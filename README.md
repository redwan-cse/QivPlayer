# QivPlayer

A zero-bloat, paravirtualized Android-on-Windows emulator built in **C++23** on top of the **Windows Hypervisor Platform (WHPX)**, **ANGLE Direct3D 11**, and **Native Vulkan 1.3**, booting a stripped, GMS-free **Android 16 (AOSP 16 QPR2 / Baklava)** UI with **Digitalis ARM64 binary translation** directly into a zero-copy DXGI flip-model window.

## Current Status

**Phases 0–5 Complete (`79/79` CTests passing, `65/65` strict `[phase5]` hardware gate assertions passing, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings across 35 files, `0` CodeQL alerts).**  
Next milestone: **Phase 6 — Dual-Target Scaling (≤8 GB Laptop vs ≥16 GB Desktop Profiles), Persistent Shader Cache, Full BISE ASTC Expansion, SELinux Enforcing Audit & Visual Keymap UI.**

| Phase | Scope | Status | Verified Gate Results |
|---|---|---|---|
| **Phase 0** | Host Win32/D3D11/DXGI 1.3 + Dear ImGui Shell, DXGI↔Vulkan Interop Probe, WSL2 Linux 6.1 Build Lab | ✅ Completed | `<20 MiB` pre-D3D11 WS, 120 FPS flip-model, LUID-matched DXGI↔Vulkan keyed-mutex interop |
| **Phase 1** | Headless WHPX MicroVM (x2APIC, 64 MiB Slabs, ACPI MADT, 64-bit Linux Boot Protocol, COM1) | ✅ Completed | `<1.0 s` SMP Linux 6.1 boot, `<1.0%` idle CPU, `0` HLT exits, exact 64 MiB `PrivateUsage` commit/decommit |
| **Phase 2** | `qiv_bus` Shmem Bus (`WHvCreateNotificationPort` + `WHvCreateTrigger`), `qiv_blk` Async Storage, Loopback `qiv_adb` | ✅ Completed | EROFS + ext4 SHA-256 integrity, 100 MiB `adb push` (1 MiB frames), strictly `127.0.0.1:5555`, zero virtual NIC |
| **Phase 3** | `qiv_asg` 512 MiB Aperture, `emugen` Codegen, Host ANGLE D3D11 Backend & Zero-Copy DXGI Presentation | ✅ Completed | `≥120 FPS` spinning ES 3.0 triangle zero-copy (`cpu_readback_count == 0`), `SIGKILL` cleanup |
| **Phase 4** | Stripped AOSP 16 (`android16-qpr2-release`) UI, Full ES 3.0 + `EGLImage` / Gralloc5 / HWC3 V3, `adbd` Shmem, `qiv_balloon` | ✅ Completed | **`4.66 s`** first GPU frame (`0` CPU readbacks), **`~7.3 s`** live / **`11.71 s`** CI cold boot to Launcher (`0` HLT exits), **`0.624%`** idle CPU, **`127.0.0.1:5555`** `ro.adb.secure=1` `adb install`, **`-132 MiB`** host commit reclaim via `qiv_balloon` |
| **Phase 5** | Gaming Stack (Digitalis ARM64 + `berberis.pcache`, ASTC/ETC2→BC1/BC3/BC7, Native Vulkan 1.3 ICD, Raw Input `qiv_touch` + Navigation Toolbar, WASAPI Audio, `qiv_net` NAT) | ✅ Completed | **Digitalis ARM64** (`ro.product.cpu.abilist=x86_64,arm64-v8a`, Zygote `Threads: 1`), `QivArm64GameApk` (`arm64-v8a`-only, `11,300` JIT blocks `interp=0`, NEON `vqtbl1q_u8` `sum=120`), **`QIV_PCACHE_HIT`** + corrupt-cache recovery, **ASTC/ETC2→BC3/BC7** (44.5–51.1 dB PSNR, 79% VRAM saved, 0 RGBA8 expansion), **`vulkan.qiv.so`** Vulkan 1.3 ICD (`QIV_VK_TEST_ICD_OK`), live WASD + 360° touch + 48 kHz WASAPI audio + `eth0` Android `EthernetService` DHCP/NAT (`VALIDATED` live internet + SSRF filter), crash-free Quickstep Recents, **`-128 MiB`** balloon reclaim, **`0.026%`** idle CPU, **`19.6 ms`** clean stop, **`0`** leaked Vulkan handles, plus verified `--gfx-backend angle` fallback |
| **Phase 6** | Dual-Target Scaling (≤8 GB Laptop vs ≥16 GB Desktop Profiles), Persistent Shader Cache & Telemetry Polish | 🔜 Planned | 2-hour 4 GB laptop & 1440p/4K 120 FPS desktop soak tests |

