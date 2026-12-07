# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$AospVhdPath = "J:\qiv-aosp\aosp16.vhdx",
    [int]$SizeGB = 440,
    [string]$OutVhdPath = "J:\qiv-aosp\aosp16-out.vhdx",
    [int]$OutSizeGB = 180,
    [int]$WslMemoryGB = 36,
    [int]$WslProcessors = 16,
    [int]$WslSwapGB = 16,
    [string]$SwapPath = "J:\qiv-wsl\swap.vhdx",
    [string]$Distro = "Ubuntu",
    [string]$DockerImage = "qivplayer-aosp16:ubuntu24.04",
    [switch]$AllowNonNvme,
    [switch]$PreflightOnly,
    [switch]$MountOnly,
    [switch]$SkipDockerBuild
)

$ErrorActionPreference = "Stop"

$DockerfileDir = Join-Path $PSScriptRoot "aosp_docker"
$WslConfigPath = Join-Path $env:USERPROFILE ".wslconfig"

function Get-DriveLetterFromPath {
    param([string]$TargetPath)
    if ($TargetPath -match '^([A-Za-z]):\\') {
        return $Matches[1].ToUpperInvariant()
    }
    throw "Path '$TargetPath' must be an absolute Windows drive path (e.g. D:\qiv-aosp\aosp16.vhdx)."
}

