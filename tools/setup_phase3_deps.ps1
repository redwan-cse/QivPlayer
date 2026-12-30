# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
[CmdletBinding()]
param(
    [string]$DepsRoot = "J:\DevDrive\qiv-deps",
    [switch]$SkipAngle,
    [switch]$SkipGfxstream,
    [switch]$SkipSync,
    [switch]$ForceRebuild
)

$ErrorActionPreference = "Stop"

function Find-InstalledWinSdkVersion {
    $incRoot = "C:\Program Files (x86)\Windows Kits\10\Include"
    if (-not (Test-Path $incRoot)) {
        return $null
    }
    $vers = Get-ChildItem -Path $incRoot -Directory |
        Where-Object { $_.Name -match '^\d+\.\d+\.\d+\.\d+$' } |
        Sort-Object { [version]$_.Name } -Descending
    if ($vers) {
        return $vers[0].Name
    }
    return $null
}

function Find-VsInstallPath {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $found = & $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
        if ($found) {
            return $found.Trim()
        }
    }
    $fallback = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
    if (Test-Path $fallback) {
        return $fallback
    }
    throw "Unable to locate Visual Studio 2022 Build Tools with VC x64 toolset."
}

function Invoke-VcvarsCommand {
    param(
        [string]$VsInstall,
        [string]$Command
    )
    $vcvars = Join-Path $VsInstall "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at '$vcvars'."
    }
    $full = "`"$vcvars`" >nul && $Command"
    & cmd.exe /d /s /c $full
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code ${LASTEXITCODE}: $Command"
    }
}

New-Item -ItemType Directory -Force -Path $DepsRoot | Out-Null
$vsInstall = Find-VsInstallPath
$stageDir = Join-Path $DepsRoot "stage"
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

# -----------------------------------------------------------------------------
# 1. google/gfxstream -> gfxstream_generic_apigen.exe (emugen)
# -----------------------------------------------------------------------------
if (-not $SkipGfxstream) {
    $gfxDir = Join-Path $DepsRoot "gfxstream"
    $gfxStageDir = Join-Path $stageDir "gfxstream"
    $apigenExe = Join-Path $gfxStageDir "gfxstream_generic_apigen.exe"
    New-Item -ItemType Directory -Force -Path $gfxStageDir | Out-Null

    if (-not (Test-Path (Join-Path $gfxDir ".git"))) {
        Write-Host "[QivPlayer Deps] Cloning google/gfxstream (shallow)..." -ForegroundColor Cyan
        & git clone --depth 1 https://github.com/google/gfxstream.git $gfxDir
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to clone google/gfxstream."
        }
    }

    if ($ForceRebuild -or -not (Test-Path $apigenExe)) {
        Write-Host "[QivPlayer Deps] Building gfxstream_generic_apigen.exe with clang-cl..." -ForegroundColor Cyan
        $apigenSrcDir = Join-Path $gfxDir "codegen\generic-apigen"
        $commonIncDir = Join-Path $gfxDir "common\base\include"
        $objDir = Join-Path $DepsRoot "build\gfxstream_apigen"
        New-Item -ItemType Directory -Force -Path $objDir | Out-Null

        $sources = @(
            "api_gen.cpp",
            "entry_point.cpp",
            "main.cpp",
            "parser.cpp",
            "str_utils.cpp",
            "type_factory.cpp"
        ) | ForEach-Object { "`"$(Join-Path $apigenSrcDir $_)`"" }

        $compileCmd = "clang-cl /nologo /O2 /EHsc /std:c++17 /D_CRT_SECURE_NO_WARNINGS /I`"$apigenSrcDir`" /I`"$commonIncDir`" /Fo`"$objDir\\`" $($sources -join ' ') /Fe:`"$apigenExe`""
        Invoke-VcvarsCommand -VsInstall $vsInstall -Command $compileCmd
    }

    if (-not (Test-Path $apigenExe)) {
        throw "Expected staged binary missing: $apigenExe"
    }
    Write-Host "[QivPlayer Deps] Staged emugen: $apigenExe" -ForegroundColor Green
}

# -----------------------------------------------------------------------------
# 2. depot_tools + standalone Windows ANGLE (D3D11 + Vulkan backends)
# -----------------------------------------------------------------------------
if (-not $SkipAngle) {
    $depotDir = Join-Path $DepsRoot "depot_tools"
    $angleDir = Join-Path $DepsRoot "angle"
    $angleStageBin = Join-Path $stageDir "angle\bin"
    $angleStageInc = Join-Path $stageDir "angle\include"
    $stagedEgl = Join-Path $angleStageBin "libEGL.dll"
    $stagedGles = Join-Path $angleStageBin "libGLESv2.dll"

    if (-not (Test-Path (Join-Path $depotDir ".git"))) {
        Write-Host "[QivPlayer Deps] Cloning Chromium depot_tools..." -ForegroundColor Cyan
        & git clone --depth 1 https://chromium.googlesource.com/chromium/tools/depot_tools.git $depotDir
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to clone depot_tools."
        }
    }

    $env:DEPOT_TOOLS_WIN_TOOLCHAIN = "0"
    $env:GYP_MSVS_OVERRIDE_PATH = $vsInstall
    $env:vs2022_install = $vsInstall
    if (-not ($env:PATH -split ';' | Where-Object { $_ -eq $depotDir })) {
        $env:PATH = "$depotDir;$env:PATH"
    }

    if (-not (Test-Path (Join-Path $depotDir "python3.bat"))) {
        Write-Host "[QivPlayer Deps] Running one-time depot_tools bootstrap..." -ForegroundColor Cyan
        $env:DEPOT_TOOLS_UPDATE = "1"
        & (Join-Path $depotDir "gclient.bat") --version
        if ($LASTEXITCODE -ne 0) {
            throw "depot_tools bootstrap failed."
        }
    }
    $env:DEPOT_TOOLS_UPDATE = "0"

    if (-not (Test-Path (Join-Path $angleDir ".git"))) {
        Write-Host "[QivPlayer Deps] Cloning standalone ANGLE..." -ForegroundColor Cyan
        & git clone --depth 1 https://chromium.googlesource.com/angle/angle $angleDir
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to clone ANGLE."
        }
    }

    if ($ForceRebuild -or -not ((Test-Path $stagedEgl) -and (Test-Path $stagedGles))) {
        Push-Location $angleDir
        try {
            $gclientFile = Join-Path $angleDir ".gclient"
            Write-Host "[QivPlayer Deps] Writing minimal standalone ANGLE .gclient (skipping test-only catapult/CTS/SwiftShader)..." -ForegroundColor Cyan
            $gclientContent = @"
solutions = [
  { "name"        : '.',
    "url"         : 'https://chromium.googlesource.com/angle/angle.git',
    "deps_file"   : 'DEPS',
    "managed"     : False,
    "custom_deps" : {
      "third_party/catapult": None,
      "third_party/VK-GL-CTS/src": None,
      "third_party/SwiftShader": None,
    },
    "custom_vars": {
      "checkout_angle_cl_deps": False,
      "checkout_angle_dawn_deps": False,
      "checkout_angle_mesa": False,
      "checkout_angle_internal": False,
      "checkout_angle_restricted_traces": False,
    },
  },
]
"@
            Set-Content -Path $gclientFile -Value $gclientContent -Encoding ASCII

            if (-not $SkipSync) {
                Write-Host "[QivPlayer Deps] Running gclient sync (--no-history --shallow)..." -ForegroundColor Cyan
                & gclient.bat sync --no-history --shallow --delete_unversioned_trees -j8
                if ($LASTEXITCODE -ne 0) {
                    throw "ANGLE gclient sync failed."
                }
            }

            # Align Chromium build scripts with locally installed Windows 11 SDK when
            # upstream Chromium HEAD targets a newer preview SDK (e.g. 10.0.28000.0).
            $installedSdk = Find-InstalledWinSdkVersion
            if ($installedSdk) {
                foreach ($relPy in @("build\vs_toolchain.py", "build\toolchain\win\setup_toolchain.py")) {
                    $pyPath = Join-Path $angleDir $relPy
                    if (Test-Path $pyPath) {
                        $pyText = Get-Content -Raw -Path $pyPath
                        if ($pyText -match "SDK_VERSION = '(\d+\.\d+\.\d+\.\d+)'") {
                            $wantedSdk = $Matches[1]
                            if (-not (Test-Path "C:\Program Files (x86)\Windows Kits\10\Include\$wantedSdk")) {
                                Write-Host "[QivPlayer Deps] Patching $relPy SDK_VERSION $wantedSdk -> $installedSdk" -ForegroundColor Yellow
                                $pyText = $pyText -replace "SDK_VERSION = '$wantedSdk'", "SDK_VERSION = '$installedSdk'"
                                Set-Content -Path $pyPath -Value $pyText -NoNewline -Encoding ASCII
                            }
                        }
                        if ($relPy -eq "build\vs_toolchain.py" -and -not (Test-Path "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\dbghelp.dll")) {
                            if ($pyText -match "\('dbghelp\.dll', False\)") {
                                Write-Host "[QivPlayer Deps] Marking optional dbghelp.dll in build\vs_toolchain.py (Debugging Tools not installed)" -ForegroundColor Yellow
                                $pyText = $pyText -replace "\('dbghelp\.dll', False\)", "('dbghelp.dll', True)"
                                Set-Content -Path $pyPath -Value $pyText -NoNewline -Encoding ASCII
                            }
                        }
                    }
                }
                if ([version]$installedSdk -lt [version]"10.0.28000.0") {
                    $winBuildGn = Join-Path $angleDir "build\config\win\BUILD.gn"
                    if (Test-Path $winBuildGn) {
                        $gnText = Get-Content -Raw -Path $winBuildGn
                        if ($gnText -match "NTDDI_VERSION=NTDDI_WIN11_BR") {
                            Write-Host "[QivPlayer Deps] Patching build\config\win\BUILD.gn NTDDI_WIN11_BR -> NTDDI_WIN11_GE for SDK $installedSdk" -ForegroundColor Yellow
                            $gnText = $gnText -replace "NTDDI_VERSION=NTDDI_WIN11_BR", "NTDDI_VERSION=NTDDI_WIN11_GE"
                            Set-Content -Path $winBuildGn -Value $gnText -NoNewline -Encoding ASCII
                        }
                    }
                }
            }

            # Phase 7B.6B: Enable Win32 external memory + keyed mutex extensions on ANGLE's
            # VkDevice so QivPlayer can perform zero-copy D3D11 <-> ANGLE Vulkan transfers
            # via EGL_ANGLE_device_vulkan + EGL_ANGLE_vulkan_image.
            $vkRendererCpp = Join-Path $angleDir "src\libANGLE\renderer\vulkan\vk_renderer.cpp"
            if (Test-Path $vkRendererCpp) {
                $vkText = Get-Content -Raw -Path $vkRendererCpp
                if (-not $vkText.Contains("QIV_ANGLE_WIN32_EXT_MEM_V1")) {
                    $needle = "    if (mFeatures.supportsExternalMemoryFuchsia.enabled)`r`n    {`r`n        mEnabledDeviceExtensions.push_back(VK_FUCHSIA_EXTERNAL_MEMORY_EXTENSION_NAME);`r`n    }"
                    $eol = "`r`n"
                    if (-not $vkText.Contains($needle)) {
                        $needle = $needle -replace "`r`n", "`n"
                        $eol = "`n"
                    }
                    if (-not $vkText.Contains($needle)) {
                        throw "Unable to locate external memory extension block in $vkRendererCpp for QIV_ANGLE_WIN32_EXT_MEM_V1."
                    }
                    $patchLines = @(
                        $needle,
                        "",
                        "    // QIV_ANGLE_WIN32_EXT_MEM_V1",
                        "#if defined(ANGLE_PLATFORM_WINDOWS)",
                        "    if (ExtensionFound(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, deviceExtensionNames))",
                        "    {",
                        "        mEnabledDeviceExtensions.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);",
                        "    }",
                        "    if (ExtensionFound(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME, deviceExtensionNames))",
                        "    {",
                        "        mEnabledDeviceExtensions.push_back(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME);",
                        "    }",
                        "#endif"
                    ) -join $eol
                    Write-Host "[QivPlayer Deps] Patching vk_renderer.cpp with QIV_ANGLE_WIN32_EXT_MEM_V1..." -ForegroundColor Yellow
                    $vkText = $vkText.Replace($needle, $patchLines)
                    Set-Content -Path $vkRendererCpp -Value $vkText -NoNewline -Encoding ASCII
                }
            }

            $outRel = Join-Path $angleDir "out\Release"
            New-Item -ItemType Directory -Force -Path $outRel | Out-Null
            $argsGn = @(
                'is_debug = false',
                'is_component_build = false',
                'target_cpu = "x64"',
                'angle_enable_d3d11 = true',
                'angle_enable_vulkan = true',
                'angle_use_custom_libvulkan = false',
                'angle_enable_cl = false',
                'angle_enable_gl = false',
                'angle_enable_null = false',
                'angle_build_all = false',
                'angle_build_tests = false',
                'angle_standalone = true',
                'symbol_level = 0'
            ) -join "`n"
            Set-Content -Path (Join-Path $outRel "args.gn") -Value $argsGn -Encoding ASCII

            Write-Host "[QivPlayer Deps] Generating ANGLE Ninja build (out/Release)..." -ForegroundColor Cyan
            & gn.bat gen out/Release
            if ($LASTEXITCODE -ne 0) {
                throw "ANGLE gn gen failed."
            }

            Write-Host "[QivPlayer Deps] Building standalone ANGLE (libEGL, libGLESv2)..." -ForegroundColor Cyan
            & autoninja.bat -C out/Release libEGL libGLESv2
            if ($LASTEXITCODE -ne 0) {
                throw "ANGLE ninja build failed."
            }

            New-Item -ItemType Directory -Force -Path $angleStageBin, $angleStageInc | Out-Null
            foreach ($dll in @("libEGL.dll", "libGLESv2.dll")) {
                $src = Join-Path $outRel $dll
                if (-not (Test-Path $src)) {
                    throw "Built ANGLE artifact missing: $src"
                }
                Copy-Item -Force $src (Join-Path $angleStageBin $dll)
            }
            $d3dComp = Join-Path $outRel "d3dcompiler_47.dll"
            if (Test-Path $d3dComp) {
                Copy-Item -Force $d3dComp (Join-Path $angleStageBin "d3dcompiler_47.dll")
            }

            foreach ($incSub in @("EGL", "GLES2", "GLES3", "KHR")) {
                $srcInc = Join-Path $angleDir "include\$incSub"
                if (Test-Path $srcInc) {
                    $dstInc = Join-Path $angleStageInc $incSub
                    New-Item -ItemType Directory -Force -Path $dstInc | Out-Null
                    Copy-Item -Force -Recurse "$srcInc\*" $dstInc
                }
            }
        } finally {
            Pop-Location
        }
    }

    if (-not ((Test-Path $stagedEgl) -and (Test-Path $stagedGles))) {
        throw "ANGLE staging incomplete under $angleStageBin"
    }
    Write-Host "[QivPlayer Deps] Staged ANGLE DLLs: $angleStageBin" -ForegroundColor Green
}

Write-Host "[QivPlayer Deps] Phase 3 external dependencies ready in $stageDir" -ForegroundColor Green
