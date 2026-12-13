# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Nightly hardware gates for QivPlayer. Example for story S5.2 of the Phase 7A.5 plan.

.DESCRIPTION
    This example was never run. Check every path, parameter and command against the repository.

    It is meant for a scheduled task on the owner's workstation, working in its own clone.
    It is outbound only: it fetches main, builds, runs the hardware gates and posts one commit
    status. Nothing on the workstation accepts work from GitHub.

    It never stops a qivplayer.exe and never touches %LOCALAPPDATA%\QivPlayer\instances.
    Logs stay on the workstation. The status text holds no paths and no test output.
#>
[CmdletBinding()]
param(
    # A dedicated clone. Never the development checkout.
    [Parameter(Mandatory)] [string] $Clone,
    # IMAGE_MANIFEST.json of the staged development image (story S5.4).
    [Parameter(Mandatory)] [string] $ImageManifest,
    [string] $Repo = 'redwan-cse/QivPlayer',
    [string] $Context = 'hw-gates/nightly',
    [string] $LogRoot = (Join-Path $env:LOCALAPPDATA 'QivPlayerNightly\logs'),
    # Do everything except post the status.
    [switch] $NoPost
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Send-CommitStatus {
    param([string] $Sha, [ValidateSet('success', 'failure', 'error')] [string] $State, [string] $Text)
    $short = if ($Text.Length -gt 140) { $Text.Substring(0, 140) } else { $Text }
    if ($NoPost) {
        Write-Host "would post: $State on $Sha : $short"
        return
    }
    gh api "repos/$Repo/statuses/$Sha" -f "state=$State" -f "context=$Context" -f "description=$short" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'could not post the commit status' }
}

$sha = $null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
New-Item -ItemType Directory -Force -Path $LogRoot | Out-Null
$log = Join-Path $LogRoot "nightly-$stamp.log"