function Test-DriveOnNvme {
    param([string]$DriveLetter)
    try {
        $part = Get-Partition -DriveLetter $DriveLetter -ErrorAction Stop
        $disk = Get-PhysicalDisk | Where-Object { $_.DeviceId -eq [string]$part.DiskNumber } | Select-Object -First 1
        if ($null -eq $disk) {
            return [pscustomobject]@{ IsNvme = $false; BusType = "Unknown"; Model = "Unknown" }
        }
        return [pscustomobject]@{
            IsNvme  = ($disk.BusType -eq "NVMe")
            BusType = [string]$disk.BusType
            Model   = [string]$disk.FriendlyName
        }
    } catch {
        return [pscustomobject]@{ IsNvme = $false; BusType = "Unknown"; Model = "Unknown" }
    }
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

Write-Host "[QivPlayer AOSP Lab] Preflight & Environment Check" -ForegroundColor Cyan

# 1. Verify AOSP VHDX drive headroom (>= SizeGB).
$aospDrive = Get-DriveLetterFromPath -TargetPath $AospVhdPath
$aospVol = Get-Volume -DriveLetter $aospDrive -ErrorAction Stop
$aospFreeGB = [math]::Round($aospVol.SizeRemaining / 1GB, 1)
$aospDiskInfo = Test-DriveOnNvme -DriveLetter $aospDrive
$existingVhdGB = 0.0
if (Test-Path $AospVhdPath) {
    $existingVhdGB = [math]::Round((Get-Item $AospVhdPath).Length / 1GB, 1)
}
$effectiveHeadroomGB = [math]::Round($aospFreeGB + $existingVhdGB, 1)
Write-Host ("  AOSP VHDX target : {0} (drive {1}: bus={2}, free={3} GB, existing_vhd={4} GB, required={5} GB)" -f `
    $AospVhdPath, $aospDrive, $aospDiskInfo.BusType, $aospFreeGB, $existingVhdGB, $SizeGB)
if (-not $aospDiskInfo.IsNvme -and -not $AllowNonNvme) {
    throw ("AOSP VHDX drive {0}: is {1}, not NVMe. Place AospVhdPath on an NVMe SSD (e.g. J:\qiv-aosp\aosp16.vhdx) or pass -AllowNonNvme." -f `
        $aospDrive, $aospDiskInfo.BusType)
}
if ($effectiveHeadroomGB -lt $SizeGB) {
    throw ("Insufficient storage headroom on {0}: ({1} GB available < {2} GB required). Free space before building AOSP 16." -f `
        $aospDrive, $effectiveHeadroomGB, $SizeGB)
}

# 2. Verify swap drive headroom and NVMe backing.
$swapDrive = Get-DriveLetterFromPath -TargetPath $SwapPath
$swapVol = Get-Volume -DriveLetter $swapDrive -ErrorAction Stop
$swapFreeGB = [math]::Round($swapVol.SizeRemaining / 1GB, 1)
$swapDiskInfo = Test-DriveOnNvme -DriveLetter $swapDrive
Write-Host ("  WSL2 NVMe swap   : {0} ({1} GB, drive {2}: bus={3}, model={4}, free={5} GB)" -f `
    $SwapPath, $WslSwapGB, $swapDrive, $swapDiskInfo.BusType, $swapDiskInfo.Model, $swapFreeGB)
if (-not $swapDiskInfo.IsNvme) {
    Write-Warning ("Swap path drive {0}: is {1}, not NVMe. Prefer an NVMe drive (e.g. C: or J:) for WSL2 swap." -f `
        $swapDrive, $swapDiskInfo.BusType)
}
if ($swapFreeGB -lt ($WslSwapGB + 8)) {
    throw ("Insufficient free space on swap drive {0}: ({1} GB free < {2} GB required)." -f `
        $swapDrive, $swapFreeGB, ($WslSwapGB + 8))
}

# 3. Inspect current .wslconfig vs approved target.
$escapedSwap = $SwapPath -replace '\\', '\\'
$desiredWslConfig = @(
    "[wsl2]"
    "memory=${WslMemoryGB}GB"
    "processors=${WslProcessors}"
    "swap=${WslSwapGB}GB"
    "swapFile=${escapedSwap}"
    ""
    "[experimental]"
    "autoMemoryReclaim=gradual"
) -join "`n"

if (Test-Path $WslConfigPath) {
    Write-Host "  Current .wslconfig ($WslConfigPath):" -ForegroundColor Gray
    Get-Content $WslConfigPath | ForEach-Object { Write-Host "    $_" -ForegroundColor DarkGray }
} else {
    Write-Host "  Current .wslconfig : <not present>" -ForegroundColor Gray
}
Write-Host ("  Target .wslconfig  : memory={0}GB, processors={1}, swap={2}GB, swapFile={3}" -f `
    $WslMemoryGB, $WslProcessors, $WslSwapGB, $SwapPath)

# 4. Verify Docker + WSL2 availability.
$dockerCmd = Get-Command docker -ErrorAction SilentlyContinue
if ($null -eq $dockerCmd) {
    throw "Docker CLI not found on PATH. Install Docker Desktop or Docker Engine in WSL2."
}
$dockerVer = & docker --version
Write-Host "  Docker CLI       : $dockerVer"

$wslList = & wsl.exe -l -q 2>&1
if ($LASTEXITCODE -ne 0) {
    throw "wsl.exe failed: $wslList"
}
Write-Host "  WSL2 distro      : $Distro"

if ($PreflightOnly) {
    Write-Host "[QivPlayer AOSP Lab] Preflight PASSED (no host mutations made)." -ForegroundColor Green
    exit 0
}

# 5. Apply .wslconfig unless already identical or -MountOnly.
$wslConfigChanged = $false
if (-not $MountOnly) {
    $swapParent = Split-Path -Parent $SwapPath
    if (-not (Test-Path $swapParent)) {
        New-Item -ItemType Directory -Path $swapParent -Force | Out-Null
    }
    $targetConfigText = ($desiredWslConfig + "`n")
    $existingConfigText = ""
    if (Test-Path $WslConfigPath) {
        $existingConfigText = (Get-Content -Path $WslConfigPath -Raw) -replace "`r`n", "`n"
    }
    if ($existingConfigText -ne $targetConfigText) {
        Set-Content -Path $WslConfigPath -Value $targetConfigText -Encoding ASCII -NoNewline
        Write-Host "[QivPlayer AOSP Lab] Updated $WslConfigPath." -ForegroundColor Green
        $wslConfigChanged = $true
    } else {
        Write-Host "[QivPlayer AOSP Lab] $WslConfigPath already up to date (skipping wsl --shutdown)." -ForegroundColor Green
    }
}

# 6. Create expandable ext4 VHDX on D: if absent.
$vhdParent = Split-Path -Parent $AospVhdPath
if (-not (Test-Path $vhdParent)) {
    New-Item -ItemType Directory -Path $vhdParent -Force | Out-Null
}
if (-not (Test-Path $AospVhdPath)) {
    if (-not (Test-IsAdministrator)) {
        throw "Creating and mounting '$AospVhdPath' requires an elevated Administrator PowerShell session."
    }
    $sizeMB = $SizeGB * 1024
    $dpScript = Join-Path $env:TEMP "qiv_create_aosp_vhdx.txt"
    $dpContent = @(
        "create vdisk file=`"$AospVhdPath`" maximum=$sizeMB type=expandable"
        "exit"
    ) -join "`r`n"
    Set-Content -Path $dpScript -Value $dpContent -Encoding ASCII
    try {
        Write-Host "[QivPlayer AOSP Lab] Creating ${SizeGB}GB expandable VHDX at $AospVhdPath..." -ForegroundColor Cyan
        & diskpart /s $dpScript
        if ($LASTEXITCODE -ne 0) {
            throw "diskpart failed creating VHDX '$AospVhdPath' (exit $LASTEXITCODE)."
        }
    } finally {
        Remove-Item $dpScript -ErrorAction SilentlyContinue
    }
}

# 7. Capture default WSL2 username before restarting WSL2 so /mnt/wsl/aosp ownership matches user.
$wslUser = [string]((& wsl.exe -d $Distro -- id -un 2>$null) | Select-Object -Last 1)
$wslGroup = [string]((& wsl.exe -d $Distro -- id -gn 2>$null) | Select-Object -Last 1)
$wslUser = $wslUser.Trim()
$wslGroup = $wslGroup.Trim()
if ($wslUser -notmatch '^[A-Za-z0-9._-]+$') { $wslUser = "root" }
if ($wslGroup -notmatch '^[A-Za-z0-9._-]+$') { $wslGroup = "root" }

if ($wslConfigChanged) {
    Write-Host "[QivPlayer AOSP Lab] Restarting WSL2 to apply .wslconfig..." -ForegroundColor Cyan
    & wsl.exe --shutdown
    Start-Sleep -Seconds 3
}

if (-not (Test-IsAdministrator)) {
    throw "Mounting '$AospVhdPath' via 'wsl --mount --vhd' requires Administrator privileges."
}

Write-Host "[QivPlayer AOSP Lab] Mounting $AospVhdPath into WSL2..." -ForegroundColor Cyan
& wsl.exe --mount --vhd $AospVhdPath --bare
if ($LASTEXITCODE -ne 0) {
    Write-Warning "wsl --mount --vhd returned $LASTEXITCODE (may already be attached); verifying inside WSL2..."
}

function Invoke-WslRootBashScript {
    param(
        [string]$DistroName,
        [string]$ScriptBody
    )
    $tmpPath = Join-Path $env:TEMP ("qiv_wsl_" + [System.Guid]::NewGuid().ToString("N") + ".sh")
    $lfText = ($ScriptBody -replace "`r`n", "`n") -replace "`r", ""
    [System.IO.File]::WriteAllText($tmpPath, $lfText + "`n", (New-Object System.Text.UTF8Encoding($false)))
    try {
        if ($tmpPath -notmatch '^([A-Za-z]):\\(.*)$') {
            throw "Temp path '$tmpPath' is not a standard Windows drive path."
        }
        $wslPath = "/mnt/" + $Matches[1].ToLowerInvariant() + "/" + ($Matches[2] -replace '\\', '/')
        & wsl.exe -d $DistroName -u root -- bash $wslPath | Out-Host
        return $LASTEXITCODE
    } finally {
        Remove-Item $tmpPath -ErrorAction SilentlyContinue
    }
}

$expectedBytes = [int64]$SizeGB * 1024L * 1024L * 1024L
$mountCmdHeader = @"
#!/usr/bin/env bash
set -euo pipefail
TARGET_BYTES='$expectedBytes'
WSL_USER='$wslUser'
WSL_GROUP='$wslGroup'
"@
$mountCmdBody = @'
DEV="$(blkid -L qiv_aosp16 2>/dev/null || true)"
if [[ -z "${DEV}" ]]; then
    DEV="$(lsblk -bdnpo NAME,SIZE,FSTYPE,MOUNTPOINT | awk -v sz="${TARGET_BYTES}" '$2 == sz && $3 == "" && $4 == "" {print $1; exit}')"
fi
if [[ -z "${DEV}" ]]; then
    echo "ERROR: Could not locate unformatted ${TARGET_BYTES}-byte or labeled qiv_aosp16 VHDX in WSL2." >&2
    lsblk -bdnpo NAME,SIZE,FSTYPE,LABEL,MOUNTPOINT >&2
    exit 1
fi
echo "[QivPlayer AOSP Lab] Matched AOSP VHDX device: ${DEV}"
mkdir -p /mnt/wsl/aosp
CUR_FSTYPE="$(findmnt -n -o FSTYPE /mnt/wsl/aosp 2>/dev/null || true)"
if [[ "${CUR_FSTYPE}" != "ext4" ]]; then
    if ! blkid -o value -s TYPE "${DEV}" 2>/dev/null | grep -qx ext4; then
        echo "[QivPlayer AOSP Lab] Formatting ${DEV} as case-sensitive ext4 (label=qiv_aosp16)..."
        mkfs.ext4 -F -L qiv_aosp16 -m 1 "${DEV}"
    else
        echo "[QivPlayer AOSP Lab] Running safe e2fsck -p on ${DEV}..."
        set +e
        e2fsck -p "${DEV}"
        FSCK_RC=$?
        set -e
        if [[ "${FSCK_RC}" -ge 4 ]]; then
            echo "ERROR: e2fsck reported uncorrectable errors (rc=${FSCK_RC}) on ${DEV}." >&2
            exit "${FSCK_RC}"
        fi
    fi
    while mountpoint -q /mnt/wsl/aosp; do
        umount /mnt/wsl/aosp 2>/dev/null || break
    done
    for stale in /mnt/wsl/docker-desktop-bind-mounts/*/*; do
        if [[ -d "${stale}" ]] && findmnt -n -o SOURCE "${stale}" 2>/dev/null | grep -q '\[/aosp\]'; then
            while mountpoint -q "${stale}"; do
                umount "${stale}" 2>/dev/null || break
            done
        fi
    done
    mount -o noatime,nodiratime "${DEV}" /mnt/wsl/aosp
fi
# Keep full NVMe throughput; avoid throttling queue depth on NVMe-backed VHDX.
ln -sfn /mnt/wsl/aosp /mnt/aosp
mkdir -p /mnt/wsl/aosp/src /mnt/wsl/aosp/ccache
chown "${WSL_USER}:${WSL_GROUP}" /mnt/wsl/aosp /mnt/wsl/aosp/src /mnt/wsl/aosp/ccache
df -h /mnt/wsl/aosp
'@
$mountRc = Invoke-WslRootBashScript -DistroName $Distro -ScriptBody ($mountCmdHeader + "`n" + $mountCmdBody)
if ($mountRc -ne 0) {
    throw "Failed formatting/mounting /mnt/wsl/aosp inside WSL2 (exit $mountRc)."
}

# 7b. Optional NVMe build output VHDX (/mnt/wsl/aosp-out) to keep HDD read-only during build.
if (-not [string]::IsNullOrWhiteSpace($OutVhdPath)) {
    $outDrive = Get-DriveLetterFromPath -TargetPath $OutVhdPath
    $outVol = Get-Volume -DriveLetter $outDrive -ErrorAction Stop
    $outFreeGB = [math]::Round($outVol.SizeRemaining / 1GB, 1)
    $existingOutGB = 0.0
    if (Test-Path $OutVhdPath) {
        $existingOutGB = [math]::Round((Get-Item $OutVhdPath).Length / 1GB, 1)
    }
    $outHeadroomGB = [math]::Round($outFreeGB + $existingOutGB, 1)
    $outDiskInfo = Test-DriveOnNvme -DriveLetter $outDrive
    Write-Host ("  AOSP NVMe OUT    : {0} (drive {1}: bus={2}, free={3} GB, existing_vhd={4} GB, target={5} GB)" -f `
        $OutVhdPath, $outDrive, $outDiskInfo.BusType, $outFreeGB, $existingOutGB, $OutSizeGB)
    if ($outHeadroomGB -lt $OutSizeGB) {
        throw ("Insufficient storage headroom on {0}: for OutVhdPath ({1} GB available < {2} GB required)." -f `
            $outDrive, $outHeadroomGB, $OutSizeGB)
    }
    $outParent = Split-Path -Parent $OutVhdPath
    if (-not (Test-Path $outParent)) {
        New-Item -ItemType Directory -Path $outParent -Force | Out-Null
    }
    if (-not (Test-Path $OutVhdPath)) {
        $outSizeMB = $OutSizeGB * 1024
        $outDpScript = Join-Path $env:TEMP "qiv_create_aosp_out_vhdx.txt"
        $outDpContent = @(
            "create vdisk file=`"$OutVhdPath`" maximum=$outSizeMB type=expandable"
            "exit"
        ) -join "`r`n"
        Set-Content -Path $outDpScript -Value $outDpContent -Encoding ASCII
        try {
            Write-Host "[QivPlayer AOSP Lab] Creating ${OutSizeGB}GB expandable NVMe OUT VHDX at $OutVhdPath..." -ForegroundColor Cyan
            & diskpart /s $outDpScript
            if ($LASTEXITCODE -ne 0) {
                throw "diskpart failed creating OUT VHDX '$OutVhdPath' (exit $LASTEXITCODE)."
            }
        } finally {
            Remove-Item $outDpScript -ErrorAction SilentlyContinue
        }
    }
    Write-Host "[QivPlayer AOSP Lab] Mounting $OutVhdPath into WSL2..." -ForegroundColor Cyan
    & wsl.exe --mount --vhd $OutVhdPath --bare
    if ($LASTEXITCODE -ne 0) {
        Write-Warning "wsl --mount --vhd returned $LASTEXITCODE for OutVhdPath (may already be attached); verifying inside WSL2..."
    }
    $outExpectedBytes = [int64]$OutSizeGB * 1024L * 1024L * 1024L
    $outMountHeader = @"
#!/usr/bin/env bash
set -euo pipefail
TARGET_BYTES='$outExpectedBytes'
WSL_USER='$wslUser'
WSL_GROUP='$wslGroup'
"@
    $outMountBody = @'
DEV="$(blkid -L qiv_aosp16_out 2>/dev/null || true)"
if [[ -z "${DEV}" ]]; then
    DEV="$(lsblk -bdnpo NAME,SIZE,FSTYPE,MOUNTPOINT | awk -v sz="${TARGET_BYTES}" '$2 == sz && $3 == "" && $4 == "" {print $1; exit}')"
fi
if [[ -z "${DEV}" ]]; then
    echo "ERROR: Could not locate unformatted ${TARGET_BYTES}-byte or labeled qiv_aosp16_out VHDX in WSL2." >&2
    lsblk -bdnpo NAME,SIZE,FSTYPE,LABEL,MOUNTPOINT >&2
    exit 1
fi
echo "[QivPlayer AOSP Lab] Matched AOSP OUT VHDX device: ${DEV}"
mkdir -p /mnt/wsl/aosp-out
CUR_FSTYPE="$(findmnt -n -o FSTYPE /mnt/wsl/aosp-out 2>/dev/null || true)"
if [[ "${CUR_FSTYPE}" != "ext4" ]]; then
    if ! blkid -o value -s TYPE "${DEV}" 2>/dev/null | grep -qx ext4; then
        echo "[QivPlayer AOSP Lab] Formatting ${DEV} as case-sensitive ext4 (label=qiv_aosp16_out)..."
        mkfs.ext4 -F -L qiv_aosp16_out -m 1 "${DEV}"
    else
        echo "[QivPlayer AOSP Lab] Running safe e2fsck -p on ${DEV}..."
        set +e
        e2fsck -p "${DEV}"
        FSCK_RC=$?
        set -e
        if [[ "${FSCK_RC}" -ge 4 ]]; then
            echo "ERROR: e2fsck reported uncorrectable errors (rc=${FSCK_RC}) on ${DEV}." >&2
            exit "${FSCK_RC}"
        fi
    fi
    while mountpoint -q /mnt/wsl/aosp-out; do
        umount /mnt/wsl/aosp-out 2>/dev/null || break
    done
    for stale in /mnt/wsl/docker-desktop-bind-mounts/*/*; do
        if [[ -d "${stale}" ]] && findmnt -n -o SOURCE "${stale}" 2>/dev/null | grep -q '\[/aosp-out\]'; then
            while mountpoint -q "${stale}"; do
                umount "${stale}" 2>/dev/null || break
            done
        fi
    done
    mount -o noatime,nodiratime "${DEV}" /mnt/wsl/aosp-out
fi
ln -sfn /mnt/wsl/aosp-out /mnt/aosp-out
chown "${WSL_USER}:${WSL_GROUP}" /mnt/wsl/aosp-out
df -h /mnt/wsl/aosp-out
'@
    $outMountRc = Invoke-WslRootBashScript -DistroName $Distro -ScriptBody ($outMountHeader + "`n" + $outMountBody)
    if ($outMountRc -ne 0) {
        throw "Failed formatting/mounting /mnt/wsl/aosp-out inside WSL2 (exit $outMountRc)."
    }
}

# 8. Build Ubuntu 24.04 AOSP 16 Docker image.
if (-not $SkipDockerBuild -and -not $MountOnly) {
    Write-Host "[QivPlayer AOSP Lab] Building Docker image $DockerImage..." -ForegroundColor Cyan
    & docker build -t $DockerImage $DockerfileDir
    if ($LASTEXITCODE -ne 0) {
        throw "docker build failed for $DockerImage."
    }
}

Write-Host "[QivPlayer AOSP Lab] Environment ready! /mnt/aosp mounted on $AospVhdPath; image=$DockerImage." -ForegroundColor Green
