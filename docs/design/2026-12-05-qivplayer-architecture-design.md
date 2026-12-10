# QivPlayer Architecture & Engineering Design Specification

**Date:** 2026-12-05  
**Project:** QivPlayer (`https://github.com/redwan-cse/QivPlayer`)  
**Status:** Implemented & Verified (Phases 0–6H Complete — Pre-Release / Beta; see [BETA_STATUS_AND_BACKLOG.md](../BETA_STATUS_AND_BACKLOG.md))

---

## 1. Intent & Vision

**QivPlayer** is a zero-bloat, AOW-style (Android-on-Windows) paravirtualized Android emulator built in C++20 on top of the **Windows Hypervisor Platform (WHPX)**.

- **Who it serves:** Windows developers and gamers who want native-feeling Android app execution without the 7–8 GB RAM overhead, legacy QEMU hardware emulation, or ad-laden launchers of conventional emulators.
- **Dual-target scaling envelope:**
  - **Low-end profile (4–8 GB RAM, 2-core Intel HD/UHD laptops):** 540p/720p @ 60 Hz, active 3D gaming modeled at **≤3,560 MB** total system RAM (~536 MB physical headroom on 4 GB Windows), dynamic 64 MB slab commit shrinking back to baseline on game exit, **<1.0%** idle host CPU.
  - **High-end profile (16 GB+ RAM, discrete Vulkan GPUs):** 1440p/4K @ 120 Hz, flat **8.33 ms** frame pacing via DXGI 1.3 flip-model swapchain (`SetMaximumFrameLatency(1)`), pinned SLAT slabs (`WHvAdviseGpaRangeCodePin`), switchable native Vulkan backend with zero-copy D3D11 interop.

---

## 2. Goals, Non-Goals, and Anti-Goals

### Goals
- Boot a stripped **x86_64 Linux 6.1 LTS** guest kernel directly via the 64-bit Linux Boot Protocol in **<1 second** (headless) and full stripped Android launcher targeting **<10 seconds**.
- Maintain **<1.0%** idle host CPU via in-hypervisor `x2APIC` `HLT` waiting, `WHvCreateNotificationPort` zero-exit doorbells, and `WHvCreateTrigger` asynchronous interrupt delivery.
- Achieve zero-copy host presentation across **ANGLE D3D11** (universal Intel HD/UHD fallback) and **switchable native Vulkan** (`VK_KHR_external_memory_win32` + `IDXGIKeyedMutex`), eliminating up to **7.96 GB/s** of 4K@120Hz CPU readback/upload copies.
- Prevent mobile compressed texture VRAM blowups (4×–16× RGBA8 expansion) via GPU compute transcoding (**ASTC/ETC2 → BC1/BC3/BC7**).
- Support **arm64-v8a** games and apps on an x86_64 guest using **Digitalis** (Apache-2.0 ARM64 Berberis fork + OpenBook persistent relocatable translation cache).
- Deliver **~14.33 ms** modeled 120 Hz input-to-photon latency (~1.83 ms controllable transport overhead) via Win32 Raw Input + an in-kernel multi-touch driver (`qiv_touch`) and low-latency **WASAPI `IAudioClient3`** audio.
- Provide frictionless developer tooling (`adb connect 127.0.0.1:5555`, `adb shell`, `adb install`, `adb logcat`) over shared memory with **zero virtual NIC** required for ADB.

### Non-Goals
- **Legacy PC hardware emulation:** No BIOS/UEFI, no PCI bus enumeration, no VirtIO-GPU/VirGL, no legacy PS/2/IDE/UHCI/AC97 chipsets.
- **32-bit ARM32 (`armeabi-v7a`) binary translation** in v1 (Digitalis is 64-bit ARM64 only; Dynarmic A32 is out of scope unless added later).
- **Bundled Google Play Services (GMS Core)** in the base image (optional user-installed MicroG/store profiles only on ≥8 GB hosts).
- **Anti-cheat or Play Integrity evasion:** QivPlayer is built transparently for developers, single-player/indie titles, and emulator-permissive games — never an anti-cheat bypass arms race.

