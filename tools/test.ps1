[CmdletBinding()]
param(
    [ValidateSet("clang-cl-debug", "clang-cl-relwithdebinfo", "clang-cl-release", "clang-cl-asan")]
    [string]$Preset = "clang-cl-relwithdebinfo",

    [string]$Filter = "",

    [switch]$VerboseOutput
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

$cmakeBinCandidates = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin",
    "C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin",
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
) | Where-Object { Test-Path $_ }

if ($cmakeBinCandidates.Count -gt 0) {
    $env:PATH = (($cmakeBinCandidates -join ";") + ";" + $env:PATH)
}

Push-Location $RepoRoot
try {
    $ctestArgs = @("--preset", $Preset, "--output-on-failure")
    if ($Filter -ne "") {
        $ctestArgs += @("-R", $Filter)
    }
    if ($VerboseOutput) {
        $ctestArgs += "-V"
    }

    Write-Host "[QivPlayer] Running CTest preset '$Preset'..." -ForegroundColor Cyan
    & ctest @ctestArgs
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
} finally {
    Pop-Location
}
