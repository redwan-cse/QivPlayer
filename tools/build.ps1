[CmdletBinding()]
param(
    [ValidateSet("clang-cl-debug", "clang-cl-relwithdebinfo", "clang-cl-release", "clang-cl-asan")]
    [string]$Preset = "clang-cl-relwithdebinfo",

    [string]$Target = "",

    [string]$FetchContentDir = "",

    [string]$AngleStageDir = "",

    [switch]$WarningsAsErrors,

    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Find-VsRoot {
    $candidates = @(
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
        "C:\Program Files\Microsoft Visual Studio\2022\Community",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
    )
    foreach ($dir in $candidates) {
        if (Test-Path (Join-Path $dir "VC\Auxiliary\Build\vcvars64.bat")) {
            return $dir
        }
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($found -and (Test-Path (Join-Path $found "VC\Auxiliary\Build\vcvars64.bat"))) {
            return $found
        }
    }
    throw "Unable to locate Visual Studio 2022 Build Tools with vcvars64.bat."
}

function Import-VsEnvironment {
    param([string]$VsRoot)
    $vcvars = Join-Path $VsRoot "VC\Auxiliary\Build\vcvars64.bat"
    $envLines = cmd.exe /d /c "`"$vcvars`" >nul 2>&1 && set"
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to initialize vcvars64.bat from '$vcvars' (exit code $LASTEXITCODE)."
    }
    foreach ($line in $envLines) {
        $idx = $line.IndexOf('=')
        if ($idx -gt 0) {
            $name = $line.Substring(0, $idx)
            $value = $line.Substring($idx + 1)
            [Environment]::SetEnvironmentVariable($name, $value, "Process")
        }
    }

    $extraPaths = @(
        (Join-Path $VsRoot "VC\Tools\Llvm\x64\bin"),
        (Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"),
        (Join-Path $VsRoot "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"),
        "C:\Program Files\LLVM\bin"
    ) | Where-Object { Test-Path $_ }

    if ($extraPaths.Count -gt 0) {
        $env:PATH = (($extraPaths -join ";") + ";" + $env:PATH)
    }
}

$vsRoot = Find-VsRoot
Import-VsEnvironment -VsRoot $vsRoot

Write-Host "[QivPlayer] Compiler:" -ForegroundColor Cyan
& clang-cl --version
if ($LASTEXITCODE -ne 0) {
    throw "clang-cl --version failed."
}

$buildDir = Join-Path $RepoRoot "build\$Preset"
if ($Clean -and (Test-Path $buildDir)) {
    Write-Host "[QivPlayer] Cleaning $buildDir..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $buildDir
}

Push-Location $RepoRoot
try {
    Write-Host "[QivPlayer] Configuring preset '$Preset'..." -ForegroundColor Cyan
    $cfgArgs = @("--preset", $Preset)
    if ($WarningsAsErrors) {
        $cfgArgs += "-DQIV_WARNINGS_AS_ERRORS=ON"
    }
    if ($FetchContentDir -ne "") {
        $normalizedDeps = $FetchContentDir -replace '\\', '/'
        $cfgArgs += "-DFETCHCONTENT_BASE_DIR=$normalizedDeps"
    }
    $resolvedAngleStage = $AngleStageDir
    if ($resolvedAngleStage -eq "" -and -not [string]::IsNullOrWhiteSpace($env:QIV_ANGLE_STAGE_BIN)) {
        $resolvedAngleStage = $env:QIV_ANGLE_STAGE_BIN
    }
    if ($resolvedAngleStage -eq "") {
        $defaultAngleStage = Join-Path (Split-Path $RepoRoot -Parent) "qiv-deps\stage\angle\bin"
        if ((Test-Path -LiteralPath (Join-Path $defaultAngleStage "libEGL.dll")) -and
            (Test-Path -LiteralPath (Join-Path $defaultAngleStage "libGLESv2.dll"))) {
            $resolvedAngleStage = $defaultAngleStage
        }
    }
    if ($resolvedAngleStage -ne "") {
        $normalizedAngle = $resolvedAngleStage -replace '\\', '/'
        $cfgArgs += "-DQIV_ANGLE_STAGE_BIN=$normalizedAngle"
    }
    & cmake @cfgArgs
    if ($LASTEXITCODE -ne 0) {
        throw "CMake configure failed with exit code $LASTEXITCODE."
    }

    $buildArgs = @("--build", "--preset", $Preset)
    if ($Target -ne "") {
        $buildArgs += @("--target", $Target)
    }

    Write-Host "[QivPlayer] Building preset '$Preset'..." -ForegroundColor Cyan
    & cmake @buildArgs
    if ($LASTEXITCODE -ne 0) {
        throw "CMake build failed with exit code $LASTEXITCODE."
    }
} finally {
    Pop-Location
}
