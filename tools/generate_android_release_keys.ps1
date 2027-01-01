# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Generates owner-held Android 16 release signing keys (decision D8) strictly outside Git and CI.

.DESCRIPTION
    Creates the 10 RSA-4096 PKCS#8 + X.509 certificate pairs required by tools/build_aosp16.sh
    (releasekey, platform, shared, media, networkstack, sdk_sandbox, bluetooth, nfc,
    cts_uicc_2021, apex_container) plus the RSA-4096 APEX payload key (apex_payload.pem) via
    WSL2 OpenSSL, restricts NTFS permissions to SYSTEM and the current Windows user, and prints
    only public X.509 SHA-256 certificate fingerprints (never private key material).

    Compatible with Windows PowerShell 5.1 (powershell.exe).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$OutDir,

    [string]$Subject = '/C=US/O=QivPlayer/OU=Release Engineering',

    [string]$WslDistro = 'Ubuntu',

    [switch]$Force
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Assert-SafeExternalKeyDirectory {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetPath,

        [Parameter(Mandatory = $true)]
        [string]$RepoRoot
    )

    if ([string]::IsNullOrWhiteSpace($TargetPath)) {
        throw 'OutDir must not be empty.'
    }

    $combined = if ([System.IO.Path]::IsPathRooted($TargetPath)) {
        $TargetPath
    }
    else {
        Join-Path (Get-Location).Path $TargetPath
    }
    $fullTarget = [System.IO.Path]::GetFullPath($combined).TrimEnd('\', '/')
    $fullRepo = [System.IO.Path]::GetFullPath($RepoRoot).TrimEnd('\', '/')

    # Reject any existing symlink/junction/reparse-point component along the path chain.
    $probe = $fullTarget
    while (-not [string]::IsNullOrEmpty($probe)) {
        if (Test-Path -LiteralPath $probe) {
            $item = Get-Item -LiteralPath $probe -Force
            if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "Refusing reparse point / symlink in release-key path: $probe"
            }
        }
        $parent = Split-Path -Path $probe -Parent
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $probe) {
            break
        }
        $probe = $parent
    }

    $repoPrefix = $fullRepo + [System.IO.Path]::DirectorySeparatorChar
    if ($fullTarget.Equals($fullRepo, [System.StringComparison]::OrdinalIgnoreCase) -or
        $fullTarget.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to store D8 Android release keys inside the Git repository: $fullTarget"
    }

    return $fullTarget
}

function Protect-OwnerOnlyAcl {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,

        [Parameter(Mandatory = $true)]
        [string]$OwnerIdentity,

        [switch]$Recursive
    )

    $dirArgs = @(
        $Path,
        '/inheritance:r',
        '/grant:r',
        'SYSTEM:(OI)(CI)F',
        "${OwnerIdentity}:(OI)(CI)F"
    )
    $output = & icacls.exe @dirArgs 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "icacls failed for directory '$Path' (exit=$LASTEXITCODE): $($output -join ' ')"
    }

    if ($Recursive) {
        # Apply explicit file-level ACEs without (OI)(CI) inheritance flags; icacls /T with (OI)(CI)
        # leaves regular files with an empty DACL on NTFS (unreadable in both Windows and WSL2).
        Get-ChildItem -LiteralPath $Path -File -Force | ForEach-Object {
            $fileArgs = @(
                $_.FullName,
                '/inheritance:r',
                '/grant:r',
                'SYSTEM:F',
                "${OwnerIdentity}:F"
            )
            $fOut = & icacls.exe @fileArgs 2>&1
            if ($LASTEXITCODE -ne 0) {
                throw "icacls failed for file '$($_.FullName)' (exit=$LASTEXITCODE): $($fOut -join ' ')"
            }
        }
    }
}

if ($Subject -notmatch '^/[A-Za-z0-9=/ ,._-]+$') {
    throw "Invalid X.509 Subject DN format: '$Subject'"
}

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$resolvedOut = Assert-SafeExternalKeyDirectory -TargetPath $OutDir -RepoRoot $repoRoot

$requiredStems = @(
    'releasekey',
    'platform',
    'shared',
    'media',
    'networkstack',
    'sdk_sandbox',
    'bluetooth',
    'nfc',
    'cts_uicc_2021',
    'apex_container'
)

if (Test-Path -LiteralPath $resolvedOut) {
    $existing = @()
    foreach ($stem in $requiredStems) {
        foreach ($ext in @('.pk8', '.x509.pem')) {
            $cand = Join-Path $resolvedOut ($stem + $ext)
            if (Test-Path -LiteralPath $cand) {
                $existing += $cand
            }
        }
    }
    $apexPayload = Join-Path $resolvedOut 'apex_payload.pem'
    if (Test-Path -LiteralPath $apexPayload) {
        $existing += $apexPayload
    }
    if ($existing.Count -gt 0 -and -not $Force) {
        throw "Release key files already exist in '$resolvedOut' ($($existing.Count) file(s)). Pass -Force only if intentional key rotation is required."
    }
}

