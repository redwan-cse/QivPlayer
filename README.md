# QivPlayer

A zero-bloat, paravirtualized Android-on-Windows emulator built in **C++23** on top of the **Windows Hypervisor Platform (WHPX)** and **ANGLE Direct3D 11**, booting a stripped, GMS-free **Android 16 (AOSP 16 QPR2 / Baklava)** UI directly into a zero-copy DXGI flip-model window.

## Current Status

**Phases 0–4 Complete (`58/58` CTests passing, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, `0` CodeQL alerts).**  
Next milestone: **Phase 5 — Gaming Stack (Digitalis ARM64 + pcache, ASTC/ETC2 → BC3/BC7 transcoding, native Vulkan interop, Raw Input multi-touch & WASAPI audio).**

| Phase | Scope | Status | Verified Gate Results |
|---|---|---|---|
| **Phase 0** | Host Win32/D3D11/DXGI 1.3 + Dear ImGui Shell, DXGI↔Vulkan Interop Probe, WSL2 Linux 6.1 Build Lab | ✅ Completed | `<20 MiB` pre-D3D11 WS, 120 FPS flip-model, LUID-matched DXGI↔Vulkan keyed-mutex interop |
| **Phase 1** | Headless WHPX MicroVM (x2APIC, 64 MiB Slabs, ACPI MADT, 64-bit Linux Boot Protocol, COM1) | ✅ Completed | `<1.0 s` SMP Linux 6.1 boot, `<1.0%` idle CPU, `0` HLT exits, exact 64 MiB `PrivateUsage` commit/decommit |
| **Phase 2** | `qiv_bus` Shmem Bus (`WHvCreateNotificationPort` + `WHvCreateTrigger`), `qiv_blk` Async Storage, Loopback `qiv_adb` | ✅ Completed | EROFS + ext4 SHA-256 integrity, 100 MiB `adb push` (1 MiB frames), strictly `127.0.0.1:5555`, zero virtual NIC |
| **Phase 3** | `qiv_asg` 512 MiB Aperture, `emugen` Codegen, Host ANGLE D3D11 Backend & Zero-Copy DXGI Presentation | ✅ Completed | `≥120 FPS` spinning ES 3.0 triangle zero-copy (`cpu_readback_count == 0`), `SIGKILL` cleanup |
| **Phase 4** | Stripped AOSP 16 (`android16-qpr2-release`) UI, Full ES 3.0 + `EGLImage` / Gralloc5 / HWC3 V3, `adbd` Shmem, `qiv_balloon` | ✅ Completed | **`4.66 s`** first GPU frame (`0` CPU readbacks), **`~7.3 s`** live / **`11.71 s`** CI cold boot to Launcher (`0` HLT exits), **`0.624%`** idle CPU, **`502 MiB`** free RAM + **`11 MiB`** LZ4 ZRAM (`low` Go profile), **`127.0.0.1:5555`** `ro.adb.secure=1` `adb install`, **`-132 MiB`** host commit reclaim via `qiv_balloon`, **`30.5 ms`** clean teardown |
| **Phase 5** | Gaming Stack (Digitalis ARM64, ASTC/ETC2→BC3/BC7, Native Vulkan, Raw Input `qiv_touch`, WASAPI Audio, `qiv_net`) | 🔜 Planned | ARM64 3D APK with WASD + 360° mouse-look, persistent `berberis.pcache`, bounded VRAM |
| **Phase 6** | Dual-Target Scaling (≤8 GB Laptop vs ≥16 GB Desktop Profiles), Persistent Shader Cache & Telemetry Polish | 🔜 Planned | 2-hour 4 GB laptop & 1440p/4K 120 FPS desktop soak tests |

## Architecture Pillars

