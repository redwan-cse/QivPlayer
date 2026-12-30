# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Runs QivPlayer dEQP-VK and dEQP-GLES31/32 conformance subsets over ADB and parses QPA results.

.DESCRIPTION
    Executes dEQP-VK (info, smoke) and dEQP-GLES31/32 (gles31_info, gles31_compute, gles32_info,
    gles32_functional) subsets on a running QivPlayer Android guest, pulls each .qpa log locally,
    summarizes counts by StatusCode, lists every non-passing test with its first diagnostic line,
    and enforces that dEQP-VK.info.device_mandatory_features passes when 'info' is run (never waived).

    Compatible with Windows PowerShell 5.1 (powershell.exe).
#>
[CmdletBinding()]
param(
    # Target ADB serial (e.g. 127.0.0.1:5555).
    [Parameter(Mandatory = $true)]
    [string]$Serial,

    # Local directory where .qpa logs and summary files will be written.
    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    # Path to adb.exe. Defaults to PATH or ..\qiv-deps\stage\platform-tools\adb.exe.
    [string]$AdbPath = '',

    # Android package and activity built from AOSP external/deqp.
    [string]$Package = 'com.drawelements.deqp',
    [string]$Activity = 'android.app.NativeActivity',

    # Per-group execution timeout in seconds.
    [ValidateRange(60, 7200)]
    [int]$TimeoutSeconds = 1800,

    # Subset groups to execute. Defaults to S6.1 required groups: info and smoke.
    [string[]]$Groups = @('info', 'smoke')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Resolve-AdbExecutable {
    param([string]$Requested)
    if (-not [string]::IsNullOrWhiteSpace($Requested)) {
        if (-not (Test-Path -LiteralPath $Requested)) {
            throw "Requested adb executable not found: $Requested"
        }
        return (Resolve-Path -LiteralPath $Requested).Path
    }
    $onPath = Get-Command 'adb.exe' -ErrorAction SilentlyContinue
    if ($null -ne $onPath) {
        return $onPath.Source
    }
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $depsStage = Join-Path (Split-Path -Parent $repoRoot) 'qiv-deps\stage'
    foreach ($cand in @(
            (Join-Path $depsStage 'adb.exe'),
            (Join-Path $depsStage 'platform-tools\adb.exe')
        )) {
        if (Test-Path -LiteralPath $cand) {
            return (Resolve-Path -LiteralPath $cand).Path
        }
    }
    throw 'adb.exe not found on PATH or under ..\qiv-deps\stage. Pass -AdbPath.'
}

function Invoke-Adb {
    param(
        [string]$AdbExe,
        [string]$DeviceSerial,
        [string[]]$Arguments,
        [switch]$AllowFailure
    )
    $allArgs = @('-s', $DeviceSerial) + $Arguments
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & $AdbExe @allArgs 2>&1
        $code = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if (-not $AllowFailure -and $code -ne 0) {
        $text = ($output | Out-String).Trim()
        throw "adb $($allArgs -join ' ') failed with exit code ${code}: $text"
    }
    return [pscustomobject]@{
        ExitCode = $code
        Output   = ($output | Out-String)
    }
}

function Wait-DeqpProcessExit {
    param(
        [string]$AdbExe,
        [string]$DeviceSerial,
        [string]$Pkg,
        [string]$RemoteLog,
        [int]$MaxSeconds
    )
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $sawRunning = $false
    $workerProc = "${Pkg}:testercore"
    while ($sw.Elapsed.TotalSeconds -lt $MaxSeconds) {
        $endRes = Invoke-Adb -AdbExe $AdbExe -DeviceSerial $DeviceSerial -Arguments @('shell', 'grep', '-q', '#endSession', $RemoteLog) -AllowFailure
        if ($endRes.ExitCode -eq 0) {
            return
        }
        $pidRes = Invoke-Adb -AdbExe $AdbExe -DeviceSerial $DeviceSerial -Arguments @('shell', 'pidof', $workerProc, $Pkg) -AllowFailure
        $pidText = $pidRes.Output.Trim()
        if (-not [string]::IsNullOrWhiteSpace($pidText)) {
            $sawRunning = $true
            Start-Sleep -Seconds 2
            continue
        }
        if ($sawRunning) {
            # Process exited; give filesystem a brief moment then return so caller inspects QPA.
            Start-Sleep -Seconds 1
            return
        }
        Start-Sleep -Seconds 2
    }
    throw "Timed out waiting for $Pkg to finish after $MaxSeconds seconds (remote log: $RemoteLog)."
}

function Read-QpaResult {
    param([string]$QpaPath)
    if (-not (Test-Path -LiteralPath $QpaPath)) {
        throw "QPA log file missing: $QpaPath"
    }
    $counts = @{}
    $cases = New-Object 'System.Collections.Generic.List[object]'
    $currentCase = ''
    $currentStatus = ''
    $currentMessage = ''
    $inCase = $false

    $reader = [System.IO.StreamReader]::new($QpaPath, [System.Text.Encoding]::UTF8)
    try {
        while (-not $reader.EndOfStream) {
            $line = $reader.ReadLine()
            if ($line -match '^#beginTestCaseResult\s+(\S+)') {
                $currentCase = $Matches[1]
                $currentStatus = ''
                $currentMessage = ''
                $inCase = $true
                continue
            }
            if (-not $inCase) {
                continue
            }
            if ($line -match '<Result\s+StatusCode="([^"]+)">([^<]*)</Result>') {
                $currentStatus = $Matches[1]
                $currentMessage = $Matches[2].Trim()
                continue
            }
            if ($line -match '<Result\s+StatusCode="([^"]+)"') {
                $currentStatus = $Matches[1]
                continue
            }
            if ($line -match '^#endTestCaseResult') {
                $statusKey = if ([string]::IsNullOrWhiteSpace($currentStatus)) { 'Incomplete' } else { $currentStatus }
                if (-not $counts.ContainsKey($statusKey)) {
                    $counts[$statusKey] = 0
                }
                $counts[$statusKey] = [int]$counts[$statusKey] + 1
                $cases.Add([pscustomobject]@{
                        CasePath   = $currentCase
                        StatusCode = $statusKey
                        Message    = $currentMessage
                    }) | Out-Null
                $inCase = $false
                $currentCase = ''
                $currentStatus = ''
                $currentMessage = ''
            }
        }
    }
    finally {
        $reader.Dispose()
    }

    return [pscustomobject]@{
        TotalCases = $cases.Count
        Counts     = $counts
        Cases      = $cases
    }
}

$groupPatterns = @{
    info              = 'dEQP-VK.info.*'
    smoke             = 'dEQP-VK.api.smoke.*'
    gles31_info       = 'dEQP-GLES31.info.*'
    gles31_compute    = 'dEQP-GLES31.functional.compute.basic.*'
    gles32_info       = 'dEQP-GLES31.functional.geometry_shading.basic.*'
    gles32_functional = 'dEQP-GLES31.functional.draw_base_vertex.draw_elements_base_vertex.*'
}

foreach ($g in $Groups) {
    if (-not $groupPatterns.ContainsKey($g)) {
        throw "Unsupported dEQP group '$g'. Supported groups: $($groupPatterns.Keys -join ', ')."
    }
}

$adb = Resolve-AdbExecutable -Requested $AdbPath
if (-not (Test-Path -LiteralPath $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}
$resolvedOutDir = (Resolve-Path -LiteralPath $OutDir).Path

$pkgCheck = Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'pm', 'list', 'packages', $Package)
if ($pkgCheck.Output -notmatch [regex]::Escape("package:$Package")) {
    throw "dEQP package '$Package' is not installed on $Serial. Build external/deqp from the AOSP tree and install it first."
}

# Ensure dEQP can write logs under /sdcard/Download on Android 16 without scoped-storage denial.
[void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'appops', 'set', $Package, 'MANAGE_EXTERNAL_STORAGE', 'allow') -AllowFailure)
[void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'pm', 'grant', $Package, 'android.permission.WRITE_EXTERNAL_STORAGE') -AllowFailure)
[void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'pm', 'grant', $Package, 'android.permission.READ_EXTERNAL_STORAGE') -AllowFailure)

