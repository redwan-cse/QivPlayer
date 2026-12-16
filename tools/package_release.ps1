# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[A-Za-z0-9._+-]+$')]
    [string]$Version,

    [Parameter(Mandatory = $true)]
    [string]$AppDir,

    [string]$AngleDir = "",

    [string]$BuildDir = "",

    [string]$SymbolsDir = "",

    [string]$GuestDir = "",

    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$CommitSha = "",

    [ValidateSet("production", "preview", "beta")]
    [string]$Channel = "preview"
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$resolvedAppDir = (Resolve-Path $AppDir).Path
$exePath = Join-Path $resolvedAppDir "qivplayer.exe"
if (-not (Test-Path -LiteralPath $exePath)) {
    throw "Missing required host executable: $exePath"
}

# Locate CMakeCache.txt (from explicit -BuildDir or parent of -AppDir) and refuse any build
# tree configured with development/test-only options enabled (S4.7 / #15).
$cmakeCachePath = ""
if ($BuildDir -ne "") {
    $candidate = Join-Path (Resolve-Path $BuildDir).Path "CMakeCache.txt"
    if (-not (Test-Path -LiteralPath $candidate)) {
        throw "Explicit -BuildDir '$BuildDir' does not contain CMakeCache.txt"
    }
    $cmakeCachePath = $candidate
} else {
    $probe = $resolvedAppDir
    for ($depth = 0; $depth -lt 4 -and $probe; $depth++) {
        $candidate = Join-Path $probe "CMakeCache.txt"
        if (Test-Path -LiteralPath $candidate) {
            $cmakeCachePath = $candidate
            break
        }
        $parent = Split-Path -Path $probe -Parent
        if ($parent -eq $probe) { break }
        $probe = $parent
    }
}

if ($cmakeCachePath -ne "") {
    $cacheContent = Get-Content -Raw -LiteralPath $cmakeCachePath
    foreach ($forbiddenOpt in @(
            "QIV_DEV_ANGLE_FALLBACK",
            "QIV_ENABLE_TEST_HOOKS",
            "QIV_ENABLE_VK_WIRE_RECORDER",
            "QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW"
        )) {
        if ($cacheContent -match "(?m)^${forbiddenOpt}:BOOL=ON\r?$") {
            throw "Refusing to package build tree '$cmakeCachePath': $forbiddenOpt is ON (must be OFF for packages)"
        }
    }
}

$pinsPath = Join-Path $RepoRoot "third_party\angle\ANGLE_PINS.json"
if (-not (Test-Path -LiteralPath $pinsPath)) {
    throw "Missing ANGLE pin manifest: $pinsPath"
}
$anglePins = Get-Content -Raw -LiteralPath $pinsPath | ConvertFrom-Json
if ($null -eq $anglePins.files -or @($anglePins.files.PSObject.Properties).Count -eq 0) {
    throw "ANGLE pin manifest '$pinsPath' has no pinned files"
}
$angleLicensePath = Join-Path $RepoRoot "third_party\angle\LICENSE"
if (-not (Test-Path -LiteralPath $angleLicensePath)) {
    throw "Missing ANGLE license text: $angleLicensePath"
}

$resolvedAngleDir = if ($AngleDir -ne "") { (Resolve-Path $AngleDir).Path } else { $resolvedAppDir }

