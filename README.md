# QivPlayer

A zero-bloat, paravirtualized Android-on-Windows emulator built in **C++23** on top of the **Windows Hypervisor Platform (WHPX)**, **ANGLE Direct3D 11**, and **Native Vulkan 1.3**, booting a stripped, GMS-free **Android 16 (AOSP 16 QPR2 / Baklava)** UI with **Digitalis ARM64 binary translation** directly into a zero-CPU-readback DXGI flip-model window.

## Current Status

**Pre-Release / Beta — Phases 0–5 + Phases 6A–6I + Phase 7A + Phase 7A.5 (Hardening) Complete (`0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, `0` CodeQL alerts, `275` Catch2 tests: `174` `~[hw]` + `101` `[hw]`).**  
All Roadmap Phases 0–7A and Phase 7A.5 (`W0–W6`, merged at `6bf75db`) are implemented and verified end-to-end under **`androidboot.selinux=enforcing`**.  
See **[Pre-Release / Beta Status, Known Issues & Backlog](docs/BETA_STATUS_AND_BACKLOG.md)** and **[Phase 7A.5 Proof Gate Evidence](docs/plans/phase-7a5/PROOF.md)** for the complete proof record: **[Phase 7A.5 Hardening](docs/plans/2026-12-12-phase-7a5-hardening.md)** (`W0–W6` merged via PR `#38` at `6bf75db`) closed 16 of 19 audit issues with evidence (`#6`, `#8`, `#9`, `#11`–`#18`, `#20`, `#22`–`#25`), leaving only owner-gated operational/key items (`#7`, `#10`, `#19`) open intentionally, and froze the guest/host ABI before standalone `QivAppCloner v1.0` integration (`fw.max_users=10` + `com.android.hardware.gatekeeper.nonsecure` vendor APEX), **[Phase 7B (Flagship App & Modern Game Compatibility, Graphics/Media Offload & HAL Realism Polish)](docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md)**, and **Phase 7C (`armeabi-v7a` 32-bit ARM binary translation & multilib support)**.

| Phase | Scope | Status | Verified Gate Results |
|---|---|---|---|
| **Phase 0** | Host Win32/D3D11/DXGI 1.3 + Dear ImGui Shell, DXGI↔Vulkan Interop Probe, WSL2 Linux 6.1 Build Lab | ✅ Completed | `3.51 MiB` (`<20 MiB`) pre-D3D11 WS, 120+ FPS flip-model, LUID-matched DXGI↔Vulkan keyed-mutex interop |
| **Phase 1** | Headless WHPX MicroVM (x2APIC, 64 MiB Slabs, ACPI MADT, 64-bit Linux Boot Protocol, COM1) | ✅ Completed | `<1.0 s` SMP Linux 6.1 boot, `<1.0%` idle CPU, `0` HLT exits, exact 64 MiB `PrivateUsage` commit/decommit |
| **Phase 2** | `qiv_bus` Shmem Bus (`WHvCreateNotificationPort` + `WHvCreateTrigger`), `qiv_blk` Async Storage, Loopback `qiv_adb` | ✅ Completed | EROFS + ext4 SHA-256 integrity, 100 MiB `adb push` (1 MiB frames), strictly `127.0.0.1:5555`, zero virtual NIC |
| **Phase 3** | `qiv_asg` 512 MiB Aperture, `emugen` Codegen, Host ANGLE D3D11 Backend & Zero-CPU-Readback DXGI Presentation | ✅ Completed | `≥120 FPS` spinning ES 3.0 triangle with zero CPU readback (`cpu_readback_count == 0`, one GPU-to-GPU copy per frame), `SIGKILL` cleanup |
| **Phase 4** | Stripped AOSP 16 (`android16-qpr2-release`) UI, Full ES 3.0 + `EGLImage` / Gralloc5 / HWC3 V3, `adbd` Shmem, `qiv_balloon` | ✅ Completed | **`4.66–5.09 s`** first GPU frame (`0` CPU readbacks), **`~7.3 s`** live / **`11.7–12.6 s`** CI cold boot to Launcher (`0` HLT exits), **`<1.0%`** idle CPU, **`127.0.0.1:5555`** `ro.adb.secure=1` `adb install`, **`-132 MiB`** host commit reclaim via `qiv_balloon` |
| **Phase 5** | Gaming Stack (Digitalis ARM64 + `berberis.pcache`, ASTC/ETC2→BC1/BC3/BC7, Native Vulkan 1.3 ICD, Raw Input `qiv_touch` + Navigation Toolbar, WASAPI Audio, `qiv_net` NAT) | ✅ Completed | **Digitalis ARM64** (`ro.product.cpu.abilist=x86_64,arm64-v8a`, Zygote `Threads: 1`), `QivArm64GameApk` (`arm64-v8a`-only, `11,300` JIT blocks `interp=0`, NEON `vqtbl1q_u8` `sum=120`), **`QIV_PCACHE_HIT`** + corrupt-cache recovery, **ASTC/ETC2→BC3/BC7** (44.5–51.1 dB PSNR, 79% VRAM saved, 0 RGBA8 expansion), **`vulkan.qiv.so`** Vulkan 1.3 ICD (`QIV_VK_TEST_ICD_OK`), live WASD + 360° touch + 48 kHz WASAPI audio + `eth0` NAT (`VALIDATED` + SSRF filter), crash-free Quickstep Recents, **`-128 MiB`** balloon reclaim, **`0.026%`** idle CPU, **`19.6 ms`** clean stop, **`0`** leaked Vulkan handles |
| **Phase 6A** | Consumer Android Experience (Clean `QivPlayer` Branding, Linux 6.1 `virt_wifi` Realistic Router SSIDs, AIDL V4 Virtual SIM, Chromium WebView + Browser2/Gallery2/Contacts + Native `QivAppCloner`, Multi-Instance `--manager` + Fluent Top Control Bar + Device Settings + 1-Click Read-Only Google Play Store Overlay) | ✅ Completed | `ro.product.model=QivPlayer` (zero `x86_64`), `wlan0@buried_eth0` `TRANSPORT_WIFI` (`Tenda_*`/`TP-Link_5G_*`/`ASUS_5G_*` + `10.0.2.15/24` + SSRF filter), Virtual SIM (`T-Mobile`/`310260`/`LTE`/`LOADED`), Chromium WebView `140.0.7339.4`, `Browser2` / `Gallery2` / `Contacts` / `QivAppCloner` (`USER_TYPE_PROFILE_CLONE` verified live), Multi-Instance `instance.lock` + template `userdata.ext4.img` untouched, **`0.195%`** idle CPU (`0` HLT exits, `0` readbacks), **`3.51 MiB`** pre-D3D11 WS, plus live verified **1-click Google Play Store** (`dl.google.com` WinHTTP + SHA-1 + headless microVM `qiv_blk3` read-only `overlayfs`, zero Google binaries in Git or base image) |
| **Phase 6B** | Core Reliability, Full RFC TCP NAT, Non-Blocking Boot Splash, Dynamic HWC3 Resolution/DPI, Out-of-Tree Chromium + AOSP Gallery2 & Working Play Store / Sign-In | ✅ Completed | **RFC sliding-window TCP NAT** (`20 MiB` WHPX download in **`1.6–3.6 s`** with exact SHA-256, `0` retransmits, strict RFC 1918/CGNAT/loopback/link-local SSRF), **non-blocking `BootWorker` + Fluent loading splash** (mid-boot cancel in `4 ms`, **`3.45 MiB`** pre-D3D11 WS, `interop_ok=true`), **dynamic HWC3 `1920x1080 @ 280 dpi`** + Per-Monitor V2 `SPI_GETWORKAREA` fitting, out-of-tree pinned **Upstream Chromium M153 (BSD-3-Clause, x86_64)** (`tools/sync_consumer_apps.sh`) + **AOSP `Gallery2` (Apache-2.0)**, standalone clean-room **`QivAppCloner`** repo, strict LIFO WHPX teardown (`0` `vid.sys` hangs), live Play Store + Sign-In (`play_colors=63`, `signin_colors=63`), **`0.16–0.31%`** idle CPU, **`0`** readbacks |
| **Phase 6C** | Fluent GUI Overhaul (`SegoeIcons.ttf` Chrome, 40 px Top Bar + Collapsible 44 px Right Quick-Tool Dock, Live-Thumbnail Device Manager & Batch Stop, End-to-End Display/Performance Settings, Visual Drag-and-Drop Keymap Editor) | ✅ Completed | **`SegoeIcons.ttf`** PUA iconography + ASCII fallback, DPI-scaled `segoeui.ttf`/`seguisb.ttf`, **40 px Fluent top bar** (Rotate, Screenshot, APK, Keymap, Instances, Settings, More) + **collapsible 44 px right quick-tool dock** (compositor + `RawInputBridge` right-inset synced), atomic **`320x180` WIC `thumb.png`** + bounded D3D11 **`ThumbnailCache`**, cross-process **`Local\QivPlayer_Stop_*`** graceful Batch Stop, **letterbox-aware visual drag-and-drop `KeymapEditor`** with hot-reloaded JSON profiles, **`3.56 MiB`** pre-D3D11 WS (`<20 MiB`), **`0.000%`** idle CPU, **`0`** readbacks |
| **Phase 6D** | Dual-Target Scaling (≤8 GB Laptop vs ≥16 GB Desktop Profiles), Persistent Shader Cache, Full BISE ASTC Expansion, Universal Multi-Res Responsive UI & `Launcher3QuickStep`, `SELinux Enforcing` Audit & Laptop/Desktop Soak Gates | ✅ Completed | **3-tier hardware scaling** (Low/Standard/High RAM + `<9 GiB` slab-pin hard block + minimize-aware unpinning), **256 MiB persistent LRU `ShaderDiskCache`** (ANGLE `EGL_ANDROID_blob_cache` + Vulkan `VkPipelineCache`, per-LUID/driver bucketing), **full Khronos BISE ASTC LDR→BC7** GPU compute transcoder (1–4 partitions, dual-plane, all 12 LDR CEMs, checksummed DXBC disk cache), **universal Auto-DPI** + responsive Fluent UI + `F11` Fullscreen / Always-on-Top / Quick Mute / `Save & Restart` + 4-tap supersampled downscaling, full **`Launcher3QuickStep`** + **`androidboot.selinux=enforcing`** (0 `permissive` hacks, 0 QivPlayer AVCs) verified across **5-res matrix** (`540p`, `720p`, `1080p@120Hz`, `1080x1920 Portrait`, `1440p@120Hz`), 64 MiB 4K wire packet cap, **`3.52 MiB`** pre-D3D11 WS, and **Laptop 4 GB Job-cap (`peak_rss=1220 MiB`, `slabs=16→9`) + Desktop 1440p/4K 120 FPS (`p99=3.62–4.84 ms`, `0.000%` idle CPU, `0` readbacks)** soak gates (`tools/run_soak_gate.ps1`) |
| **Phase 6E** | Native Video Playback (Gralloc5 YUV420 + Codec2 `mediaswcodec`), Grow-Only NTFS Sparse Storage (`16–128 GB` + Offline `resize2fs`), WHPX Reboot/Shutdown Traps & Rotate Reliability, Verified OEM Device/GPU Identity (Option A), Fluent Device Settings & Force Discrete GPU | ✅ Completed | **Gralloc5 YUV420 (`YU12`/`YV12`/`NV21`)** BT.709/BT.601 multi-plane upload + AOSP **`media.swcodec`** (`c2.android.{avc,hevc,vp8,vp9,av1,aac}.decoder`, `0` AVCs) + `ro.config.low_ram=false` at ≥3 GB RAM, **grow-only NTFS sparse `userdata.ext4.img`** (offline pre-mount `qiv_resize_data` + `e2fsck`/`resize2fs`), **WHPX reboot/shutdown traps** (`--wait-pid` + Landscape↔Portrait rotate reset), **Option A verified OEM identity** & categorized Fluent Settings (`IDXGIFactory6` Force Discrete GPU), **`<1.0%`** idle CPU, **`0`** readbacks, **`0`** AVCs |
| **Phase 6F** | Virtual GPU Tiers, IBO Shadow Cache & Skia Text Fix, Decimal Storage Buckets (`64/128/256 GB` + `nodelalloc`), AIDL Codec2 + Clearkey DRM, Local-Owner CPIO ADB Auto-Auth, `release-keys` + `su` Removal & GPLv3-Free Consumer Apps | ✅ Completed | **GLES IBO shadow cache** (zero blank Skia text across all Adreno tiers), **decimal storage sizing + ext4 `project,quota` in-place migration** (`tune2fs` + `nodelalloc` fixing `Gallery2` & Android 16 `vold::PrepareAppDirFromRoot`), **AIDL Codec2 + Clearkey DRM** live H.264/AAC playback, **local-owner CPIO `/adb_keys` auto-auth** (`ro.adb.secure=1`), **Upstream Chromium M153 (BSD-3-Clause, `DevicePolicyEngine` `BrowserSignin=0`)** + AOSP **`Gallery2`**, **`Camera2` + AIDL `EmulatedCamera`**, **`Contacts`**, **`StorageManager`**, **`WallpaperPicker2`**, **`SettingsIntelligence`** |
| **Phase 6G** | Independent Multi-Device Manager & Resizable Settings OS Windows, Full-App Tabs & Focused 4-Tier Adreno GPU Catalog | ✅ Completed | **Standalone Multi-Device Manager** as default `qivplayer.exe` launch hub (`--instance <id>` boots emulator directly), **independent resizable Device Settings OS window** (`--settings --instance <id>`) with `Local\` session singletons + live `Reload`/`Restart`/`Save & Start` IPC + shared `ui_prefs.json` Light/Dark sync, **on-demand zero-idle-CPU rendering** (`<0.5%` CPU, `<=80 MiB` Private WS), **Full-App Tabs** (`[ Home ] [ Gallery × ] [ Camera × ] ...`) driven by blocking `logcat -b events` (`AppTabBridge`, `<1.0%` idle CPU, narrow Portrait overflow), and **focused 5-GPU (`Default` + Adreno `540/640/740/840`) / 14-model catalog** with non-destructive legacy `instance.json` auto-migration. Catalog superseded by Phase 6I. |
| **Phase 6H** | 4-Tier Adreno GPU Hardening, Standard Handheld Play Store & Chrome/Firefox/gpuservice Compatibility, and On-Demand Windows Webcam + Screen-Region Virtual Camera | ✅ Completed | **Non-Go standard handheld AOSP 16 profile** (`handheld_core_hardware.xml` + GPS/Sensors/Camera/WebView/PiP + idle-free `com.android.hardware.sensors` APEX + single-write `ro.config.low_ram` + `512m` Dalvik heap), **hardened 4-tier Adreno GLES/EGL/Vulkan stack** (clean `GL_VERSION`, Qualcomm `0x5143` / tier `deviceID`, honest extensions, `EGL_KHR_no_config_context`, `EGL_EXT_buffer_age`, `EGL_SYNC_NATIVE_FENCE_ANDROID` + 5-mode live HW matrix `ink=6132`), **Firefox `x86_64` `MessageQueue.next()` `@UnsupportedAppUsage`** + **`gpuservice` BPF-map abort fix** + **`hal_sensors_default` FMQ SELinux rule**, and **on-demand `/dev/qiv_camera` (`QIV_DEV_CAMERA`)** + runtime-loaded Windows Media Foundation webcam & draggable `WDA_EXCLUDEFROMCAPTURE` screen-region virtual camera (live switchable in Settings & `...` menu, `rgb=(13,237,237)` verified in `Camera2` JPEG, `0.0 ms` host stop release, `0.117–0.898%` idle CPU, `0` HLT exits, `0` readbacks, `0` AVCs) |
| **Phase 7A** | Full Vulkan 1.3 Paravirtual Pipeline, Dual-Path Renderer & Digitalis ARM64 Runtime Hardening | ✅ Completed | **Hybrid Vulkan 1.3 paravirtual pipeline** (`vulkan.qiv.so` v2 protocol + opcode-hash handshake, batched `QivVkCmdRecorder` + `/dev/qiv_asg` `kAsgFlagVulkanStream` ↔ host `VulkanBackend` / `VulkanWireDecoder` / `SPIRV-Tools` validator / `VulkanResourceTable` + `VulkanSyncThread` async fences/timeline semaphores + non-blocking DXGI↔Vulkan shared-texture presentation with zero CPU readback and one GPU-to-GPU copy per frame + app-thread bounded present wait), **ASTC/ETC2/EAC R11/RG11→BC1/BC3/BC4/BC5/BC7** GPU compute transcoding, **SKU-gated** `/vendor/etc/permissions/sku_vk/` Vulkan XMLs (`ro.boot.product.vendor.sku=vk\|angle`) + **hardened Digitalis ARM64** (`0` hot-path `logd` spam, v2 Hot-PC Gear-2 `qiv_pcache`, `zygote64` `Threads: 1`), verified live on `NVIDIA GeForce RTX 3060` (`QivVk3DTestApk` `x86_64` + `arm64-v8a`: `submissions=256`, `transcoded=4`, `x86_diff=921588`, `arm_diff=921560`, `SIGKILL` `active_sessions=0`, **`0.781%`** idle CPU, **`0`** HLT exits, **`0/0`** readbacks, **`25.5 ms`** clean stop, **`0`** leaked Vulkan handles, **`0`** AVCs, ANGLE-only `zero_gpu_degrade=1` `stop=32.1 ms`) + **5-mode GPU non-regression** (`default` + `adreno_540/640/740/840` `ink=6132`, `0` AVCs) + **Linux `libFuzzer` & Mesa Lavapipe validation CI** |
| **Phase 7A.5** | Hardening ([Design](docs/design/2026-12-12-phase-7a5-hardening-design.md), [Plan](docs/plans/2026-12-12-phase-7a5-hardening.md), [Issue Map](docs/plans/phase-7a5/ISSUE-MAP.md), [Proof Gate](docs/plans/phase-7a5/PROOF.md)) | ✅ Completed (`6bf75db`, PR `#38`) | `W0–W6` merged (`3efa9d1`, `9b36703`, `385a0aa`, `43e3f16`, `91b7ddc`, `838192c`, `a5469d5`, `6bf75db`); `W6` proof gate passed (`5906407`, `PROOF.md`): `dEQP-VK.info.*` `17/19` (`device_mandatory_features` **Pass**) + `dEQP-VK.api.smoke.*` `6/6` Pass; 3 real third-party `arm64-v8a` Vulkan apps (`Sascha gears`, `Godot 4.8`, `Khronos Sponza`) 60 s PASS (`0` stderr); `8.41` CPU-h Lavapipe+VVL oracle (`50.0M` units) + `0.54` CPU-h fast (`33.8M` units) `0` findings (`106` fixed / `0` open / `0` waived, `73.75%`/`71.11%` line coverage); `11/11` hosted CI & CodeQL PASS (`Windows x64 ASan & Clang-Tidy` `pass`), clean unsigned Release package `#15` (`14/14` verified, bundled ANGLE boot), `19/19` `user-dryrun` + `shipping` kernel PASS (`0` test-cert violations), and quiet D16 `dev` + 15m laptop/desktop soak gates (`handles -19 / -5`, `p99=3.60 ms`, `0.000%–0.586%` idle, `0` readbacks). Closed 16/19 issues (`#6`, `#8`, `#9`, `#11`–`#18`, `#20`, `#22`–`#25`); owner-only `#7` (`D14`/`D7`), `#10` (`D8` real keys), and `#19` (Digitalis mirror/attestation/`D12`) remain open intentionally; owner finalized `D2` (ANGLE D3D11 default / Vulkan 1.2 opt-in until Phase 7B.6) and promoted `aosp16-w6-dev` to live `aosp16` |
| **Phase 6I** | GPU tiers v2 and device catalog: three Adreno tiers (710, 740, 840), eight devices, Custom GPU, new instances start as Galaxy S23 Ultra with Adreno 740 ([Design](docs/design/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog-design.md), [Plan](docs/plans/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog.md)) | ✅ Completed | Merged as `f24d2d8` (PR `#28`) and promoted to live stage (`pre-w1-6i-f24d2d8` backup saved); replaces the five-GPU / fourteen-device catalog with three Adreno tiers (`710`, `740`, `840`), eight devices, and `Custom...` GPU (including Pixel XL / `Adreno (TM) 530` guest metadata), verified on `5ad3a38` (`42 of 43` in-session + `[phase4][hw]` `10/10` D16 quiet under D27, UI accepted) |
| **Phase 7B** | Flagship App & Modern Game Compatibility, Graphics/Media Offload, HAL Realism, Android 17 Readiness & Optional `QivRoot` Companion Integration ([Plan](docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md), [QivRoot Workstream](docs/plans/phase-7b/7B8-QIVROOT-WORKSTREAM.md)) | 🔄 In Progress (`7B.0`–`7B.3` ✅ merged & promoted; `7B.4` next) | Starts from the frozen Phase 7A.5 ABI (**`QIV_ASG_VERSION=2`**, **`QIV_VK_WIRE_PROTOCOL_VERSION=4`**, **`QIV_VK_OPCODE_TABLE_HASH=0x4794dda3ad649715`**, **`QIV_GRALLOC_HANDLE_NUM_INTS=12`**, `renderControl_qiv_opcodes.h` SHA-256 `b88860b288254e44c32025a48db300898b0a33c531bda9016d3928014b20418a`): ✅ **`7B.0`** Play Store triage & IPv6 instant fallback; ✅ **`7B.1`** Digitalis ARM64 / 4 KB+16 KB / WebView audit; ✅ **`7B.2`** Virtual GNSS (GPS) HAL (`android.hardware.gnss-service.qiv`); ✅ **`7B.3`** realistic Battery (`health-service.qiv`), on-demand MEMS Sensors, bidirectional WASAPI Microphone + `FAST` 10 ms audio & Sound Settings UX; ⏳ **`7B.4`** multi-mode 60/90/120/144 Hz HWC3 + truthful color/HDR/orientation metadata + host VBlank + standard DPI/20:9 + runtime rotate + P-core pacing + zero-idle AIDL Thermal & ADPF Power HALs + Display/FPS Settings UX; ⏳ **`7B.5`** Codec2 → Windows D3D11VA/MF hardware video decode+encode; ⏳ **`7B.6`** sandboxed `qiv_gpu_worker.exe` + per-UID `VkDevice` unlocking honest Vulkan 1.3, ES 3.1/3.2, `SkiaVK` & optional `memtrack`, cross-vendor GPU routing & `qiv_blk` TRIM; ⏳ **`7B.7`** flagship app fixes (`com.android.chrome`), AIDL Camera Provider migration (eliminating last HIDL HAL) + QR/MP4 injection, voice `AudioEffect`, interactive Virtual Location map picker & Developer Options; ⏳ **`7B.8`** opt-in per-instance developer root access (`QivRoot` companion integration & Magisk qualification, stock stays unrooted); ⏳ **`7B.9`** Phase 7B Exit Gate |
| **Phase 7C** | `armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support *(renamed from old Phase 7B)* | ⏳ Planned | Starts after Phase 7B on the frozen ABI for legacy 32-bit-only ARM apps and games |

## Architecture Pillars

1. **Minimal WHPX MicroVM & 3-Tier Hardware Scaling (`host/vmm/`, `host/devices/`)** — Direct 64-bit Linux Boot Protocol boot of a stripped monolithic `x86_64` Linux `6.1.193` LTS kernel (zero PCI/USB/BT/NFC/DRM/ALSA/KSM bloat; includes minimal `CONFIG_VIRT_WIFI` + custom `virt_wifi.ssid=` cmdline patch) with in-hypervisor x2APIC emulation, Hyper-V TSC/APIC enlightenments, lock-free SPSC shared-memory rings, `WHvCreateNotificationPort` zero-exit doorbells, `WHvCreateTrigger` async IRQs, 3-tier hardware scaling (`LowRamLaptop` ≤8 GiB / `StandardDesktop` / `HighEndDesktop` ≥16 GiB) with `<9 GiB` slab-pin hard block and minimize-aware slab unpinning, and a 64 MiB chunked `MEM_RESERVE` / `MEM_COMMIT` / `WHvUnmapGpaRange` + `MEM_DECOMMIT` slab allocator coordinated with the guest `qiv_balloon` driver.
2. **Zero-CPU-Readback Graphics, Opt-In Vulkan Preview, Persistent Shader Cache & Full BISE ASTC/ETC2/EAC Transcoding (`host/gfx/`, `common/gfx_proto/`, `common/generated/vk/`, `guest/android/hardware/qiv/vulkan/`)** — 156-opcode `emugen` ES 3.0 + `EGLImage` forwarding plus a hybrid Khronos `vk.xml`-generated + bounded hand-authored Vulkan paravirtual wire layer (`tools/gen_vk_codecs.py`, `vk_wire_codec.hpp`, `VulkanWireDecoder`, `VulkanResourceTable`, 64 MiB wire packet cap). Defaults to **ANGLE Direct3D 11** (`--gfx-backend auto|angle`, reporting `0` Vulkan GPUs with zero misrouted packets and no `android.hardware.vulkan.*` features); **Native Vulkan 1.2** is currently an **opt-in preview** (`--gfx-backend vulkan` or Settings → `Vulkan (Preview)`, with automatic fallback to ANGLE when Vulkan interop is unavailable) per owner decision `D2` until Phase 7B.6 (`qiv_gpu_worker.exe` per-UID `VkDevice`). Vulkan preview runs via dynamically loaded `vulkan-1.dll`, `VulkanSyncThread` async fence/timeline-semaphore completion with zero `vkQueueWaitIdle`, DXGI↔Vulkan shared-texture presentation (zero CPU readback with one GPU-to-GPU copy per frame), and guest batched `/vendor/lib64/hw/vulkan.qiv.so`, alongside **ANGLE Direct3D 11** for GLES 3.0. Includes a 256 MiB LRU per-LUID/driver **`ShaderDiskCache`** (ANGLE `EGL_ANDROID_blob_cache` + Vulkan `VkPipelineCache`) and host D3D11 `cs_5_0` compute shaders (`TextureTranscoder`) with full Khronos ASTC LDR BISE + ETC2 + EAC R11/RG11 decoding into **BC1/BC3/BC4/BC5/BC7** (79% VRAM savings, zero RGBA8 VRAM expansion, `cpu_readback_count == 0`, `live_vk_handle_count == 0`).
3. **Consumer AOSP 16 (`SELinux Enforcing`) + Full `Launcher3QuickStep` + Virtual Wi-Fi & SIM + Hardened Digitalis ARM64 + Optional 1-Click Play Store Overlay (`guest/android/`)** — Pinned `android16-qpr2-release` (`BUILD_ID=BP4A.251205.006`, Baklava) booting under **`androidboot.selinux=enforcing`** with minimal least-privilege vendor + `system_ext` policies (dedicated `qiv_boot_setup` coredomain, `gpuservice` `/dev/qiv_asg` access, zero `permissive` domains), full **`Launcher3QuickStep`** (adaptive tablet/desktop `6x5` at ≥900p landscape and phone `5x5` on Portrait / `<900p`), clean `PRODUCT_MODEL := QivPlayer`, dynamic HWC3 resolution/Auto-DPI/refresh (`ro.boot.qiv_{width,height,dpi,refresh_hz}`), hardened **Digitalis** ARM64 native bridge (`libberberis_arm64.so` + `libberberis_proxy_libvulkan.so`, single-threaded Zygote `Threads: 1`, silenced hot-path `logd`, single `binfmt_misc` mount, real v2 Hot-PC Gear-2 per-UID `qiv_pcache`), virtual Wi-Fi (`virt_wifi` `wlan0` wrapping `buried_eth0` with CSPRNG realistic home-router SSIDs), event-driven AOSP 16 `minradio` AIDL V4 Virtual SIM (`T-Mobile` / `310260` / `LTE`), Chromium WebView (`140.0.7339.4`), and modular out-of-tree Soong staging (`..\qiv-deps\apps\{user,priv}\` via `tools/sync_consumer_apps.sh`) for SHA-256-pinned **Upstream Chromium (`org.chromium.chrome`, M153 BSD-3-Clause x86_64, sign-in disabled via Android `DevicePolicyEngine`)** alongside AOSP **`Gallery2`**, **`Camera2` + AIDL `EmulatedCamera`**, **`Contacts`**, **`StorageManager`**, **`WallpaperPicker2`**, and **`SettingsIntelligence`** (all Apache-2.0), plus optional standalone companion apps such as **`QivAppCloner` v1.0** (10-user quota `fw.max_users=10` and `com.android.hardware.gatekeeper.nonsecure` vendor APEX with least-privilege SELinux `hal_gatekeeper_service` policy). Base `system.erofs.img` ships **100% GMS-free** without proprietary Google applications or services. Experimental Google Play integration is **disabled in public production (`Release`) builds** pending licensing review (`QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=OFF`); internal developer builds allow explicit-consent opt-in testing only where permitted by applicable licenses (see [Owner Identity & Play Flow Policy](docs/legal/identity-and-play-flow.md)).
4. **Standalone Multi-Device Manager, Independent Settings OS Window, Full-App Tabs & Low-Latency Gaming I/O (`host/app/`, `host/shell/`, `host/input/`, `host/devices/qiv_{touch,audio,net}.*`)** — Launching `qivplayer.exe` opens the standalone **Multi-Device Manager** hub (live-thumbnail card grid, exclusive `instance.lock`, cross-process graceful Batch Stop, per-instance sparse `userdata.ext4.img`, MAC/SSID/IMEI/ADB port, safe `gms_ever_booted` detach guard, flexible deletion allowing any powered-off instance—including `default`—to be deleted whenever at least one other instance remains); **Device Settings** opens in its own resizable OS window (`--settings --instance <id>`) with `Local\` session singleton focus, live `Reload`/`Restart`/`Save & Start` IPC sync, shared `ui_prefs.json` Light/Dark theme, three Adreno GPU tiers (`710`, `740`, `840`) + `Custom...` GPU and eight curated matching device models (retaining Samsung Galaxy S23 Ultra + Adreno (TM) 740 as the default reference profile under `PresetsOptIn` policy, booting neutral `QivPlayer` identity until explicitly opted in; see [GPU Tiers & Device Models](docs/GPU_TIERS_AND_DEVICES.md) and [NOTICE.md](NOTICE.md)), and on-demand `MsgWaitForMultipleObjectsEx` rendering (`0.0%` idle CPU); emulator windows feature **Full-App Tabs** (`[ Home ] [ App 1 × ] [ App 2 × ]`) backed by a zero-idle-CPU event-driven `AppTabBridge`, off-thread cancellable `BootWorker` with Fluent loading splash, Per-Monitor V2 `WM_DPICHANGED` + `SPI_GETWORKAREA` fitting, 4-tap supersampled downscaling, visual drag-and-drop `KeymapEditor`, Win32 Raw Input multi-touch keymapper, lock-free WASAPI `IAudioClient3` audio, and driverless `qiv_net` RFC TCP/UDP/DHCP NAT with table-driven host-address SSRF filtering, LRU class-based flow eviction, new-flow rate budgets, symmetric connected UDP sockets (one host ephemeral port per destination so unsolicited stray datagrams are dropped by the OS stack; client-server traffic is unaffected while peer-to-peer UDP hole punching falls back to relays), and a connected DNS forwarder with CSPRNG transaction-ID randomization and strict sender/question reply matching.

## Repository Layout

```text
QivPlayer/
├── common/
│   ├── include/qiv/abi/     # Dual-licensed C11/C++23 ABI headers (ring, bus, blk, adb, asg, balloon, touch, audio, net, camera)
│   ├── include/qiv/gfx/     # Wire packet validator wrapper, ring IOStream, overflow-safe ES 3.0 pixel_bounds.hpp
│   ├── gfx_proto/           # emugen protocol definitions (renderControl_qiv, egl_qiv, gles2_qiv)
│   └── generated/           # Auto-generated emugen GLES codecs (gfx/) and Khronos vk.xml codecs (vk/)
├── host/
│   ├── app/                 # qivplayer.exe CLI (--manager, --instance, --install-gms, --net-mode, --gfx-backend), BootWorker, InstanceManager, GmsOverlayInstaller
│   ├── devices/             # QivBlk, QivAdb (127.0.0.1:<port>), QivAsg, QivBalloon, QivTouch, QivAudio (WASAPI), QivNet (RFC TCP/UDP NAT), QivCamera (MF Webcam + Screen Region)
│   ├── gfx/                 # AngleBackend, VulkanBackend, VulkanWireDecoder, VulkanResourceTable, VulkanSyncThread, ShaderDiskCache (256 MiB LRU), TextureTranscoder (BISE ASTC/ETC2/EAC cs_5_0), RenderThread, InteropProbe
│   ├── input/               # RawInputBridge (Win32 Raw Input + top-bar/dock guard + F11/F12 hotkeys), 2-state InputMapper, JSON KeymapProfile
│   ├── shell/               # Win32Window (Per-Monitor V2 DPI, F11 Fullscreen, Always-on-Top), D3D11SwapChain, D3D11Compositor (4-tap supersampling), Fluent Dear ImGui Shell, WIC PNG & ThumbnailCache
│   ├── vmm/                 # WHPX partition, vCPU manager, 64 MiB SlabAllocator (minimize-aware pin/unpin), AsgAperture, ACPI/boot/UART/IOAPIC, QivBus (strict LIFO teardown)
│   └── tests/               # Catch2 v3 unit, sanitizer, live WHPX Phase 0–7A.5 verification gates & Laptop/Desktop soak gates (275 Catch2 tests)
├── guest/
│   ├── initramfs/           # Headless Linux microVM GMS overlay packer (qiv_super_scan LpMetadata parser + gms_packer_init.sh)
│   ├── kernel/              # Stripped Linux 6.1 LTS fragment, virt_wifi.ssid patch, built-in drivers/qiv/* (bus, blk, adb, asg, balloon, touch, audio, net, camera)
│   ├── libs/qiv_gfx/        # Guest /dev/qiv_asg client (per-thread & process-shared locks) and GLClientState
│   ├── android/             # Stripped AOSP 16 device/qiv/qivplayer/, Gralloc5/HWC3/EGL/GLESv2/Audio/Vulkan/Wi-Fi/Radio HALs, adbd & Digitalis patches
│   └── tests/               # BusyBox initramfs (with qiv_wifi_connect), qiv_adbd, gles_triangle, QivTestApk, QivVkTestApk, QivVk3DTestApk (x86_64 + arm64-v8a), QivArm64GameApk
├── tools/                   # PowerShell build/CI/codegen/NVMe AOSP setup & WSL2 Linux/Docker AOSP/Digitalis sync & build scripts
├── docs/                    # Beta status/known-issues backlog, architecture specs, master roadmap, and Phase 0–7A plans
└── .github/                 # CI (with required CI Gate), CodeQL & Dependabot (releases published manually)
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

# Run full local CI (Linux hygiene/SPDX/ShellCheck/Clang ASan+UBSan, Windows relwithdebinfo + ASan, clang-tidy, 275 Catch2 tests)
.\tools\ci-check.ps1

# Optional: Run automated Phase 6D Laptop 4 GB Job-Cap & Desktop 1440p/4K 120 FPS Soak Gates (CSV + JSON reports)
.\tools\run_soak_gate.ps1 -Mode both -Minutes 2        # Quick 2-minute smoke gate
.\tools\run_soak_gate.ps1 -Mode both -Minutes 120      # Full 2-hour unattended soak gate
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

# Sync pinned AOSP 16 QPR2 + Digitalis ARM64 + SHA-256 verified upstream Chromium APK (BSD-3-Clause, into ../qiv-deps/apps/user/) and build images
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/sync_aosp16.sh && bash tools/sync_digitalis.sh && bash tools/sync_consumer_apps.sh && bash tools/build_aosp16.sh -j 12"
```

### 5. Launch Multi-Device Manager, Standalone Settings, Consumer AOSP 16 & Optional 1-Click Play Store
```powershell
# Open the standalone Multi-Device Manager hub (default launch — zero VM until you click Start)
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe

# Or open the independent Device Settings OS window for any instance
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --settings --instance default

# Or launch a specific Android 16 instance directly (auto-resolves ..\qiv-deps\stage\aosp16 + Fluent Top Bar with Full-App Tabs + Dock)
#   --instance <id>                 (managed instance ID; e.g. "default")
#   --net-mode wifi|ethernet        (default: wifi via virt_wifi + realistic router SSID)
#   --android-profile low|desktop   (low = 2 vCPU / 2 GB; desktop = 4+ vCPU / 4+ GB)
#   --gfx-backend auto|angle|vulkan|software (default 'auto' uses ANGLE D3D11; 'vulkan' is an opt-in preview until the Phase 7A.5 proof gate passes, with automatic fallback to ANGLE)
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --instance default

# Experimental (internal developer builds only; disabled in public Release builds pending licensing review):
# Fetch/import compatible Google Play components where permitted by applicable licenses (zero Google files in Git):
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --install-gms --accept-gms-disclaimer

# Controls inside the QivPlayer window:
#   - Responsive DPI-scaled Fluent Top Bar + collapsible Right Quick-Tool Dock: Back, Home, Apps (Recents), Aim, Vol+/Vol-, Quick Mute, Rotate, Screenshot, Install APK, Visual Keymap Editor, Always-on-Top, Fullscreen, Google Play, Devices, Settings (with Save & Restart), More
#   - F1  : Toggle UI_CURSOR_FREE (mouse click/drag/scroll) <-> AIM_LOCKED (WASD thumbstick + 360° Raw Input camera)
#   - F2  : Toggle Host Telemetry HUD (FPS, p99, GPU backend, Shader Cache hits/MiB, VkPipelineCache, ASTC/ETC2 VRAM saved, Slab Pinning, Balloon reclaim, Hardware Tier)
#   - F11 : Toggle Borderless Fullscreen (hides window chrome cleanly; restores previous geometry)
#   - F12 : Capture PNG screenshot into %USERPROFILE%\Pictures\QivPlayer\

# In another terminal (strictly 127.0.0.1:<instance_port>, ro.adb.secure=1)
adb connect 127.0.0.1:5555
adb -s 127.0.0.1:5555 install -r "..\qiv-deps\stage\aosp16\qiv_arm64_game_apk.apk"
adb -s 127.0.0.1:5555 shell am start -n com.qivplayer.arm64game/android.app.NativeActivity
```

## CI/CD & Manual Releases

QivPlayer runs automated verification under [`.github/`](.github/), while release builds are packaged and published manually when ready:

- **Continuous Integration ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)):** Path-filtered PR & `main` verification covering SPDX/LF/ADB loopback hygiene, YAML validation, ShellCheck, PSScriptAnalyzer, Gitleaks, Linux Clang ASan+UBSan (`libFuzzer` Vulkan decoder fuzzing + Mesa Lavapipe `VK_LAYER_KHRONOS_validation`), Linux 6.1 guest kernel + BusyBox + GMS packer initramfs, Windows `clang-cl` (`debug` / `relwithdebinfo` / `release` `/W4 /WX` with JUnit test reports), Windows ASan + `clang-tidy` (`0` warnings), and an always-running **`CI Gate`** job for GitHub Branch Protection.
- **Security Analysis ([`.github/workflows/codeql.yml`](.github/workflows/codeql.yml)) & Dependency Updates ([`.github/dependabot.yml`](.github/dependabot.yml)):** Weekly & push/PR C/C++ `security-extended` CodeQL scanning plus automated weekly GitHub Actions updates.
- **Manual Release Packaging ([`tools/package_release.ps1`](tools/package_release.ps1)):** Automated GitHub preview/release publishing workflows are intentionally removed; portable builds and checksums are packaged locally and published manually only when explicitly verified.

## Documentation

- **[Pre-Release / Beta Status, Known Issues & Backlog](docs/BETA_STATUS_AND_BACKLOG.md)**
- **[GPU Tiers and Device Models](docs/GPU_TIERS_AND_DEVICES.md)**
- **[Identity Presets & Play Flow Owner Policy Record](docs/legal/identity-and-play-flow.md)**
- **[Legal, Copyright & Trademark Notices](NOTICE.md)**
- [Architecture & Engineering Design Specification](docs/design/2026-12-05-qivplayer-architecture-design.md)
- [Master Engineering Roadmap (Phases 0–6H)](docs/plans/2026-12-05-roadmap-phases-0-to-6.md)
- [Phase 0 Plan: Host Shell & Build Lab](docs/plans/2026-12-05-phase-0-host-shell-and-build-lab.md)
- [Phase 1 Plan: Headless WHPX Kernel Boot](docs/plans/2026-12-05-phase-1-headless-whpx-kernel-boot.md)
- [Phase 2 Plan: Paravirtualized Shmem Bus, Storage & ADB](docs/plans/2026-12-05-phase-2-shmem-bus-storage-and-adb.md)
- [Phase 3 Plan: Spinning ANGLE Triangle](docs/plans/2026-12-05-phase-3-spinning-angle-triangle.md)
- [Phase 4 Plan: Stripped AOSP 16 UI & Developer MVP](docs/plans/2026-12-05-phase-4-stripped-aosp16-ui-and-dev-mvp.md)
- [Phase 5 Plan: Gaming Stack — Input, Audio, Net Proxy, BC Transcoding, Vulkan & Digitalis ARM64](docs/plans/2026-12-06-phase-5-gaming-stack.md)
- [Phase 6A Design Specification: Consumer Android Experience & Fluent Multi-Instance Shell](docs/design/2026-12-07-phase-6a-consumer-android-design.md)
- [Phase 6A Plan: Consumer Android Experience](docs/plans/2026-12-07-phase-6a-consumer-android.md)
- [Phases 6B–6D Master Design Specification: Core Reliability, Fluent GUI Overhaul & Dual-Target Scaling](docs/design/2026-12-07-phase-6b-6c-6d-master-design.md)
- [Phase 6B Plan: Core Reliability, Full TCP NAT, Play Store, Dynamic Display & Real Consumer Apps](docs/plans/2026-12-07-phase-6b-core-reliability-tcp-playstore-display-apps.md)
- [Phase 6C Plan: Modern Windows 11 Fluent GUI Overhaul & Visual Keymap Editor](docs/plans/2026-12-08-phase-6c-fluent-gui-and-keymap-editor.md)
- [Phase 6D Plan: Dual-Target Scaling, Persistent Shader Cache, Full BISE ASTC, Multi-Res Launcher3QuickStep, SELinux Enforcing & Soak Gates](docs/plans/2026-12-08-phase-6d-scaling-cache-astc-selinux-soak.md)
- [Phase 6E Design Specification: Media Playback, Sparse Storage, Reboot/Rotate Reliability, Verified Device/GPU Identity & Fluent Settings](docs/design/2026-12-08-phase-6e-media-storage-identity-settings-design.md)
- [Phase 6E Plan: Media Playback, Sparse Storage, Reboot/Rotate Reliability, Device/GPU Identity & Settings](docs/plans/2026-12-08-phase-6e-media-storage-identity-settings.md)
- [Phase 6F Design Specification: Tiered Virtual GPUs, Skia Text Fix, Media & App Stability, Decimal Sparse Storage & CodeQL Fixes](docs/design/2026-12-09-phase-6f-gpu-tiers-media-storage-stability-design.md)
- [Phase 6F Plan: Tiered Virtual GPUs, Skia Text Fix, Media & App Stability, Decimal Sparse Storage & CodeQL Fixes](docs/plans/2026-12-09-phase-6f-gpu-tiers-media-storage-stability.md)
- [Phase 6G Design Specification: Independent Multi-Device Manager & Settings OS Windows, Full-App Tabs & Curated 4-Tier GPU Catalog](docs/design/2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md)
- [Phase 6G Plan: Independent Manager & Settings Windows, Full-App Tabs & Focused 4-Tier GPU Catalog](docs/plans/2026-12-09-phase-6g-multiwindow-manager-app-tabs-gpu-catalog.md)
- [Phase 6H Design Specification: 4-Tier GPU Hardening, Full App Compatibility & Real Host Webcam Passthrough](docs/design/2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md)
- [Phase 6H Plan: 4-Tier GPU Hardening, App Compatibility & On-Demand Host Webcam](docs/plans/2026-12-09-phase-6h-gpu-hardening-app-compat-webcam.md)
- [Phase 7A Design Specification: Full Vulkan 1.3 Paravirtual Pipeline & Digitalis ARM64 Runtime Hardening](docs/design/2026-12-10-phase-7a-vulkan-13-and-digitalis-runtime-design.md)
- [Phase 7A Plan: Full Vulkan 1.3 Paravirtual Pipeline & Digitalis ARM64 Runtime Hardening](docs/plans/2026-12-10-phase-7a-vulkan-13-and-digitalis-runtime.md)
- [Phase 7A.5 Hardening Design](docs/design/2026-12-12-phase-7a5-hardening-design.md)
- [Phase 7A.5 Hardening Implementation Plan](docs/plans/2026-12-12-phase-7a5-hardening.md)
- [Phase 7A.5 Issue Closure Map](docs/plans/phase-7a5/ISSUE-MAP.md)
- [Phase 7A.5 Proof Gate Evidence](docs/plans/phase-7a5/PROOF.md)
- [Phase 6I Design Specification: GPU Tiers v2 and Device Catalog](docs/design/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog-design.md)
- [Phase 6I Plan: GPU Tiers v2 and Device Catalog](docs/plans/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog.md)
- [Phase 7B Master Plan: Flagship App & Modern Game Compatibility, Graphics/Media Offload, HAL Realism & `QivRoot`](docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md)
- [Phase 7B.0 Triage Report & IPv6 Fallback](docs/plans/phase-7b/7B0-TRIAGE-REPORT.md) · [Phase 7B.1 Digitalis & WebView Audit](docs/plans/phase-7b/7B1-DIGITALIS-WEBVIEW-AUDIT.md) · [Phase 7B.2 Virtual GNSS Audit](docs/plans/phase-7b/7B2-GNSS-AUDIT.md) · [Phase 7B.3 HAL Realism & Audio Audit](docs/plans/phase-7b/7B3-HAL-REALISM-AUDIO-AUDIT.md)
- [Phase 7B.8 `QivRoot` Companion Workstream & Qualification Plan](docs/plans/phase-7b/7B8-QIVROOT-WORKSTREAM.md)

## License & Trademark Notices

QivPlayer is licensed under the **PolyForm Noncommercial License 1.0.0** — see [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md). Personal, educational, and noncommercial use is permitted; commercial use requires a separate commercial license from the copyright holder.

> Required Notice: Copyright 2026 redwan-cse (https://github.com/redwan-cse/QivPlayer)

Guest Linux kernel drivers under `guest/kernel/drivers/qiv/` are licensed `GPL-2.0-only` for Linux kernel compatibility, and shared C11 ABI headers under `common/include/qiv/abi/` are dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`.

Device and GPU presets are simulated compatibility profiles referencing existing hardware. They do not represent genuine physical devices or guarantee equivalent hardware performance. Samsung, OnePlus, Xiaomi, Qualcomm, Adreno and other third-party trademarks belong to their respective owners. QivPlayer is not affiliated with or endorsed by these companies. See [NOTICE.md](NOTICE.md) and [docs/legal/identity-and-play-flow.md](docs/legal/identity-and-play-flow.md).
