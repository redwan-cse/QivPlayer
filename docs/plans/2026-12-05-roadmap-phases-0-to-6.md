# QivPlayer Master Engineering Roadmap (Phases 0–6)

**Date:** 2026-12-05  
**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)  
**Deep Task Plans Available Now:**
- [Phase 0: Host Shell & Build Lab](2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1: Headless WHPX Kernel Boot](2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- [Phase 2: Paravirtualized Shmem Bus, Storage & ADB](2026-12-05-phase-2-shmem-bus-storage-and-adb.md)
- [Phase 3: Spinning ANGLE Triangle](2026-12-05-phase-3-spinning-angle-triangle.md)
- [Phase 4: Stripped AOSP 16 UI & Developer MVP](2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)
- [Phase 5: Gaming Stack — Input, Audio, Net Proxy, BC Transcoding, Vulkan & Digitalis ARM64](2026-12-06-phase-5-gaming-stack.md)

---

## Dependency Graph Across Phases

```mermaid
flowchart TD
    P0["Phase 0: Host Shell & Build Lab\n(Win32+D3D11+ImGui, Vk/D3D11 Interop Probe,\nWSL2 Linux 6.1 LTS + BusyBox)"]
    P1["Phase 1: Headless WHPX Kernel Boot\n(x2APIC, 64MB Slabs, 64-bit Boot, ACPI MADT,\nCOM1 UART, <1s boot, <1% idle CPU)"]
    P2["Phase 2: Shmem Bus, Storage & ADB\n(qiv_bus, SPSC+Doorbell+Trigger, qiv_blk,\nqiv_adb on 127.0.0.1:5555)"]
    P3["Phase 3: Spinning ANGLE Triangle\n(depot_tools/ANGLE build, qiv_asg.ko,\ngfxstream emugen, zero-copy D3D11 swapchain)"]
    P4["Phase 4: Stripped AOSP 16 UI & Dev MVP\n(AOSP 16 android16-qpr2, Gralloc/HWC3,\nZRAM LZ4 + PSI lmkd, qiv_balloon MEM_DECOMMIT)"]
    P5["Phase 5: Gaming Stack\n(Digitalis ARM64 + pcache, ASTC/ETC2->BC3/BC7,\nNative Vulkan Interop, Raw Input + qiv_touch,\nWASAPI IAudioClient3 + Net Proxy)"]
    P6["Phase 6: Dual-Target Scaling & Telemetry\n(Auto 4GB vs 16GB+ Profiles, WHvPin,\nPersistent Shader Cache, ImGui HUD & Keymap UI)"]

    P0 --> P1
    P1 --> P2
    P2 --> P3
    P3 --> P4
    P4 --> P5
    P5 --> P6
```

Each phase is executed as a strict vertical slice. A phase does not start until the preceding phase passes its quantitative verification gate on the development machine. Detailed task-by-task implementation plans for Phases 2–6 will be authored immediately after the preceding phase gate closes so they incorporate verified interfaces and measurements.

---

## Phase-by-Phase Blueprint

### Phase 0: Host Shell & Build Lab (Weeks 1–2) — ✅ COMPLETED
- **Deep Plan:** [2026-12-05-phase-0-host-shell-and-build-lab.md](2026-12-05-phase-0-host-shell-and-build-lab.md)
- **Deliverables:**
  - CMake 3.31 + `clang-cl 19.1.5` + Ninja build system (`CMakePresets.json`, `tools/build.ps1`, `tools/test.ps1`) with Catch2 tests.
  - Shared ABI foundation (`common/include/qiv/abi/qiv_ring.h`, `qiv_bus_abi.h`) with compile-time layout assertions and multi-threaded SPSC stress tests.
  - Native Win32 + D3D11 + DXGI 1.3 flip-model swapchain (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, `SetMaximumFrameLatency(1)`, waitable frame latency object) + Dear ImGui telemetry shell (`qivplayer.exe`).
  - DXGI ↔ Vulkan zero-copy shared-texture interop probe (`DXGI_ADAPTER_DESC::AdapterLuid` ↔ `VkPhysicalDeviceIDProperties::deviceLUID`, `VK_KHR_external_memory_win32`, `IDXGIKeyedMutex`, `VK_IMAGE_LAYOUT_GENERAL`).
  - WSL2 stripped Linux 6.1 LTS `x86_64` kernel build pipeline (`bzImage` / `vmlinux`) and static BusyBox `initramfs.cpio.gz` builder (building on WSL2 native ext4, staging outputs to `build/guest/`).
  - *ANGLE Deferred:* `depot_tools` / standalone ANGLE build is explicitly deferred to Phase 3.
- **Verification Gate ("Done"):**
  - `qivplayer.exe` renders Dear ImGui at 120 FPS (or display refresh cap) with **<20 MB** pre-D3D11 shell private working set and **≤110 MB** total process working set (including D3D11/DXGI/NVIDIA UMD).
  - DXGI↔Vulkan interop probe passes on NVIDIA RTX 3060 with matching LUID and clean `IDXGIKeyedMutex` round-trip.
  - Stripped Linux 6.1 LTS `bzImage` and BusyBox `initramfs.cpio.gz` build cleanly via `tools/wsl-kernel.ps1` with all required Android/QivPlayer kernel options verified.

### Phase 1: Headless WHPX Kernel Boot (Weeks 3–6) — ✅ COMPLETED
- **Deep Plan:** [2026-12-05-phase-1-headless-whpx-kernel-boot.md](2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- **Deliverables:**
  - WHPX partition lifecycle with in-hypervisor `x2APIC` (fallback `xAPIC`) configured *before* `WHvSetupPartition`, Hyper-V `SyntheticProcessorFeaturesBanks` (`HypervisorPresent`, `Hv1`, `AccessFrequencyRegs`), per-VP `WHV_X64_CPUID_RESULT2` APIC IDs, and `WHvMsrActionIgnoreWriteReadZero`.
  - 64 MiB chunked guest slab allocator (`MEM_RESERVE` upfront, chunked `MEM_COMMIT` + `WHvMapGpaRange`, reference-counted `WHvUnmapGpaRange` + `MEM_DECOMMIT` shrink, optional `WHvAdviseGpaRangeCodePin`).
  - Minimal 16550A COM1 UART (`0x3F8`), minimal virtual IOAPIC (`0xFEC0_0000`), and `WinHvEmulation` I/O + MMIO dispatch.
  - Minimal ACPI table builder (RSDP/XSDT/HW-reduced FADT/MADT at GPA `0x000E_0000`) and 64-bit Linux Boot Protocol loader (`boot_params`, GDT + valid 64-bit TSS, 4-level 2 MiB identity page tables, E820 map, `initramfs`).
  - Multi-vCPU manager with `WHvSuspendPartitionTime` TSC sync, AP `StartupSuspend = 1`, and clean `WHvCancelRunVirtualProcessor` shutdown.
- **Verification Gate ("Done"):**
  - Headless Linux 6.1 LTS boots to BusyBox `/bin/sh` over COM1 in **<1.0 s** with all configured vCPUs online (`nproc` matches config).
  - Idle host CPU at shell prompt stays **<1.0%** with **0** `WHvRunVpExitReasonX64Halt` exits.
  - Slab allocator test proves `PrivateUsage` commit charge rises/drops by exact 64 MiB increments on commit/decommit.

### Phase 2: Paravirtualized Shmem Bus, Storage & `adb shell` (Weeks 7–10) — ✅ COMPLETED
- **Deliverables:**
  - `qiv_bus` fixed-GPA (`0xFE00_0000`) discovery page + guest `qiv_bus.ko` driver registering `WHvCreateNotificationPort` (`WHvNotificationPortTypeDoorbell`) doorbells and `WHvCreateTrigger` (`WHvTriggerTypeInterrupt`) IRQ lines via the virtual IOAPIC.
  - Lock-free SPSC ring transport wired end-to-end between Windows host worker threads (`WaitForSingleObject` at 0% CPU when `host_sleeping == 1`) and guest Linux kernel modules.
  - Paravirtualized raw/sparse block device (`host/devices/qiv_blk.*` + `guest/kernel/drivers/qiv/qiv_blk.c`) supporting overlapped Windows async I/O (`ReadFile`/`WriteFile` with `OVERLAPPED` / IOCP) and EROFS/ext4 guest mounts.
  - Shared-memory ADB bridge: host Winsock2 TCP listener hard-coded strictly to **`127.0.0.1:5555`** splicing raw 24-byte-header + up to **1 MiB** payload ADB frames over a 2 MiB bidirectional SPSC ring to `/dev/qiv_adb` (`qiv_adb.c`) and a custom `adbd` transport (`daemon/transport_qiv_shmem.cpp`, protocol `0x01000001`, `ro.adb.secure=1`).
- **Verification Gate ("Done"):**
  - Guest Linux mounts an EROFS read-only image and ext4 userdata disk via `/dev/qiv_blk*` with data integrity verified (SHA-256).
  - `adb connect 127.0.0.1:5555`, `adb shell`, `adb logcat`, and a 100 MB `adb push` (1 MiB packets) pass with zero virtual NIC and **<1.0%** idle host CPU; port `5555` is verified bound exclusively to `127.0.0.1` (`netstat -ano`).

### Phase 3: Spinning ANGLE Triangle (Weeks 11–16) — ✅ COMPLETED
- **Deep Plan:** [2026-12-05-phase-3-spinning-angle-triangle.md](2026-12-05-phase-3-spinning-angle-triangle.md)
- **External Dependencies Staged on `J:\DevDrive\qiv-deps\`:** `depot_tools` + standalone Windows ANGLE (`libEGL.dll`, `libGLESv2.dll` built with `angle_enable_d3d11=true`, `angle_enable_vulkan=true`), `google/gfxstream` (`codegen/generic-apigen` + host libraries built with `clang-cl`).
- **Deliverables:**
  - Guest `qiv_asg.ko` shared-memory graphics aperture (`0xC000_0000`–`0xDFFF_FFFF`) allocating per-thread 4 MiB SPSC rings (`asg_ring_storage` + `ring_config`).
  - Automated `gfxstream_generic_apigen` (`emugen`) CMake codegen target generating minimal `renderControl`, `EGL`, and `GLESv2` guest encoders and host decoders (zero hand-written GL wire codecs).
  - Host `RenderThread` (1:1 per guest thread) driving ANGLE D3D11 via `eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE, d3d11Device, nullptr)` and wrapping host `ID3D11Texture2D` color buffers via `EGL_ANGLE_d3d_texture_client_buffer` (`EGL_D3D_TEXTURE_ANGLE = 0x33A3`) straight into the Phase 0 DXGI flip-model swapchain.
  - Standalone C++ guest binary (`guest/tests/gles_triangle/`) linked against guest `libEGL_qiv.so` + `libGLESv2_qiv.so`.
- **Verification Gate ("Done"):**
  - Standalone guest binary renders a 120 FPS spinning OpenGL ES 3.0 triangle zero-copy inside `qivplayer.exe` alongside the Dear ImGui HUD, with zero CPU pixel readbacks and flat frame pacing.

### Phase 4: Stripped AOSP 16 UI & Developer MVP (Weeks 17–24) — ✅ COMPLETED (2026-12-06)
- **Deep Plan:** [2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md](2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)
- **Pre-Phase 4 Host Preparation:** Completed Tier A (balloon, kernel readiness, ES 3.0 codecs + `GLClientState`, cross-process `ColorBuffer`/`EGLImage`) before Tier B AOSP builds. Provisioned external `D:\qiv-aosp\aosp16.vhdx` (440 GB ext4) + NVMe `J:\qiv-aosp\aosp16-out.vhdx` (180 GB ext4) + `C:\Users\redwan\.wslconfig` (`36 GB` RAM / `16` vCPUs / `16 GB` NVMe swap) and built pinned `android16-qpr2-release` (`BUILD_ID=BP4A.251205.006`, Baklava, `manifest-pinned.xml`) inside Ubuntu 24.04 Docker with staged images in `J:\DevDrive\qiv-deps\stage\aosp16\`.
- **Deliverables:**
  - Full 156-opcode `emugen` ES 3.0 + `EGLImage` + Gralloc/HWC3 codecs with auto-generated wire validator (`tools/gen_packet_validator.py`) + shared overflow-safe `pixel_bounds.hpp`, per-`EGLContext` `GLClientState`, kernel-authenticated `tgid` `ProcessResourceGroup` handle sharing, `pending_adopt` zero-leak Gralloc `IAllocator`/`IMapper` v5 HAL, and zero-copy HWC3 V3 composer (`rcPostColorBuffer`).
  - Stripped GMS-free **AOSP 16 (`android16-qpr2-release`)** device tree (`device/qiv/qivplayer/`) inheriting `go_defaults_common.mk`, EROFS LZ4 `/system` (633 MiB) & `/vendor` (58 MiB), LZ4 ZRAM (~50% guest RAM), PSI `lmkd`, runtime `ro.config.low_ram` boot-arg switch, stub AIDL Audio HAL APEX, `/dev/qiv_adb` `adbd` shmem transport (`ro.adb.secure=1`), and standalone native ES 3.0 `QivTestApk`.
  - Dynamic 64 MiB guest memory balloon driver (`qiv_balloon.c` + host coordinator + async HUD telemetry worker) executing safe zero-ref `WHvUnmapGpaRange` + `VirtualFree(..., MEM_DECOMMIT)` after app exit.
- **Verification Gate ("Done") — Verified Measured Results (`7da940f`):**
  - First non-black zero-copy GPU frame: **`4.66 s`** (`AngleBackend::cpu_readback_count() == 0`); cold boot to `sys.boot_completed=1` + `Launcher3QuickStepGo`: **`11.71 s`** in Catch2 harness (`~7.3 s` in live `qivplayer.exe` window), **`0` HLT exits**.
  - Idle guest RAM/ZRAM (`low` Go profile): `ro.config.low_ram=true`, `MemTotal=1011876 kB`, `MemAvailable=513784 kB` (~502 MiB free), `zram0=11008 kB` used (`lz4`, 505,932 kB disksize), settled idle host CPU **`0.624%`** (`< 1.0%` gate).
  - Loopback-only ADB security (`127.0.0.1:5555 LISTENING`, `0` wildcard/IPv6 listeners, `ro.adb.secure=1`, zero virtual/hardware NICs): `adb logcat`, disconnect/reconnect, streamed `adb install -r qiv_test_apk.apk` (`Success`), and native ES 3.0 `QivTestApk` render (`diff_pixels=921,515`, `magenta_pixels=456,697`, `cpu_readback_count == 0`).
  - 128 MiB workload exit + `qiv_balloon` reclaim: host Windows `PrivateUsage` commit charge dropped **`1421.97 MiB -> 1289.97 MiB` (`-132.00 MiB` across `reclaimed_slabs=2`)**; clean VM stop in **`30.52 ms`** (`< 1000 ms`) with **`0` leaked ASG contexts**.
  - Full `ci-check.ps1`: **59/59 CTests PASS (60.16 s)**, `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings (26/26 host files), Linux hygiene/SPDX/ShellCheck/ASan+UBSan PASS.

### Phase 5: Gaming Stack — ARM64 Digitalis, Vulkan, Input & Audio (Weeks 25–34) — ✅ COMPLETED (2026-12-07)
- **Deep Plan:** [2026-12-06-phase-5-gaming-stack.md](2026-12-06-phase-5-gaming-stack.md)
- **NVMe AOSP Lab Migration:** Retired HDD `D:\qiv-aosp\aosp16.vhdx` completely; migrated both `aosp16.vhdx` and `aosp16-out.vhdx` onto NVMe SSD `J:\qiv-aosp\` (`setup_phase4_aosp_env.ps1` now enforces NVMe storage; incremental AOSP builds dropped to 8–47 s).
- **Deliverables:**
  - **ARM64 Translation:** Integrated pinned **Digitalis** (`66b3fa60c507b98b226593b18c94787859d77de3` on `android16`, `enable_arm64_to_x86_64.mk`, `ro.product.cpu.abilist=x86_64,arm64-v8a`, `ro.dalvik.vm.native.bridge=libberberis_arm64.so`, 57 guest NDK proxy libs, `binfmt_misc`) + per-UID content-hashed OpenBook `berberis.pcache` (`O_EXCL|O_NOFOLLOW`, atomic rename, corrupt-cache unlink & recovery); verified strictly single-threaded Zygote (`Threads: 1`, `main` only).
  - **Texture Compression:** Host D3D11 `cs_5_0` compute shader transcoder (`TextureTranscoder`) transcoding **ETC2/EAC/ASTC → BC1/BC3/BC7** directly in VRAM (44.5–51.1 dB PSNR, exact EAC alpha, 79% VRAM savings, 0 RGBA8 expansion).
  - **Switchable Native Vulkan 1.3 Backend & Guest ICD:** Khronos `vk.xml`-generated 233-opcode wire codecs (`common/generated/vk/`), dynamic `vulkan-1.dll` `VulkanBackend`, 0%-idle-CPU `VulkanSyncThread` (monotonic atomic serials, zero `vkQueueWaitIdle`, `QivAsgDevice::signal_sync_irq`), `VK_IMAGE_LAYOUT_GENERAL` DXGI↔Vulkan zero-copy, `--gfx-backend <auto|angle|vulkan>`, and Android `/vendor/lib64/hw/vulkan.qiv.so` ICD (`HWVULKAN_DISPATCH_MAGIC`, `VK_ANDROID_native_buffer`, `VK_KHR_timeline_semaphore`, ASTC/ETC2 advertising).
  - **Low-Latency Gaming Input & Android Toolbar:** Host Win32 Raw Input (`GetRawInputBuffer`) + 2-state `UI_CURSOR_FREE` / `AIM_LOCKED` (`F1`) keymapper (10 MT Type B slots: Slot 0 WASD thumbstick, Slot 1 infinite 360° camera with atomic lift/re-touch, Slots 2–9 JSON `--keymap`) feeding `/dev/qiv_touch` (`qiv_touch.c` + `/vendor/usr/idc/qiv_touch.idc`), plus a MuMuPlayer-style right-edge Android Navigation Toolbar (`Home`, `Back`, `Apps`, `Vol+`, `Vol-`, `Wake`, `Aim`, `HUD`).
  - **Low-Latency Audio & Driverless NAT Proxy:** `/dev/qiv_audio` + `libqiv_audio_hal` → host WASAPI `IAudioClient3` (`Pro Audio` MMCSS, `AUTOCONVERTPCM`, headless silent fallback) and driverless `eth0` (`android.hardware.ethernet.xml` + Android `EthernetService` / RFC 2131 DHCP `10.0.2.15/24`) user-space ARP/DHCP/DNS-UDP+TCP/TCP/UDP NAT with strict SSRF blocklist (`127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`, gateway/DNS egress, IPv4 fragment rejection, TCP `seq` validation).
- **Verification Gate ("Done") — Verified Measured Results:**
  - Strict `QIV_REQUIRE_PHASE5_GAMING=1` `[phase5]` hardware gate: **65/65 assertions PASS** across both Native Vulkan (`auto`/`vulkan`) and secondary ANGLE (`--gfx-backend angle`) boots:
    - `QivVkTestApk`: `QIV_VK_TEST_ICD_OK device=QivPlayer Virtual Vulkan 1.3 GPU api=1.3 etc2=1 astc=1` (`vk_icd=1`).
    - Strictly `arm64-v8a`-only `QivArm64GameApk` (verified `AArch64` ELF, zero `x86_64` `.so`): `11,300` Digitalis JIT blocks (`interp=0`), NEON `vqtbl1q_u8` (`neon_tbl_sum=120`), ASTC/ETC2→BC3/BC7 GPU transcoding (`transcoded > 0`, `vram_saved > 0`), `/dev/qiv_audio` (`9600` bytes), live multi-touch WASD + 360° camera (`count=40`, emerald→gold visual diff > 20,000 px), `eth0` Android `EthernetService` DHCP/NAT (`VALIDATED` live internet + SSRF drop `dropped_ssrf_packets > 0`), crash-free Quickstep Recents (`TaskSnapshot` Binder handoff), warm **`QIV_PCACHE_HIT`** + intentional corruption **`QIV_PCACHE_CORRUPT_RECOVERED`**.
    - Balloon reclaim **`-128.24 MiB`** (`reclaimed=2`), settled idle host CPU **`0.026%`** (`< 1.0%`), **`0`** HLT exits, **`0`** CPU readbacks, clean VM stop **`19.58 ms`** (`< 1000 ms`), **`0`** leaked ASG contexts & **`0`** leaked Vulkan handles.
  - Fresh-context Pro whole-branch code review (`b716345..HEAD`) completed with consolidated TDD hardening fixes.
  - Full `.\tools\ci-check.ps1`: **79/79 CTests PASS (211.51 s)**, `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings (`35/35` host files), Linux hygiene/SPDX/ShellCheck/ASan+UBSan PASS.

### Phase 6: Dual-Target Scaling, Shader Cache & Telemetry Polish (Weeks 35–40)
- **Deliverables:**
  - Auto-detected hardware profiles: **Low-RAM Laptop Profile** (≤8 GB host: 540p/720p @ 60 Hz, 2 vCPUs, 768 MB initial slabs expanding to 1.5–2.0 GB with `MEM_DECOMMIT` shrink, `ro.config.low_ram=true`, ANGLE D3D11 fallback) vs. **Desktop Performance Profile** (≥16 GB host: 1440p/4K @ 120 Hz, 4–8 vCPUs, pre-committed slabs pinned with `WHvAdviseGpaRangeCodePopulate` + `WHvAdviseGpaRangeCodePin` and unpinned on minimize/pause, `ro.config.low_ram=false`, native Vulkan / ANGLE-Vulkan).
  - Persistent host ANGLE + Vulkan pipeline/shader disk cache, full multi-partition BISE ASTC LDR compute shader block-mode expansion, and SELinux `enforcing` AVC domain audit (`qiv_boot_setup`).
  - Dear ImGui live HUD (FPS, p99 frame time, host working set/commit, guest RAM/ZRAM, active backend, visual drag-and-drop per-package keymap editor).
- **Verification Gate ("Done"):**
  - 2-hour soak test under simulated 4 GB laptop cap confirms stable **<3.6 GB** total modeled system RAM at 540p/720p with clean post-game slab decommit.
  - 2-hour soak test on desktop RTX 3060 confirms flat **8.33 ms** frame times at 1440p/4K 120 FPS with zero memory/handle leaks.
