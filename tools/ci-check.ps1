[CmdletBinding()]
param(
    [switch]$Quick,
    [switch]$SkipWsl,
    [string]$Distro = "Ubuntu"
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Convert-ToWslPath {
    param([string]$WinPath)
    if ($WinPath -match '^([A-Za-z]):\\(.*)$') {
        $drive = $Matches[1].ToLowerInvariant()
        $rest = $Matches[2] -replace '\\', '/'
        return "/mnt/$drive/$rest"
    }
    throw "Cannot convert path '$WinPath' to WSL /mnt/<drive> path."
}

Push-Location $RepoRoot
try {
    if (-not $SkipWsl) {
        Write-Host "[QivPlayer CI] Step 1/4: Linux hygiene, ShellCheck, & Clang ASan/UBSan..." -ForegroundColor Cyan
        $wslScript = Convert-ToWslPath -WinPath (Join-Path $RepoRoot "tools\ci_linux_check.sh")
        & wsl.exe -d $Distro -- bash $wslScript
        if ($LASTEXITCODE -ne 0) {
            throw "Linux CI check failed with exit code $LASTEXITCODE."
        }
    } else {
        Write-Host "[QivPlayer CI] Step 1/4: Skipping WSL Linux checks (-SkipWsl)." -ForegroundColor Yellow
    }

    Write-Host "[QivPlayer CI] Step 2/4: Building clang-cl-relwithdebinfo (/W4 /WX) & clang-cl-asan..." -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot "build.ps1") -Preset clang-cl-relwithdebinfo -WarningsAsErrors
    if ($LASTEXITCODE -ne 0) {
        throw "clang-cl-relwithdebinfo build failed."
    }
    & (Join-Path $PSScriptRoot "build.ps1") -Preset clang-cl-asan
    if ($LASTEXITCODE -ne 0) {
        throw "clang-cl-asan build failed."
    }

    Write-Host "[QivPlayer CI] Step 3/4: Running clang-tidy static analysis..." -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot "run_clang_tidy.ps1") -Preset clang-cl-relwithdebinfo
    if ($LASTEXITCODE -ne 0) {
        throw "clang-tidy failed."
    }

    Write-Host "[QivPlayer CI] Step 4/4: Running host tests..." -ForegroundColor Cyan
    if ($Quick) {
        $testExe = Join-Path $RepoRoot "build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe"
        & $testExe "~[hw]"
        if ($LASTEXITCODE -ne 0) {
            throw "Hardware-independent Catch2 tests failed."
        }
    } else {
        & (Join-Path $PSScriptRoot "test.ps1") -Preset clang-cl-relwithdebinfo
        if ($LASTEXITCODE -ne 0) {
            throw "Full RelWithDebInfo CTest suite failed."
        }
    }

    Write-Host "[QivPlayer CI] ALL LOCAL CHECKS PASSED." -ForegroundColor Green
} finally {
    Pop-Location
}