New-Item -ItemType Directory -Force -Path $resolvedOut | Out-Null
$ownerIdentity = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
Protect-OwnerOnlyAcl -Path $resolvedOut -OwnerIdentity $ownerIdentity

$winForward = $resolvedOut.Replace('\', '/')
$wslOut = (& wsl.exe -d $WslDistro --exec wslpath -u $winForward 2>&1)
if ($LASTEXITCODE -ne 0) {
    throw "Failed translating OutDir to WSL path (exit=$LASTEXITCODE): $($wslOut -join ' ')"
}
$wslOutStr = ($wslOut | Out-String).Trim()
if ([string]::IsNullOrWhiteSpace($wslOutStr)) {
    throw 'WSL wslpath returned an empty path.'
}

$bashScript = @'
set -euo pipefail
umask 077
OUT_DIR="$1"
SUBJ_BASE="$2"
TMP_DIR="$(mktemp -d /tmp/qiv_d8_keygen_XXXXXX)"
chmod 700 "${TMP_DIR}"
trap 'rm -rf "${TMP_DIR}"' EXIT

for stem in releasekey platform shared media networkstack sdk_sandbox bluetooth nfc cts_uicc_2021 apex_container; do
    raw="${TMP_DIR}/${stem}.raw.pem"
    openssl genrsa -f4 4096 2>/dev/null > "${raw}"
    chmod 600 "${raw}"
    openssl pkcs8 -in "${raw}" -topk8 -outform DER -nocrypt -out "${OUT_DIR}/${stem}.pk8"
    openssl req -new -x509 -sha256 -key "${raw}" -out "${OUT_DIR}/${stem}.x509.pem" \
        -days 10000 -subj "${SUBJ_BASE}/CN=QivPlayer ${stem}" 2>/dev/null
    rm -f "${raw}"
    fp="$(openssl x509 -in "${OUT_DIR}/${stem}.x509.pem" -noout -fingerprint -sha256 | cut -d= -f2 | tr -d ':' | tr '[:upper:]' '[:lower:]')"
    printf 'key=%s cert_sha256=%s\n' "${stem}" "${fp}"
done

openssl genrsa -f4 -out "${OUT_DIR}/apex_payload.pem" 4096 2>/dev/null
pub_fp="$(openssl rsa -in "${OUT_DIR}/apex_payload.pem" -pubout -outform DER 2>/dev/null | sha256sum | awk '{print $1}')"
printf 'key=apex_payload pubkey_sha256=%s\n' "${pub_fp}"
'@ -replace "`r`n", "`n"

$tmpScriptWin = Join-Path ([System.IO.Path]::GetTempPath()) ("qiv_d8_keygen_" + [Guid]::NewGuid().ToString('N') + '.sh')
try {
    [System.IO.File]::WriteAllBytes($tmpScriptWin, [System.Text.Encoding]::UTF8.GetBytes($bashScript))
    $wslScriptRaw = (& wsl.exe -d $WslDistro --exec wslpath -u ($tmpScriptWin.Replace('\', '/')) 2>&1)
    if ($LASTEXITCODE -ne 0) {
        throw "Failed translating temporary keygen script path (exit=$LASTEXITCODE): $($wslScriptRaw -join ' ')"
    }
    $wslScriptPath = ($wslScriptRaw | Out-String).Trim()
    $bashOut = & wsl.exe -d $WslDistro --exec bash $wslScriptPath $wslOutStr $Subject 2>&1
    $bashRc = $LASTEXITCODE
    if ($bashRc -ne 0) {
        throw "OpenSSL release key generation failed inside WSL2 (exit=$bashRc): $($bashOut -join ' ')"
    }
}
finally {
    if (Test-Path -LiteralPath $tmpScriptWin) {
        Remove-Item -LiteralPath $tmpScriptWin -Force -ErrorAction SilentlyContinue
    }
}

Protect-OwnerOnlyAcl -Path $resolvedOut -OwnerIdentity $ownerIdentity -Recursive

$expectedFiles = @('apex_payload.pem')
foreach ($stem in $requiredStems) {
    $expectedFiles += ($stem + '.pk8')
    $expectedFiles += ($stem + '.x509.pem')
}
foreach ($fname in $expectedFiles) {
    $fpath = Join-Path $resolvedOut $fname
    if (-not (Test-Path -LiteralPath $fpath)) {
        throw "Expected generated release key file missing: $fpath"
    }
    $finfo = Get-Item -LiteralPath $fpath
    if ($finfo.Length -le 0) {
        throw "Generated release key file is empty: $fpath"
    }
}

Write-Output "[QivPlayer D8 Keys] Generated $($expectedFiles.Count) release key files with owner-only NTFS ACLs."
foreach ($line in $bashOut) {
    Write-Output $line
}