### Anti-Goals (Failure Modes Even If Technically Working)
- Using `VirtualAlloc(..., MEM_RESET)` or `DiscardVirtualMemory` as a substitute for true commit release (`WHvUnmapGpaRange` + `VirtualFree(..., MEM_DECOMMIT)`) on 4 GB laptops.
- Hand-writing OpenGL ES or Vulkan wire encoders instead of using `gfxstream`'s `emugen` and Khronos XML generators.
- Binding the host ADB TCP listener to `0.0.0.0:5555` instead of strictly `127.0.0.1:5555` with `ro.adb.secure=1`.
- Spawning background JIT or worker threads during Zygote's `LoadNativeBridge` (must defer until `DidForkFromZygote(kInitialize)`).
- Polling shared-memory rings in spin-loops on idle host threads or using cross-thread `CommandQueue::waitIdle` / `VK_IMAGE_LAYOUT_UNDEFINED` in Vulkan↔D3D11 interop.

---

## 3. Architectural Approaches & Locked Decisions

| Decision Area | Alternatives Considered | Chosen Approach & Rationale |
|---|---|---|
| **Naming & Identifiers** | `aow-*` (overlaps commercial AOW branding) vs. distinct project identity | **QivPlayer** (`redwan-cse/QivPlayer`, public). Host executable `qivplayer.exe`, C++20 root namespace `qiv`, kernel/HAL/device prefix `qiv_` (`qiv_bus`, `qiv_asg`, `qiv_blk`, `qiv_adb`, `qiv_touch`, `qiv_audio`, `qiv_balloon`, `vulkan.qiv.so`, `device/qiv/qivplayer`). |
| **Windows Host Compiler** | MSVC `cl 14.44` primary vs. `clang-cl 19.1.5` primary | **`clang-cl 19.1.5` + Ninja (C++23)** (via VS 2022 Build Tools `vcvars64.bat` and CMake Presets). Matches `gfxstream`'s Windows `-T ClangCL` requirement, enables standard `std::expected`, and preserves C11 compatibility in shared ABI headers. |
| **Phase 0 ANGLE Strategy** | Build standalone ANGLE via `depot_tools` in Phase 0 vs. defer to Phase 3 | **Defer `depot_tools`/ANGLE build to Phase 3.** Phase 0 delivers the Win32 + D3D11 + DXGI 1.3 flip-model + Dear ImGui host shell, a DXGI↔Vulkan LUID & `VK_KHR_external_memory_win32` interop probe (using the installed Vulkan SDK), and the WSL2 stripped Linux 6.1 LTS `vmlinux` + BusyBox initramfs build pipeline. |
| **AOSP Version Baseline** | AOSP 12L/13 (tightest RAM floor, heavy Digitalis backport) vs. AOSP 16 `android16-qpr2` (native Digitalis) | **Stripped GMS-free AOSP 16 (`android16-qpr2`).** Eliminates multi-month `NativeBridgeCallbacks` / Bionic / NDK backporting for Digitalis ARM64 + OpenBook patches. Pair with `go_defaults_common.mk`, dynamic `ro.config.low_ram`, LZ4 ZRAM (~50% guest RAM), EROFS read-only `/system`+`/vendor`, and PSI `lmkd` to keep idle guest RAM as lean as possible (accepting ~700–850 MB stripped idle if AOSP 16 overhead exceeds the 650 MB AOSP 12L model, while preserving the 4 GB laptop envelope via 64 MB slab decommit). |
| **Guest Linux Kernel** | Linux 5.15 vs. Linux 6.1 LTS vs. Linux 6.6 | **Linux 6.1 LTS (`x86_64`)** monolithic stripped kernel (`CONFIG_PSI=y`, `CONFIG_ZRAM=y`, `CONFIG_ZRAM_DEF_COMP_LZ4=y`, `CONFIG_ANDROID_BINDER_IPC=y`, `CONFIG_BINFMT_MISC=y`, `CONFIG_EROFS_FS=y`, `CONFIG_INPUT_EVDEV=y`, `CONFIG_KSM=n`). Supported by AOSP 16 GKI requirements and battle-tested for direct WHPX boot. |
| **Binary Translation** | Box64 (impossible: x86_64→ARM64 only) vs. proprietary `libndk_translation`/`libhoudini` vs. Digitalis | **Digitalis** (`DigitalisX64/platform_frameworks_libs_binary_translation`, Apache-2.0) + OpenBook patches (`berberis.pcache` relocatable cache, word-aligned `ClearExecutable`, TBL/TBX lowering, ANAL-200 MRS/FP fixes). |
| **Paravirt Device Discovery (PCI-less)** | Emulate PCI host bridge + ECAM vs. fixed-GPA `qiv_bus` descriptor table + ACPI MADT | **Fixed-GPA `qiv_bus` MMIO discovery page (`0xFE000000`) + minimal ACPI RSDP/XSDT/MADT** (for SMP APIC IDs) + dedicated WHPX `WHvCreateTrigger` (`WHvTriggerTypeInterrupt`) direct x2APIC vectors (`0x40..0x4F`). Keeps VMM & guest drivers tiny (~250 LOC each) with zero PCI complexity. |
| **Docs & Planning Tracking** | Commit `plan/` exports vs. track clean markdown in `docs/` | **`plan/` gitignored completely**; all living architecture specs and phased implementation plans live in `docs/design/` and `docs/plans/`. |

