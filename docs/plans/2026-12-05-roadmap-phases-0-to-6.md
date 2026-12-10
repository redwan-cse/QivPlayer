# QivPlayer Master Engineering Roadmap (Phases 0–6H)

**Date:** 2026-12-05 (Updated 2026-12-10 — Pre-Release / Beta)  
**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)  
**Beta Status & Next-Cycle Backlog:** [BETA_STATUS_AND_BACKLOG.md](../BETA_STATUS_AND_BACKLOG.md)  
**Deep Task Plans Available Now:**
- [Phase 0: Host Shell & Build Lab](2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1: Headless WHPX Kernel Boot](2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- [Phase 2: Paravirtualized Shmem Bus, Storage & ADB](2026-12-05-phase-2-shmem-bus-storage-and-adb.md)
- [Phase 3: Spinning ANGLE Triangle](2026-12-05-phase-3-spinning-angle-triangle.md)
- [Phase 4: Stripped AOSP 16 UI & Developer MVP](2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)
- [Phase 5: Gaming Stack — Input, Audio, Net Proxy, BC Transcoding, Vulkan & Digitalis ARM64](2026-12-06-phase-5-gaming-stack.md)
- [Phase 6A: Consumer Android Experience — Virtual Wi-Fi, Virtual SIM, Consumer Apps, Multi-Instance Fluent Shell & 1-Click Play Store](2026-12-07-phase-6a-consumer-android.md)
- [Phase 6B: Core Reliability, Full TCP NAT, Play Store, Dynamic Display & Real Consumer Apps](2026-12-07-phase-6b-core-reliability-tcp-playstore-display-apps.md)
- [Phase 6C: Modern Windows 11 Fluent GUI Overhaul & Visual Keymap Editor](2026-12-08-phase-6c-fluent-gui-and-keymap-editor.md)
- [Phase 6D: Dual-Target Scaling, Persistent Shader Cache, Full BISE ASTC, Multi-Res Launcher3QuickStep, SELinux Enforcing & Soak Gates](2026-12-08-phase-6d-scaling-cache-astc-selinux-soak.md)
- [Phase 6E: Media Playback, Sparse Storage, Reboot/Rotate Reliability, Device/GPU Identity & Settings](2026-12-08-phase-6e-media-storage-identity-settings.md)
- [Phase 6F: Tiered Virtual GPUs, Skia Text Fix, Media & App Stability, Decimal Sparse Storage & CodeQL Fixes](2026-12-09-phase-6f-gpu-tiers-media-storage-stability.md)
- [Phase 6G: Independent Manager & Settings Windows, MuMu-Style Full-App Tabs & Focused 4-Tier GPU Catalog](2026-12-09-phase-6g-multiwindow-manager-app-tabs-gpu-catalog.md)
- [Phase 6H: 4-Tier GPU Hardening, App Compatibility & On-Demand Host Webcam](2026-12-09-phase-6h-gpu-hardening-app-compat-webcam.md)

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
    P6A["Phase 6A: Consumer Android Experience\n(Clean QivPlayer Branding, virt_wifi + Virtual SIM,\nChromium WebView + Consumer Apps + QivAppCloner,\nMulti-Instance Fluent Shell + 1-Click Play Store)"]
    P6B["Phase 6B: Core Reliability & Real Apps\n(RFC TCP NAT, BootWorker Splash, Dynamic HWC3,\nPlay Store Sign-In, Strict LIFO Teardown)"]
    P6C["Phase 6C: Fluent GUI Overhaul\n(SegoeIcons Top Bar & Right Dock, Live Thumbnails,\nBatch Stop, Visual KeymapEditor)"]
    P6D["Phase 6D: Dual-Target Scaling & Soak\n(3-Tier Scaling, 256MB Shader Cache, BISE ASTC,\nLauncher3QuickStep, SELinux Enforcing, Soak Gates)"]
    P6E["Phase 6E: Media, Sparse Storage & Identity\n(Gralloc5 YUV420 + Codec2, Sparse Resize, WHPX Traps,\nVerified OEM Models & MuMu-Style Settings)"]
    P6F["Phase 6F: GPU Tiers, Stability & Clean Apps\n(IBO Shadow Cache, Decimal Storage + nodelalloc/quota,\nAIDL Codec2/DRM, CPIO adb_keys, Upstream Chromium M153)"]
    P6G["Phase 6G: Multi-Window Hub & Full-App Tabs\n(Standalone Manager & Settings OS Windows, Win32 IPC,\nMuMu Full-App Tabs, Curated 4-Tier Adreno Catalog)"]
    P6H["Phase 6H: GPU Hardening, Compat & Webcam\n(Standard Handheld Profile, 4-Tier Adreno Hardening,\nFirefox/gpuservice/bp4a Fixes, /dev/qiv_camera Webcam)"]

    P0 --> P1
    P1 --> P2
    P2 --> P3
    P3 --> P4
    P4 --> P5
    P5 --> P6A
    P6A --> P6B
    P6B --> P6C
    P6C --> P6D
    P6D --> P6E
    P6E --> P6F
    P6F --> P6G
    P6G --> P6H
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

### Phase 6A: Consumer Android Experience — ✅ COMPLETED (2026-12-07)
- **Design Spec:** [2026-12-07-phase-6a-consumer-android-design.md](../design/2026-12-07-phase-6a-consumer-android-design.md)
- **Deep Plan:** [2026-12-07-phase-6a-consumer-android.md](2026-12-07-phase-6a-consumer-android.md)
- **Deliverables:**
  - **Clean Consumer Branding:** `PRODUCT_MODEL := QivPlayer` (zero `x86_64` in visible Android device model) plus per-instance friendly `Settings.Global.DEVICE_NAME` and `net.hostname`.
  - **Virtual Wi-Fi (`virt_wifi`):** Minimal Linux `6.1.193` `CONFIG_VIRT_WIFI=y` + `virt_wifi.ssid=` cmdline override patch (`GPL-2.0`), pure `NETLINK_ROUTE` `/vendor/bin/qiv_setup_wifi` wrapping `buried_eth0 -> wlan0`, `wpa_supplicant` + `android.hardware.wifi-service` + `wificond`, and CSPRNG realistic home-router SSIDs (`Tenda_*`, `TP-Link_5G_*`, `ASUS_5G_*`, `NETGEAR_*`, `Linksys_*`) with `--net-mode ethernet` fallback intact.
  - **Virtual SIM & Carrier HAL:** Event-driven AOSP 16 `minradio` AIDL V4 service (`/vendor/bin/hw/android.hardware.radio-service.qiv`, statically linking `android.hardware.radio-library.minradio`) reporting `T-Mobile` / `310260` / `LTE` / `LOADED` (`EF_AD`, `EF_SPN`, Luhn-validated IMEI, deterministic IMSI/ICCID) with zero polling and without touching `buried_eth0`.
  - **Consumer Apps & Native App Cloner:** Chromium WebView (`com.android.webview` `140.0.7339.4`), `Browser2` (`org.chromium.webview_shell`), `Gallery2`, `Contacts`, and privileged `QivAppCloner` (`/system/priv-app`, Android 16 `USER_TYPE_PROFILE_CLONE` + `fw.max_users=4`).
  - **Genymotion-Style 1-Click Google Play Store Read-Only Overlay:** Explicit consent/liability disclaimer -> pure-Windows WinHTTP (`dl.google.com` allowlist + manual redirect re-validation) + BCrypt SHA-1 verification + Windows `tar.exe` extraction + headless WHPX Linux 6.1 microVM packer (`qiv_super_scan` `LpMetadata` parser + `mke2fs`) producing local `gms_overlay.ext4.img`, mounted read-only on `/dev/block/qiv_blk3` (`context=u:object_r:system_file:s0`) and merged via read-only `overlayfs` onto `/system/product` & `/system/system_ext`. Zero Google binaries in Git or base `system.erofs.img`.
  - **Multi-Instance Manager & Fluent Dear ImGui Shell:** `InstanceManager` (`instance.json`, sparse per-instance `userdata.ext4.img`, exclusive `instance.lock`, per-instance MAC/SSID/IMEI/ADB port, safe `gms_ever_booted` detach guard), full-window `--manager` Device Manager, dedicated 36 px non-overlapping Fluent Top Control Bar (`segoeui.ttf`, Light/Dark), Left-Sidebar `Device Settings` modal, native Win32 APK installer, and `F12` WIC PNG screenshots.
- **Verification Gate ("Done") — Verified Measured Results:**
  - Strict `QIV_REQUIRE_PHASE6A_CONSUMER=1` `[phase6a][hw]` gate (**47/47 assertions PASS**): `model=QivPlayer`, `device_name=QivConsumerA`, `wlan0@buried_eth0` `10.0.2.15/24` `TRANSPORT_WIFI` `CONNECTED` + `0.09 ms` ping + SSRF drop, Virtual SIM `T-Mobile`/`310260`/`LTE`/`LOADED`, Chromium WebView `140.0.7339.4`, `Browser2`/`Gallery2`/`Contacts`/`QivAppCloner` (live `QivClone` profile + cloned APK), zero Google packages on base image, crash-free Quickstep Recents, **`0.195%`** idle CPU, **`0`** HLT exits, **`0`** CPU readbacks, clean stop `<1000 ms`.
  - Local 1-click Google Play Store end-to-end installer + `[phase6a][gms][hw]` gate (**22/22 assertions PASS**): `com.android.vending` + `PrebuiltGmsCore` + `GoogleServicesFramework` mounted cleanly via read-only `overlayfs` on `/system/product` & `/system/system_ext`, Play Store launched cleanly with base AOSP WebView/`Browser2` intact.
  - Shell footprint benchmark (`--benchmark-frames 60 --uncapped`): **`3.51 MiB`** pre-D3D11 WS (`<20 MiB`), **`63.16 MiB`** total WS, **`3117.31 FPS`**, `interop_ok=true`.
  - Fresh-context Pro whole-branch code review (`d311ad2..HEAD` + working tree) completed with all Critical & Important findings fixed via TDD.
  - Full `.\tools\ci-check.ps1` (`QIV_REQUIRE_PHASE5_GAMING=1`, `QIV_REQUIRE_PHASE6A_CONSUMER=1`): **`93/93` CTests PASS (`305.66 s`)**, `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings (`39/39` host files), Linux hygiene (`spdx_files=99, lf_files=17`) / ShellCheck / Clang-21 ASan+UBSan PASS.

### Phase 6B: Core Reliability, Full TCP NAT, Play Store, Dynamic Display & Real Consumer Apps — ✅ COMPLETED (2026-12-08)
- **Design Spec:** [2026-12-07-phase-6b-6c-6d-master-design.md](../design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 1)
- **Deep Plan:** [2026-12-07-phase-6b-core-reliability-tcp-playstore-display-apps.md](2026-12-07-phase-6b-core-reliability-tcp-playstore-display-apps.md)
- **Deliverables:**
  - **RFC Sliding-Window TCP NAT (`host/devices/qiv_net_tcp.hpp`, `host/devices/qiv_net.{hpp,cpp}`):** Full 32-bit wrap-safe send window paced by guest `RCV.WND` (`MSS=1400`, `WSCALE=4`), 3-dup-ACK fast retransmit (exempting pure window updates per RFC 5681 §2), exponential RTO backoff (`250 ms -> 4000 ms`, max 8 retries), 500 ms zero-window persist probes, `FD_WRITE`/`WSAEWOULDBLOCK` TX queueing, RX-ring backpressure gating, `TIME_WAIT` duplicate-FIN re-ACK, deferred `recv()` until handshake ACK, `max_nat_sockets=512`, and strict SSRF egress blocklist (`127/8`, `169.254/16`, `0/8`, RFC 1918 `10/8`, `172.16/12`, `192.168/16`, CGNAT `100.64/10`, multicast/broadcast).
  - **Non-Blocking Startup `BootWorker` & Animated Fluent Splash (`host/app/boot_worker.{hpp,cpp}`, `host/shell/imgui_overlay.{hpp,cpp}`, `host/app/main.cpp`):** Off-thread cancellable VM/graphics startup with live stage progress and isolated off-thread D3D11 interop probe device, eliminating Windows `Not Responding` during cold boot while preserving `<20 MiB` pre-D3D11 WS.
  - **Dynamic HWC3 Resolution, DPI & Refresh Rate (`host/app/instance_manager.{hpp,cpp}`, `guest/android/device/qiv/qivplayer/init.qivplayer.rc`, HWC3 HAL):** Per-instance `ro.boot.qiv_{width,height,dpi,refresh_hz}` (`1920x1080 @ 280 dpi` Desktop default, `1280x720 @ 240 dpi` Low default), `ro.sf.lcd_density ${ro.boot.qiv_dpi:-240}`, and Per-Monitor V2 `SPI_GETWORKAREA` client-area fitting (`compute_fitted_window_client_size`).
  - **Out-of-Tree Real Consumer Apps & Standalone `QivAppCloner` (`tools/sync_consumer_apps.sh`, `tools/build_aosp16.sh`):** SHA-256-pinned **Chromium (Cromite v153 x86_64, `org.cromite.cromite`)** and **Fossify Gallery (1.14.3 x86_64, `org.fossify.gallery`)** staged outside Git in `..\qiv-deps\apps\user\` and imported into AOSP via modular `prebuilt_apps` Soong generation (`presigned: true, preprocessed: true`), replacing `Browser2`/`Gallery2`; decoupled `QivAppCloner` into its own standalone clean-room repository (`J:\DevDrive\QivAppCloner`).
  - **Play Store Self-Update / Sign-In Reliability & Strict LIFO WHPX Teardown (`guest/initramfs/gms_packer_init.sh`, `host/vmm/vm.cpp`, `host/vmm/qiv_bus.{hpp,cpp}`):** Expanded GMS packer allowlist (`PlayAutoInstallConfig*`, `GooglePlayServicesUpdater*`, `GmsCoreSetupPrebuilt*`, `GoogleAccountManager*`, intentionally excluding conflicting `GoogleConfigOverlay.apk` RROs), and enforced strict LIFO `QivBus::reset()` notification-port deletion before `vcpus_.clear()` to eliminate Windows 11 `vid!VidDestroySynicPort` teardown hangs.
- **Verification Gate ("Done") — Verified Measured Results:**
  - Live WHPX `[net][tcp][hw]` gate: **20 MiB TCP download in `1.64–3.57 s`** with exact SHA-256 match, `0` retransmits, `<1.0%` idle CPU, `0` HLT exits.
  - Strict `QIV_REQUIRE_PHASE6B_RELIABILITY=1` `[phase6b][hw]` gate (**41/41 assertions PASS**): `wm size` = `1920x1080`, `wm density` = `280`, `wlan0` HTTP/1.1 200 `4 MiB` TCP download (`dl_bytes=4195609`, `content-length: 4194304`), live link-local (`169.254.169.254`) + RFC 1918 (`192.168.1.1`) SSRF drops, crash-free cold launch of **Fossify Gallery** (`org.fossify.gallery`) & **Chromium** (`org.cromite.cromite`), `<1.0%` idle CPU (`0.16–0.86%`), `0` HLT exits, `0` CPU readbacks.
  - Local `[phase6b][gms][hw]` gate (**24/24 assertions PASS**): `1920x1080 @ 280 dpi` Play Store & Google Sign-In render non-blank responsive UI (`play_colors=63`, `signin_colors=63`) with base Chromium & Fossify Gallery intact.
  - Shell footprint benchmark (`--benchmark-frames 60 --uncapped`): **`3.45 MiB`** pre-D3D11 WS (`<20 MiB`), **`19.42 MiB`** D3D11+ImGui WS, **`2743.05 FPS`**, `interop_ok=true`.
  - Fresh-context Pro whole-branch code review (`82ae6b3..cbe0d99` + `J:\DevDrive\QivAppCloner`) completed with all Critical, Important, and Minor findings fixed via TDD.
  - Full strict `.\tools\ci-check.ps1` (`QIV_REQUIRE_PHASE5_GAMING=1`, `QIV_REQUIRE_PHASE6A_CONSUMER=1`, `QIV_REQUIRE_PHASE6B_RELIABILITY=1`): **`99/99` CTests PASS**, `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings (`40/40` host files), Linux hygiene (`spdx_files=102, lf_files=18`) / ShellCheck / Clang-21 ASan+UBSan PASS.

### Phase 6C: Fluent GUI Overhaul — ✅ COMPLETED (2026-12-08)
- **Design Spec:** [2026-12-07-phase-6b-6c-6d-master-design.md](../design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 2)
- **Deep Plan:** [2026-12-08-phase-6c-fluent-gui-and-keymap-editor.md](2026-12-08-phase-6c-fluent-gui-and-keymap-editor.md)
- **Deliverables:** `SegoeIcons.ttf` PUA chrome + ASCII fallback, DPI-scaled `segoeui.ttf`/`seguisb.ttf`, 40 px Fluent top bar + collapsible 44 px right quick-tool dock (compositor & `RawInputBridge` right-inset synced), atomic `320x180` WIC `thumb.png` + bounded D3D11 `ThumbnailCache`, cross-process `Local\QivPlayer_Stop_*` graceful Batch Stop, and letterbox-aware visual drag-and-drop `KeymapEditor` with hot-reloaded JSON profiles (`3.56 MiB` pre-D3D11 WS, `0.000%` idle CPU, `0` readbacks).

### Phase 6D: Dual-Target Scaling, Persistent Shader Cache, BISE ASTC, SELinux Enforcing & Soak Gates — ✅ COMPLETED (2026-12-08)
- **Design Spec:** [2026-12-07-phase-6b-6c-6d-master-design.md](../design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 3)
- **Deep Plan:** [2026-12-08-phase-6d-scaling-cache-astc-selinux-soak.md](2026-12-08-phase-6d-scaling-cache-astc-selinux-soak.md)
- **Deliverables:** 3-tier hardware scaling (`LowRamLaptop` ≤8 GiB / `StandardDesktop` / `HighEndDesktop` ≥16 GiB, `<9 GiB` slab-pin block + minimize-aware unpinning), 256 MiB persistent LRU `ShaderDiskCache` (ANGLE + Vulkan), full Khronos BISE ASTC LDR→BC7 compute transcoder, universal Auto-DPI + responsive multi-res Fluent UI + `F11` Fullscreen / Always-on-Top / Quick Mute + 4-tap supersampling, full `Launcher3QuickStep`, and **`androidboot.selinux=enforcing`** (`0` permissive domains, `0` QivPlayer AVCs) verified across 5-resolution matrix + Laptop 4 GB Job-cap (`peak_rss=1220 MiB`, `slabs=16→9`) & Desktop 1440p/4K 120 FPS (`p99=3.62–4.84 ms`) soak gates (`tools/run_soak_gate.ps1`).

### Phase 6E: Media Playback, Expandable Sparse Storage, Clean Rotate/Reboot, Verified Identity & MuMu-Style Settings — ✅ COMPLETED (2026-12-08)
- **Design Spec:** [2026-12-08-phase-6e-media-storage-identity-settings-design.md](../design/2026-12-08-phase-6e-media-storage-identity-settings-design.md)
- **Deep Plan:** [2026-12-08-phase-6e-media-storage-identity-settings.md](2026-12-08-phase-6e-media-storage-identity-settings.md)
- **Deliverables:** Gralloc5 YUV420 (`YU12`/`YV12`/`NV21`) BT.709/BT.601 upload + AOSP `mediaswcodec` (`c2.android.{avc,hevc,vp8,vp9,av1,aac}.decoder`), grow-only NTFS sparse `userdata.ext4.img` + offline pre-mount `qiv_resize_data` (`e2fsck`/`resize2fs`), WHPX `0x64`/`0xCF9`/ACPI reboot & shutdown traps (`--wait-pid` handoff + Landscape↔Portrait rotate reset), verified OEM device/GPU identity (`androidboot.qiv_*`), and MuMu-style Device Settings (`IDXGIFactory6` Force Discrete GPU).

### Phase 6F: Virtual GPU Tiers, IBO Shadow Cache, Decimal Storage, AIDL Codec2/DRM, Local CPIO ADB Auth & GPLv3-Free Consumer Apps — ✅ COMPLETED (2026-12-09)
- **Design Spec:** [2026-12-09-phase-6f-gpu-tiers-media-storage-stability-design.md](../design/2026-12-09-phase-6f-gpu-tiers-media-storage-stability-design.md)
- **Deep Plan:** [2026-12-09-phase-6f-gpu-tiers-media-storage-stability.md](2026-12-09-phase-6f-gpu-tiers-media-storage-stability.md)
- **Deliverables:** GLES IBO shadow cache fixing Skia blank text on non-default GPUs, decimal-GB sparse sizing (`64/128/256 GB`) + ext4 `project,quota` migration + `nodelalloc`, `media.c2.hal.selection=aidl` + Clearkey DRM, local-owner CPIO `/adb_keys` auto-auth, `release-keys` + `su` removal, CodeQL security fixes, and GPLv3-free consumer apps (**Upstream Chromium M153 BSD-3-Clause** with `BrowserSignin=0` policy + AOSP **Gallery2**, **Camera2** + AIDL `EmulatedCamera`, **Contacts**, **StorageManager**, **WallpaperPicker2**, **SettingsIntelligence**).

### Phase 6G: Independent Multi-Device Manager & Settings OS Windows, MuMu-Style Full-App Tabs & Focused 4-Tier GPU Catalog — ✅ COMPLETED (2026-12-09)
- **Design Spec:** [2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md](../design/2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md)
- **Deep Plan:** [2026-12-09-phase-6g-multiwindow-manager-app-tabs-gpu-catalog.md](2026-12-09-phase-6g-multiwindow-manager-app-tabs-gpu-catalog.md)
- **Deliverables:** Standalone Multi-Device Manager default launch hub, independent resizable Device Settings OS window (`--settings --instance <id>`) with `Local\` session singletons + live `Reload`/`Restart`/`Save & Start` IPC + shared `ui_prefs.json` theme, zero-idle-CPU `MsgWaitForMultipleObjectsEx` utility loop, MuMu-style Full-App Tabs (`AppTabBridge` over blocking `logcat -b events`), focused 4-tier Adreno GPU (`540/640/740/840` + `Default`) & 14 curated device models with legacy auto-migration, and flexible instance deletion (`>=2` instances allows deleting any stopped instance including `default`).

### Phase 6H: 4-Tier GPU Hardening, Standard Handheld Compatibility & On-Demand Host Webcam Passthrough — ✅ COMPLETED (2026-12-10, Pre-Release / Beta)
- **Design Spec:** [2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md](../design/2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md)
- **Deep Plan:** [2026-12-09-phase-6h-gpu-hardening-app-compat-webcam.md](2026-12-09-phase-6h-gpu-hardening-app-compat-webcam.md)
- **Deliverables:** Standard non-Go handheld AOSP 16 profile (`handheld_core_hardware.xml`, `bp4a`/`REL` production properties, `512m` Dalvik heap, single-write `ro.config.low_ram`, idle-free `com.android.hardware.sensors` APEX), hardened 4-tier Adreno GLES/EGL/Vulkan metadata & IBO/Chromium text parity, Firefox `x86_64` `MessageQueue.next()` + `gpuservice` BPF-map abort + `hal_sensors_default` FMQ SELinux fixes, and on-demand `/dev/qiv_camera` (`QIV_DEV_CAMERA = 7`) + Windows Media Foundation V4 upright full-res webcam & draggable `WDA_EXCLUDEFROMCAPTURE` screen-region virtual camera.
- **Remaining Unsolved Items & Phase 7 Backlog:** Tracked in [BETA_STATUS_AND_BACKLOG.md](../BETA_STATUS_AND_BACKLOG.md).