Push-Location $Clone
try {
    git fetch --quiet origin main
    if ($LASTEXITCODE -ne 0) { throw 'git fetch failed' }
    git checkout --quiet --detach origin/main
    if ($LASTEXITCODE -ne 0) { throw 'git checkout failed' }
    if (git status --porcelain) { throw 'the nightly clone is not clean' }
    $sha = (git rev-parse HEAD).Trim()

    # Never compete with, or stop, an instance the owner started.
    if (Get-Process -Name 'qivplayer' -ErrorAction SilentlyContinue) {
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: a QivPlayer instance was running'
        return
    }

    # The staged image must match the guest code of this commit.
    $manifest = Get-Content -Raw -LiteralPath $ImageManifest | ConvertFrom-Json
    $imageCommit = [string] $manifest.repo_commit
    $changed = git diff --name-only "$imageCommit..$sha" -- guest common
    if ($LASTEXITCODE -ne 0 -or $changed) {
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: the staged image is older than the guest code'
        return
    }

    # Full build so qivplayer.exe (used by [phase6g][multiwindow][hw]) and qiv_host_tests.exe match HEAD.
    & .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors *>> $log
    if ($LASTEXITCODE -ne 0) {
        Send-CommitStatus -Sha $sha -State 'failure' -Text 'build failed'
        return
    }

    $exe = '.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe'
    $env:QIV_REQUIRE_PHASE4_AOSP = '1'
    $env:QIV_REQUIRE_PHASE5_GAMING = '1'
    $env:QIV_REQUIRE_PHASE6A_CONSUMER = '1'
    $env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
    $env:QIV_REQUIRE_PHASE6E_POLISH = '1'
    $env:QIV_REQUIRE_PHASE6F_HW = '1'
    $env:QIV_REQUIRE_PHASE6G_HW = '1'
    $env:QIV_REQUIRE_PHASE6H_HW = '1'
    $env:QIV_REQUIRE_PHASE7A_HW = '1'

    # Complete D16 non-soak [hw] filter list (same list as docs/plans/2026-12-12-phase-7a5-hardening.md).
    # Group subtotals derived from --list-tests: 14 + 23 + 30 + 3 + 18 = 88 non-soak tests across 43 filters.
    $allowSkip = @('[phase6a][gms][hw]', '[phase6b][gms][hw]')
    $filters = @(
        # Primary / Core gates (4 filters -> 14 tests)
        '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase6g][multiwindow][hw]',
        # Unswitched host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop (6 filters -> 23 tests)
        '[angle][hw]', '[vulkan][hw]', '[d3d11][hw]', '[interop][hw]', '[cache][hw]', '[transcode][hw]',
        # Unswitched VMM / WHPX / Slab / QivBus / Paravirt devices & Linux 6.1 (13 filters -> 30 tests)
        '[whpx][hw]', '[vm][hw]', '[qiv_bus][hw]', '[slab][hw]', '[blk][hw]', '[adb][hw]',
        '[asg][hw]', '[balloon][hw]', '[touch][hw]', '[audio][hw]', '[net][hw]~[audio]',
        '[wifi][hw]', '[kernel][hw]',
        # Unswitched Linux 6.1 Phase 1-3 gates (3 filters -> 3 tests)
        '[phase1][hw]', '[phase2][hw]', '[phase3][hw]',
        # Switched AOSP Phase 4 & 6A-6H gates (17 filters -> 18 tests)
        '[phase4][hw]', '[phase6a][hw]~[gms]', '[phase6a][gms][hw]',
        '[phase6b][hw]~[gms]', '[phase6b][gms][hw]', '[phase6d][multires][hw]',
        '[phase6e][media][hw]', '[phase6e][storage][hw]', '[phase6e][reboot][hw]', '[phase6e][identity][hw]',
        '[phase6f][gpu_text][hw]', '[phase6f][identity][hw]', '[phase6f][storage][hw]', '[phase6f][media][hw]',
        '[phase6g][tabs][hw]', '[phase6h][compat][hw]', '[phase6h][camera][hw]'
    )
    $p7a5List = & $exe '[phase7a5][hw]' --list-tests 2>$null
    if ($LASTEXITCODE -eq 0 -and (($p7a5List | Select-Object -Last 1) -match '^([1-9]\d*) matching test case')) {
        $filters += '[phase7a5][hw]'
    }

    $failed = @()
    foreach ($filter in $filters) {
        $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $junit = Join-Path $LogRoot "nightly-$stamp-$slug.xml"
        if (Test-Path -LiteralPath $junit) { Remove-Item -LiteralPath $junit -Force }

        Add-Content -LiteralPath $log -Value "=== $filter ==="
        & $exe $filter -r console -r "junit::out=$junit" *>> $log
        $rc = $LASTEXITCODE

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
                $summary = "exit=$rc tests=$totalTests testcases=$testCases failures=$totalFailures errors=$totalErrors skipped=$totalSkipped skipped_nodes=$skippedNodes"
                if ($rc -eq 0 -and $totalTests -gt 0 -and $testCases -gt 0 -and $totalFailures -eq 0 -and $totalErrors -eq 0 -and $skipOk) {
                    $gateOk = $true
                }
            }
            catch {
                $summary = "exit=$rc junit_parse_error=$($_.Exception.Message)"
            }
        }
        Add-Content -LiteralPath $log -Value "GATE_SUMMARY $filter : $summary"
        if (-not $gateOk) { $failed += $filter }
    }

    if ($failed.Count -eq 0) {
        Send-CommitStatus -Sha $sha -State 'success' -Text "$($filters.Count) hardware gate filters passed"
    }
    else {
        Send-CommitStatus -Sha $sha -State 'failure' -Text ('failed: ' + ($failed -join ' '))
    }
}
catch {
    Add-Content -LiteralPath $log -Value $_.ToString()
    if ($sha) {
        try { Send-CommitStatus -Sha $sha -State 'error' -Text 'nightly script error: see the local log' } catch { }
    }
    exit 1
}
finally {
    Pop-Location
}

<#
Owner, once (see docs/OPERATIONS-NIGHTLY.md). Schedule a copy of this script that lives outside
the clone, so a checkout cannot change a script that is running:

    $action  = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument (
        '-NoProfile -ExecutionPolicy Bypass -File C:\QivNightly\run_hw_nightly.ps1 ' +
        '-Clone C:\QivNightly\QivPlayer -ImageManifest C:\QivNightly\image\IMAGE_MANIFEST.json')
    $trigger = New-ScheduledTaskTrigger -Daily -At 3am
    Register-ScheduledTask -TaskName 'QivPlayer nightly hardware gates' -Action $action -Trigger $trigger

Run it only while you are logged on: the gates open a window and use the GPU.
#>
