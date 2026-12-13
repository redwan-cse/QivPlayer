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
    $env:QIV_REQUIRE_PHASE7A_HW = '1'
    $env:QIV_REQUIRE_PHASE5_GAMING = '1'
    $env:QIV_REQUIRE_PHASE6H_HW = '1'

    $failed = @()
    foreach ($filter in '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase7a5][hw]') {
        $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
        $junit = Join-Path $LogRoot "nightly-$stamp-$slug.xml"
        if (Test-Path -LiteralPath $junit) { Remove-Item -LiteralPath $junit -Force }

        Add-Content -LiteralPath $log -Value "=== $filter ==="
        & $exe $filter -r console -r "junit::out=$junit" *>> $log
        $rc = $LASTEXITCODE

        $gateOk = $false
        $summary = "exit=$rc junit=missing"
        if (Test-Path -LiteralPath $junit) {
            try {
                [xml]$doc = Get-Content -Raw -LiteralPath $junit
                $suites = @($doc.SelectNodes('//testsuite'))
                $totalTests = 0
                $totalFailures = 0
                $totalErrors = 0
                $totalSkipped = 0
                foreach ($suite in $suites) {
                    if ($null -ne $suite.Attributes['tests']) { $totalTests += [int]$suite.Attributes['tests'].Value }
                    if ($null -ne $suite.Attributes['failures']) { $totalFailures += [int]$suite.Attributes['failures'].Value }
                    if ($null -ne $suite.Attributes['errors']) { $totalErrors += [int]$suite.Attributes['errors'].Value }
                    if ($null -ne $suite.Attributes['skipped']) { $totalSkipped += [int]$suite.Attributes['skipped'].Value }
                }
                $testCases = @($doc.SelectNodes('//testcase')).Count
                $skippedNodes = @($doc.SelectNodes('//skipped')).Count
                $summary = "exit=$rc tests=$totalTests testcases=$testCases failures=$totalFailures errors=$totalErrors skipped=$totalSkipped skipped_nodes=$skippedNodes"
                if ($rc -eq 0 -and $totalTests -gt 0 -and $testCases -gt 0 -and $totalFailures -eq 0 -and $totalErrors -eq 0 -and $totalSkipped -eq 0 -and $skippedNodes -eq 0) {
                    $gateOk = $true
                }
            }
            catch {
                $summary = "exit=$rc junit_parse_error=$($_.Exception.Message)"
            }
        }
        Add-Content -LiteralPath $log -Value "GATE_SUMMARY $filter : $summary"
        if (-not $gateOk) { $failed += $filter }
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

    $action  = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument (
        '-NoProfile -ExecutionPolicy Bypass -File C:\QivNightly\run_hw_nightly.ps1 ' +
        '-Clone C:\QivNightly\QivPlayer -ImageManifest C:\QivNightly\image\IMAGE_MANIFEST.json')
    $trigger = New-ScheduledTaskTrigger -Daily -At 3am
    Register-ScheduledTask -TaskName 'QivPlayer nightly hardware gates' -Action $action -Trigger $trigger

Run it only while you are logged on: the gates open a window and use the GPU.
#>