$allSummaries = New-Object 'System.Collections.Generic.List[object]'
$mandatoryFeaturesStatus = $null

foreach ($groupName in $Groups) {
    $pattern = $groupPatterns[$groupName]
    $remoteQpa = "/sdcard/Download/deqp-$groupName.qpa"
    $localQpa = Join-Path $resolvedOutDir "deqp-$groupName.qpa"

    [void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'am', 'force-stop', $Package) -AllowFailure)
    [void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('shell', 'rm', '-f', $remoteQpa) -AllowFailure)

    $cmdLine = "deqp --deqp-case=$pattern --deqp-log-filename=$remoteQpa"
    Write-Output "[dEQP S6.1] Starting group '$groupName' ($pattern) -> $remoteQpa"
    [void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @(
            'shell', 'am', 'start', '-W',
            '-n', "$Package/$Activity",
            '-e', 'cmdLine', "'$cmdLine'"
        ))

    Wait-DeqpProcessExit -AdbExe $adb -DeviceSerial $Serial -Pkg $Package -RemoteLog $remoteQpa -MaxSeconds $TimeoutSeconds
    [void](Invoke-Adb -AdbExe $adb -DeviceSerial $Serial -Arguments @('pull', $remoteQpa, $localQpa))

    $parsed = Read-QpaResult -QpaPath $localQpa
    if ($parsed.TotalCases -le 0) {
        throw "dEQP group '$groupName' produced 0 test case results in $localQpa."
    }

    $nonPassing = @($parsed.Cases | Where-Object { $_.StatusCode -ne 'Pass' -and $_.StatusCode -ne 'NotSupported' })
    if ($groupName -eq 'info') {
        $mf = $parsed.Cases | Where-Object { $_.CasePath -eq 'dEQP-VK.info.device_mandatory_features' } | Select-Object -First 1
        $mandatoryFeaturesStatus = if ($null -ne $mf) { $mf.StatusCode } else { 'Missing' }
    }

    $summaryObj = [pscustomobject]@{
        Group            = $groupName
        CasePattern      = $pattern
        QpaPath          = $localQpa
        TotalCases       = $parsed.TotalCases
        StatusCounts     = $parsed.Counts
        NonPassingCases  = $nonPassing
    }
    $allSummaries.Add($summaryObj) | Out-Null

    Write-Output "[dEQP S6.1] Group '$groupName' complete: total=$($parsed.TotalCases)"
    foreach ($k in ($parsed.Counts.Keys | Sort-Object)) {
        Write-Output "  $k : $($parsed.Counts[$k])"
    }
    if ($nonPassing.Count -gt 0) {
        Write-Output "  Non-passing cases ($($nonPassing.Count)):"
        foreach ($np in $nonPassing) {
            Write-Output "    - $($np.CasePath) [$($np.StatusCode)] $($np.Message)"
        }
    }
}

$jsonPath = Join-Path $resolvedOutDir 'deqp-subset-summary.json'
$allSummaries | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $jsonPath -Encoding UTF8

if ($Groups -contains 'info' -and $mandatoryFeaturesStatus -ne 'Pass') {
    throw "dEQP-VK.info.device_mandatory_features did not pass (status: $mandatoryFeaturesStatus). Never waive this test (W6 S6.1)."
}

Write-Output "[dEQP S6.1] Summary written to $jsonPath"
