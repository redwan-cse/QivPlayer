# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Outbound-only nightly hardware gate runner for QivPlayer (Phase 7A.5 S5.2, decision D7).

.DESCRIPTION
    Designed for a Windows Task Scheduler job on the owner's workstation working in a dedicated
    clone outside the development checkout. The scheduled copy of this script must live outside
    the clone so fetching a new commit cannot modify the running script.

    Outbound-only security model (D7):
      - Fetches origin/main and checks out origin/main detached; never accepts work from GitHub
        and never runs pull request code.
      - Never stops a running qivplayer.exe and never touches %LOCALAPPDATA%\QivPlayer\instances.
        If any qivplayer.exe is running, posts state=error ("skipped: a QivPlayer instance was running")
        and exits cleanly.
      - Checks that the staged Android development image matches origin/main (via IMAGE_MANIFEST.json
        or -ImageCommit) before building or running tests.
      - Runs the complete D16 non-soak [hw]~[soak] filter suite (66 disjoint filters) with per-filter
        Catch2 JUnit validation.
      - Keeps all logs and JUnit XML files local under -LogRoot. Posts one sanitized <=140-char
        commit status (context: hw-gates/nightly) with zero local paths, user names, or test output.

    Compatible with Windows PowerShell 5.1 (powershell.exe).
