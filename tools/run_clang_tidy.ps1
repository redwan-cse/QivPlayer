[CmdletBinding()]
param(
    [ValidateSet("clang-cl-debug", "clang-cl-relwithdebinfo", "clang-cl-release", "clang-cl-asan")]
    [string]$Preset = "clang-cl-debug",

    [int]$MaxJobs = 0
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $RepoRoot "build\$Preset"
$CompileDb = Join-Path $BuildDir "compile_commands.json"

if (-not (Test-Path $CompileDb)) {
    throw "Missing '$CompileDb'. Run .\tools\build.ps1 -Preset $Preset first."
}

function Find-ClangTidy {
    $cmd = Get-Command clang-tidy -ErrorAction SilentlyContinue
    if ($cmd) {
        return $cmd.Source
    }
    $candidates = @(
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin\clang-tidy.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\Llvm\x64\bin\clang-tidy.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\Llvm\x64\bin\clang-tidy.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-tidy.exe",
        "C:\Program Files\LLVM\bin\clang-tidy.exe"
    )
    foreach ($p in $candidates) {
        if (Test-Path $p) {
            return $p
        }
    }
    throw "Unable to locate clang-tidy.exe."
}

$clangTidy = Find-ClangTidy
if ($MaxJobs -le 0) {
    $MaxJobs = [Math]::Max(2, [Math]::Min(8, [Environment]::ProcessorCount))
}

$sourceDirs = @(
    (Join-Path $RepoRoot "host\app"),
    (Join-Path $RepoRoot "host\devices"),
    (Join-Path $RepoRoot "host\gfx"),
    (Join-Path $RepoRoot "host\input"),
    (Join-Path $RepoRoot "host\shell"),
    (Join-Path $RepoRoot "host\vmm")
) | Where-Object { Test-Path $_ }

$files = Get-ChildItem -Path $sourceDirs -Include *.cpp -Recurse |
    Sort-Object FullName |
    ForEach-Object { $_.FullName }

Write-Host "[QivPlayer] Running clang-tidy on $($files.Count) host C++ files (jobs=$MaxJobs, preset=$Preset)..." -ForegroundColor Cyan

# Run clang-tidy in parallel via background PowerShell jobs (works in PS 5.1 & PS 7+).
$activeJobs = @()
$failedFiles = @()

function Receive-CompletedJob {
    param([switch]$WaitAll)
    while ($true) {
        if ($script:activeJobs.Count -eq 0) {
            return
        }
        if ($WaitAll) {
            $finished = Wait-Job -Job $script:activeJobs -Any
        } else {
            $finished = $script:activeJobs | Where-Object { $_.State -ne 'Running' }
        }
        if (-not $finished) {
            return
        }
        foreach ($job in @($finished)) {
            $result = Receive-Job -Job $job
            Remove-Job -Job $job -Force
            $script:activeJobs = @($script:activeJobs | Where-Object { $_.Id -ne $job.Id })
            if ($result.ExitCode -ne 0) {
                $script:failedFiles += $result.File
                Write-Host "[clang-tidy FAIL] $($result.File)" -ForegroundColor Red
                if ($result.Output) {
                    Write-Host $result.Output
                }
            }
        }
        if (-not $WaitAll) {
            return
        }
    }
}

foreach ($file in $files) {
    while ($activeJobs.Count -ge $MaxJobs) {
        Wait-Job -Job $activeJobs -Any | Out-Null
        Receive-CompletedJob
    }
    $job = Start-Job -ScriptBlock {
        $exe = $using:clangTidy
        $dbDir = $using:BuildDir
        $filePath = $using:file
        $out = & $exe -p $dbDir --quiet --extra-arg=/EHsc $filePath 2>&1 | Out-String
        [PSCustomObject]@{
            File     = $filePath
            ExitCode = $LASTEXITCODE
            Output   = $out.Trim()
        }
    }
    $activeJobs += $job
}

Receive-CompletedJob -WaitAll

if ($failedFiles.Count -gt 0) {
    throw "clang-tidy failed on $($failedFiles.Count) file(s)."
}

Write-Host "[QivPlayer] clang-tidy PASSED ($($files.Count) files, 0 warnings)." -ForegroundColor Green