## Architecture Pillars

1. **Minimal WHPX MicroVM (`host/vmm/`, `host/devices/`)** — Direct 64-bit Linux Boot Protocol boot of a stripped monolithic `x86_64` Linux `6.1.193` LTS kernel (zero PCI/USB/BT/NFC/Wireless/DRM/ALSA/KSM bloat) with in-hypervisor x2APIC emulation, Hyper-V TSC/APIC enlightenments, lock-free SPSC shared-memory rings, `WHvCreateNotificationPort` zero-exit doorbells, `WHvCreateTrigger` async IRQs, and a 64 MiB chunked `MEM_RESERVE` / `MEM_COMMIT` / `WHvUnmapGpaRange` + `MEM_DECOMMIT` slab allocator coordinated with the guest `qiv_balloon` driver.
2. **Zero-Copy Graphics, Native Vulkan 1.3 & GPU Texture Transcoding (`host/gfx/`, `common/gfx_proto/`, `common/generated/vk/`, `guest/android/hardware/qiv/vulkan/`)** — 156-opcode `emugen` ES 3.0 + `EGLImage` forwarding plus a 233-opcode Khronos `vk.xml`-generated Vulkan wire layer (`tools/gen_vk_codecs.py`). Supports both universal **ANGLE Direct3D 11** (`--gfx-backend angle`) and **Native Vulkan 1.3** (`--gfx-backend vulkan|auto`, dynamically loading `vulkan-1.dll`, `VulkanSyncThread` monotonic atomic serials with zero `vkQueueWaitIdle`, `VK_IMAGE_LAYOUT_GENERAL` DXGI↔Vulkan zero-copy, and guest `/vendor/lib64/hw/vulkan.qiv.so`). Host D3D11 `cs_5_0` compute shaders (`TextureTranscoder`) transcode mobile **ETC2/EAC/ASTC** directly into desktop **BC1/BC3/BC7** (79% VRAM savings, zero RGBA8 VRAM expansion, `cpu_readback_count == 0`).
3. **Stripped GMS-Free AOSP 16 + Digitalis ARM64 + Loopback Shmem ADB (`guest/android/`)** — Pinned `android16-qpr2-release` (`BUILD_ID=BP4A.251205.006`, Baklava) inheriting `go_defaults_common.mk` and **Digitalis** (`libberberis_arm64.so`, 57 guest ARM64 NDK proxy libraries, `binfmt_misc`, single-threaded Zygote `Threads: 1`) with per-UID FNV-1a checksummed persistent OpenBook `berberis.pcache` (`QIV_PCACHE_HIT` + atomic corrupt-cache recovery), EROFS LZ4 `/system` & `/vendor`, LZ4 ZRAM (50% guest RAM), PSI `lmkd`, custom Gralloc5/HWC3 V3/EGL/GLESv2/Vulkan 1.3 HALs, and loopback-only (`127.0.0.1:5555`, `ro.adb.secure=1`) shared-memory `adbd` over `/dev/qiv_adb`.
4. **Low-Latency Gaming I/O & Android Navigation Toolbar (`host/input/`, `host/devices/qiv_{touch,audio,net}.*`, `host/shell/imgui_overlay.*`)** — Win32 Raw Input (`GetRawInputBuffer`) driving a 2-state `UI_CURSOR_FREE` / `AIM_LOCKED` (`F1`) multi-touch keymapper (10 MT Type B slots: Slot 0 WASD thumbstick, Slot 1 infinite 360° camera with atomic edge lift/re-touch, Slots 2–9 JSON `--keymap` bindings) plus a collapsible MuMuPlayer-style right-edge Android Navigation Toolbar (`Home`, `Back`, `Apps`, `Vol+`, `Vol-`, `Wake`, `Aim`, `HUD`). Pairs with lock-free `/dev/qiv_audio` → WASAPI `IAudioClient3` (`Pro Audio` MMCSS + `AUTOCONVERTPCM` + headless silent fallback) and driverless user-space `qiv_net` (`eth0` provisioned via Android `EthernetService` + RFC 2131 DHCP `10.0.2.15/24`, ARP/DNS-UDP+TCP/TCP/UDP NAT with strict SSRF blocklist for `127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`, gateway/DNS).

## Repository Layout