1. **Minimal WHPX MicroVM (`host/vmm/`, `host/devices/`)** — Direct 64-bit Linux Boot Protocol boot of a stripped monolithic `x86_64` Linux `6.1.193` LTS kernel (zero PCI/USB/BT/NFC/Wireless/DRM/Sound/KSM bloat) with in-hypervisor x2APIC emulation, Hyper-V TSC/APIC enlightenments, lock-free SPSC shared-memory rings, `WHvCreateNotificationPort` zero-exit doorbells, `WHvCreateTrigger` async IRQs, and a 64 MiB chunked `MEM_RESERVE` / `MEM_COMMIT` / `WHvUnmapGpaRange` + `MEM_DECOMMIT` slab allocator coordinated with the guest `qiv_balloon` driver.
2. **Zero-Copy Paravirtualized Graphics (`host/gfx/`, `common/gfx_proto/`, `guest/libs/qiv_gfx/`, `guest/kernel/drivers/qiv/qiv_asg.c`)** — 156-opcode `emugen` (`renderControl_qiv`, `egl_qiv`, `gles2_qiv`) ES 3.0 + `EGLImage` forwarding with an auto-generated wire packet validator (`tools/gen_packet_validator.py`) and shared overflow-safe ES 3.0 pixel bounds (`common/include/qiv/gfx/pixel_bounds.hpp`). Drives standalone Windows ANGLE Direct3D 11 (`EGL_D3D11_DEVICE_ANGLE`, `EGL_D3D_TEXTURE_ANGLE`, `EGL_ANGLE_image_d3d11_texture`) with kernel-authenticated `tgid` process handle groups, zero-leak `pending_adopt` Gralloc5 buffers, and zero-copy DXGI 1.3 flip-model composition (`cpu_readback_count == 0`).
3. **Stripped GMS-Free AOSP 16 + Loopback Shmem ADB (`guest/android/`)** — Pinned `android16-qpr2-release` (`BUILD_ID=BP4A.251205.006`, Baklava) device tree (`device/qiv/qivplayer/`) inheriting `go_defaults_common.mk`, EROFS LZ4 read-only `/system` & `/vendor`, LZ4 ZRAM (50% guest RAM), PSI `lmkd`, runtime `ro.config.low_ram` profile switch (`--android-profile low|desktop`), custom Gralloc5 `IAllocator`/`IMapper` v5, HWC3 V3 `composer3-service.qiv`, `libEGL_qiv.so`/`libGLESv2_qiv.so`, and a loopback-only (`127.0.0.1:5555`, `ro.adb.secure=1`) shared-memory `adbd` transport over `/dev/qiv_adb` with zero virtual NIC.
4. **ARM64 Binary Translation & Gaming I/O *(Phase 5)*** — Planned integration of **Digitalis** (`berberis` ARM64-to-x86_64 + persistent `berberis.pcache`), GPU compute ASTC/ETC2 → BC3/BC7 transcoding, switchable native Vulkan interop, Win32 Raw Input multi-touch keymapper (`qiv_touch`), WASAPI `IAudioClient3` audio, and driverless user-space networking (`qiv_net`).

## Repository Layout

```text
QivPlayer/
├── common/
│   ├── include/qiv/abi/     # Dual-licensed C11/C++23 ABI headers (qiv_ring, qiv_bus, qiv_blk, qiv_adb, qiv_asg, qiv_balloon)
│   ├── include/qiv/gfx/     # Wire packet validator wrapper, ring IOStream, overflow-safe ES 3.0 pixel_bounds.hpp
│   ├── gfx_proto/           # emugen protocol definitions (renderControl_qiv, egl_qiv, gles2_qiv)
│   └── generated/gfx/       # Auto-generated emugen codecs & qiv_packet_validator_gen.hpp
├── host/
│   ├── app/                 # qivplayer.exe CLI (--android-dir, --android-profile), headless runner, async BalloonHudWorker
│   ├── devices/             # QivBlkDevice, QivAdbBridge (127.0.0.1:5555), QivAsgDevice, QivBalloonDevice, DeviceSet
│   ├── gfx/                 # AngleBackend (D3D11 zero-copy ColorBuffer/EGLImage/Sync), RenderThread, DXGI↔Vulkan probe
│   ├── shell/               # Win32Window, D3D11SwapChain, D3D11Compositor, Dear ImGui HUD & telemetry
│   ├── vmm/                 # WHPX partition, vCPU manager, 64 MiB SlabAllocator, AsgAperture, ACPI/boot/UART/IOAPIC, QivBus
│   └── tests/               # Catch2 v3 unit, sanitizer, and live WHPX Phase 0–4 verification gates (58 tests)
├── guest/
│   ├── kernel/              # Stripped Linux 6.1 LTS fragment, built-in drivers/qiv/* (bus, blk, adb, asg, balloon), WSL2 builder
│   ├── libs/qiv_gfx/        # Guest /dev/qiv_asg client (per-thread & process-shared locks) and GLClientState
│   ├── android/             # Stripped AOSP 16 device/qiv/qivplayer/, Gralloc5/HWC3/EGL/GLESv2 HALs, adbd shmem patch
│   └── tests/               # BusyBox initramfs builder, guest qiv_adbd, gles_triangle, native ES 3.0 QivTestApk
├── tools/                   # PowerShell build/CI/codegen/AOSP-lab setup & WSL2 Linux/Docker AOSP sync & build scripts
├── docs/                    # Architecture design spec, master roadmap, and detailed Phase 0–4 plans
└── .github/workflows/       # Windows build/ASan/clang-tidy, Linux ASan/UBSan, ShellCheck, PSScriptAnalyzer, Gitleaks, CodeQL
```

