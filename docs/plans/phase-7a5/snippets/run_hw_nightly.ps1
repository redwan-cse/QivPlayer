# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
<#
.SYNOPSIS
    Nightly hardware gates for QivPlayer. Example for story S5.2 of the Phase 7A.5 plan.

.DESCRIPTION
    This example was never run. Check every path, parameter and command against the repository.

    It is meant for a scheduled task on the owner's workstation, working in its own clone.
    It is outbound only: it fetches main, builds, runs the hardware gates and posts one commit
    status. Nothing on the workstation accepts work from GitHub.

    It never stops a qivplayer.exe and never touches %LOCALAPPDATA%\QivPlayer\instances.
    Logs stay on the workstation. The status text holds no paths and no test output.
#>
[CmdletBinding()]
param(
    # A dedicated clone. Never the development checkout.
    [Parameter(Mandatory)] [string] $Clone,
    # IMAGE_MANIFEST.json of the staged development image (story S5.4).
    [Parameter(Mandatory)] [string] $ImageManifest,
    [string] $Repo = 'redwan-cse/QivPlayer',
    [string] $Context = 'hw-gates/nightly',
    [string] $LogRoot = (Join-Path $env:LOCALAPPDATA 'QivPlayerNightly\logs'),
    # Do everything except post the status.
    [switch] $NoPost
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Send-CommitStatus {
    param([string] $Sha, [ValidateSet('success', 'failure', 'error')] [string] $State, [string] $Text)
    $short = if ($Text.Length -gt 140) { $Text.Substring(0, 140) } else { $Text }
    if ($NoPost) {
        Write-Host "would post: $State on $Sha : $short"
        return
    }
    gh api "repos/$Repo/statuses/$Sha" -f "state=$State" -f "context=$Context" -f "description=$short" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'could not post the commit status' }
}

$sha = $null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
New-Item -ItemType Directory -Force -Path $LogRoot | Out-Null
$log = Join-Path $LogRoot "nightly-$stamp.log"

Push-Location $Clone
try {
    git fetch --quiet origin main
    if ($LASTEXITCODE -ne 0) { throw 'git fetch failed' }
    git checkout --quiet --detach origin/main
    if ($LASTEXITCODE -ne 0) { throw 'git checkout failed' }
    if (git status --porcelain) { throw 'the nightly clone is not clean' }
    $sha = (git rev-parse HEAD).Trim()

    # Never compete with, or stop, an instance the owner started.
    if (Get-Process -Name 'qivplayer' -ErrorAction SilentlyContinue) {
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: a QivPlayer instance was running'
        return
    }

    # The staged image must match the guest code of this commit.
    $manifest = Get-Content -Raw -LiteralPath $ImageManifest | ConvertFrom-Json
    $imageCommit = [string] $manifest.repo_commit
    $changed = git diff --name-only "$imageCommit..$sha" -- guest common
    if ($LASTEXITCODE -ne 0 -or $changed) {
        Send-CommitStatus -Sha $sha -State 'error' -Text 'skipped: the staged image is older than the guest code'
        return
    }

    & .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors *>> $log
    if ($LASTEXITCODE -ne 0) {
        Send-CommitStatus -Sha $sha -State 'failure' -Text 'build failed'
        return
    }

    $exe = '.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe'
    $failed = @()
    foreach ($filter in '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase7a5][hw]') {
        Add-Content -LiteralPath $log -Value "=== $filter ==="
        & $exe $filter *>> $log
        if ($LASTEXITCODE -ne 0) { $failed += $filter }
    }

    if ($failed.Count -eq 0) {
        Send-CommitStatus -Sha $sha -State 'success' -Text '4 hardware gates passed'
    }
    else {
        Send-CommitStatus -Sha $sha -State 'failure' -Text ('failed: ' + ($failed -join ' '))
    }
}
catch {
    Add-Content -LiteralPath $log -Value $_.ToString()
    if ($sha) {
        try { Send-CommitStatus -Sha $sha -State 'error' -Text 'nightly script error: see the local log' } catch { }
    }
    exit 1
}
finally {
    Pop-Location
}

<#
Owner, once (see docs/OPERATIONS-NIGHTLY.md). Schedule a copy of this script that lives outside
the clone, so a checkout cannot change a script that is running:

    $action  = New-ScheduledTaskAction -Execute 'pwsh.exe' -Argument (
        '-NoProfile -File C:\QivNightly\run_hw_nightly.ps1 ' +
        '-Clone C:\QivNightly\QivPlayer -ImageManifest C:\QivNightly\image\IMAGE_MANIFEST.json')
    $trigger = New-ScheduledTaskTrigger -Daily -At 3am
    Register-ScheduledTask -TaskName 'QivPlayer nightly hardware gates' -Action $action -Trigger $trigger

Run it only while you are logged on: the gates open a window and use the GPU.
#>