if ($CommitSha -eq "") {
    try {
        $CommitSha = (& git -C $RepoRoot rev-parse HEAD 2>$null).Trim()
    } catch {
        $CommitSha = "unknown"
    }
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$resolvedOutDir = (Resolve-Path $OutDir).Path

$stageRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("qivplayer_pkg_" + [System.Guid]::NewGuid().ToString("N"))
$distDir = Join-Path $stageRoot "dist"
$symStageDir = Join-Path $stageRoot "symbols"

try {
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null

    Copy-Item -LiteralPath $exePath -Destination (Join-Path $distDir "qivplayer.exe") -Force

    # Verify and copy every pinned ANGLE DLL by exact SHA-256 (S4.7 / #15).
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
    }
    Copy-Item -LiteralPath $angleLicensePath -Destination (Join-Path $distDir "ANGLE-LICENSE.txt") -Force

    $guestFilesIncluded = @()
    if ($GuestDir -ne "" -and (Test-Path -LiteralPath $GuestDir)) {
        $resolvedGuestDir = (Resolve-Path $GuestDir).Path
        $guestOutDir = Join-Path $distDir "guest"
        New-Item -ItemType Directory -Force -Path $guestOutDir | Out-Null
        foreach ($gfile in @("bzImage", "initramfs.cpio.gz", "gms_packer_initramfs.cpio.gz", "kernel.config")) {
            $gsrc = Join-Path $resolvedGuestDir $gfile
            if (Test-Path -LiteralPath $gsrc) {
                Copy-Item -LiteralPath $gsrc -Destination (Join-Path $guestOutDir $gfile) -Force
                $guestFilesIncluded += "guest/$gfile"
            }
        }
    }

    foreach ($docSpec in @(
            @{ Src = (Join-Path $RepoRoot "LICENSE"); Dst = "LICENSE" },
            @{ Src = (Join-Path $RepoRoot "NOTICE.md"); Dst = "NOTICE.md" },
            @{ Src = (Join-Path $RepoRoot "README.md"); Dst = "README.md" },
            @{ Src = (Join-Path $RepoRoot "docs\BETA_STATUS_AND_BACKLOG.md"); Dst = "BETA_STATUS_AND_BACKLOG.md" }
        )) {
        if (Test-Path -LiteralPath $docSpec.Src) {
            Copy-Item -LiteralPath $docSpec.Src -Destination (Join-Path $distDir $docSpec.Dst) -Force
        }
    }

    $utcNow = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    $guestSummary = if ($guestFilesIncluded.Count -gt 0) { $guestFilesIncluded -join ", " } else { "none (build via tools/wsl-kernel.ps1)" }
    $buildInfoLines = @(
        "QivPlayer Portable Package (unsigned)"
        "Version: $Version"
        "Channel: $Channel"
        "Commit: $CommitSha"
        "BuiltUTC: $utcNow"
        "Platform: Windows x64"
        "Signing: unsigned (D12)"
        "ANGLECommit: $($anglePins.commit)"
        "GuestArtifacts: $guestSummary"
        "Notes: Pinned ANGLE DLLs (libEGL.dll, libGLESv2.dll, d3dcompiler_47.dll) and ANGLE-LICENSE.txt are bundled beside qivplayer.exe."
    )
    $buildInfoPath = Join-Path $distDir "BUILD_INFO.txt"
    Set-Content -LiteralPath $buildInfoPath -Value $buildInfoLines -Encoding UTF8

    $mainZipName = "QivPlayer-$Version-win-x64.zip"
    $mainZipPath = Join-Path $resolvedOutDir $mainZipName
    if (Test-Path -LiteralPath $mainZipPath) {
        Remove-Item -LiteralPath $mainZipPath -Force
    }
    Compress-Archive -Path (Join-Path $distDir "*") -DestinationPath $mainZipPath -CompressionLevel Optimal
    Write-Host "[QivPlayer Package] Created $mainZipPath" -ForegroundColor Green

    $artifactPaths = @($mainZipPath)

    $pdbCandidate = ""
    if ($SymbolsDir -ne "" -and (Test-Path -LiteralPath (Join-Path $SymbolsDir "qivplayer.pdb"))) {
        $pdbCandidate = (Resolve-Path (Join-Path $SymbolsDir "qivplayer.pdb")).Path
    } elseif (Test-Path -LiteralPath (Join-Path $resolvedAppDir "qivplayer.pdb")) {
        $pdbCandidate = (Resolve-Path (Join-Path $resolvedAppDir "qivplayer.pdb")).Path
    }

    if ($pdbCandidate -ne "") {
        New-Item -ItemType Directory -Force -Path $symStageDir | Out-Null
        Copy-Item -LiteralPath $pdbCandidate -Destination (Join-Path $symStageDir "qivplayer.pdb") -Force
        Copy-Item -LiteralPath $buildInfoPath -Destination (Join-Path $symStageDir "BUILD_INFO.txt") -Force

        $symZipName = "QivPlayer-$Version-win-x64-symbols.zip"
        $symZipPath = Join-Path $resolvedOutDir $symZipName
        if (Test-Path -LiteralPath $symZipPath) {
            Remove-Item -LiteralPath $symZipPath -Force
        }
        Compress-Archive -Path (Join-Path $symStageDir "*") -DestinationPath $symZipPath -CompressionLevel Optimal
        Write-Host "[QivPlayer Package] Created $symZipPath" -ForegroundColor Green
        $artifactPaths += $symZipPath
    }

    $checksumLines = @()
    foreach ($art in $artifactPaths) {
        $hash = (Get-FileHash -LiteralPath $art -Algorithm SHA256).Hash.ToLowerInvariant()
        $leaf = Split-Path -Path $art -Leaf
        $checksumLines += "$hash  $leaf"
    }
    $checksumFile = Join-Path $resolvedOutDir "SHA256SUMS.txt"
    $checksumBody = ($checksumLines -join "`n") + "`n"
    [System.IO.File]::WriteAllText($checksumFile, $checksumBody, [System.Text.Encoding]::ASCII)
    Write-Host "[QivPlayer Package] Wrote $checksumFile" -ForegroundColor Green
} finally {
    if (Test-Path -LiteralPath $stageRoot) {
        Remove-Item -LiteralPath $stageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}
