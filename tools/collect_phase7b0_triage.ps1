# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Secret-free diagnostic collector for QivPlayer Phase 7B.0 post-7A.5 triage.

.DESCRIPTION
    Collects platform baseline, declared hardware features, WebView configuration,
    SurfaceFlinger/gfxinfo frame-pacing telemetry, APK native ABI slices, and
    redacted crash/tombstone/AVC/seccomp logs from an isolated loopback ADB instance.

    Security invariants:
      - Accepts loopback ADB serials only (^127\.0\.0\.1:\d+$).
      - Refuses to write inside the repository tree so diagnostic dumps cannot enter Git.
      - Never reads /data/data/*, account databases, OAuth tokens, or cookies, and redacts
        email/Bearer/token patterns defensively from captured logcat excerpts.
      - Compatible with Windows PowerShell 5.1 (powershell.exe).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Serial,

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$Package = '',

    [int]$AdbServerPort = 0,

    [int]$LaunchWaitSeconds = 8,

    [string]$AdbPath = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($Serial -notmatch '^127\.0\.0\.1:(\d+)$') {
    throw "Refusing non-loopback ADB serial '$Serial'. Only 127.0.0.1:<port> is permitted."
}
$serialPort = [int]$Matches[1]
if ($serialPort -lt 1 -or $serialPort -gt 65535) {
    throw "Invalid loopback ADB port '$serialPort' in serial '$Serial'."
}

if (-not [string]::IsNullOrWhiteSpace($Package)) {
    if ($Package -notmatch '^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z0-9_]+)+$') {
        throw "Invalid Android package name '$Package'."
    }
}

if ($AdbServerPort -lt 0 -or $AdbServerPort -gt 65535) {
    throw "Invalid -AdbServerPort '$AdbServerPort'."
}
if ($LaunchWaitSeconds -lt 1 -or $LaunchWaitSeconds -gt 60) {
    throw "Invalid -LaunchWaitSeconds '$LaunchWaitSeconds' (expected 1..60)."
}

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$resolvedOutParent = [System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir))
$repoPrefix = $repoRoot.TrimEnd('\', '/') + [System.IO.Path]::DirectorySeparatorChar
if ($resolvedOutParent.Equals($repoRoot, [System.StringComparison]::OrdinalIgnoreCase) -or
    $resolvedOutParent.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to write triage output inside the repository tree ($resolvedOutParent). Use a directory under %TEMP% or outside the repo."
}

function Resolve-AdbExecutable {
    param([string]$ExplicitPath, [string]$RepoDir)
    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (-not (Test-Path -LiteralPath $ExplicitPath)) {
            throw "Specified -AdbPath does not exist: $ExplicitPath"
        }
        return (Resolve-Path -LiteralPath $ExplicitPath).Path
    }
    $cmd = Get-Command -Name 'adb.exe' -ErrorAction SilentlyContinue
    if ($cmd) {
        return $cmd.Source
    }
    $fallback = Join-Path (Split-Path -Path $RepoDir -Parent) 'qiv-deps\platform-tools\adb.exe'
    if (Test-Path -LiteralPath $fallback) {
        return (Resolve-Path -LiteralPath $fallback).Path
    }
    throw 'Could not locate adb.exe on PATH or under ..\qiv-deps\platform-tools\adb.exe.'
}

function Format-RedactedText {
    param([string]$Text)
    if ([string]::IsNullOrEmpty($Text)) {
        return ''
    }
    $redacted = [regex]::Replace($Text, '[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}', '<REDACTED_EMAIL>')
    $redacted = [regex]::Replace($redacted, '(?i)(Bearer\s+)[A-Za-z0-9._\-+/=]+', '$1<REDACTED_TOKEN>')
    $redacted = [regex]::Replace($redacted, '(?i)(cookie|set-cookie|authorization)\s*[:=]\s*[^\r\n]+', '$1=<REDACTED>')
    $redacted = [regex]::Replace($redacted, '(?i)(oauth_token|access_token|refresh_token|id_token)\s*[:=]\s*\S+', '$1=<REDACTED>')
    return $redacted
}

function Invoke-AdbCommand {
    param(
        [string]$Exe,
        [int]$ServerPort,
        [string]$TargetSerial,
        [string[]]$AdbArgs
    )
    $allArgs = New-Object System.Collections.Generic.List[string]
    if ($ServerPort -gt 0) {
        $allArgs.Add('-P')
        $allArgs.Add([string]$ServerPort)
    }
    if (-not [string]::IsNullOrEmpty($TargetSerial)) {
        $allArgs.Add('-s')
        $allArgs.Add($TargetSerial)
    }
    foreach ($a in $AdbArgs) {
        $allArgs.Add($a)
    }

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $raw = & $Exe @allArgs 2>&1
        $rc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    $text = ($raw | ForEach-Object { [string]$_ }) -join "`n"
    return [PSCustomObject]@{
        ExitCode = $rc
        Output   = $text
    }
}

function Write-SafeUtf8File {
    param(
        [string]$Path,
        [string]$Content
    )
    $safe = Format-RedactedText -Text $Content
    [System.IO.File]::WriteAllText($Path, $safe, (New-Object System.Text.UTF8Encoding($false)))
}

$adbExe = Resolve-AdbExecutable -ExplicitPath $AdbPath -RepoDir $repoRoot
New-Item -ItemType Directory -Force -Path $resolvedOutParent | Out-Null

# Ensure loopback transport is connected and responsive.
[void](Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial '' -AdbArgs @('connect', $Serial))
$probe = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'echo', 'QIV_TRIAGE_READY')
if ($probe.ExitCode -ne 0 -or $probe.Output -notmatch 'QIV_TRIAGE_READY') {
    throw "ADB loopback target '$Serial' is not reachable (exit=$($probe.ExitCode)): $($probe.Output)"
}

Write-Host "[Phase 7B.0 Triage] Collecting platform baseline from $Serial -> $resolvedOutParent"

$baselineCmd = @(
    'echo ===_BUILD_AND_IDENTITY_===',
    'for p in ro.build.type ro.build.tags ro.build.fingerprint ro.build.version.release ro.build.version.sdk ro.product.model ro.product.manufacturer ro.product.brand ro.product.device ro.product.cpu.abilist ro.product.cpu.abilist64 ro.product.cpu.abilist32 ro.opengles.version ro.boot.product.vendor.sku ro.hardware.egl ro.hardware.vulkan ro.sf.lcd_density ro.dalvik.vm.native.bridge; do echo $p=$(getprop $p); done',
    'echo PAGE_SIZE=$(getconf PAGE_SIZE 2>/dev/null || echo unknown)',
    'echo SELINUX=$(getenforce 2>/dev/null || echo unknown)',
    'echo ===_DISPLAY_===',
    'wm size 2>/dev/null || true',
    'wm density 2>/dev/null || true',
    'echo ===_NETWORK_===',
    'ip addr show wlan0 2>/dev/null || true',
    'ip -6 addr show wlan0 2>/dev/null || true',
    'ip route show 2>/dev/null || true'
) -join '; '
$baseline = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', $baselineCmd)
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent 'baseline.txt') -Content $baseline.Output

$buildTypeRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'getprop', 'ro.build.type')
$isDevImage = ($buildTypeRes.Output.Trim() -ne 'user')

$features = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'pm list features | sort')
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent 'features.txt') -Content $features.Output

$webview = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys webviewupdate')
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent 'webview.txt') -Content $webview.Output

$thirdParty = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'pm list packages -3 | sort')
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent 'installed_packages_third_party.txt') -Content $thirdParty.Output

$sfLat = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys SurfaceFlinger --latency 2>/dev/null || true')
$dispRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys display 2>/dev/null || true')
$dispLines = ($dispRaw.Output -split "`r?`n" | Where-Object { $_ -match 'mActiveMode|supportedModes|renderFrameRate|mRefreshRate|DisplayModeRecord|physicalRefreshRate' } | Select-Object -First 40) -join "`n"
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent 'surfaceflinger_latency.txt') -Content ("=== SurfaceFlinger --latency ===`n" + $sfLat.Output + "`n=== Display Refresh ===`n" + $dispLines)

if ([string]::IsNullOrWhiteSpace($Package)) {
    Write-Host "[Phase 7B.0 Triage] Baseline capture complete (no -Package specified)."
    return
}

$slug = ($Package -replace '[^A-Za-z0-9._-]', '_')
Write-Host "[Phase 7B.0 Triage] Auditing package '$Package' (wait=${LaunchWaitSeconds}s, dev_image=$isDevImage)..."

$pkgMetaRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys', 'package', $Package)
$pkgMetaLines = ($pkgMetaRaw.Output -split "`r?`n" | Where-Object {
    $_ -match 'Package \[|versionCode=|versionName=|primaryCpuAbi=|secondaryCpuAbi=|cpuAbiOverride=|codePath=|legacyNativeLibraryDir=|usesLibraries|usesOptionalLibraries|minSdk=|targetSdk=|flags=\[|pkgFlags=\[|requested permissions:|install permissions:|runtime permissions:|android\.permission\.'
} | Select-Object -First 250) -join "`n"
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_metadata.txt") -Content $pkgMetaLines

$apkPathsRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'pm', 'path', $Package)
$apkAbiReport = New-Object System.Collections.Generic.List[string]
foreach ($line in ($apkPathsRes.Output -split "`r?`n")) {
    $trimmed = $line.Trim()
    if ($trimmed -match '^package:(.+)$') {
        $apkPath = $Matches[1].Trim()
        if ($apkPath -notmatch '^/[A-Za-z0-9._+/=~:-]+\.apk$') {
            $apkAbiReport.Add("=== APK: <SKIPPED_UNSAFE_PATH> ===")
            continue
        }
        $apkAbiReport.Add("=== APK: $apkPath ===")
        $unzipRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'unzip', '-l', $apkPath)
        $soLines = @($unzipRes.Output -split "`r?`n" | Where-Object { $_ -match 'lib/.*\.so$' } | Select-Object -First 120)
        if ($soLines.Count -eq 0) {
            $apkAbiReport.Add('(no native .so entries)')
        }
        else {
            foreach ($s in $soLines) { $apkAbiReport.Add($s) }
        }
    }
}
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_apk_abis.txt") -Content ($apkAbiReport -join "`n")

[void](Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'logcat', '-b', 'all', '-c'))
[void](Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys', 'gfxinfo', $Package, 'reset'))

$launch = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'monkey', '-p', $Package, '-c', 'android.intent.category.LAUNCHER', '1')
Start-Sleep -Seconds $LaunchWaitSeconds

$pidRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'pidof', $Package)
$psRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'ps', '-A')
$pkgEscaped = [regex]::Escape($Package)
$psFiltered = ($psRaw.Output -split "`r?`n" | Where-Object { $_ -match "${pkgEscaped}|webview|sandboxed_process|chrome" } | Select-Object -First 40) -join "`n"
$topRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys', 'activity', 'top')
$topHead = ($topRaw.Output -split "`r?`n" | Select-Object -First 35) -join "`n"
$launchContent = "=== MONKEY ===`n$($launch.Output)`n=== LAUNCH ===`nPID=$($pidRes.Output.Trim())`n$psFiltered`n=== TOP ACTIVITY ===`n$topHead"
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_launch.txt") -Content $launchContent

$crashLog = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'logcat', '-d', '-b', 'crash')
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_crash.txt") -Content $crashLog.Output

$errRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', "logcat -d '*:E'")
$errPattern = "${pkgEscaped}|AndroidRuntime|DEBUG|WebView|Chromium|berberis|seccomp|avc:|FATAL|libc|linker|EGL|Vulkan|SurfaceFlinger|hwcomposer|MediaCodec|Widevine|PlayCore"
$errFiltered = ($errRaw.Output -split "`r?`n" | Where-Object { $_ -match $errPattern } | Select-Object -Last 300) -join "`n"
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_errors.txt") -Content $errFiltered

$gfxRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys', 'gfxinfo', $Package, 'framestats')
$gfxHead = ($gfxRaw.Output -split "`r?`n" | Select-Object -First 200) -join "`n"
$sfPost = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dumpsys', 'SurfaceFlinger', '--latency')
Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_gfxinfo.txt") -Content ("=== GFXINFO FRAMESTATS ===`n" + $gfxHead + "`n=== SURFACEFLINGER LATENCY ===`n" + $sfPost.Output)

if ($isDevImage) {
    $tombList = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'su', '0', 'ls', '-lt', '/data/tombstones')
    if ($tombList.ExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($tombList.Output)) {
        $tombList = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'ls', '-lt', '/data/tombstones')
    }
    $tombOut = New-Object System.Collections.Generic.List[string]
    $tombOut.Add('=== /data/tombstones ===')
    $tombOut.Add((($tombList.Output -split "`r?`n" | Select-Object -First 12) -join "`n"))
    $tombNames = @($tombList.Output -split "`r?`n" | ForEach-Object {
        if ($_ -match '\b(tombstone_\d+)\s*$') { $Matches[1] }
    } | Select-Object -First 2)
    foreach ($tn in $tombNames) {
        $tombOut.Add("=== /data/tombstones/$tn ===")
        $headRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'su', '0', 'head', '-n', '80', "/data/tombstones/$tn")
        if ($headRes.ExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($headRes.Output)) {
            $headRes = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'head', '-n', '80', "/data/tombstones/$tn")
        }
        $tombOut.Add($headRes.Output)
    }
    Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_tombstones.txt") -Content ($tombOut -join "`n")

    $dmesgRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'su', '0', 'dmesg')
    if ($dmesgRaw.ExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($dmesgRaw.Output)) {
        $dmesgRaw = Invoke-AdbCommand -Exe $adbExe -ServerPort $AdbServerPort -TargetSerial $Serial -AdbArgs @('shell', 'dmesg')
    }
    $dmesgFiltered = ($dmesgRaw.Output -split "`r?`n" | Where-Object { $_ -match 'avc: denied|seccomp|SIGSEGV|SIGABRT|SIGILL|SIGSYS' } | Select-Object -Last 120) -join "`n"
    Write-SafeUtf8File -Path (Join-Path $resolvedOutParent "pkg_${slug}_dmesg_sec.txt") -Content $dmesgFiltered
}

Write-Host "[Phase 7B.0 Triage] Capture complete for '$Package' -> $resolvedOutParent"
