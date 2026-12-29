<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B Plan: Flagship App & Modern Game Compatibility, Graphics/Media Offload, HAL Realism & Device Settings Polish

**Date:** 2026-12-15  
**Status:** Planned (starts after Phase 7A.5 exits on the frozen guest/host ABI)  
**Roadmap Position:** `Phase 7A.5 (Hardening & ABI Freeze, W0–W2 merged / W3–W6 next)` → **Phase 7B (this plan)** → **Phase 7C (`armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support, renamed from old Phase 7B)** → **Phase 7D (Host-Guest QoL & Controller Bridges)** → **Phase 7E (Packaging, Release Engineering & Android 10 Light Image)**

---

## 1. Purpose & Relationship to Phase 7A.5 and Phase 7C

Several compatibility and Play Store blockers will already be fixed or clarified during **Phase 7A.5 W3–W6** (CodeQL #23 secure zeroing, real signed `user`/`release-keys` build in `S3.5a`/`S3.5b`, evidence-backed feature flags in `S3.2`, hardened Linux 6.1 kernel + KASLR in `S3.3`, app-private `qiv_pcache` in `S3.4`, identity & Play flow policy in `S3.6`, NAT/ADB/ANGLE + host compiler hardening in `W4`, supply-chain pinning & nightly fuzzing in `W5`, and `dEQP-VK` + 3 real Vulkan apps + default-renderer decision in `W6`).

**Phase 7B** starts immediately after Phase 7A.5 exits on its frozen ABI and addresses **every remaining blocker** preventing flagship consumer apps (**Facebook**, **Google Chrome**, **YouTube**, **WhatsApp**) and **modern high-FPS ARM64 games** from being downloadable, smooth, and crash-free on QivPlayer—plus cross-vendor GPU readiness, hardware video decode/encode, realistic HALs (GNSS, Battery, Sensors, Microphone + low-latency `FAST` audio), high-refresh/VBlank display pacing, and commercial-grade Sound/Display/Developer Settings controls.

Any app or game proven during Phase 7B triage to require **32-bit `armeabi-v7a` native binaries** (with zero `arm64-v8a` or `x86_64` slice) is handed off to **Phase 7C** (renamed from old Phase 7B).

### Non-Negotiable C/C++23 Secure-Coding, Architectural & Legal Guardrails
1. **Modern C/C++23 & Secure Coding Everywhere:** All new host and guest C/C++ code strictly enforces RAII ownership (zero raw owning `new`/`delete`), `std::span` / `std::string_view` bounds checking, overflow-checked integer arithmetic before allocation or pointer arithmetic, `[[nodiscard]]`, fail-closed wire decoders treating every guest length/pointer/descriptor as hostile, constant-time secret comparison, `SecureZeroMemory` / `explicit_bzero` for sensitive buffers (zero dead-store `memset` warnings — CWE-14), zero secret logging, `/W4 /WX` + `clang-tidy` 0 warnings, and ASan/UBSan + `libFuzzer` on every new guest↔host boundary.
2. **Zero proprietary third-party translator or DRM blobs in Git / base image:** Open-source **Digitalis** (`frameworks/libs/binary_translation`, Apache-2.0) handles `arm64-v8a` translation; closed-source third-party translators (`libndk_translation`, `libhoudini`) and proprietary Widevine binaries (`libwvdrmengine.so`) are **never** committed to Git or bundled into base `system.erofs.img`.
3. **Extend QivPlayer's own WHPX graphics stack:** QivPlayer owns a zero-CPU-readback paravirtual **ANGLE D3D11 + Native Vulkan** pipeline over `/dev/qiv_asg` (plus persistent 256 MiB per-LUID `ShaderDiskCache` and full Khronos BISE ASTC/ETC2→BC GPU compute transcoding). Phase 7B upgrades this native stack via sandboxed out-of-process GPU isolation (`qiv_gpu_worker.exe`), per-UID `VkDevice`, honest **Vulkan 1.3**, **OpenGL ES 3.1/3.2**, and cross-vendor GPU routing.
4. **Zero hardware-attestation spoofing & zero fake feature XMLs:** Bypassing Play Integrity hardware attestation (`MEETS_DEVICE_INTEGRITY` TEE keyboxes) remains an explicit non-goal. Every feature XML (e.g., `location.gps`, `microphone`, `audio.low_latency`, `vulkan.version-1_3`) is declared **only** when backed by a real HAL, a `feature_evidence.tsv` row, updated golden `pm list features`, and a WHPX gate. Bluetooth stays in `qiv_unavailable_features.xml` unless a real virtual BT HCI HAL is built (faking BT crash-loops `com.android.bluetooth` and triggers RescueParty).
5. **No third-party commercial emulator brand names** anywhere in code, UI strings, tests, or documentation (PolyForm Noncommercial 1.0.0 clean-room discipline).
6. **Core runtime invariants hold on every workstream:** `androidboot.selinux=enforcing` (`0` permissive domains, `0` QivPlayer AVCs), `< 1.0%` idle host CPU (`0` polling timers when unsubscribed/idle), `0` HLT exits, `0` presentation CPU readbacks, loopback-only `127.0.0.1` ADB (`ro.adb.secure=1`), unrooted shipping `user` image, and read-only shared `system.erofs.img` / `vendor.erofs.img`.

---

## 2. Ground-Truth Gap Matrix (Current Codebase vs. Phase 7B Scope)

| Area | Current State (`main` @ `16136b5`) | Solved in 7A.5 W3–W6 | Solved in **Phase 7B** (or **7C/7D/7E**) |
|---|---|---|---|
| **ARM64 Translation & 4 KB/16 KB Pages** | Open-source **Digitalis ARM64** (`ro.product.cpu.abilist=x86_64,arm64-v8a`, 57 proxies) on native **4 KB** Linux `6.1.193` x86_64 (`BOARD_FLASH_BLOCK_SIZE := 4096`). | `S3.3` kernel hardening; `S3.4` app-private `qiv_pcache`; `S3.5b` owner-signed `user` build. | **7B.0/7B.1:** Play Store compatibility triage, Digitalis proxy symbol audit, 4 KB + 16 KB `.so` gate, WebView `config_webview_packages.xml` audit. **7C:** 32-bit `armeabi-v7a` multilib. |
| **Virtual GNSS (GPS) HAL** | `qivplayer_x86_64.mk:42` declares `location.gps.xml` with **no GNSS HAL**. | `S3.2` removes unbacked `location.gps.xml`. | **7B.2:** Real paravirtual `/dev/qiv_gnss` + AIDL `android.hardware.gnss-service.qiv` + privacy-first Settings coordinate/city/GPX picker (`0%` idle CPU) → honestly restores `location.gps.xml`. |
| **Battery, Sensors, Microphone & Low-Latency Audio + Sound Settings** | Static AOSP `health-service.example` & default `com.android.hardware.sensors`; WASAPI `IAudioClient3` + MMCSS `"Pro Audio"` playback works, but **no mic capture** and `audio_policy_configuration.xml` lacks `AUDIO_OUTPUT_FLAG_FAST`. | `S3.1` locks `/dev/qiv_audio` to `0660`; `S3.2` removes unbacked `audio.low_latency` & marks `microphone` unavailable. | **7B.3:** Realistic `android.hardware.health-service.qiv`, on-demand MEMS-noise Sensors (`0%` idle when unsubscribed), **bidirectional `QIV_DEV_AUDIO` WASAPI microphone capture** (restoring `android.hardware.microphone` for Facebook/WhatsApp/Messenger), AudioFlinger `FAST` output (restoring `audio.low_latency`), plus **Sound Settings UX** (host Speaker & Microphone endpoint dropdowns, Auto-mute when minimized, Disable system sound for multi-instance). |
| **Display, High-Refresh, VBlank Sync, DPI/20:9, Runtime Rotate & P-Core Pacing** | HWC3 exposes **1 static config** at boot (`60/90/120/144 Hz`) with guest `steady_clock` loop; DPI defaults to `280`/`240`; rotation reboots VM; no P-core CPU sets or CPUID cache topology; swapchain already supports `FLIP_DISCARD | ALLOW_TEARING`. | `S3.6` finalizes identity policy. | **7B.4:** Multi-mode `60/90/120/144 Hz` HWC3 + host DXGI VBlank phase sync, standard Play Store DPI buckets (`320`/`420`/`480`) + `20:9` phone presets (`1080x2400`), seamless runtime Portrait↔Landscape rotation without VM reboot, soft P-core `SetThreadSelectedCpuSets` + CPUID cache topology, SoC metadata under `S3.6`, plus **Display Settings UX** (`Maximum FPS`, `FPS counter` HUD, `Vertical sync` / VRR tearing toggle, `Idle/AFK FPS reduction` e.g. 15 FPS, window position/size remember, optional custom cursor). |
| **Hardware Video Decode & Encode** | CPU-only AOSP `mediaswcodec` (`media_codecs.xml`); no hardware decode or encode. | Unchanged in 7A.5. | **7B.5:** Paravirtual AIDL **Codec2 HAL** (`c2.qiv.{avc,hevc,vp9,av1}.decoder` + `c2.qiv.{avc,hevc}.encoder`) → Windows D3D11VA / Media Foundation (NVDEC/NVENC, AMD VCN/AMF, Intel QSV) into zero-readback D3D11 NV12 surfaces, with `mediaswcodec` fallback. |
| **GPU Process Isolation, Vulkan 1.3, ES 3.2, Cross-Vendor Routing & Storage TRIM** | Shared `VkDevice` caps Vulkan at **1.2** (`D5`); `ro.opengles.version=196608` (ES 3.0 only); tested on NVIDIA only; `qiv_blk` has IOCP + sparse files but no `DISCARD`. | `W6` verifies Vulkan 1.2 `dEQP-VK` + 3 real apps; `W4` adds host `/guard:cf`, `/CETCOMPAT`, `/HIGHENTROPYVA`, `/GS`. | **7B.6:** Sandboxed **`qiv_gpu_worker.exe`** (`AppContainer`/Job + crash-recovery watchdog) + per-UID `VkDevice` (`FOLLOW-UPS.md` #1/#2/#13/#14) → unlocks honest **Vulkan 1.3** (`sku_vk13`), **OpenGL ES 3.1/3.2** (`ro.opengles.version=196610` once dEQP-verified), cross-vendor GPU auto-routing (NVIDIA/AMD/Intel) + async pipeline compile, guest `sync_file` fences (`#6`), and `qiv_blk` `TRIM`/`DISCARD` → `FSCTL_SET_ZERO_DATA` (plus optional ZSTD ZRAM benchmark on `<=8 GB` laptops). |
| **IPv6 Fast Fallback (`qiv_net`)** | `qiv_net.cpp` silently drops EtherType `0x86DD`, risking Meta/Facebook IPv6 timeout stalls (`FOLLOW-UPS.md` #3). | `W4` hardens IPv4 NAT fairness, spoofed-UDP drop, host-addr block, host DNS. | **7B.0 / 7B.7:** Immediate **ICMPv6 Destination Unreachable** for instant IPv4 Happy Eyeballs fallback (with optional full dual-stack IPv6 NAT + SSRF blocklist). |
| **Flagship Apps, Camera Injection & Widevine Policy** | Open Beta Issues #1–#6 (`com.android.chrome` crash, Facebook, YouTube, WhatsApp, webcam polish). | `W3`–`W6` harden signing, quotas, Vulkan 1.2, NAT, ANGLE. | **7B.7:** Fix `com.android.chrome`, live verification of Facebook / YouTube / WhatsApp / modern ARM64 games across Adreno `710`/`740`/`840`, webcam polish + **QR-image & MP4 video-file virtual camera injection**, optional Widevine L3 owner-legal evaluation (never in Git/base image), and Phase 7C `armeabi-v7a` handoff list. |

---

## 3. Workstreams & Execution Order

### 7B.0 — Post-7A.5 Entry Triage, Play Store Audit & IPv6 Fast Fallback (`FOLLOW-UPS.md` #3, #11)
- [ ] Run a 2-day diagnostic pass on the post-7A.5 signed `user` and `dev` images with optional Play Store overlay; record exact Play Store compatibility filters and runtime traces for **Facebook (`com.facebook.katana`)**, **Google Chrome (`com.android.chrome`)**, **YouTube**, **WhatsApp**, **Instagram**, and 5 modern ARM64 3D games.
- [ ] Capture full `com.android.chrome` launch-crash logs (`logcat -b all`, `/data/tombstones/`, `dmesg` AVCs/seccomp).
- [ ] Patch `host/devices/qiv_net.cpp` to answer guest IPv6 probes with immediate **ICMPv6 Destination Unreachable** (eliminating Meta/Facebook silent IPv6 timeouts while keeping IPv4-only egress secure; document full dual-stack IPv6 SSRF scope if needed later).
- [ ] Partition every failure cleanly into **7B.1–7B.7**, **Phase 7C `armeabi-v7a` handoff**, or **Play Integrity attestation non-goal**.

### 7B.1 — Digitalis ARM64 Completeness, 4 KB / 16 KB Page-Size Gate & WebView Audit
- [ ] Verify native 4 KB kernel/Bionic alignment (`getconf PAGE_SIZE == 4096`) and add `[phase7b][hw][pagesize]` proving both 4 KB-aligned (`-Wl,-z,max-page-size=4096`) and 16 KB-aligned (`-Wl,-z,max-page-size=16384`) `arm64-v8a` `.so` libraries load and run cleanly under Digitalis with app-private `qiv_pcache` (`S3.4`) and `0` hot-path `logd` lines.
- [ ] Audit Digitalis guest NDK proxy libraries (`frameworks/libs/binary_translation`) against symbols imported by Facebook, Chrome/Trichrome, and modern UE4/Unity/Godot engines; patch missing Apache-2.0 proxy thunks under `guest/android/patches/digitalis/`.
- [ ] Audit `config_webview_packages.xml` so both pinned out-of-tree Chromium WebView (BSD-3-Clause, M153+) and Play Store `Android System WebView` / `TrichromeWebView` register cleanly for OAuth and Facebook login web dialogs.

### 7B.2 — Virtual GNSS (GPS / Location) HAL (`android.hardware.gnss-service.qiv`)
- [ ] Add `common/include/qiv/abi/gnss_abi.h`, `/dev/qiv_gnss` (`0660 gps gps`, `hal_gnss_default`, `neverallow appdomain`), host `QivGnss` (`host/devices/qiv_gnss.*`), and AIDL `android.hardware.gnss-service.qiv` (`IGnss/default`).
- [ ] Zero-idle-CPU contract: emit `GnssLocation` fixes **strictly while an Android app holds an active `start()` session** (`0` timers when stopped).
- [ ] Add privacy-first **Virtual Location** controls in Device Settings (manual coordinates, city presets, optional GPX route playback; never reads host OS location without explicit opt-in).
- [ ] Honestly restore `android.hardware.location.gps.xml` with its `feature_evidence.tsv` row, golden feature list update, unit/fuzz tests, and `[phase7b][hw][gnss]`.

### 7B.3 — Realistic Battery, On-Demand Sensors, Guest Microphone Capture, Low-Latency `FAST` Audio & Sound Settings UX *(DONE — see `docs/plans/phase-7b/7B3-HAL-REALISM-AUDIO-AUDIT.md`)*
- [x] **Battery (`android.hardware.health-service.qiv`):** Replaced `android.hardware.health-service.example` and removed legacy `cmd battery set` override; boots non-charging (`DISCHARGING`) at randomized `91..97%`, gradually drains to `50..60%`, charges AC to `90..95%`, stops charging, and repeats via 60 s `CLOCK_BOOTTIME` wakealarm (`0%` idle CPU).
- [x] **Sensors:** Patched `com.android.hardware.sensors` (`QIV_SENSORS_HAL_PATCH_V1`) with `"QivPlayer"` vendor branding, bounded MEMS micro-noise across Accel/Gyro/Mag/Light/Pressure/Temp/Humidity, Proximity `5.0f` unobstructed far, AOSP fused Gravity/LinearAccel/RotationVector, and strict `0%` idle CPU when unsubscribed.
- [x] **Guest Microphone Capture (`FOLLOW-UPS.md` #5):** Added bidirectional `QIV_DEV_AUDIO` `h2g` `16 KiB` SPSC capture ring (`0660 audioserver audio`, IRQ-driven blocking `qiv_audio_read()`, `SIGKILL` auto-stop `<= 250 ms` on `android.hardware.audio.service-aidl.example`, cross-session stale-buffer drain, zero idle capture when idle) → honestly removed `android.hardware.microphone` from `qiv_unavailable_features.xml` with `feature_evidence.tsv` proof.
- [x] **Low-Latency `FAST` Audio:** Enabled `AUDIO_OUTPUT_FLAG_PRIMARY AUDIO_OUTPUT_FLAG_FAST` (`10 ms` / `480` frames @ `48 kHz`) in `audio_policy_configuration.xml` and `ModulePrimary::getNominalLatencyMs`, activating AudioFlinger `FastMixer` + `AAUDIO_PERFORMANCE_MODE_LOW_LATENCY == 12`, and honestly restored `android.hardware.audio.low_latency.xml`.
- [x] **Sound Settings UX (Device Settings → Sound):**
  - Host **Speaker** output device dropdown (`Main audio output device` + enumerated WASAPI render endpoints, live hot-switch).
  - Host **Microphone** input device dropdown (`Main audio input device` + enumerated WASAPI capture endpoints, live hot-switch).
  - **Auto-mute when minimized** toggle.
  - **Disable system sound** boot-only toggle (omits `QIV_DEV_AUDIO` virtual audio hardware to minimize multi-instance CPU overhead).
- [x] Gate: `[phase7b][hw][hal_realism]` + `[phase7b][hw][audio_capture]` (plus 7 regression gates, all PASS on `..\qiv-deps\stage\aosp16-7b3`).

### 7B.4 — Multi-Mode High-Refresh HWC3, Host VBlank Sync, Standard DPI/20:9, Runtime Rotation, P-Core Pacing & Display Settings UX
- [ ] **HWC3 Multi-Mode & Host VBlank Sync:** Upgrade `QivHwc3Composer::getDisplayConfigurations()` to expose `60 / 90 / 120` (and `144`) Hz modes within one `configGroup`, implement `setActiveConfigWithConstraints()`, and synchronize guest HWC3 VSync phase to host DXGI VBlank (`IDXGIOutput::WaitForVBlank` / `DwmGetCompositionTimingInfo`).
- [ ] **Standard Play Store DPI & Phone Aspect Ratios:** Snap Auto-DPI in `fluent_theme.cpp` / `instance_manager.cpp` to standard Android buckets (`320` xhdpi, `420`, `480` xxhdpi) and add `20:9` phone presets (`1080x2400 @ 420 dpi`, `1080x1920 @ 420 dpi`).
- [ ] **Runtime Rotation Without Reboot:** Switch Portrait↔Landscape live via HWC3 + `DisplayManager` without killing open apps or rebooting the VM.
- [ ] **P-Core Scheduling & Cache Topology:** Use Windows `SetThreadSelectedCpuSets` (`GetSystemCpuSetInformation` EfficiencyClass — soft P-core preference without starving DWM/audio) for vCPU & render threads, and expose accurate CPUID L1/L2/L3 cache/topology leaves (`0x04`/`0x0B`/`0x1F`).
- [ ] **SoC Metadata Alignment (under `S3.6` policy):** Sync `ro.board.platform`, `ro.soc.manufacturer`, and `ro.soc.model` for opt-in Phase 6I flagship presets.
- [ ] **Display Settings UX (Device Settings → Display):**
  - **FPS settings:** `Maximum FPS` selector (`30 / 60 / 90 / 120 / 144`), `FPS counter` HUD overlay checkbox, `Vertical sync` toggle (VSync vs. `DXGI_PRESENT_ALLOW_TEARING` / VRR), and **Idle/unattended FPS reduction** checkbox + target FPS (`10 / 15 / 30` for multi-instance / AFK low CPU & GPU usage).
  - **Screen presets**, **Window position/size remember**, and optional **QivPlayer custom cursor** toggle.
- [ ] Gate: `[phase7b][hw][display_hz]`.

### 7B.5 — Hardware Video Decode & Encode Offload (Paravirtual Codec2 HAL → Windows D3D11VA / Media Foundation)
- [ ] Add `common/include/qiv/abi/video_abi.h`, `/dev/qiv_video` (W1 kernel-reported `uid`/`tgid` ownership + per-UID session quotas), host `VideoCodecBackend` (runtime-loaded Windows Media Foundation `IMFDXGIDeviceManager` + D3D11VA — NVDEC/NVENC, AMD VCN/AMF, Intel QSV), and AIDL Codec2 HAL (`c2.qiv.{avc,hevc,vp9,av1}.decoder` + `c2.qiv.{avc,hevc}.encoder`).
- [ ] Output decoded frames directly to zero-CPU-readback D3D11 NV12 shared textures imported into Gralloc5 / ColorBuffer surfaces (`cpu_readback_count == 0`); keep AOSP `mediaswcodec` as automatic fallback for unsupported host GPU codecs or software mode.
- [ ] Register truthful performance ranges in `media_codecs.xml` and `media_codecs_performance_c2.xml`.
- [ ] Security: bounded compressed frame size, per-UID active codec quota, ASan/UBSan wire fuzzer on malformed bitstreams/packets, `SIGKILL` leak-freedom (`0` leaked D3D11/MF handles).
- [ ] Gate: `[phase7b][hw][hwvideo]` (1080p60 H.264/VP9/HEVC decode + 1080p30 H.264 encode, `0` readbacks, `0` leaks, `0` AVCs).

### 7B.6 — Sandboxed GPU Worker Process, Per-UID `VkDevice`, Honest Vulkan 1.3, OpenGL ES 3.2, Cross-Vendor Routing & `qiv_blk` TRIM
- [ ] **Sandboxed `qiv_gpu_worker.exe` (`FOLLOW-UPS.md` #1, #13):** Implement [docs/design/2026-12-12-gpu-process-boundary-design.md](../design/2026-12-12-gpu-process-boundary-design.md) running `VulkanWireDecoder`, `VulkanResourceTable`, `VulkanBackend`, `AngleBackend`, and `TextureTranscoder` inside a restricted-token / `AppContainer` + Job-object child process exchanging DXGI shared handles with the VMM compositor, with an automatic crash-recovery watchdog that restarts crashed GPU/device workers without rebooting the VM.
- [ ] **One `VkDevice` per App UID (`FOLLOW-UPS.md` #2, #14):** Eliminates cross-app device-local VRAM disclosure (`#23`) and indirect-draw GPU-fault blast radius.
- [ ] **Honest Vulkan 1.3 (`sku_vk13`):** Enable `bufferDeviceAddress` and Vulkan 1.3 core features on per-UID `VkDevice`; upgrade `sku_vk12` → `sku_vk13` (`android.hardware.vulkan.version-1_3.xml`, plus `level-1.xml` only if verified by `dEQP-VK`) and pass `dEQP-VK.info.device_mandatory_features` + Lavapipe validation oracle.
- [ ] **OpenGL ES 3.1 / 3.2 Upgrade (`ro.opengles.version=196610`):** Extend `common/gfx_proto/gles2_qiv` + `emugen` + `AngleBackend` for ES 3.1/3.2 entry points and raise `ro.opengles.version` **strictly after** backing and verifying mandatory `dEQP-GLES31`/`32` conformance.
- [ ] **Cross-Vendor GPU Auto-Routing & Async Pipeline Compilation:** Vendor-aware capability/quirk selection across **NVIDIA** (Vulkan-first + ANGLE D3D11), **AMD Radeon / Ryzen iGPU** (Vulkan + ANGLE D3D11/Vulkan option), and **Intel UHD / Iris Xe / Arc** (safe ANGLE D3D11 default + Vulkan probe), plus async shader/pipeline compilation (`VK_EXT_pipeline_creation_cache_control` / background worker) to eliminate first-frame hitches.
- [ ] **Real Guest Sync Fences (`FOLLOW-UPS.md` #6):** Guest `sync_file` / timeline-fence handoff removing the remaining app-side present wait in `signal_release_android_image`.
- [ ] **`qiv_blk` `TRIM`/`DISCARD` + Optional ZSTD ZRAM Benchmark:** Add `QIV_BLK_OP_DISCARD` (`REQ_OP_DISCARD` → `FSCTL_SET_ZERO_DATA` on NTFS sparse `userdata.ext4.img`) so `fstrim` automatically shrinks sparse host disk usage; benchmark `ZSTD` vs `LZ4` ZRAM on `<=8 GB` laptop profiles (keeping `LZ4` on desktop for minimal gaming decompression latency).
- [ ] Gate: `[phase7b][hw][gpu_proc]` + Vulkan 1.3 `dEQP-VK` + `dEQP-GLES31/32` + worker crash-recovery + `TRIM` shrink + `0` leaks + `0` readbacks.

### 7B.7 — Flagship App Fixes, Camera QR/Video Injection & Developer Options Polish
- [ ] **Google Chrome (`com.android.chrome`, Open Issue #1):** Root-cause fix from `7B.0` with an automated regression test.
- [ ] **Facebook, YouTube, WhatsApp & Modern ARM64 Games:** Verify Play Store visibility, download/install, sign-in, Reels/1080p/4K hardware video playback, audio/mic calls, and 90/120 FPS gameplay across Adreno `710`/`740`/`840` + Custom.
- [ ] **Virtual Camera Polish & Injection (Open Issue #3):** Front/back lens selection, Portrait/Landscape aspect-ratio cropping, plus **Static Image / QR Code & MP4 Video File Injection** as a third virtual camera source in `host/devices/qiv_camera.*` + Settings UI.
- [ ] **Interactive Virtual Location Map Picker & Quick-Menu Shortcut (Phase 7B.2 UX Follow-Up):** Add a `"Virtual Location"` quick-access item to the emulator top-bar `...` menu that opens an interactive map picker window (OpenStreetMap / Leaflet tiles with address search, click-to-drop pin, zoom `+`/`-`, and live hot-switch into `QivGnssDevice`), plus a privacy-disclosed **Approximate IP Geolocation** option (user-configurable default or one-click `"Center on approximate IP location"` lookup that never calls Windows OS location APIs and degrades cleanly offline to the neutral landmark preset).
- [ ] **Developer Options Settings UX (Device Settings → Developer options):** Clean `ADB debug` dropdown (`Disabled` vs `Enable local connection (127.0.0.1)` — strictly loopback-only, never LAN/0.0.0.0) and `Disk sharing` indicator (`Read-only shared system disk (recommended)` enforced on shipping `user` builds; no root toggle in shipping builds).
- [ ] **Optional Widevine L3 Legal Evaluation:** Only evaluate Widevine L3 inside the optional user-consented overlay if explicitly approved under the owner's `S3.6` legal record; never bundle proprietary Widevine binaries in Git or base `system.erofs.img`.
- [ ] Record any remaining strictly 32-bit-only `armeabi-v7a` apps/games as formal **Phase 7C** entry test cases.

### 7B.8 — Phase 7B Exit Gate
- [ ] Full D16 non-soak + soak hardware gates pass on **both** `dev` and signed `user` images on one commit, including all new `[phase7b][hw][*]` filters (`pagesize`, `gnss`, `hal_realism`, `audio_capture`, `display_hz`, `hwvideo`, `gpu_proc`).
- [ ] `feature_evidence.tsv` + golden `features_<sku>.txt` pass CI (`0` unbacked features).
- [ ] Hosted CI & CodeQL **11/11 `pass`** (`0` skipped, `0` open CodeQL alerts), `tools/check_hygiene.py` PASS, `tools/ci_linux_check.sh` PASS, `SELinux Enforcing` `0` AVCs, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks.
- [ ] Owner signs off before starting **Phase 7C (`armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support)**.

---

## 4. Note for Phase 7A.5 Wave 3 Coordination

1. **`S3.0` (CodeQL Alert #23):** Closed first in Wave 3 before guest image work (`host/tests/test_android_hal_logic.cpp:504,69`), keeping `main` at `0` open CodeQL alerts.
2. **`S3.2` (Feature flags with evidence, `#17`):** Wave 3 cleanly removes unbacked `location.gps.xml`, `audio.low_latency.xml`, and unbacked camera XMLs and adds `android.hardware.microphone` to `qiv_unavailable_features.xml`; **Phase 7B.2 / 7B.3** honestly restore `location.gps`, `microphone`, and `audio.low_latency` with real HALs and `feature_evidence.tsv` proof rows.
3. **`S3.5a` / `S3.5b` (Real signed `user` image, `#10`) & `S3.6` (Identity & Play flow policy, `#11`):** Directly prepare the signed `user` baseline and legal policy switch that Phase 7B.0 & 7B.4 build upon.
