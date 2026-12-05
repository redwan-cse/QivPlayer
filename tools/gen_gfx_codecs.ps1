# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$ApigenPath = "J:\DevDrive\qiv-deps\stage\gfxstream\gfxstream_generic_apigen.exe"
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$ProtoDir = Join-Path $RepoRoot "common\gfx_proto"
$EncDir = Join-Path $RepoRoot "common\generated\gfx\enc"
$DecDir = Join-Path $RepoRoot "common\generated\gfx\dec"

if (-not (Test-Path $ApigenPath)) {
    throw "gfxstream_generic_apigen.exe not found at '$ApigenPath'. Run .\tools\setup_phase3_deps.ps1 -SkipAngle first."
}

New-Item -ItemType Directory -Force -Path $EncDir, $DecDir | Out-Null

$protocols = @("renderControl_qiv", "egl_qiv", "gles2_qiv")
foreach ($proto in $protocols) {
    Write-Host "[QivPlayer Codegen] Generating emugen encoder + decoder for '$proto'..." -ForegroundColor Cyan
    & $ApigenPath -B $proto -i $ProtoDir -E $EncDir -D $DecDir
    if ($LASTEXITCODE -ne 0) {
        throw "gfxstream_generic_apigen failed for '$proto' (exit code $LASTEXITCODE)."
    }
}

Write-Host "[QivPlayer Codegen] Generating emugen packet validator..." -ForegroundColor Cyan
$ValScript = Join-Path $RepoRoot "tools\gen_packet_validator.py"
python $ValScript
if ($LASTEXITCODE -ne 0) {
    throw "gen_packet_validator.py failed (exit code $LASTEXITCODE)."
}

Write-Host "[QivPlayer Codegen] Generated codecs cleanly into common/generated/gfx/{enc,dec}." -ForegroundColor Green
