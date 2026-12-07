[CmdletBinding()]
param(
    [string]$Distro = "Ubuntu",
    [string]$KernelVersion = "",
    [switch]$KernelOnly,
    [switch]$InitramfsOnly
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

$wslRepoRoot = Convert-ToWslPath -WinPath $RepoRoot
$outDirWin = Join-Path $RepoRoot "build\guest"
New-Item -ItemType Directory -Force -Path $outDirWin | Out-Null
$wslOutDir = Convert-ToWslPath -WinPath $outDirWin

$envPrefix = ""
if ($KernelVersion -ne "") {
    $envPrefix = "QIV_KERNEL_VERSION='$KernelVersion' "
}

if (-not $InitramfsOnly) {
    Write-Host "[QivPlayer] Building stripped Linux 6.1 LTS kernel in WSL2 ($Distro)..." -ForegroundColor Cyan
    $cmd = "${envPrefix}bash '$wslRepoRoot/guest/kernel/scripts/build_kernel.sh' '$wslOutDir'"
    & wsl.exe -d $Distro -- bash -lc $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "WSL2 kernel build failed with exit code $LASTEXITCODE."
    }
}

if (-not $KernelOnly) {
    Write-Host "[QivPlayer] Building static BusyBox initramfs in WSL2 ($Distro)..." -ForegroundColor Cyan
    $cmd = "bash '$wslRepoRoot/guest/tests/initramfs/build_initramfs.sh' '$wslOutDir'"
    & wsl.exe -d $Distro -- bash -lc $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "WSL2 initramfs build failed with exit code $LASTEXITCODE."
    }

    Write-Host "[QivPlayer] Building headless GMS packer initramfs in WSL2 ($Distro)..." -ForegroundColor Cyan
    $gmsCmd = "bash '$wslRepoRoot/guest/initramfs/build_gms_packer_initramfs.sh' '$wslOutDir'"
    & wsl.exe -d $Distro -- bash -lc $gmsCmd
    if ($LASTEXITCODE -ne 0) {
        throw "WSL2 GMS packer initramfs build failed with exit code $LASTEXITCODE."
    }
}

Write-Host "[QivPlayer] Staged guest artifacts in ${outDirWin}:" -ForegroundColor Green
Get-ChildItem -Path $outDirWin | Format-Table Name, Length, LastWriteTime -AutoSize