> Large third-party trees (standalone ANGLE, `gfxstream_generic_apigen`, and the 440+ GB AOSP 16 checkout/build `out/`) are strictly isolated out-of-tree (`J:\DevDrive\qiv-deps\`, `D:\qiv-aosp\aosp16.vhdx`, `J:\qiv-aosp\aosp16-out.vhdx`) and never committed to this repository.

## Quick Start (Windows 11 + WHPX + WSL2)

### 1. Build Host & Run Full Verification Suite
```powershell
# Build host binaries (clang-cl 19.1.5 + Ninja + CMake 3.31, /W4 /WX)
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors

# Run full local CI (Linux hygiene/SPDX/ShellCheck/Clang ASan+UBSan, Windows relwithdebinfo + ASan, clang-tidy, 58 CTests)
.\tools\ci-check.ps1
```

### 2. Build Stripped Linux 6.1 LTS Kernel & BusyBox Initramfs
```powershell
.\tools\wsl-kernel.ps1
```

### 3. Build Stripped AOSP 16 (`android16-qpr2-release`) Out-of-Tree
```powershell
# Prepare external ext4 VHDX volumes, WSL2 limits, and Ubuntu 24.04 AOSP Docker image
.\tools\setup_phase4_aosp_env.ps1 -OutVhdPath "J:\qiv-aosp\aosp16-out.vhdx"

# Sync pinned AOSP 16 QPR2 tree and build stripped qivplayer_x86_64 images + QivTestApk
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/sync_aosp16.sh && bash tools/build_aosp16.sh -j 12"
```

### 4. Launch Live Windowed AOSP 16 & Connect via Loopback ADB
```powershell
# Launch stripped AOSP 16 UI (low = 2 vCPU / 1 GB Go profile; desktop = 4 vCPU / 2 GB profile)
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe `
    --android-dir "J:\DevDrive\qiv-deps\stage\aosp16" `
    --android-profile low

# In another terminal (strictly 127.0.0.1:5555, ro.adb.secure=1, zero virtual NIC)
adb connect 127.0.0.1:5555
adb -s 127.0.0.1:5555 shell getprop sys.boot_completed
adb -s 127.0.0.1:5555 install -r "J:\DevDrive\qiv-deps\stage\aosp16\qiv_test_apk.apk"
```

## Documentation

- [Architecture & Engineering Design Specification](docs/design/2026-12-05-qivplayer-architecture-design.md)
- [Master Engineering Roadmap (Phases 0–6)](docs/plans/2026-12-05-roadmap-phases-0-to-6.md)
- [Phase 0 Plan: Host Shell & Build Lab](docs/plans/2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1 Plan: Headless WHPX Kernel Boot](docs/plans/2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- [Phase 2 Plan: Paravirtualized Shmem Bus, Storage & ADB](docs/plans/2026-12-05-phase-2-shmem-bus-storage-and-adb.md)
- [Phase 3 Plan: Spinning ANGLE Triangle](docs/plans/2026-12-05-phase-3-spinning-angle-triangle.md)
- [Phase 4 Plan: Stripped AOSP 16 UI & Developer MVP](docs/plans/2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)

## License

QivPlayer is licensed under the **PolyForm Noncommercial License 1.0.0** — see [LICENSE](LICENSE). Personal, educational, and noncommercial use is permitted; commercial use requires a separate commercial license from the copyright holder.

> Required Notice: Copyright 2026 redwan-cse (https://github.com/redwan-cse/QivPlayer)

Guest Linux kernel drivers under `guest/kernel/drivers/qiv/` are licensed `GPL-2.0-only` for Linux kernel compatibility, and shared C11 ABI headers under `common/include/qiv/abi/` are dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`.