---

## 4. Platform & Environment Constraints

Verified on the target development workstation:
- **Host OS & CPU:** Windows 11 Pro 26H2 (Build 26300), Intel Core i9-10900K (10C/20T), 64 GB RAM.
- **Host GPU:** NVIDIA RTX 3060 12 GB — Vulkan `1.4.357`, `deviceLUIDValid=true`, `VK_KHR_external_memory_win32`, `VK_KHR_external_semaphore_win32`, `VK_KHR_external_fence_win32`.
- **WHPX:** Unprivileged smoke test verified (`WHvCreatePartition`, `X2Apic`, `WHvAdviseGpaRange`, `WHvCreateTrigger`, `WHvCreateNotificationPort`).
- **Windows Toolchain:** VS 2022 Build Tools `17.14` (`vcvars64.bat`, `clang-cl 19.1.5`, MSVC `14.44`, `cmake 3.31.6`, `ninja 1.12.1`), Windows 11 SDK `10.0.26100.0`, LunarG Vulkan SDK `1.4.363.0` (`C:\VulkanSDK\1.4.363.0` with `vma`, `Volk`, `glslc`), Android Platform-Tools `37.0.3` (`adb`).
- **WSL2 (`Ubuntu` 26.04 LTS):** `clang 21`, `lld 21`, `gcc`, `make`, `cmake`, `ninja`, `bison`, `flex`, `bc`, `cpio`, static `busybox`, `mkfs.erofs`, `pahole`, `libssl-dev`, `libelf-dev`, `libncurses-dev`.
- **Storage & Deferred Prerequisites:** Heavy dependencies (`depot_tools`/ANGLE, `gfxstream`, Linux kernel source) go on `J:` outside the Git repo (e.g. `J:\DevDrive\qiv-deps\`). Before Phase 4 AOSP: free ≥400 GB, raise `.wslconfig` RAM/vCPUs above current 8 GB / 4 vCPUs, and use an Ubuntu 22.04/24.04 Docker container for AOSP host compatibility.

---

## 5. System Architecture Blueprint

### 5.1 Monorepo Layout

```text
QivPlayer/
├── CMakeLists.txt                   # Top-level C++20 Windows host build
├── CMakePresets.json                # clang-cl-debug, clang-cl-release, clang-cl-relwithdebinfo
├── common/
│   └── include/qiv/abi/             # C11/C++20 shared ABI headers (zero Win32/Linux deps)
│       ├── qiv_ring.h               # Lock-free SPSC ring header (cache-line padded indices + host_sleeping)
│       ├── qiv_bus_abi.h            # Fixed-GPA 0xFE000000 device discovery table, doorbell offsets, IRQ vectors
│       ├── qiv_blk_abi.h            # Paravirt block request/completion descriptors (Phase 2)
│       ├── qiv_adb_abi.h            # Shmem ADB transport framing (Phase 2)
│       ├── qiv_asg_abi.h            # Graphics AddressSpace aperture & context protocol (Phase 3)
│       ├── qiv_touch_abi.h          # 10-slot MT Type B packed touch frame (Phase 5)
│       └── qiv_audio_abi.h          # 48 kHz PCM ring header (Phase 5)
├── host/
│   ├── app/                         # Entry point (qivplayer.exe), CLI flags, hardware profile detector
│   ├── shell/                       # Win32 window, D3D11 device, DXGI 1.3 flip-model swapchain, Dear ImGui HUD
│   ├── gfx/                         # Interop probe (Phase 0), ANGLE D3D11 + Vulkan backends (Phase 3/5), BC3/BC7 transcoder
│   ├── vmm/                         # WHPX partition, vCPU threads, 64 MB slab allocator, Linux 64-bit boot loader, ACPI MADT, COM1 UART, MMIO/doorbell/trigger router
│   ├── devices/                     # Host backends for qiv_blk, qiv_adb (127.0.0.1:5555), qiv_touch, qiv_audio, qiv_balloon, net proxy
│   ├── input/                       # Win32 Raw Input (GetRawInputBuffer) + 2-state AIM_LOCKED/UI_CURSOR_FREE keymapper
│   └── tests/                       # Catch2 unit & integration tests (WHPX smoke, slab decommit, SPSC ring, UART, boot)
├── guest/
│   ├── kernel/
│   │   ├── configs/                 # linux-6.1-qiv-x86_64.fragment (stripped monolithic config)
│   │   ├── drivers/qiv/             # qiv_bus.c, qiv_blk.c, qiv_adb.c, qiv_asg.c, qiv_touch.c, qiv_audio.c, qiv_balloon.c
│   │   └── scripts/                 # build_kernel.sh (WSL2 clang/lld build)
│   ├── android/                     # device/qiv/qivplayer/, Gralloc/HWC3/Audio HALs, adbd shmem transport, IDC, Digitalis patches
│   └── tests/
│       ├── initramfs/               # Phase 1 BusyBox minimal initramfs builder (WSL2)
│       ├── shmem_probe/             # Phase 2 guest SPSC/doorbell/IRQ/blk test binary
│       └── gles_triangle/           # Phase 3 standalone 120 FPS spinning OpenGL ES 3.0 triangle binary
├── tools/
│   ├── build.ps1                    # Invokes vcvars64.bat + CMake preset + Ninja cleanly from PowerShell
│   ├── test.ps1                     # Runs CTest + Phase verification gates
│   └── wsl-kernel.ps1               # Runs WSL2 kernel/initramfs builds and stages outputs into build/guest/
├── docs/
│   ├── design/                      # Architecture specifications
│   └── plans/                       # Phased implementation plans
└── third_party/                     # Small CMake FetchContent wrappers / patches (no heavy repos committed)
```

### 5.2 Guest Physical Address (GPA) Map

All addresses are 4 KiB-aligned; slabs are 64 MiB-aligned. Keeping a single static GPA map from Phase 1 onward prevents breaking changes across phases:

| GPA Range | Size | Purpose | Backing / WHPX Mapping |
|---|---|---|---|
| `0x0000_0000` – `0x0000_0FFF` | 4 KiB | Zero guard / Real-mode IVT unused | Mapped inside Slab 0 |
| `0x0000_1000` – `0x0000_1FFF` | 4 KiB | Minimal GDT (`__BOOT_CS=0x10`, `__BOOT_DS=0x18`, 64-bit Busy TSS at `0x20` -> `0x1100`) | Inside Slab 0 |
| `0x0000_7000` – `0x0000_7FFF` | 4 KiB | Linux `struct boot_params` ("zero page", passed in `%rsi`) | Inside Slab 0 |
| `0x0000_8000` – `0x0000_8FFF` | 4 KiB | Kernel command line (`cmd_line_ptr`) | Inside Slab 0 |
| `0x0000_9000` – `0x0000_EFFF` | 24 KiB | 4-level identity page tables (6 contiguous pages: PML4 `0x9000`, PDPT `0xA000`, 4×PD `0xB000..0xE000` using 2 MiB huge pages covering 0..4 GiB) | Inside Slab 0 |
| `0x000E_0000` – `0x000E_FFFF` | 64 KiB | Minimal ACPI tables: RSDP (`0x000E_0000`), XSDT, FADT (HW-reduced), MADT (x2APIC/LAPIC IDs) | Inside Slab 0 (E820 reserved) |
| `0x0010_0000` – `0x01FF_FFFF` | ~31 MiB | Protected-mode / 64-bit Linux kernel payload (`vmlinux` or `bzImage` payload at `0x100000` or `0x1000000` per `pref_address` / `relocatable_kernel`) | Inside Slab 0 |
| `0x0400_0000` – `0x07FF_FFFF` | up to 64 MiB | Initramfs (`ramdisk_image` / `ramdisk_size`) | Inside Slab 1 |
| `0x0000_0000` – `0xBFFF_FFFF` | up to 3.0 GiB | Low Guest RAM (up to 48 × 64 MiB dynamic slabs; Phase 1 boots with 2–4 slabs = 128–256 MiB, laptop idle baseline = 12 slabs = 768 MiB) | `MEM_RESERVE` + chunked 64 MiB `MEM_COMMIT` / `WHvMapGpaRange` |
| `0xC000_0000` – `0xDFFF_FFFF` | 512 MiB | `qiv_asg` Graphics Shared-Memory Aperture (4 MiB per-thread SPSC rings + shared transfers, Phase 3) | Dedicated host-mapped shmem slabs |
| `0xFE00_0000` – `0xFE00_FFFF` | 64 KiB | `qiv_bus` Control & Doorbell MMIO Aperture (unmapped GPA for `WHvCreateNotificationPort` doorbells + MMIO config page) | `WHvNotificationPortTypeDoorbell` + `WHvEmulatorTryMmioEmulation` |
| `0xFE01_0000` – `0xFE3F_FFFF` | ~4 MiB | Non-graphics paravirt SPSC Rings: `qiv_adb` (2 MiB), `qiv_blk` (1 MiB), `qiv_touch` (64 KiB), `qiv_audio` (32 KiB), `qiv_balloon` (64 KiB), `qiv_net` (512 KiB) | Mapped RW shmem (`WHvMapGpaRange`) |
| `0xFEE0_0000` – `0xFEE0_0FFF` | 4 KiB | Local APIC MMIO window (emulated natively by WHPX when `X2Apic`/`XApic` enabled) | Hypervisor-owned |
| `0x1_0000_0000` – `0x1_FFFF_FFFF` | up to 4.0 GiB | High Guest RAM expansion slabs (16 GB+ desktop profile: up to 4–6 GiB total RAM) | 64 MiB slabs (pinned via `WHvAdviseGpaRangeCodePin` on ≥16 GB hosts) |

### 5.3 Memory & Performance Budgets (Verified Targets)

| Subsystem / Gate | Metric | Target |
|---|---|---|
| **Phase 0 Host Shell** | Pre-D3D11 Win32 shell private working set | **<20 MB** (12–20 MB modeled) |
| **Phase 0 Host + D3D11/ImGui** | Total process private working set (incl. D3D11/DXGI/NVIDIA UMD) | **≤110 MB** (modeled 60–105 MB) at steady **120 FPS** |
| **Phase 1 Headless Kernel** | Boot to BusyBox `/bin/sh` over COM1 serial | **<1.0 s** |
| **Phase 1 Idle Host CPU** | Host process CPU utilization at idle shell prompt | **<1.0%** (0 userspace HLT exits) |
| **Phase 1/4 Slab Shrink** | Host commit charge after guest slab decommit (`WHvUnmapGpaRange` + `MEM_DECOMMIT`) | Immediate 64 MiB drop per reclaimed slab in `PROCESS_MEMORY_COUNTERS_EX::PrivateUsage` |
| **Phase 3 Spinning Triangle** | Guest GLES 3.0 triangle over SPSC + ANGLE D3D11 zero-copy | **120 FPS** with 0 CPU pixel readbacks |
| **Phase 4 Stripped Android** | Cold boot to Launcher; idle guest RAM | Target **<10 s**; lean stripped AOSP 16 + ZRAM LZ4 (benchmark against ≤750 MB idle target, tune aggressively) |
| **Phase 5 Input-to-Photon** | 120 Hz Raw Input → `qiv_touch` → DXGI flip-model (`MaxLatency=1`) | **~14.33 ms** total (~1.83 ms transport overhead) |
| **Phase 5 Audio** | WASAPI `IAudioClient3` shared mode | Min period (**2.67 ms / 128 frames** @ 48 kHz) with automatic **10 ms** OEM fallback |

### 5.4 PCI-less `qiv_bus` & Interrupt Delivery Design (Phases 1–2)
- WHPX runs with `WHvPartitionPropertyCodeLocalApicEmulationMode = WHvX64LocalApicEmulationModeX2Apic` (fallback `XApic`).
- **Host → Guest IRQs:** Host creates one persistent `WHvCreateTrigger` (`WHvTriggerTypeInterrupt`, `WHvX64InterruptTypeFixed`, `WHvX64InterruptDestinationModePhysical`, `WHvX64InterruptTriggerModeEdge`) per paravirtualized device targeting vCPU 0 (APIC ID 0) with dedicated vectors (`0x40` = `qiv_blk`, `0x41` = `qiv_adb`, `0x42` = `qiv_touch`, `0x43` = `qiv_audio`, `0x44` = `qiv_asg_sync`, `0x45` = `qiv_balloon`, `0x46` = `qiv_net`).
- **Guest IRQ Handling:** Rather than emulating an entire PCI + IOAPIC chipset, our minimal `qiv_bus` Linux kernel driver reserves the fixed vector range via an x86 platform IRQ / `sysvec` or minimal emulated IOAPIC shim (16 GSI lines mapped 1:1 to vectors `0x40..0x4F` in ACPI MADT) — **Decision:** implementing a ~120-line read/write **minimal virtual IOAPIC MMIO stub at `0xFEC0_0000`** + MADT IOAPIC entry lets standard Linux `request_irq(gsi, handler, ...)` work completely unmodified with zero kernel arch patches, while still dispatching host interrupts via zero-overhead `WHvCreateTrigger` (`SetEvent`) once Linux programs the redirection table!
- **Guest → Host Doorbells:** Each paravirt device has a 4-byte MMIO doorbell register inside `0xFE00_1000..0xFE00_1FFF` bound to a Win32 auto-reset `HANDLE` via `WHvCreateNotificationPort` (`WHvNotificationPortTypeDoorbell`). Guest writes the doorbell GPA **only** when shared-memory `host_sleeping == 1`, avoiding synchronous VM-exits on every command.

---

## 6. Eight Architectural Pitfalls (Hard Engineering Invariants)

Every phase implementation and code review must verify these invariants:
1. **Configure `LocalApicEmulationMode` before `WHvSetupPartition`** — otherwise guest `HLT` exits to userspace and breaks <1% idle CPU.
2. **Never hand-write GLES/Vulkan wire encoders** — use `gfxstream`'s `emugen` (`gfxstream_generic_apigen`) and Khronos XML codegen.
3. **Never rely on `MEM_RESET` / `DiscardVirtualMemory` for commit reduction** — always coordinate `WHvUnmapGpaRange` + `VirtualFree(..., MEM_DECOMMIT)` on full 64 MiB slabs.
4. **Never decode ASTC/ETC2 textures to uncompressed RGBA8 on GPU** — transcode via compute shader to BC1/BC3/BC7.
5. **Track AOSP 16 (`android16-qpr2`) for Digitalis** — avoid branching away from Digitalis's tested NDK/NativeBridge ABI.
6. **Keep `LoadNativeBridge` strictly single-threaded inside Zygote** — defer JIT/thread init to `DidForkFromZygote(kInitialize)`.
7. **In Vulkan↔D3D11 interop, initialize imported images from `VK_IMAGE_LAYOUT_GENERAL` and synchronize via atomic submitted serials** — never `VK_IMAGE_LAYOUT_UNDEFINED` or cross-thread `CommandQueue::waitIdle`.
8. **Hard-code host ADB loopback strictly to `127.0.0.1:5555` with `ro.adb.secure=1`** — never bind `0.0.0.0`.
