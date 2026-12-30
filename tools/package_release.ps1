# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Builds a portable Windows x64 QivPlayer package with PACKAGE_MANIFEST.json and optional
    Authenticode signing hook (Phase 7A.5 S4.7 / S5.4, decision D12).

.DESCRIPTION
    A package is not a release: running this script publishes nothing.
    When -CertThumbprint is omitted (D12), archives carry "-unsigned" in their filenames and
    PACKAGE_MANIFEST.json records signed=false. When -CertThumbprint is provided, the script
    refuses self-signed, test, or expired certificates, signs qivplayer.exe with SHA-256 + RFC 3161
    timestamp via signtool.exe, and verifies the signature before archiving.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[A-Za-z0-9._+-]+$')]
    [string]$Version,

    [Parameter(Mandatory = $true)]
    [string]$AppDir,

    [string]$AngleDir = '',

    [string]$BuildDir = '',

    [string]$SymbolsDir = '',

    [string]$GuestDir = '',

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$CommitSha = '',

    [ValidateSet('production', 'preview', 'beta')]
    [string]$Channel = 'preview',

    # Optional path to IMAGE_MANIFEST.json associated with this package (S5.4).
    [string]$ImageManifest = '',

    # Optional 40-char SHA-1 thumbprint of a non-test code-signing cert in Cert:\CurrentUser\My or Cert:\LocalMachine\My.
    [string]$CertThumbprint = '',

    # RFC 3161 timestamp authority URL used when -CertThumbprint is supplied.
    [string]$TimestampUrl = 'http://timestamp.digicert.com'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Find-SignToolPath {
    $cmd = Get-Command -Name 'signtool.exe' -ErrorAction SilentlyContinue
    if ($null -ne $cmd) {
        return $cmd.Source
    }
    $kitsRoot = 'C:\Program Files (x86)\Windows Kits\10\bin'
    if (Test-Path -LiteralPath $kitsRoot) {
        $candidates = @(Get-ChildItem -LiteralPath $kitsRoot -Filter 'signtool.exe' -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\signtool\.exe$' } |
            Sort-Object FullName -Descending)
        if ($candidates.Count -gt 0) {
            return $candidates[0].FullName
        }
    }
    return ''
}