```text
QivPlayer/
├── common/
│   ├── include/qiv/abi/     # Dual-licensed C11/C++23 ABI headers (ring, bus, blk, adb, asg, balloon, touch, audio, net)
│   ├── include/qiv/gfx/     # Wire packet validator wrapper, ring IOStream, overflow-safe ES 3.0 pixel_bounds.hpp
│   ├── gfx_proto/           # emugen protocol definitions (renderControl_qiv, egl_qiv, gles2_qiv)
│   └── generated/           # Auto-generated emugen GLES codecs (gfx/) and Khronos vk.xml codecs (vk/)
├── host/
│   ├── app/                 # qivplayer.exe CLI (--android-dir, --android-profile, --gfx-backend, --keymap), headless runner
│   ├── devices/             # QivBlk, QivAdb (127.0.0.1:5555), QivAsg, QivBalloon, QivTouch, QivAudio (WASAPI), QivNet (NAT)
│   ├── gfx/                 # AngleBackend, VulkanBackend, VulkanSyncThread, TextureTranscoder (cs_5_0), RenderThread, InteropProbe
│   ├── input/               # RawInputBridge (Win32 Raw Input), 2-state InputMapper, JSON KeymapProfile
│   ├── shell/               # Win32Window, D3D11SwapChain, D3D11Compositor, Dear ImGui HUD & Android Navigation Toolbar
│   ├── vmm/                 # WHPX partition, vCPU manager, 64 MiB SlabAllocator, AsgAperture, ACPI/boot/UART/IOAPIC, QivBus
│   └── tests/               # Catch2 v3 unit, sanitizer, and live WHPX Phase 0–5 verification gates (79 CTests)
├── guest/
│   ├── kernel/              # Stripped Linux 6.1 LTS fragment, built-in drivers/qiv/* (bus, blk, adb, asg, balloon, touch, audio, net)
│   ├── libs/qiv_gfx/        # Guest /dev/qiv_asg client (per-thread & process-shared locks) and GLClientState
│   ├── android/             # Stripped AOSP 16 device/qiv/qivplayer/, Gralloc5/HWC3/EGL/GLESv2/Audio/Vulkan 1.3 HALs, adbd & Digitalis pcache patches
│   └── tests/               # BusyBox initramfs, guest qiv_adbd, gles_triangle, QivTestApk, QivVkTestApk, arm64-v8a QivArm64GameApk
├── tools/                   # PowerShell build/CI/codegen/NVMe AOSP setup & WSL2 Linux/Docker AOSP/Digitalis sync & build scripts
├── docs/                    # Architecture design spec, master roadmap, and detailed Phase 0–5 plans
└── .github/workflows/       # Windows build/ASan/clang-tidy, Linux ASan/UBSan, ShellCheck, PSScriptAnalyzer, Gitleaks, CodeQL
```

## External Contributors & Out-of-Tree Dependencies (`qiv-deps`)

You do **not** need `qiv-deps`, a Vulkan SDK, ANGLE, or an AOSP checkout to clone, build, and contribute to QivPlayer:

- **Zero-dependency clone & test (works out of the box on Windows 11 + VS 2022 Clang-CL + Ninja):**
  ```powershell
  .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
  .\tools\test.ps1 -Preset clang-cl-relwithdebinfo -Filter "~[hw]"
  ```
  Host builds load `libEGL.dll` / `libGLESv2.dll` (ANGLE) and `vulkan-1.dll` dynamically at runtime, CMake fetches Catch2 + Dear ImGui automatically, and hardware/image tests (`[hw]`) gracefully `SKIP` when optional staged artifacts are absent.
