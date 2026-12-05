# QivPlayer

A zero-bloat, paravirtualized Android-on-Windows emulator built in C++23 on top of the **Windows Hypervisor Platform (WHPX)**.

## Architecture Pillars

1. **Minimal WHPX MicroVM (`host/vmm/`)** — Direct 64-bit Linux Boot Protocol boot of a stripped x86_64 Linux 6.1 LTS kernel with in-hypervisor x2APIC emulation, Hyper-V TSC/APIC frequency enlightenments, lock-free SPSC shared-memory rings, `WHvCreateNotificationPort` zero-exit doorbells, `WHvCreateTrigger` async IRQs, and a 64 MB chunked `MEM_RESERVE` / `MEM_COMMIT` / `WHvUnmapGpaRange` + `MEM_DECOMMIT` slab memory manager.
2. **Paravirtualized Graphics Pipeline (`host/gfx/`, `guest/kernel/qiv_asg/`)** — 1:1 per-thread API forwarding modeled on Google `gfxstream` driving ANGLE Direct3D 11 and switchable native Vulkan (`VK_KHR_external_memory_win32` + `IDXGIKeyedMutex`) with zero-copy DXGI 1.3 flip-model composition and GPU compute ASTC/ETC2 → BC3/BC7 texture transcoding.
3. **Stripped GMS-Free AOSP 16 + Shmem ADB (`guest/android/`)** — Custom AOSP 16 (`android16-qpr2`) build inheriting `go_defaults_common.mk` with dynamic `ro.config.low_ram` profiles, LZ4 ZRAM, PSI `lmkd`, EROFS read-only partitions, and a loopback-only (`127.0.0.1:5555`) shared-memory `adbd` bridge.
4. **ARM64 Binary Translation & Low-Latency Gaming I/O** — Native integration with **Digitalis** (Apache-2.0 ARM64 Berberis fork + persistent relocatable translation cache), Win32 Raw Input keymapper feeding an in-kernel multi-touch driver (`qiv_touch`), and `IAudioClient3` WASAPI low-latency audio.

## Repository Layout

```text
QivPlayer/
├── common/          # Shared C11/C++23 ABI headers (SPSC ring, MMIO/doorbell regs, paravirt structs)
├── host/            # C++23 Win32 + D3D11 + ImGui shell, WHPX VMM, slab mgr, gfx, input, audio, ADB proxy
├── guest/
│   ├── kernel/      # Linux 6.1 LTS defconfig fragments, qiv_* drivers, WSL2 build scripts
│   ├── android/     # AOSP 16 device tree (device/qiv/qivplayer), HALs, adbd shmem transport, Digitalis
│   └── tests/       # BusyBox initramfs builder, shmem/ADB harness, standalone GLES guest test
├── tools/           # PowerShell (vcvars64 + clang-cl) & WSL2 build/verification helpers
├── docs/            # Architecture design spec & phased implementation plans (Phases 0–6)
└── third_party/     # Lightweight deps & patches (large external trees live out-of-tree)
```

## Documentation

- [Architecture & Engineering Design Specification](docs/design/2026-12-05-qivplayer-architecture-design.md)
- [Master Engineering Roadmap (Phases 0–6)](docs/plans/2026-12-05-roadmap-phases-0-to-6.md)
- [Phase 0 Implementation Plan: Host Shell & Build Lab](docs/plans/2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1 Implementation Plan: Headless WHPX Kernel Boot](docs/plans/2026-12-05-phase-1-headless-whpx-kernel-boot.md)

## Status

Currently executing **Phase 0: Host Shell & Build Lab**.

## License

QivPlayer is licensed under the **PolyForm Noncommercial License 1.0.0** — see [LICENSE](LICENSE). Personal, educational, and noncommercial use is permitted; commercial use requires a separate commercial license from the copyright holder.

> Required Notice: Copyright 2026 redwan-cse (https://github.com/redwan-cse/QivPlayer)

Guest Linux kernel drivers under `guest/kernel/drivers/qiv/` (when added in Phase 2+) are licensed `GPL-2.0-only` for Linux kernel compatibility, and shared C11 ABI headers under `common/include/qiv/abi/` are dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`.