function Invoke-CodeSignExecutable {
    param(
        [Parameter(Mandatory = $true)]
        [string]$FilePath,

        [Parameter(Mandatory = $true)]
        [string]$Thumbprint,

        [Parameter(Mandatory = $true)]
        [string]$TimestampServer
    )
    $normThumb = ($Thumbprint -replace '[\s:-]+', '').ToUpperInvariant()
    if ($normThumb -notmatch '^[0-9A-F]{40}$') {
        throw "Invalid -CertThumbprint '$Thumbprint': expected 40-character SHA-1 hex thumbprint."
    }

    $cert = $null
    $isMachineStore = $false
    foreach ($store in @('Cert:\CurrentUser\My', 'Cert:\LocalMachine\My')) {
        $probe = Join-Path $store $normThumb
        if (Test-Path -LiteralPath $probe) {
            $cert = Get-Item -LiteralPath $probe
            $isMachineStore = ($store -eq 'Cert:\LocalMachine\My')
            break
        }
    }
    if ($null -eq $cert) {
        throw "Code-signing certificate '$normThumb' not found in Cert:\CurrentUser\My or Cert:\LocalMachine\My."
    }
    if (-not $cert.HasPrivateKey) {
        throw "Code-signing certificate '$normThumb' does not have a private key."
    }
    if ($cert.Subject -eq $cert.Issuer) {
        throw "Refusing to sign with a self-signed certificate ('$($cert.Subject)'). Never sign packages with a test certificate (D12)."
    }
    if ($cert.Subject -match '(?i)\b(test|dev|self[- ]?signed|localhost|qivplayer[- ]?test)\b') {
        throw "Refusing to sign with a test/development certificate ('$($cert.Subject)')."
    }
    if ($cert.NotAfter -lt (Get-Date)) {
        throw "Refusing to sign with an expired certificate ('$($cert.Subject)', NotAfter=$($cert.NotAfter))."
    }

    $signTool = Find-SignToolPath
    if ([string]::IsNullOrEmpty($signTool)) {
        throw 'signtool.exe not found on PATH or under Windows Kits 10.'
    }

    $signArgs = @('sign', '/fd', 'SHA256', '/sha1', $normThumb, '/tr', $TimestampServer, '/td', 'SHA256')
    if ($isMachineStore) {
        $signArgs += '/sm'
    }
    $signArgs += $FilePath
    & $signTool @signArgs
    if ($LASTEXITCODE -ne 0) {
        throw "signtool sign failed for $FilePath (exit=$LASTEXITCODE)."
    }
    & $signTool verify /pa /v $FilePath
    if ($LASTEXITCODE -ne 0) {
        throw "signtool verify failed for $FilePath (exit=$LASTEXITCODE)."
    }
    return $normThumb
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$resolvedAppDir = (Resolve-Path $AppDir).Path
$exePath = Join-Path $resolvedAppDir 'qivplayer.exe'
if (-not (Test-Path -LiteralPath $exePath)) {
    throw "Missing required host executable: $exePath"
}
$gpuWorkerPath = Join-Path $resolvedAppDir 'qiv_gpu_worker.exe'
if (-not (Test-Path -LiteralPath $gpuWorkerPath)) {
    throw "Missing required GPU worker executable: $gpuWorkerPath"
}

# Locate CMakeCache.txt (from explicit -BuildDir or parent of -AppDir) and refuse any build
# tree configured with development/test-only options enabled (S4.7 / #15).
$cmakeCachePath = ''
if ($BuildDir -ne '') {
    $candidate = Join-Path (Resolve-Path $BuildDir).Path 'CMakeCache.txt'
    if (-not (Test-Path -LiteralPath $candidate)) {
        throw "Explicit -BuildDir '$BuildDir' does not contain CMakeCache.txt"
    }
    $cmakeCachePath = $candidate
}
else {
    $probe = $resolvedAppDir
    for ($depth = 0; $depth -lt 4 -and $probe; $depth++) {
        $candidate = Join-Path $probe 'CMakeCache.txt'
        if (Test-Path -LiteralPath $candidate) {
            $cmakeCachePath = $candidate
            break
        }
        $parent = Split-Path -Path $probe -Parent
        if ($parent -eq $probe) { break }
        $probe = $parent
    }
}

if ($cmakeCachePath -ne '') {
    $cacheContent = Get-Content -Raw -LiteralPath $cmakeCachePath
    foreach ($forbiddenOpt in @(
            'QIV_DEV_ANGLE_FALLBACK',
            'QIV_ENABLE_TEST_HOOKS',
            'QIV_ENABLE_VK_WIRE_RECORDER',
            'QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW'
        )) {
        if ($cacheContent -match "(?m)^${forbiddenOpt}:BOOL=ON\r?$") {
            throw "Refusing to package build tree '$cmakeCachePath': $forbiddenOpt is ON (must be OFF for packages)"
        }
    }
}

$pinsPath = Join-Path $RepoRoot 'third_party\angle\ANGLE_PINS.json'
if (-not (Test-Path -LiteralPath $pinsPath)) {
    throw "Missing ANGLE pin manifest: $pinsPath"
}
$anglePinsSha256 = (Get-FileHash -LiteralPath $pinsPath -Algorithm SHA256).Hash.ToLowerInvariant()
$anglePins = Get-Content -Raw -LiteralPath $pinsPath | ConvertFrom-Json
if ($null -eq $anglePins.files -or @($anglePins.files.PSObject.Properties).Count -eq 0) {
    throw "ANGLE pin manifest '$pinsPath' has no pinned files"
}
$angleLicensePath = Join-Path $RepoRoot 'third_party\angle\LICENSE'
if (-not (Test-Path -LiteralPath $angleLicensePath)) {
    throw "Missing ANGLE license text: $angleLicensePath"
}

$imageManifestSha256 = $null
if (-not [string]::IsNullOrWhiteSpace($ImageManifest)) {
    if (-not (Test-Path -LiteralPath $ImageManifest)) {
        throw "Specified -ImageManifest does not exist: $ImageManifest"
    }
    $imageManifestSha256 = (Get-FileHash -LiteralPath (Resolve-Path -LiteralPath $ImageManifest).Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

$resolvedAngleDir = if ($AngleDir -ne '') { (Resolve-Path $AngleDir).Path } else { $resolvedAppDir }

if ($CommitSha -eq '') {
    try {
        $CommitSha = (& git -C $RepoRoot rev-parse HEAD 2>$null).Trim()
    }
    catch {
        $CommitSha = 'unknown'
    }
}

$repoDirty = $false
try {
    $gitPorcelain = (& git -C $RepoRoot status --porcelain 2>$null)
    if ($LASTEXITCODE -eq 0 -and $gitPorcelain) {
        $repoDirty = $true
    }
}
catch {
    $repoDirty = $false
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$resolvedOutDir = (Resolve-Path $OutDir).Path

$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ('qivplayer_pkg_' + [System.Guid]::NewGuid().ToString('N'))
$distDir = Join-Path $stageRoot 'dist'
$symStageDir = Join-Path $stageRoot 'symbols'

try {
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null

    $stagedExe = Join-Path $distDir 'qivplayer.exe'
    Copy-Item -LiteralPath $exePath -Destination $stagedExe -Force
    $stagedGpuWorker = Join-Path $distDir 'qiv_gpu_worker.exe'
    Copy-Item -LiteralPath $gpuWorkerPath -Destination $stagedGpuWorker -Force

    $isSigned = $false
    $signingLabel = 'unsigned (D12)'
    if (-not [string]::IsNullOrWhiteSpace($CertThumbprint)) {
        $verifiedThumb = Invoke-CodeSignExecutable -FilePath $stagedExe -Thumbprint $CertThumbprint -TimestampServer $TimestampUrl
        [void](Invoke-CodeSignExecutable -FilePath $stagedGpuWorker -Thumbprint $CertThumbprint -TimestampServer $TimestampUrl)
        $isSigned = $true
        $signingLabel = "signed (sha1=$verifiedThumb)"
    }

    # Verify and copy every pinned ANGLE DLL by exact SHA-256 (S4.7 / #15).
    $anglePinFilesMap = [ordered]@{}
    foreach ($entry in $anglePins.files.PSObject.Properties) {
        $dllName = $entry.Name
        $expectedHash = if ($entry.Value -is [string]) { $entry.Value } else { $entry.Value.sha256 }
        if ([string]::IsNullOrWhiteSpace($expectedHash)) {
            throw "ANGLE pin entry '$dllName' is missing a sha256 value"
        }
        $dllPath = Join-Path $resolvedAngleDir $dllName
        if (-not (Test-Path -LiteralPath $dllPath)) {
            throw "ANGLE pinned file missing: $dllName (expected in $resolvedAngleDir)"
        }
        $actualHash = (Get-FileHash -LiteralPath $dllPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actualHash -ne $expectedHash.ToLowerInvariant()) {
            throw "ANGLE pinned file hash mismatch for ${dllName}: expected $($expectedHash.ToLowerInvariant()), got $actualHash"
        }
        Copy-Item -LiteralPath $dllPath -Destination (Join-Path $distDir $dllName) -Force
        $anglePinFilesMap[$dllName] = $actualHash
    }
    Copy-Item -LiteralPath $angleLicensePath -Destination (Join-Path $distDir 'ANGLE-LICENSE.txt') -Force

    $guestFilesIncluded = @()
    if ($GuestDir -ne '' -and (Test-Path -LiteralPath $GuestDir)) {
        $resolvedGuestDir = (Resolve-Path $GuestDir).Path
        $guestOutDir = Join-Path $distDir 'guest'
        New-Item -ItemType Directory -Force -Path $guestOutDir | Out-Null
        foreach ($gfile in @('bzImage', 'initramfs.cpio.gz', 'gms_packer_initramfs.cpio.gz', 'kernel.config')) {
            $gsrc = Join-Path $resolvedGuestDir $gfile
            if (Test-Path -LiteralPath $gsrc) {
                Copy-Item -LiteralPath $gsrc -Destination (Join-Path $guestOutDir $gfile) -Force
                $guestFilesIncluded += "guest/$gfile"
            }
        }
    }

    foreach ($docSpec in @(
            @{ Src = (Join-Path $RepoRoot 'LICENSE'); Dst = 'LICENSE' },
            @{ Src = (Join-Path $RepoRoot 'NOTICE.md'); Dst = 'NOTICE.md' },
            @{ Src = (Join-Path $RepoRoot 'README.md'); Dst = 'README.md' },
            @{ Src = (Join-Path $RepoRoot 'docs\BETA_STATUS_AND_BACKLOG.md'); Dst = 'BETA_STATUS_AND_BACKLOG.md' }
        )) {
        if (Test-Path -LiteralPath $docSpec.Src) {
            Copy-Item -LiteralPath $docSpec.Src -Destination (Join-Path $distDir $docSpec.Dst) -Force
        }
    }

    $utcNow = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    $guestSummary = if ($guestFilesIncluded.Count -gt 0) { $guestFilesIncluded -join ', ' } else { 'none (build via tools/wsl-kernel.ps1)' }
    $headerTag = if ($isSigned) { 'signed' } else { 'unsigned' }
    $buildInfoLines = @(
        "QivPlayer Portable Package ($headerTag)"
        "Version: $Version"
        "Channel: $Channel"
        "Commit: $CommitSha"
        "BuiltUTC: $utcNow"
        'Platform: Windows x64'
        "Signing: $signingLabel"
        "ANGLECommit: $($anglePins.commit)"
        "GuestArtifacts: $guestSummary"
        'Notes: Pinned ANGLE DLLs (libEGL.dll, libGLESv2.dll, d3dcompiler_47.dll) and ANGLE-LICENSE.txt are bundled beside qivplayer.exe.'
    )
    $buildInfoPath = Join-Path $distDir 'BUILD_INFO.txt'
    Set-Content -LiteralPath $buildInfoPath -Value $buildInfoLines -Encoding UTF8

    # Hash every file in $distDir into PACKAGE_MANIFEST.json (excluding PACKAGE_MANIFEST.json itself).
    $packagedFiles = [ordered]@{}
    $distPrefix = $distDir.TrimEnd('\', '/') + '\'
    $allFiles = @(Get-ChildItem -LiteralPath $distDir -File -Recurse | Sort-Object FullName)
    foreach ($f in $allFiles) {
        $rel = $f.FullName.Substring($distPrefix.Length).Replace('\', '/')
        $packagedFiles[$rel] = (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    }

    $manifestObj = [ordered]@{
        schema                = 1
        version               = $Version
        channel               = $Channel
        repo_commit           = $CommitSha
        repo_dirty            = $repoDirty
        built_at_utc          = $utcNow
        signed                = $isSigned
        angle_pins            = [ordered]@{
            commit           = [string]$anglePins.commit
            pins_file_sha256 = $anglePinsSha256
            files            = $anglePinFilesMap
        }
        image_manifest_sha256 = $imageManifestSha256
        files                 = $packagedFiles
    }
    $manifestJson = ($manifestObj | ConvertTo-Json -Depth 6) + "`n"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    $distManifestPath = Join-Path $distDir 'PACKAGE_MANIFEST.json'
    $outManifestPath = Join-Path $resolvedOutDir 'PACKAGE_MANIFEST.json'
    [System.IO.File]::WriteAllText($distManifestPath, $manifestJson, $utf8NoBom)
    [System.IO.File]::WriteAllText($outManifestPath, $manifestJson, $utf8NoBom)
    Write-Host "[QivPlayer Package] Wrote $outManifestPath (files=$($packagedFiles.Count), signed=$isSigned)" -ForegroundColor Green

    $suffix = if ($isSigned) { '' } else { '-unsigned' }
    $mainZipName = "QivPlayer-$Version-win-x64$suffix.zip"
    $mainZipPath = Join-Path $resolvedOutDir $mainZipName
    if (Test-Path -LiteralPath $mainZipPath) {
        Remove-Item -LiteralPath $mainZipPath -Force
    }
    Compress-Archive -Path (Join-Path $distDir '*') -DestinationPath $mainZipPath -CompressionLevel Optimal
    Write-Host "[QivPlayer Package] Created $mainZipPath" -ForegroundColor Green

    $artifactPaths = @($mainZipPath, $outManifestPath)

    $pdbCandidate = ''
    if ($SymbolsDir -ne '' -and (Test-Path -LiteralPath (Join-Path $SymbolsDir 'qivplayer.pdb'))) {
        $pdbCandidate = (Resolve-Path (Join-Path $SymbolsDir 'qivplayer.pdb')).Path
    }
    elseif (Test-Path -LiteralPath (Join-Path $resolvedAppDir 'qivplayer.pdb')) {
        $pdbCandidate = (Resolve-Path (Join-Path $resolvedAppDir 'qivplayer.pdb')).Path
    }

    if ($pdbCandidate -ne '') {
        New-Item -ItemType Directory -Force -Path $symStageDir | Out-Null
        Copy-Item -LiteralPath $pdbCandidate -Destination (Join-Path $symStageDir 'qivplayer.pdb') -Force
        Copy-Item -LiteralPath $buildInfoPath -Destination (Join-Path $symStageDir 'BUILD_INFO.txt') -Force

        $symZipName = "QivPlayer-$Version-win-x64$suffix-symbols.zip"
        $symZipPath = Join-Path $resolvedOutDir $symZipName
        if (Test-Path -LiteralPath $symZipPath) {
            Remove-Item -LiteralPath $symZipPath -Force
        }
        Compress-Archive -Path (Join-Path $symStageDir '*') -DestinationPath $symZipPath -CompressionLevel Optimal
        Write-Host "[QivPlayer Package] Created $symZipPath" -ForegroundColor Green
        $artifactPaths += $symZipPath
    }

    $checksumLines = @()
    foreach ($art in $artifactPaths) {
        $hash = (Get-FileHash -LiteralPath $art -Algorithm SHA256).Hash.ToLowerInvariant()
        $leaf = Split-Path -Path $art -Leaf
        $checksumLines += "$hash  $leaf"
    }
    $checksumFile = Join-Path $resolvedOutDir 'SHA256SUMS.txt'
    $checksumBody = ($checksumLines -join "`n") + "`n"
    [System.IO.File]::WriteAllText($checksumFile, $checksumBody, [System.Text.Encoding]::ASCII)
    Write-Host "[QivPlayer Package] Wrote $checksumFile" -ForegroundColor Green
}
finally {
    if (Test-Path -LiteralPath $stageRoot) {
        Remove-Item -LiteralPath $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
