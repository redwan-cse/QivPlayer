# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$VkXmlPath = ""
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$OutDir = Join-Path $RepoRoot "common\generated\vk"

if ([string]::IsNullOrWhiteSpace($VkXmlPath)) {
    $candidates = @()
    if ($env:QIV_DEPS_DIR) {
        $candidates += (Join-Path $env:QIV_DEPS_DIR "gfxstream\third_party\vulkan_docs\xml\vk.xml")
    }
    $ParentDir = Split-Path -Parent $RepoRoot
    $candidates += (Join-Path $ParentDir "qiv-deps\gfxstream\third_party\vulkan_docs\xml\vk.xml")
    if ($env:VULKAN_SDK) {
        $candidates += (Join-Path $env:VULKAN_SDK "share\vulkan\registry\vk.xml")
    }
    foreach ($c in $candidates) {
        if (Test-Path $c) {
            $VkXmlPath = $c
            break
        }
    }
}

if ([string]::IsNullOrWhiteSpace($VkXmlPath) -or -not (Test-Path $VkXmlPath)) {
    throw "Khronos vk.xml not found. Stage gfxstream (.\tools\setup_phase3_deps.ps1) or pass -VkXmlPath."
}

$GenScript = Join-Path $RepoRoot "tools\gen_vk_codecs.py"
Write-Host "[QivPlayer VkCodegen] Generating Vulkan 1.3 wire opcodes + dispatch from '$VkXmlPath'..." -ForegroundColor Cyan
python $GenScript --vk-xml $VkXmlPath --out-dir $OutDir
if ($LASTEXITCODE -ne 0) {
    throw "gen_vk_codecs.py failed (exit code $LASTEXITCODE)."
}

Write-Host "[QivPlayer VkCodegen] Generated Vulkan codecs cleanly into common/generated/vk." -ForegroundColor Green
