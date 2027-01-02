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

function Resolve-SubstDrivePath {
    param(
        [Parameter(Mandatory = $true)]
        [string]$FullPath
    )

    $substMap = @{}
    $substLines = & subst.exe 2>$null
    if ($LASTEXITCODE -eq 0 -and $null -ne $substLines) {
        foreach ($line in @($substLines)) {
            if ($line -match '^([A-Za-z]):\\:\s*=>\s*(.+)$') {
                $substMap[$Matches[1].ToUpperInvariant()] = $Matches[2].Trim().TrimEnd('\', '/')
            }
        }
    }

    $current = $FullPath
    for ($hop = 0; $hop -lt 8; $hop++) {
        if ($current -match '^([A-Za-z]):(.*)$') {
            $drv = $Matches[1].ToUpperInvariant()
            $rest = $Matches[2]
            if ($substMap.ContainsKey($drv)) {
                $base = $substMap[$drv]
                if ([string]::IsNullOrEmpty($rest) -or $rest -eq '\') {
                    $current = $base
                }
                else {
                    $current = $base + '\' + $rest.TrimStart('\', '/')
                }
                $current = [System.IO.Path]::GetFullPath($current).TrimEnd('\', '/')
                continue
            }
        }
        break
    }
    return $current
}

function Expand-LongExistingPrefix {
    param(
        [Parameter(Mandatory = $true)]
        [string]$FullPath
    )

    $fso = New-Object -ComObject Scripting.FileSystemObject
    $probe = $FullPath
    $suffix = New-Object System.Collections.Generic.List[string]
    while (-not [string]::IsNullOrEmpty($probe)) {
        if (Test-Path -LiteralPath $probe) {
            if ([System.IO.Directory]::Exists($probe)) {
                $longBase = $fso.GetFolder($probe).Path.TrimEnd('\', '/')
            }
            elseif ([System.IO.File]::Exists($probe)) {
                $longBase = $fso.GetFile($probe).Path.TrimEnd('\', '/')
            }
            else {
                $longBase = $probe.TrimEnd('\', '/')
            }
            $result = $longBase
            for ($i = $suffix.Count - 1; $i -ge 0; $i--) {
                $result = Join-Path $result $suffix[$i]
            }
            return $result.TrimEnd('\', '/')
        }
        $leaf = Split-Path -Path $probe -Leaf
        $parent = Split-Path -Path $probe -Parent
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $probe) {
            break
        }
        $suffix.Add($leaf)
        $probe = $parent
    }
    return $FullPath.TrimEnd('\', '/')
}

function Assert-NoReparsePointsInChain {
    param(
        [Parameter(Mandatory = $true)]
        [string]$PathToCheck
    )

    $probe = $PathToCheck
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
}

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

    if ($TargetPath -match '^(?:\\\\|//)') {
        throw "Refusing UNC or extended device path for D8 release keys: $TargetPath"
    }

    $combined = if ([System.IO.Path]::IsPathRooted($TargetPath)) {
        $TargetPath
    }
    else {
        Join-Path (Get-Location).Path $TargetPath
    }
    $fullTarget = [System.IO.Path]::GetFullPath($combined).TrimEnd('\', '/')
    if ($fullTarget -match '^\\\\' -or $fullTarget -notmatch '^([A-Za-z]):(?:\\|$)') {
        throw "Refusing non-local or UNC path for D8 release keys: $fullTarget"
    }

    $driveLetter = $Matches[1].ToUpperInvariant()
    $driveInfo = New-Object System.IO.DriveInfo($driveLetter)
    if ($driveInfo.DriveType -eq [System.IO.DriveType]::Network) {
        throw "Refusing mapped network drive for D8 release keys: $fullTarget"
    }

    Assert-NoReparsePointsInChain -PathToCheck $fullTarget

    $canonicalTarget = Expand-LongExistingPrefix -FullPath (Resolve-SubstDrivePath -FullPath $fullTarget)
    Assert-NoReparsePointsInChain -PathToCheck $canonicalTarget

    $fullRepo = [System.IO.Path]::GetFullPath($RepoRoot).TrimEnd('\', '/')
    $canonicalRepo = Expand-LongExistingPrefix -FullPath (Resolve-SubstDrivePath -FullPath $fullRepo)

    $repoPrefix = $canonicalRepo + [System.IO.Path]::DirectorySeparatorChar
    if ($canonicalTarget.Equals($canonicalRepo, [System.StringComparison]::OrdinalIgnoreCase) -or
        $canonicalTarget.StartsWith($repoPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to store D8 Android release keys inside the Git repository: $canonicalTarget"
    }

    return $canonicalTarget
}

function Protect-OwnerOnlyAclItem {
    param(
        [Parameter(Mandatory = $true)]
        [string]$ItemPath,

        [Parameter(Mandatory = $true)]
        [bool]$IsDirectory,

        [Parameter(Mandatory = $true)]
        [System.Security.Principal.SecurityIdentifier]$SystemSid,

        [Parameter(Mandatory = $true)]
        [System.Security.Principal.SecurityIdentifier]$OwnerSid
    )

    $accessSection = [System.Security.AccessControl.AccessControlSections]::Access
    $acl = if ($IsDirectory) {
        [System.IO.Directory]::GetAccessControl($ItemPath, $accessSection)
    }
    else {
        [System.IO.File]::GetAccessControl($ItemPath, $accessSection)
    }

    $acl.SetAccessRuleProtection($true, $false)
    foreach ($existingRule in @($acl.GetAccessRules($true, $true, [System.Security.Principal.SecurityIdentifier]))) {
        $acl.PurgeAccessRules($existingRule.IdentityReference)
    }

    $inhFlags = if ($IsDirectory) {
        [System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor
        [System.Security.AccessControl.InheritanceFlags]::ObjectInherit
    }
    else {
        [System.Security.AccessControl.InheritanceFlags]::None
    }
    $propFlags = [System.Security.AccessControl.PropagationFlags]::None
    $allow = [System.Security.AccessControl.AccessControlType]::Allow
    $full = [System.Security.AccessControl.FileSystemRights]::FullControl

    $acl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule($SystemSid, $full, $inhFlags, $propFlags, $allow)))
    $acl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule($OwnerSid, $full, $inhFlags, $propFlags, $allow)))

    if ($IsDirectory) {
        [System.IO.Directory]::SetAccessControl($ItemPath, $acl)
    }
    else {
        [System.IO.File]::SetAccessControl($ItemPath, $acl)
    }

    # Verify post-condition: strictly protected DACL containing only S-1-5-18 and the current owner SID.
    $verified = if ($IsDirectory) {
        [System.IO.Directory]::GetAccessControl($ItemPath, $accessSection)
    }
    else {
        [System.IO.File]::GetAccessControl($ItemPath, $accessSection)
    }
    if (-not $verified.AreAccessRulesProtected) {
        throw "ACL inheritance remained enabled after hardening: $ItemPath"
    }
    $allowedSids = @($SystemSid.Value, $OwnerSid.Value)
    foreach ($rule in @($verified.GetAccessRules($true, $true, [System.Security.Principal.SecurityIdentifier]))) {
        if ($rule.IsInherited -or $rule.AccessControlType -ne $allow -or ($allowedSids -notcontains $rule.IdentityReference.Value)) {
            throw "Unexpected ACE remained after owner-only ACL hardening on '$ItemPath': $($rule.IdentityReference.Value)"
        }
    }
}

function Protect-OwnerOnlyAcl {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,

        [switch]$Recursive
    )

    $systemSid = New-Object System.Security.Principal.SecurityIdentifier('S-1-5-18')
    $ownerSid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
    if ($null -eq $ownerSid) {
        throw 'Unable to resolve current Windows user SID for owner-only ACL hardening.'
    }

    Protect-OwnerOnlyAclItem -ItemPath $Path -IsDirectory $true -SystemSid $systemSid -OwnerSid $ownerSid

    if ($Recursive) {
        Get-ChildItem -LiteralPath $Path -File -Force | ForEach-Object {
            Protect-OwnerOnlyAclItem -ItemPath $_.FullName -IsDirectory $false -SystemSid $systemSid -OwnerSid $ownerSid
        }
    }
}

function Invoke-WslCommand {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Distro,

        [Parameter(Mandatory = $true)]
        [string[]]$ExecArgs
    )

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $exitCode = -1
    $output = @()
    try {
        $output = @(& wsl.exe -d $Distro --exec @ExecArgs 2>&1)
        $exitCode = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    return [pscustomobject]@{
        ExitCode = $exitCode
        Output   = $output
    }
}

if ($Subject -notmatch '^(?:/[A-Za-z][A-Za-z0-9]*=[A-Za-z0-9 ,._-]+)+$') {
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
Protect-OwnerOnlyAcl -Path $resolvedOut

$winForward = $resolvedOut.Replace('\', '/')
$wslOutRes = Invoke-WslCommand -Distro $WslDistro -ExecArgs @('wslpath', '-u', $winForward)
if ($wslOutRes.ExitCode -ne 0) {
    throw "Failed translating OutDir to WSL path (exit=$($wslOutRes.ExitCode)): $($wslOutRes.Output -join ' ')"
}
$wslOutStr = ($wslOutRes.Output | Out-String).Trim()
if ([string]::IsNullOrWhiteSpace($wslOutStr)) {
    throw 'WSL wslpath returned an empty path.'
}

$wslRepoRes = Invoke-WslCommand -Distro $WslDistro -ExecArgs @('wslpath', '-u', ($repoRoot.Replace('\', '/')))
if ($wslRepoRes.ExitCode -ne 0) {
    throw "Failed translating RepoRoot to WSL path (exit=$($wslRepoRes.ExitCode)): $($wslRepoRes.Output -join ' ')"
}
$wslRepoStr = ($wslRepoRes.Output | Out-String).Trim()
if ([string]::IsNullOrWhiteSpace($wslRepoStr)) {
    throw 'WSL wslpath returned an empty repo path.'
}

$bashScript = @'
set -euo pipefail
umask 077
OUT_DIR="$(realpath -m "$1")"
SUBJ_BASE="$2"
REPO_DIR="$(realpath -m "$3")"
if [[ "${OUT_DIR}" == "${REPO_DIR}" || "${OUT_DIR}" == "${REPO_DIR}/"* ]]; then
    echo "Refusing to store D8 Android release keys inside the Git repository (WSL canonical): ${OUT_DIR}" >&2
    exit 1
fi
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
    $wslScriptRes = Invoke-WslCommand -Distro $WslDistro -ExecArgs @('wslpath', '-u', ($tmpScriptWin.Replace('\', '/')))
    if ($wslScriptRes.ExitCode -ne 0) {
        throw "Failed translating temporary keygen script path (exit=$($wslScriptRes.ExitCode)): $($wslScriptRes.Output -join ' ')"
    }
    $wslScriptPath = ($wslScriptRes.Output | Out-String).Trim()
    $bashRes = Invoke-WslCommand -Distro $WslDistro -ExecArgs @('bash', $wslScriptPath, $wslOutStr, $Subject, $wslRepoStr)
    if ($bashRes.ExitCode -ne 0) {
        throw "OpenSSL release key generation failed inside WSL2 (exit=$($bashRes.ExitCode)): $($bashRes.Output -join ' ')"
    }
    $bashOut = $bashRes.Output
}
finally {
    if (Test-Path -LiteralPath $tmpScriptWin) {
        Remove-Item -LiteralPath $tmpScriptWin -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path -LiteralPath $resolvedOut) {
        Protect-OwnerOnlyAcl -Path $resolvedOut -Recursive
    }
}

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