#>
[CmdletBinding()]
param(
    # Dedicated nightly clone directory. Never the active development checkout.
    [Parameter(Mandatory = $true)]
    [string]$Clone,

    # Path to IMAGE_MANIFEST.json of the staged development image (preferred, S5.4).
    [string]$ImageManifest = '',

    # Fallback 40-character commit SHA of the staged image when -ImageManifest is not yet present.
    [string]$ImageCommit = '',

    [string]$Repo = 'redwan-cse/QivPlayer',

    [string]$Context = 'hw-gates/nightly',

    [string]$LogRoot = (Join-Path $env:LOCALAPPDATA 'QivPlayerNightly\logs'),

    # Execute everything except posting the GitHub commit status.
    [switch]$NoPost
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not ('QivNightlyPower' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class QivNightlyPower {
    [DllImport("kernel32.dll")]
    public static extern uint SetThreadExecutionState(uint esFlags);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct STARTUPINFO {
        public int cb;
        public string lpReserved;
        public string lpDesktop;
        public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct STARTUPINFOEX {
        public STARTUPINFO StartupInfo;
        public IntPtr lpAttributeList;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PROCESS_INFORMATION {
        public IntPtr hProcess, hThread;
        public int dwProcessId, dwThreadId;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool InitializeProcThreadAttributeList(
        IntPtr lpAttributeList, int dwAttributeCount, int dwFlags, ref IntPtr lpSize);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool UpdateProcThreadAttribute(
        IntPtr lpAttributeList, uint dwFlags, IntPtr Attribute, IntPtr lpValue,
        IntPtr cbSize, IntPtr lpPreviousValue, IntPtr lpReturnSize);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern void DeleteProcThreadAttributeList(IntPtr lpAttributeList);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool CreateProcessW(
        string lpApplicationName, string lpCommandLine, IntPtr lpProcessAttributes, IntPtr lpThreadAttributes,
        bool bInheritHandles, uint dwCreationFlags, IntPtr lpEnvironment, string lpCurrentDirectory,
        ref STARTUPINFOEX lpStartupInfo, out PROCESS_INFORMATION lpProcessInformation);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetHandleInformation(IntPtr hObject, uint dwMask, uint dwFlags);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint WaitForSingleObject(IntPtr hHandle, uint dwMilliseconds);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetExitCodeProcess(IntPtr hProcess, out uint lpExitCode);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    public static int RunToFile(string exePath, string commandLine, string outFile) {
        using (var fs = new FileStream(outFile, FileMode.Create, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete)) {
            IntPtr hOut = fs.SafeFileHandle.DangerousGetHandle();
            if (!SetHandleInformation(hOut, 1u, 1u)) {
                throw new InvalidOperationException("SetHandleInformation failed: " + Marshal.GetLastWin32Error());
            }
            IntPtr attrSize = IntPtr.Zero;
            InitializeProcThreadAttributeList(IntPtr.Zero, 1, 0, ref attrSize);
            IntPtr attrBuf = Marshal.AllocHGlobal(attrSize);
            IntPtr handleSlot = Marshal.AllocHGlobal(IntPtr.Size);
            bool attrInit = false;
            try {
                Marshal.WriteIntPtr(handleSlot, hOut);
                if (!InitializeProcThreadAttributeList(attrBuf, 1, 0, ref attrSize)) {
                    throw new InvalidOperationException("InitializeProcThreadAttributeList failed: " + Marshal.GetLastWin32Error());
                }
                attrInit = true;
                if (!UpdateProcThreadAttribute(attrBuf, 0u, new IntPtr(0x00020002), handleSlot, new IntPtr(IntPtr.Size), IntPtr.Zero, IntPtr.Zero)) {
                    throw new InvalidOperationException("UpdateProcThreadAttribute failed: " + Marshal.GetLastWin32Error());
                }
                var si = new STARTUPINFOEX();
                si.StartupInfo.cb = Marshal.SizeOf(typeof(STARTUPINFOEX));
                si.StartupInfo.dwFlags = 0x00000100; // STARTF_USESTDHANDLES
                si.StartupInfo.hStdInput = new IntPtr(-1);
                si.StartupInfo.hStdOutput = hOut;
                si.StartupInfo.hStdError = hOut;
                si.lpAttributeList = attrBuf;
                PROCESS_INFORMATION pi;
                // EXTENDED_STARTUPINFO_PRESENT (0x00080000) | CREATE_NO_WINDOW (0x08000000)
                if (!CreateProcessW(exePath, commandLine, IntPtr.Zero, IntPtr.Zero, true, 0x08080000u, IntPtr.Zero, null, ref si, out pi)) {
                    throw new InvalidOperationException("CreateProcessW failed: " + Marshal.GetLastWin32Error());
                }
                try {
                    WaitForSingleObject(pi.hProcess, 0xFFFFFFFFu);
                    uint code = 1;
                    GetExitCodeProcess(pi.hProcess, out code);
                    return unchecked((int)code);
                } finally {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
            } finally {
                if (attrInit) {
                    DeleteProcThreadAttributeList(attrBuf);
                }
                Marshal.FreeHGlobal(handleSlot);
                Marshal.FreeHGlobal(attrBuf);
            }
        }
    }
}
'@
}

function Invoke-SleepInhibit {
    param([bool]$Enable)
    if ($Enable) {
        # ES_CONTINUOUS (0x80000000) | ES_SYSTEM_REQUIRED (0x00000001)
        [void][QivNightlyPower]::SetThreadExecutionState([uint32]2147483649)
    }
    else {
        # ES_CONTINUOUS (0x80000000)
        [void][QivNightlyPower]::SetThreadExecutionState([uint32]2147483648)
    }
}

function Format-SafeStatusText {
    param([string]$Text)
    $clean = ($Text -replace '[\r\n\t]+', ' ').Trim()
    # Defense-in-depth: never allow local drive paths, UNC paths, or local username into public status.
    if ($clean -match '[A-Za-z]:\\' -or $clean -match '\\\\') {
        $clean = 'nightly gate status sanitized (see local log)'
    }
    if (-not [string]::IsNullOrEmpty($env:USERNAME)) {
        $escapedUser = [regex]::Escape($env:USERNAME)
        if ($clean -match "(?i)\b$escapedUser\b") {
            $clean = 'nightly gate status sanitized (see local log)'
        }
    }
    if ($clean.Length -gt 140) {
        $clean = $clean.Substring(0, 137) + '...'
    }
    return $clean
}

function Send-CommitStatus {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Sha,

        [Parameter(Mandatory = $true)]
        [ValidateSet('success', 'failure', 'error')]
        [string]$State,

        [Parameter(Mandatory = $true)]
        [string]$Text,

        [Parameter(Mandatory = $true)]
        [string]$TargetRepo,

        [Parameter(Mandatory = $true)]
        [string]$StatusContext,

        [bool]$DryRun
    )
    $short = Format-SafeStatusText -Text $Text
    if ($DryRun) {
        Write-Host "would post: $State on $Sha : $short"
        return
    }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & gh api "repos/$TargetRepo/statuses/$Sha" -f "state=$State" -f "context=$StatusContext" -f "description=$short" | Out-Null
        $ghRc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($ghRc -ne 0) {
        throw "Could not post commit status (gh api exit=$ghRc)."
    }
}

function Read-StagedImageInfo {
    param(
        [string]$ManifestPath,
        [string]$FallbackCommit
    )
    if (-not [string]::IsNullOrWhiteSpace($ManifestPath)) {
        if (-not (Test-Path -LiteralPath $ManifestPath)) {
            throw "IMAGE_MANIFEST.json not found: $ManifestPath"
        }
        $resolvedManifest = (Resolve-Path -LiteralPath $ManifestPath).Path
        $manifestObj = Get-Content -Raw -LiteralPath $resolvedManifest | ConvertFrom-Json
        if ([int]$manifestObj.schema -ne 1) {
            throw "Unsupported IMAGE_MANIFEST.json schema version (expected 1)."
        }
        $commit = [string]$manifestObj.repo_commit
        if ($commit -notmatch '^[0-9a-fA-F]{40}$') {
            throw "IMAGE_MANIFEST.json repo_commit is missing or not a 40-char SHA."
        }
        $stageDir = Split-Path -Path $resolvedManifest -Parent
        return [PSCustomObject]@{
            Commit   = $commit.ToLowerInvariant()
            StageDir = $stageDir
        }
    }
    if (-not [string]::IsNullOrWhiteSpace($FallbackCommit)) {
        if ($FallbackCommit -notmatch '^[0-9a-fA-F]{7,40}$') {
            throw "Invalid -ImageCommit value '$FallbackCommit' (expected hex commit SHA)."
        }
        return [PSCustomObject]@{
            Commit   = $FallbackCommit.Trim()
            StageDir = ''
        }
    }
    throw 'Specify either -ImageManifest (preferred, S5.4) or -ImageCommit.'
}

if (-not (Test-Path -LiteralPath $Clone)) {
    throw "Nightly clone directory does not exist: $Clone"
}
$resolvedClone = (Resolve-Path -LiteralPath $Clone).Path
if (-not (Test-Path -LiteralPath (Join-Path $resolvedClone '.git'))) {
    throw "Nightly clone directory is not a Git checkout: $resolvedClone"
}

# Enforce D7/S5.2 rule: the running copy of this script must live outside the clone it updates.
$resolvedScript = (Resolve-Path -LiteralPath $PSCommandPath).Path
$clonePrefix = $resolvedClone.TrimEnd('\', '/') + [System.IO.Path]::DirectorySeparatorChar
if ($resolvedScript.StartsWith($clonePrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to run from inside the nightly clone ($resolvedScript). Copy run_hw_nightly.ps1 outside the clone per docs/OPERATIONS-NIGHTLY.md."
}

$sha = $null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
New-Item -ItemType Directory -Force -Path $LogRoot | Out-Null
$log = Join-Path $LogRoot "nightly-$stamp.log"

Invoke-SleepInhibit -Enable $true
Push-Location -LiteralPath $resolvedClone
try {
    Add-Content -LiteralPath $log -Value "=== QivPlayer Nightly Hardware Gates ($stamp) ==="

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & git fetch --quiet origin main 2>&1 | Out-File -FilePath $log -Append -Encoding utf8
        $fetchRc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($fetchRc -ne 0) { throw "git fetch origin main failed (exit=$fetchRc)" }

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & git checkout --quiet --detach origin/main 2>&1 | Out-File -FilePath $log -Append -Encoding utf8
        $coRc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($coRc -ne 0) { throw "git checkout --detach origin/main failed (exit=$coRc)" }

    $porcelain = (& git status --porcelain)
    if ($LASTEXITCODE -ne 0) { throw 'git status failed' }
    if ($porcelain) { throw 'the nightly clone is not clean' }

    $sha = (& git rev-parse HEAD).Trim()
    if ($LASTEXITCODE -ne 0 -or $sha -notmatch '^[0-9a-fA-F]{40}$') {
        throw 'could not resolve HEAD commit SHA'
    }
    Add-Content -LiteralPath $log -Value "HEAD=$sha"

    # Never compete with, or stop, an instance the owner started.
    if (Get-Process -Name 'qivplayer' -ErrorAction SilentlyContinue) {
        Add-Content -LiteralPath $log -Value 'SKIPPED: running qivplayer.exe detected'
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: a QivPlayer instance was running' -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
        return
    }

    # The staged image must match the guest OS/HAL/kernel/ABI code of this commit.
    $imageInfo = Read-StagedImageInfo -ManifestPath $ImageManifest -FallbackCommit $ImageCommit
    $imageCommit = $imageInfo.Commit
    if (-not [string]::IsNullOrEmpty($imageInfo.StageDir)) {
        $env:QIV_AOSP_STAGE_DIR = $imageInfo.StageDir
        Add-Content -LiteralPath $log -Value "QIV_AOSP_STAGE_DIR=$($imageInfo.StageDir)"
    }
    Add-Content -LiteralPath $log -Value "IMAGE_COMMIT=$imageCommit"

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $changed = @(& git diff --name-only "$imageCommit..$sha" -- `
            common guest `
            ':(exclude)guest/tests/fuzz_corpus/**' `
            ':(exclude)guest/tests/fuzz_*.cpp' `
            ':(exclude)guest/tests/golden/**' `
            ':(exclude)guest/tests/linux_*' 2>&1)
        $diffRc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($diffRc -ne 0 -or $changed.Count -gt 0) {
        Add-Content -LiteralPath $log -Value ("SKIPPED: image staleness check diffRc=$diffRc changed_count=$($changed.Count)")
        if ($changed.Count -gt 0) {
            $changed | Out-File -FilePath $log -Append -Encoding utf8
        }
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: the staged image is older than the guest code' -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
        return
    }

    # Full build in an isolated powershell.exe child so native CMake warnings on stderr never
    # trigger PS 5.1 ErrorActionPreference=Stop inside redirected pipelines, while real build
    # failures still return non-zero $LASTEXITCODE.
    Add-Content -LiteralPath $log -Value '=== Build (clang-cl-relwithdebinfo -WarningsAsErrors) ==='
    $buildOk = $true
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & powershell.exe -NoProfile -ExecutionPolicy Bypass `
            -File (Join-Path $resolvedClone 'tools\build.ps1') `
            -Preset clang-cl-relwithdebinfo -WarningsAsErrors 2>&1 |
            Out-File -FilePath $log -Append -Encoding utf8
        if ($LASTEXITCODE -ne 0) { $buildOk = $false }
    }
    catch {
        Add-Content -LiteralPath $log -Value ("BUILD_EXCEPTION: " + $_.ToString())
        $buildOk = $false
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if (-not $buildOk) {
        Send-CommitStatus -Sha $sha -State 'failure' -Text 'build failed' -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
        return
    }

    $exe = '.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe'
    if (-not (Test-Path -LiteralPath $exe)) {
        Send-CommitStatus -Sha $sha -State 'failure' -Text 'build failed: test binary missing' -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
        return
    }

    # Enable all 10 non-soak hardware gate switches (decision D16 + Phase 7B).
    $env:QIV_REQUIRE_PHASE4_AOSP = '1'
    $env:QIV_REQUIRE_PHASE5_GAMING = '1'
    $env:QIV_REQUIRE_PHASE6A_CONSUMER = '1'
    $env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
    $env:QIV_REQUIRE_PHASE6E_POLISH = '1'
    $env:QIV_REQUIRE_PHASE6F_HW = '1'
    $env:QIV_REQUIRE_PHASE6G_HW = '1'
    $env:QIV_REQUIRE_PHASE6H_HW = '1'
    $env:QIV_REQUIRE_PHASE7A_HW = '1'
    $env:QIV_REQUIRE_PHASE7B_HW = '1'

    # Complete authoritative D16 non-soak [hw]~[soak] filter list (66 disjoint filters = 140 tests;
    # synced with qiv_host_tests.exe "[hw]~[soak]" --list-tests).
    $allowSkip = @('[phase6a][gms][hw]', '[phase6b][gms][hw]', '[phase7b][hw][qivroot]', '[phase7b][hw][shipping_user]')
    $filters = @(
        # Primary / Core gates (4 filters -> 14 tests)
        '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase6g][multiwindow][hw]',
        # Unswitched host GPU / D3D11 / ANGLE / Vulkan / Video / Cache / Transcoder / Interop (9 filters -> 39 tests)
        '[angle][hw]~[gpu_worker]', '[vulkan][hw]~[phase7a]~[phase7a5]', '[d3d11][hw]', '[interop][hw]', '[cache][hw]', '[transcode][hw]',
        '[video][hw]', '[gpu_worker][hw]', '[hal][memtrack][hw]',
        # Unswitched VMM / WHPX / Slab / QivBus / Paravirt devices & Linux 6.1 (13 filters -> 35 tests)
        '[whpx][hw]', '[vm][hw]', '[qiv_bus][hw]', '[slab][hw]', '[blk][hw]', '[adb][hw]~[phase7a5]',
        '[asg][hw]', '[balloon][hw]', '[touch][hw]', '[audio][hw]~[phase7a5]~[phase7b]', '[net][hw]~[audio]~[phase7a5]',
        '[wifi][hw]', '[kernel][hw]',
        # Unswitched Linux 6.1 Phase 1-3 gates (3 filters -> 3 tests)
        '[phase1][hw]', '[phase2][hw]', '[phase3][hw]',
        # Switched AOSP Phase 4 & 6A-6H gates (17 filters -> 18 tests)
        '[phase4][hw]', '[phase6a][hw]~[gms]', '[phase6a][gms][hw]',
        '[phase6b][hw]~[gms]', '[phase6b][gms][hw]', '[phase6d][multires][hw]',
        '[phase6e][media][hw]', '[phase6e][storage][hw]', '[phase6e][reboot][hw]', '[phase6e][identity][hw]',
        '[phase6f][gpu_text][hw]', '[phase6f][identity][hw]', '[phase6f][storage][hw]', '[phase6f][media][hw]',
        '[phase6g][tabs][hw]', '[phase6h][compat][hw]', '[phase6h][camera][hw]',
        # Phase 7A.5 Wave gates (6 filters -> 8 tests)
        '[phase7a5][hw][ownership]', '[phase7a5][hw][vulkan]', '[phase7a5][hw][audio]', '[phase7a5][hw][features]',
        '[phase7a5][hw][net]', '[phase7a5][hw][adb]',
        # Phase 7B gates (13 filters -> 13 tests)
        '[phase7b][hw][ipv6]', '[phase7b][hw][pagesize]', '[phase7b][hw][gnss]',
        '[phase7b][hw][hal_realism]', '[phase7b][hw][audio_capture]', '[phase7b][hw][display_hz]',
        '[phase7b][hw][hwvideo]', '[phase7b][hw][gpu_proc]', '[phase7b][hw][gles32]',
        '[phase7b][hw][compat_7b7]', '[phase7b][hw][qivroot_stock]', '[phase7b][hw][qivroot]',
        '[phase7b][hw][shipping_user]',
        # Phase 7B.8A VMM/blk verified-handoff HW gates (1 filter -> 3 tests)
        '[phase7b8][hw]'
    )

    $failed = @()
    foreach ($filter in $filters) {
        $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $junit = Join-Path $LogRoot "nightly-$stamp-$slug.xml"
        $filterOut = Join-Path $LogRoot "nightly-$stamp-$slug.out.log"
        if (Test-Path -LiteralPath $junit) { Remove-Item -LiteralPath $junit -Force -ErrorAction SilentlyContinue }

        Add-Content -LiteralPath $log -Value "=== $filter ==="
        # Redirect stdout/stderr to a real Win32 file handle via CreateProcessW + explicit
        # PROC_THREAD_ATTRIBUTE_HANDLE_LIST and wait strictly on the child process handle so a
        # detached adb fork-server cannot hold an anonymous pipe open and hang the runner.
        $resolvedExe = (Resolve-Path -LiteralPath $exe).Path
        $cmdLine = "`"$resolvedExe`" `"$filter`" -r console -r `"junit::out=$junit`""
        $rc = [QivNightlyPower]::RunToFile($resolvedExe, $cmdLine, $filterOut)
        if (Test-Path -LiteralPath $filterOut) {
            $chunk = Get-Content -Raw -LiteralPath $filterOut -ErrorAction SilentlyContinue
            if (-not [string]::IsNullOrEmpty($chunk)) {
                Add-Content -LiteralPath $log -Value $chunk
            }
            Remove-Item -LiteralPath $filterOut -Force -ErrorAction SilentlyContinue
        }

        $gateOk = $false
        $summary = "exit=$rc junit=missing"
        if (Test-Path -LiteralPath $junit) {
            try {
                [xml]$doc = Get-Content -Raw -LiteralPath $junit
                $suites = @($doc.SelectNodes('//testsuite'))
                $totalTests = 0
                $totalFailures = 0
                $totalErrors = 0
                $totalSkipped = 0
                foreach ($suite in $suites) {
                    if ($null -ne $suite.Attributes['tests']) { $totalTests += [int]$suite.Attributes['tests'].Value }
                    if ($null -ne $suite.Attributes['failures']) { $totalFailures += [int]$suite.Attributes['failures'].Value }
                    if ($null -ne $suite.Attributes['errors']) { $totalErrors += [int]$suite.Attributes['errors'].Value }
                    if ($null -ne $suite.Attributes['skipped']) { $totalSkipped += [int]$suite.Attributes['skipped'].Value }
                }
                $testCases = @($doc.SelectNodes('//testcase')).Count
                $skippedNodes = @($doc.SelectNodes('//skipped')).Count
                $skipAllowed = ($allowSkip -contains $filter)
                $skipOk = $skipAllowed -or ($totalSkipped -eq 0 -and $skippedNodes -eq 0)
                $rcOk = ($rc -eq 0) -or ($skipAllowed -and $rc -eq 4 -and $totalSkipped -gt 0 -and $totalFailures -eq 0 -and $totalErrors -eq 0)
                $summary = "exit=$rc tests=$totalTests testcases=$testCases failures=$totalFailures errors=$totalErrors skipped=$totalSkipped skipped_nodes=$skippedNodes"
                if ($rcOk -and $totalTests -gt 0 -and $testCases -gt 0 -and $totalFailures -eq 0 -and $totalErrors -eq 0 -and $skipOk) {
                    $gateOk = $true
                }
            }
            catch {
                $summary = "exit=$rc junit_parse_error=$($_.Exception.Message)"
            }
        }
        Add-Content -LiteralPath $log -Value "GATE_SUMMARY $filter : $summary"
        if (-not $gateOk) {
            $failed += $filter
        }
    }

    if ($failed.Count -eq 0) {
        Send-CommitStatus -Sha $sha -State 'success' -Text "$($filters.Count) hardware gate filters passed" -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
    }
    else {
        Send-CommitStatus -Sha $sha -State 'failure' -Text ("failed ($($failed.Count)/$($filters.Count)): " + ($failed -join ' ')) -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
    }
}
catch {
    Add-Content -LiteralPath $log -Value $_.ToString()
    if ($sha) {
        try {
            Send-CommitStatus -Sha $sha -State 'error' -Text 'nightly script error: see the local log' -TargetRepo $Repo -StatusContext $Context -DryRun ([bool]$NoPost)
        }
        catch {
            Add-Content -LiteralPath $log -Value ("STATUS_POST_ERROR: " + $_.Exception.Message)
        }
    }
    exit 1
}
finally {
    Pop-Location
    Invoke-SleepInhibit -Enable $false
}