- **Why large third-party trees live outside the repo (`..\qiv-deps\` or `$env:QIV_DEPS_DIR`):**
  Unmodified upstream builds — standalone ANGLE DLLs, `gfxstream` `emugen` / Khronos `vk.xml`, Digitalis (`frameworks/libs/binary_translation`), and the 440+ GB AOSP 16 checkout/build `out/` — are intentionally kept in a sibling directory (`..\qiv-deps\`, configurable via `QIV_DEPS_DIR`) and external NVMe ext4 VHDX volumes (`J:\qiv-aosp\aosp16.vhdx` + `aosp16-out.vhdx`). This keeps the Git repository fast to clone, avoids committing hundreds of megabytes of upstream code, and preserves clean PolyForm / GPL-2.0 / Apache-2.0 license boundaries. All QivPlayer patches (`guest/android/patches/adbd/` and `guest/android/patches/digitalis/`) live inside this repo and are applied idempotently by the setup scripts below.

## Quick Start (Windows 11 + WHPX + WSL2)

### 1. Build Host & Run Full Local CI Suite
```powershell
# Build host binaries (clang-cl 19.1.5 + Ninja + CMake 3.31, /W4 /WX)
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors

# Run full local CI (Linux hygiene/SPDX/ShellCheck/Clang ASan+UBSan, Windows relwithdebinfo + ASan, clang-tidy, 79 CTests)
.\tools\ci-check.ps1
```

### 2. Optional: Bootstrap Out-of-Tree ANGLE & `gfxstream` (`..\qiv-deps\`)
```powershell
# Downloads & builds unmodified upstream ANGLE (libEGL.dll/libGLESv2.dll) and gfxstream apigen into ..\qiv-deps\ (or $env:QIV_DEPS_DIR)
.\tools\setup_phase3_deps.ps1
```

### 3. Build Stripped Linux 6.1 LTS Kernel & BusyBox Initramfs
```powershell
.\tools\wsl-kernel.ps1
```

### 4. Build Stripped AOSP 16 + Digitalis ARM64 Out-of-Tree (NVMe SSD Recommended)
```powershell
# Provision & mount NVMe ext4 VHDX volumes (default J:\qiv-aosp\aosp16.vhdx + aosp16-out.vhdx) and Ubuntu 24.04 Docker image
.\tools\setup_phase4_aosp_env.ps1

# Sync pinned AOSP 16 QPR2 + pinned Digitalis ARM64 native bridge and build images + test APKs
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/sync_aosp16.sh && bash tools/sync_digitalis.sh && bash tools/build_aosp16.sh -j 12"
```

### 5. Launch Live Windowed AOSP 16 & Gaming Controls
```powershell
# Launch stripped AOSP 16 + Digitalis ARM64 UI
#   --android-profile low|desktop   (low = 2 vCPU / 1 GB Go; desktop = 4 vCPU / 2 GB)
#   --gfx-backend auto|angle|vulkan (auto prefers Native Vulkan 1.3 when DXGI interop passes, falls back to ANGLE D3D11)
#   --keymap <path.json>            (optional custom FPS/MOBA keymap profile)
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe `
    --android-dir "..\qiv-deps\stage\aosp16" `
    --android-profile desktop `
    --gfx-backend auto

# Controls inside the QivPlayer window:
#   - Right-edge Android Navigation Toolbar: Home, Back, Apps (Recents), Vol+, Vol-, Wake, Aim, HUD, Collapse
#   - F1: Toggle UI_CURSOR_FREE (mouse click/drag/scroll) <-> AIM_LOCKED (WASD thumbstick + 360° Raw Input camera)
#   - F2: Toggle Host Telemetry HUD (FPS, p99, active GPU backend, ASTC/ETC2 VRAM saved, Balloon slab reclaim)

# In another terminal (strictly 127.0.0.1:5555, ro.adb.secure=1)
adb connect 127.0.0.1:5555
adb -s 127.0.0.1:5555 install -r "..\qiv-deps\stage\aosp16\qiv_arm64_game_apk.apk"
adb -s 127.0.0.1:5555 shell am start -n com.qivplayer.arm64game/android.app.NativeActivity
```

## Documentation

- [Architecture & Engineering Design Specification](docs/design/2026-12-05-qivplayer-architecture-design.md)
- [Master Engineering Roadmap (Phases 0–6)](docs/plans/2026-12-05-roadmap-phases-0-to-6.md)
- [Phase 0 Plan: Host Shell & Build Lab](docs/plans/2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1 Plan: Headless WHPX Kernel Boot](docs/plans/2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- [Phase 2 Plan: Paravirtualized Shmem Bus, Storage & ADB](docs/plans/2026-12-05-phase-2-shmem-bus-storage-and-adb.md)
- [Phase 3 Plan: Spinning ANGLE Triangle](docs/plans/2026-12-05-phase-3-spinning-angle-triangle.md)
- [Phase 4 Plan: Stripped AOSP 16 UI & Developer MVP](docs/plans/2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)
- [Phase 5 Plan: Gaming Stack — Input, Audio, Net Proxy, BC Transcoding, Vulkan & Digitalis ARM64](docs/plans/2026-12-06-phase-5-gaming-stack.md)

## License

QivPlayer is licensed under the **PolyForm Noncommercial License 1.0.0** — see [LICENSE](LICENSE). Personal, educational, and noncommercial use is permitted; commercial use requires a separate commercial license from the copyright holder.

> Required Notice: Copyright 2026 redwan-cse (https://github.com/redwan-cse/QivPlayer)

Guest Linux kernel drivers under `guest/kernel/drivers/qiv/` are licensed `GPL-2.0-only` for Linux kernel compatibility, and shared C11 ABI headers under `common/include/qiv/abi/` are dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`.
