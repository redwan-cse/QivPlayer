<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B Plan: Flagship App & Modern Game Compatibility, Graphics/Media Offload & HAL Realism Polish

**Date:** 2026-12-15  
**Status:** Planned (starts after Phase 7A.5 exits on the frozen guest/host ABI)  
**Roadmap Position:** `Phase 7A.5 (Hardening & ABI Freeze, W0–W2 merged / W3–W6 next)` → **Phase 7B (this plan)** → **Phase 7C (`armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support, renamed from old Phase 7B)** → **Phase 7D (Guest Microphone & Camera Audio Polish)** → **Phase 7E (Packaging, Release Engineering & Android 10 Light Image)**

---

## 1. Purpose & Relationship to Phase 7A.5 and Phase 7C

Several compatibility and Play Store blockers will already be fixed or clarified during **Phase 7A.5 W3–W6** (real signed `user`/`release-keys` build in `S3.5a`/`S3.5b`, evidence-backed feature flags in `S3.2`, app-private `qiv_pcache` in `S3.4`, identity & Play flow policy in `S3.6`, NAT/ADB/ANGLE hardening in `W4`, and `dEQP-VK` + 3 real Vulkan apps + default-renderer decision in `W6`).

**Phase 7B** starts immediately after Phase 7A.5 exits on its frozen ABI and addresses **every remaining blocker** preventing flagship consumer apps (**Facebook**, **Google Chrome**, **YouTube**, **WhatsApp**) and **modern high-FPS ARM64 games** from being downloadable, smooth, and crash-free on QivPlayer—plus the high-impact architecture follow-ups deferred from Phase 7A.5 (`FOLLOW-UPS.md` #1, #2, #6, #11, #14).

Any app or game proven during Phase 7B triage to require **32-bit `armeabi-v7a` native binaries** (with zero `arm64-v8a` or `x86_64` slice) is cleanly handed off to **Phase 7C** (renamed from old Phase 7B).

### Non-Negotiable Architectural & Legal Guardrails
1. **Zero proprietary third-party translator blobs:** QivPlayer uses open-source **Digitalis** (`frameworks/libs/binary_translation`, Apache-2.0) for `arm64-v8a` binary translation. Closed-source third-party translators (such as Google's `libndk_translation` or Intel's `libhoudini`) are **never** bundled, extracted into Git, or redistributed.
2. **Extend QivPlayer's own WHPX graphics stack (no QEMU/Cuttlefish `gfxstream` or VirGL swap):** QivPlayer already owns a zero-CPU-readback paravirtual **ANGLE D3D11 + Native Vulkan** pipeline over `/dev/qiv_asg`. Phase 7B upgrades this native stack via out-of-process GPU isolation (`qiv_gpu_worker.exe`), per-UID `VkDevice`, honest **Vulkan 1.3**, and **OpenGL ES 3.1/3.2**.
3. **Zero hardware-attestation spoofing:** Bypassing Play Integrity hardware attestation or faking vendor cryptographic keys remains an explicit non-goal. Phase 7B achieves compatibility strictly through legitimate platform completeness (real HALs, honest features, real GPU/video offload, real crash fixes).
4. **Honest features only (`feature_evidence.tsv`):** Every new feature flag added back in Phase 7B (e.g., `android.hardware.location.gps.xml`, `android.hardware.vulkan.version-1_3.xml`, updated OpenGL ES version) must be backed by a real HAL, an evidence row in `feature_evidence.tsv`, updated golden `pm list features` lists, and a passing WHPX hardware gate.
5. **Project runtime & security invariants hold on every workstream:** `androidboot.selinux=enforcing` (`0` permissive domains, `0` QivPlayer AVCs), `< 1.0%` idle host CPU (`0` background polling timers when no guest app listens), `0` HLT exits, `0` presentation CPU readbacks, loopback-only `127.0.0.1` ADB (`ro.adb.secure=1`), base `system.erofs.img` 100% GMS-free & GPLv3-free, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, and clean `tools/check_hygiene.py` + `tools/ci_linux_check.sh`.

---

## 2. Ground-Truth Gap Audit (External Research vs. Current QivPlayer Codebase)

| Area | Current State in QivPlayer (`main` @ `16136b5`) | What Phase 7A.5 W3–W6 Changes | Remaining Gap Solved in **Phase 7B** (or Handed to **7C**) |
|---|---|---|---|
| **1. ARM64 Binary Translation & ABI Filtering** | Open-source **Digitalis ARM64** already active (`BoardConfig.mk`: `TARGET_NATIVE_BRIDGE_ABI := arm64-v8a` → `ro.product.cpu.abilist=x86_64,arm64-v8a`, 57 NDK proxy libs, `libberberis_proxy_libvulkan.so`, silent hot-path `logd`, v2 Hot-PC `qiv_pcache`). | `S3.4` moves `qiv_pcache` to app-private dir (`0700`); `S3.5a`/`S3.5b` builds real signed `user`/`release-keys` image; `S3.6` finalizes identity & Play policy. | **7B.0 / 7B.1:** Diagnose exact Play Store rejection causes for Facebook & modern games on signed `user` image; audit/patch missing Digitalis NDK proxy symbols (`libmediandk`, `libcamera2ndk`, Vulkan 1.3, GLES 3.2). **7C:** 32-bit `armeabi-v7a` multilib for 32-bit-only apps/games. |
| **2. Page Size Compatibility (4 KB vs. 16 KB)** | Guest Linux `6.1.193` on `x86_64` runs **native 4 KB pages** (`PAGE_SIZE == 4096`); `BoardConfig.mk` sets `BOARD_FLASH_BLOCK_SIZE := 4096` with zero `TARGET_BOOTS_16K`. Legacy 4 KB `.so` libs are not broken by 16 KB kernel alignment. | `S3.3` hardens the 4 KB Linux 6.1 kernel (`KASLR`, stack protector, hardened usercopy, etc.). | **7B.1:** Add explicit automated gate verifying `PAGE_SIZE == 4096` and proving both 4 KB-aligned legacy (UE4/Unity) and 16 KB-aligned Android 16 `arm64-v8a` `.so` libraries load and execute cleanly under Digitalis. |
| **3. Graphics (Vulkan 1.3+ & OpenGL ES 3.2)** | Paravirtual `vulkan.qiv.so` + ANGLE D3D11 over `/dev/qiv_asg` with zero CPU readbacks and ASTC/ETC2→BC compute transcoding. **Gaps:** (a) Vulkan honestly capped at **1.2** (`S2.8` / D5) while apps share one `VkDevice`; (b) `qivplayer_x86_64.mk:159` advertises **`ro.opengles.version=196608` (ES 3.0 only)**, causing Play Store `<uses-feature android:glEsVersion>` filtering on ES 3.1/3.2 games. | `W6` (`S6.1`–`S6.5`) runs `dEQP-VK` + 3 real Vulkan apps and decides default renderer switch on Vulkan 1.2. | **7B.6:** Implement **GPU Process Isolation** (`qiv_gpu_worker.exe`, `FOLLOW-UPS.md` #1/#2/#14, design `docs/design/2026-12-12-gpu-process-boundary-design.md`) with **one `VkDevice` per app UID** → unlocks **honest Vulkan 1.3** (`bufferDeviceAddress`, `sku_vk13`) + device-local memory isolation + **OpenGL ES 3.1/3.2** upgrade (`ro.opengles.version=196610` once backed and dEQP-verified) + optional guest `sync_file` fences (`FOLLOW-UPS.md` #6). |
| **4. Hardware Video Decode Codecs** | `media_codecs.xml` configures CPU-only AOSP `mediaswcodec` (`c2.android.*`). Zero host GPU hardware decode → frame drops/high vCPU load on Facebook Reels, YouTube 1080p/4K/Shorts, and WhatsApp video. | Unchanged in 7A.5. | **7B.5:** Build paravirtual AIDL **Codec2 Hardware Video Decoder HAL** (`c2.qiv.{avc,hevc,vp9,av1}.decoder`) backed by Windows **Media Foundation / D3D11 Video (DXVA2/D3D11VA — NVDEC / AMD VCN / Intel QSV)** outputting directly into zero-CPU-readback D3D11/Gralloc5 NV12 surfaces, with `mediaswcodec` automatic fallback. |
| **5. High-Refresh Display HAL (90/120/144 Hz) & SoC Metadata** | `QivHwc3Composer` supports `60 / 90 / 120 / 144 Hz` via boot cmdline `ro.boot.qiv_refresh_hz`, and Phase 6I provides 8 flagship presets (Galaxy S23 Ultra / Adreno 740 default). **Gaps:** `hwc3/service.cpp:427` returns only **1 static display config** (no live `Display.Mode` switching); `ro.board.platform` / `ro.soc.*` are not synced with presets. | `S3.6` finalizes the owner's legal identity policy (`docs/legal/identity-and-play-flow.md`). | **7B.4:** Expose multi-mode `60 / 90 / 120` (and `144`) Hz configs in HWC3 (`getDisplayConfigurations` + `setActiveConfigWithConstraints`) synced to host DXGI pacing; align `ro.board.platform` / `ro.soc.{manufacturer,model}` with opt-in presets under the `S3.6` policy. |
| **6. Realistic Battery & Sensor HALs** | `qivplayer_x86_64.mk:106,114` ships AOSP `android.hardware.health-service.example` (static hardcoded dummy battery) and default `com.android.hardware.sensors` (zero-variance static values). | Unchanged in 7A.5 (`S3.2` records evidence for existing sensors). | **7B.3:** Replace example Health HAL with **`android.hardware.health-service.qiv`** (realistic charge/voltage/temperature curve or host-battery mirror + AC/discharging toggle, zero idle wakeups) and upgrade Sensors HAL so **only actively subscribed listeners** receive orientation-aware gravity + realistic MEMS micro-noise (`0 Hz` / `0%` CPU when unsubscribed) + optional keymap tilt/shake triggers. |
| **7. Virtual GNSS (GPS / Location) HAL** | `qivplayer_x86_64.mk:42` copies `android.hardware.location.gps.xml` with **no GNSS HAL in `manifest_qiv.xml`** — fake declaration. | `S3.2` removes the unbacked `android.hardware.location.gps.xml`, leaving the image with zero GPS provider. | **7B.2:** Implement a real, privacy-first, zero-idle-CPU paravirtual **AIDL GNSS HAL (`android.hardware.gnss-service.qiv`)** over `/dev/qiv_gnss` (`0660`, `hal_gnss_default`) + host `QivGnss` with Settings coordinate/city picker & optional GPX route playback, then honestly re-add `android.hardware.location.gps.xml` with `feature_evidence.tsv` proof. |
| **8. Flagship App Crashes & Webcam Polish** | Open Beta Issues #1 (`com.android.chrome` crash on launch), #2 (Play Store Facebook/mainstream catalog), #3 (physical webcam Portrait/Landscape & front/back lens polish), #4–#6 (Adreno edge cases, YouTube, WhatsApp). | `W3`–`W6` harden signing, quotas, Vulkan 1.2, NAT, and ANGLE loading, likely resolving part of #2/#4/#6. | **7B.0 & 7B.7:** Root-cause fix for `com.android.chrome`, live Play Store download + playback + high-FPS verification of Facebook, YouTube, WhatsApp, Chrome, and modern ARM64 games across Adreno `710`/`740`/`840` + Custom, plus live physical webcam polish. |

---

## 3. Workstreams & Execution Order

Each workstream follows strict test-first development (`RED` → `GREEN`), zero-warning `/W4 /WX` & `clang-tidy`, `tools/ci_linux_check.sh` green, and D16 WHPX hardware verification.

### 7B.0 — Post-7A.5 Entry Triage & Play Store Compatibility Audit (`FOLLOW-UPS.md` #11)
**Goal:** Establish exact root causes on the completed Phase 7A.5 signed `user` and `dev` images before writing Phase 7B code.

- **Tasks:**
  - [ ] Capture `pm list features`, `getprop`, and Play Store device profile telemetry on the post-7A.5 signed `user` image with optional Play Store overlay.
  - [ ] Test search, download, install, and launch for **Facebook (`com.facebook.katana`)**, **Google Chrome (`com.android.chrome`)**, **YouTube**, **WhatsApp**, **Instagram**, and 5 top modern ARM64 3D games; record the exact Play Store rejection or runtime crash reason for every failure.
  - [ ] Capture full `com.android.chrome` launch-crash diagnostics (`adb logcat -b all`, `/data/tombstones/`, `dmesg` SELinux/seccomp logs) to isolate `isolated_app` / `webview_zygote` / Trichrome / GPU sandbox failure points.
  - [ ] Partition findings cleanly into: **Phase 7B fixes** (`7B.1`–`7B.7`), **Phase 7C `armeabi-v7a` handoff list** (apps genuinely lacking `arm64-v8a` / `x86_64`), and **Play Integrity hardware attestation** (documented out-of-scope).
- **Done when:** Triage report is checked in and every failure in the target app/game set has a verified root cause.

### 7B.1 — Digitalis ARM64 Completeness & 4 KB / 16 KB Page-Size Verification
**Goal:** Prove 4 KB/16 KB `.so` binary compatibility on Android 16 and close any missing Digitalis ARM64 NDK proxy gaps found in `7B.0`.

- **Tasks:**
  - [ ] Verify guest kernel & Bionic runtime stay native 4 KB (`getconf PAGE_SIZE == 4096`, `BOARD_FLASH_BLOCK_SIZE := 4096`, zero `TARGET_BOOTS_16K`).
  - [ ] Add automated WHPX test (`[phase7b][hw][pagesize]`) loading and executing both a 4 KB-aligned (`-Wl,-z,max-page-size=4096`) and a 16 KB-aligned (`-Wl,-z,max-page-size=16384`) `arm64-v8a` native test `.so` under Digitalis with zero `SIGBUS` or alignment errors and working app-private `qiv_pcache`.
  - [ ] Audit upstream Digitalis guest proxy libraries (`frameworks/libs/binary_translation`) against symbols imported by Facebook, Chrome/Trichrome, and modern UE4/Unity/Godot ARM64 engines; add any missing Apache-2.0 proxy thunks under `guest/android/patches/digitalis/` (including Vulkan 1.3 and GLES 3.2 entry points as `7B.6` lands).
- **Done when:** `[phase7b][hw][pagesize]` passes, `0` unresolved Digitalis proxy symbol crashes occur across the `7B.0` triage list, and `zygote64` remains single-threaded (`Threads: 1`) with `0` hot-path `logd` lines.

### 7B.2 — Virtual GNSS (GPS / Location) HAL (`android.hardware.gnss-service.qiv`)
**Goal:** Provide a real, privacy-first, zero-idle-CPU GPS provider so Google Play Services (`FusedLocationProvider`), Play Store compatibility filters, Facebook, and location-aware apps work reliably.

- **Files:** New `common/include/qiv/abi/gnss_abi.h`, `guest/kernel/drivers/qiv/qiv_gnss.c`, `host/devices/qiv_gnss.{hpp,cpp}`, `guest/android/hardware/qiv/gnss/` (AIDL `android.hardware.gnss-service.qiv`), `manifest_qiv.xml`, `sepolicy/`, `qivplayer_x86_64.mk`, `feature_evidence.tsv`, Device Settings Virtual Location panel, `host/tests/test_qiv_gnss.cpp` & `host/tests/test_phase7b_hw.cpp`.
- **Tasks:**
  - [ ] Implement `/dev/qiv_gnss` (`0660 gps gps`, `SELinux Enforcing` `hal_gnss_default`, `neverallow appdomain`) carrying bounded binary fix frames (`lat`, `lon`, `alt`, `speed`, `bearing`, `accuracy`, `timestamp_ms`, `satellites`).
  - [ ] Implement AIDL `IGnss/default` (`start()`, `stop()`, `setPositionMode()`, `IGnssCallback`) emitting fixes **strictly while a guest client holds an active `start()` session** (`0` host/guest timer wakeups when idle).
  - [ ] Add privacy-safe Virtual Location controls to Device Settings (manual lat/lon, curated city presets, optional GPX route playback; never reads Windows host location without explicit user opt-in).
  - [ ] Re-enable `android.hardware.location.gps.xml` in `qivplayer_x86_64.mk`, add its `feature_evidence.tsv` proof row, and update golden `features_<sku>.txt`.
- **Done when:** Unit tests + `[phase7b][hw][gnss]` pass (`LocationManager` receives injected coordinates in `< 2 s`, stops cleanly with `idle_cpu < 1.0%`, `0` AVCs, malformed wire frames fail closed).

### 7B.3 — Realistic Battery (`health`) & On-Demand Sensor HALs
**Goal:** Eliminate static zero-variance dummy battery/sensor states flagged by consumer app integrity checks while preserving `< 1.0%` idle host CPU.

- **Files:** New `guest/android/hardware/qiv/health/` (`android.hardware.health-service.qiv`), updated sensor HAL (`guest/android/hardware/qiv/sensors/` or configured `com.android.hardware.sensors`), optional `qiv_bus` telemetry channel, Device Settings Battery & Sensors controls, `sepolicy/`, `host/tests/test_phase7b_hw.cpp`.
- **Tasks:**
  - [ ] Replace `android.hardware.health-service.example` with **`android.hardware.health-service.qiv`** reporting realistic charge percentage (host-battery mirror on laptops or configurable virtual charge e.g. `72%–88%` with gradual realistic drift when active), realistic voltage (`~3.85–4.25 V`) & temperature (`~28–34 °C`), and AC/unplugged toggle in Settings — event-driven with zero idle polling.
  - [ ] Upgrade sensor delivery (accelerometer, gyroscope, magnetometer, gravity, linear acceleration, rotation vector, light, proximity) so:
    - Unsubscribed sensors perform **zero work** (`0 Hz`, `0.0%` idle CPU).
    - Subscribed sensors emit physically consistent gravity rotated by current Portrait/Landscape display orientation plus bounded realistic MEMS micro-noise (non-zero sample variance) and optional host keymap tilt/shake injection.
- **Done when:** `[phase7b][hw][hal_realism]` confirms realistic `dumpsys battery` telemetry, non-zero accelerometer/gyro variance during active subscription, `idle_cpu < 1.0%` after unsubscribe, and `0` AVCs.

### 7B.4 — Multi-Mode High-Refresh Virtual Display HAL (60 / 90 / 120 / 144 Hz) & SoC Metadata
**Goal:** Let Android 16 apps and high-FPS games query and dynamically switch between 60 / 90 / 120 Hz (and 144 Hz when configured) through standard `Display.Mode` / HWC3 APIs, with consistent SoC properties.

- **Files:** `guest/android/hardware/qiv/hwc3/{composer.hpp,service.cpp,vsync_thread.hpp}`, `host/shell/d3d11_swapchain.*`, `host/app/device_presets.*`, `guest/android/patches/init/apply_init_patch.sh`, `host/tests/test_phase7b_hw.cpp`.
- **Tasks:**
  - [ ] Upgrade `QivHwc3Composer::getDisplayConfigurations()` to advertise the refresh-rate ladder up to the instance's configured ceiling (`60`, `90`, `120`, and `144` Hz) within a shared `configGroup` so seamless mode switches work via `setActiveConfigWithConstraints()` + `VsyncPeriodChangeTimeline` without rebooting.
  - [ ] Sync active guest vsync period changes with host DXGI swapchain frame pacing (zero CPU readbacks, smooth frame times on both 60 Hz and 120+ Hz monitors).
  - [ ] Under the owner's `S3.6` identity policy, align `ro.board.platform`, `ro.soc.manufacturer`, and `ro.soc.model` for opt-in Phase 6I flagship presets without re-introducing build-tag rewrites.
- **Done when:** `[phase7b][hw][display_hz]` verifies multi-mode `dumpsys display` (`60/90/120 Hz`), live `Surface.setFrameRate` switching, `0` presentation readbacks, and `idle_cpu < 1.0%`.

### 7B.5 — Hardware Video Decode Offload (Paravirtual Codec2 HAL → Windows D3D11VA / Media Foundation)
**Goal:** Offload H.264, HEVC, VP9, and AV1 video decoding from guest vCPUs (`mediaswcodec`) to the host GPU (NVDEC / AMD VCN / Intel QSV) with zero CPU readback so Facebook Reels, YouTube 1080p/4K/Shorts, and WhatsApp video play smoothly.

- **Files:** New `common/include/qiv/abi/video_abi.h`, `host/media/video_decoder_backend.{hpp,cpp}` (runtime-loaded Windows Media Foundation / `IMFDXGIDeviceManager` + D3D11 Video), `host/devices/qiv_video.*`, `guest/kernel/drivers/qiv/qiv_video.c`, `guest/android/hardware/qiv/codec2/` (`c2.qiv.{avc,hevc,vp9,av1}.decoder`), `media_codecs.xml`, `media_codecs_performance_c2.xml`, `sepolicy/`, unit/fuzz tests + `[phase7b][hw][hwvideo]`.
- **Tasks:**
  - [ ] Design bounded paravirtual Codec2 wire protocol carrying compressed access units (`qiv_bus` / `qiv_asg` ring) with kernel-reported `uid`/`tgid` ownership and strict per-UID active decoder quotas (reusing W1 ownership model).
  - [ ] Implement host Windows Media Foundation / D3D11VA hardware decoder outputting directly to D3D11 NV12 textures shared into the guest's Gralloc5 / ColorBuffer surface (**zero CPU readback**), automatically probing host GPU codec support (e.g., gracefully falling back to `mediaswcodec` for AV1 on GPUs without hardware AV1 decode).
  - [ ] Register `c2.qiv.*` above `c2.android.*` in `media_codecs.xml` with truthful performance ranges; keep `mediaswcodec` intact for fallback and ANGLE-only / software modes.
  - [ ] Add unit tests, ASan/UBSan wire fuzzer for malformed NAL/OBU/codec headers, and `SIGKILL` leak-freedom test (`0` leaked D3D11/MF objects).
- **Done when:** `[phase7b][hw][hwvideo]` plays 1080p60 H.264 & VP9/HEVC via `MediaCodec` → `Surface` with `cpu_readback_count == 0`, low host CPU, `0` leaked decoder sessions on `SIGKILL`, and `0` AVCs.

### 7B.6 — GPU Process Isolation, Honest Vulkan 1.3 Upgrade & OpenGL ES 3.2 Readiness
**Goal:** Complete `FOLLOW-UPS.md` #1, #2, #6, #14 starting from [docs/design/2026-12-12-gpu-process-boundary-design.md](../design/2026-12-12-gpu-process-boundary-design.md) to unlock honest **Vulkan 1.3** and **OpenGL ES 3.1/3.2** safely.

- **Tasks:**
  - [ ] **Out-of-process `qiv_gpu_worker.exe`:** Move `VulkanWireDecoder`, `VulkanResourceTable`, `VulkanBackend`, `AngleBackend`, `TextureTranscoder`, and host GPU driver calls into a sandboxed child worker process (restricted token / Job object) exchanging DXGI shared handles with the VMM compositor; prove automatic worker crash recovery without taking down the VMM.
  - [ ] **One `VkDevice` per app UID:** Give each app UID its own host `VkDevice` inside the GPU worker, eliminating cross-app device-local VRAM disclosure (`FOLLOW-UPS.md` #2 / `#23`) and indirect-draw GPU-fault blast radius (`FOLLOW-UPS.md` #14).
  - [ ] **Honest Vulkan 1.3 Upgrade:** Enable `bufferDeviceAddress` and remaining Vulkan 1.3 core features once per-UID `VkDevice` isolation is live; upgrade `sku_vk12` → `sku_vk13` (`android.hardware.vulkan.version-1_3.xml`, plus `level-1.xml` only if every level-1 requirement passes `dEQP-VK`), update `feature_evidence.tsv`, and verify against `dEQP-VK.info.device_mandatory_features` + Lavapipe validation oracle.
  - [ ] **OpenGL ES 3.1 / 3.2 Upgrade (`ro.opengles.version=196610`):** Extend `common/gfx_proto/gles2_qiv` + `emugen` + `AngleBackend` for honest ES 3.1/3.2 entry points (compute shaders, SSBOs, indirect draws, texture buffers, advanced blend/copy/ASTC where backed by ANGLE D3D11). Raise `ro.opengles.version` from `196608` (3.0) to `196609` (3.1) / `196610` (3.2) **strictly after** backing and verifying every mandatory ES 3.1/3.2 entry point via `dEQP-GLES31`/`32` and updating `feature_evidence.tsv`.
  - [ ] **Real Guest Sync Fences (`FOLLOW-UPS.md` #6):** Add guest `sync_file` / timeline-fence signaling between `vulkan.qiv.so`, HWC3, and host DXGI present to eliminate the remaining app-side present wait in `signal_release_android_image`.
- **Done when:** `[phase7b][hw][gpu_proc]` + Vulkan 1.3 `dEQP-VK` + `dEQP-GLES31/32` pass with worker crash recovery, `0` leaked handles, `0` presentation readbacks, and `0` AVCs.

### 7B.7 — Flagship App Root-Cause Fixes & Live Compatibility Verification
**Goal:** Close Open Beta Issues #1–#6 (except explicit attestation non-goals and 32-bit-only `armeabi-v7a` apps handed to Phase 7C).

- **Tasks:**
  - [ ] **Google Chrome (`com.android.chrome`, Open Issue #1):** Implement root-cause fix from `7B.0` (`isolated_app` / `webview_zygote` / Trichrome / seccomp / GPU sandbox) with an automated regression test.
  - [ ] **Facebook (`com.facebook.katana`, Open Issue #2):** Verify Play Store discovery, download, install, login/feed browse, and Reels hardware-decoded playback via `c2.qiv.*` + GNSS/Sensors/Battery realism.
  - [ ] **YouTube & WhatsApp (Open Issues #5, #6):** Verify 1080p/4K video & Shorts playback via `c2.qiv.*` across Portrait & Landscape, plus clean WhatsApp launch/messaging stability across all Adreno tiers (`710`/`740`/`840`).
  - [ ] **Modern ARM64 Games:** Verify Play Store install, Vulkan 1.3 / ES 3.2 rendering, 90/120 Hz frame pacing, and keymapper input across 3+ modern ARM64 games on Adreno `710`/`740`/`840` + Custom.
  - [ ] **Physical Webcam Polish (Open Issue #3):** Live verification of front/back lens switching and Portrait/Landscape cropping in Camera2, WhatsApp, and Facebook (audio capture completes in Phase 7D).
- **Done when:** All target apps/games pass live verification (with any remaining 32-bit-only `armeabi-v7a` apps formally recorded as Phase 7C entry tests).

### 7B.8 — Phase 7B Exit Gate
- **Requirements:**
  - Full D16 non-soak + soak hardware gates pass on **both** `dev` and signed `user` images on one commit.
  - All new `[phase7b][hw][*]` filters (`pagesize`, `gnss`, `hal_realism`, `display_hz`, `hwvideo`, `gpu_proc`) added to the D16 filter inventory (`0` unallowed skips, `0` failures).
  - Updated `feature_evidence.tsv` and golden `features_<sku>.txt` pass CI.
  - Hosted CI & CodeQL **11/11 `pass`** (`0` skipped), `tools/check_hygiene.py` PASS, `tools/ci_linux_check.sh` PASS, `0` AVCs under `SELinux Enforcing`, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks.
  - Owner signs off before starting **Phase 7C (`armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support)**.

---

## 4. Note for Phase 7A.5 Wave 3 Coordination

Before resuming **Phase 7A.5 Wave 3 (`S3.1`–`S3.7`)**, note these explicit handoff points between Wave 3 and Phase 7B:
1. **`S3.2` (Feature flags with evidence, `#17`):** Wave 3 cleanly removes unbacked `android.hardware.location.gps.xml` (and unbacked camera/audio-low-latency/microphone flags) so `main` stays 100% honest; **Phase 7B.2** brings `android.hardware.location.gps.xml` back backed by the real `android.hardware.gnss-service.qiv` HAL with its `feature_evidence.tsv` proof row.
2. **`S3.5a` / `S3.5b` (Real `user` image & owner release signing, `#10`):** Directly advances Play Store / Facebook / Chrome readiness so `7B.0` runs against a real signed `user` image rather than a patched `userdebug` build.
3. **`S3.6` (Identity & Play flow policy, `#11`):** Establishes the legal/UI policy switch that **Phase 7B.4** respects for SoC/device metadata alignment.
