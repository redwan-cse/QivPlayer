<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.0 Post-7A.5 Triage Report & Dual-Stack IPv6 SSRF Scope Specification

**Date:** 2026-12-19  
**Branch:** `feat/phase-7b0-triage-and-ipv6`  
**Owner Policy Alignment:** `S3.6` (`Q1`–`Q4`), `D2` (ANGLE D3D11 default; Vulkan 1.2 opt-in until `7B.6`), `D8` (owner-held release keys), `D9` (neutral identity by default; presets & Play flow opt-in).

---

## 1. Test Environment

| Field | Measured Value |
|---|---|
| Host Build Commit (IPv6 Fast Fallback + Collector) | `962995e` (`feat/phase-7b0-triage-and-ipv6`; host C++ unchanged since `f269ced`) |
| Host OS & Hardware | Windows 11 x64, 20 logical CPUs, 63.92 GiB RAM (`DesktopHighPerf`: 4 vCPUs, 4096–8192 MiB guest RAM) |
| Host GPU | `NVIDIA GeForce RTX 3060` (Driver `32.0.16.2147`) |
| Active Graphics Backend | ANGLE D3D11 (`--gfx-backend auto`, `ro.boot.product.vendor.sku=angle`, `ro.hardware.egl=qiv`, `ro.opengles.version=196608` / GLES 3.0) |
| Guest OS & Kernel | AOSP 16 (`android16-qpr2-release`, API 36, `qivplayer_x86_64-bp4a-userdebug`, `SELinux Enforcing`, `PAGE_SIZE=4096`), Linux `6.1.193` (`dev`) |
| Guest ABI & Native Bridge | `ro.product.cpu.abilist=x86_64,arm64-v8a`, `ro.product.cpu.abilist32=` (empty, 64-bit only), `ro.dalvik.vm.native.bridge=libberberis_arm64.so` |
| Guest Display & Density | `1920x1080` landscape, `280 dpi` (`sw617dp` -> Play Store **Tablet** form factor), single `60.0 Hz` mode (`16.67 ms`) |
| Guest Identity (Default `D9`) | `ro.product.model=QivPlayer`, `ro.build.type=userdebug`, `ro.build.tags=test-keys`, `QivPlayer/...:userdebug/test-keys` |
| Staged `IMAGE_MANIFEST.json` SHA-256 | `9698b76d545a4b38f08cf524819c4245bd40378a12a1327b6d3918bbab0f73df` (built from `fb69101`) |
| `system.erofs.img` SHA-256 | `a1497ad3b07350d285fd06a845fc1e556e744e80f74553a882b5b5bfc4db0500` |
| `vendor.erofs.img` SHA-256 | `eb9a518c3936fc580aee272b0c15f9514ef51cdab3d604b429a018c05b6c727e` |
| `android-ramdisk.cpio.gz` SHA-256 | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `bzImage` SHA-256 | `498ee6401b7792853e34ce551ba81b7804199899a04879a767746949e052ebf6` |
| Opt-In Developer Overlay | Read-only `gms_overlay.ext4.img` on isolated `%TEMP%\qiv_7b0_triage` (`Play Store 55.1.11-34`, `GMS 26.49.34`, `x86_64`) |
| System WebView | `com.android.webview` `134.0.6998.135` (`versionCode=699813507`, `targetSdk=35`, valid/enabled) |
| Live IPv6 Fast-Fallback Gate (`[phase7b][hw][ipv6]`) | **PASS** (`ping6_ms=95.1`, `rejected_delta=1`, `v4_ping=ok`, `idle_cpu=0.659%`, `avcs=0`, `readbacks=0`, `hlt=0`) |

---

## 2. Platform Feature & Capability Audit (`pm list features`)

Comparing the live guest `features.txt` (`64` declared features with GMS overlay) against the Play Store filtering checklist immediately explains why multiple flagship apps are marked incompatible:

| Capability / Property | Current Live State (`sku=angle`) | Impact on Play Store & Apps | Target Phase |
|---|---|---|---|
| OpenGL ES version (`reqGlEsVersion`) | **`0x30000` (GLES 3.0 only)** | Filters out GLES 3.1/3.2 games (**PUBG Mobile**, modern UE/Unity titles) and triggers `eglCreateContext: Requested version is not supported` in Chromium | **7B.1 / 7B.4** (GLES 3.1/3.2 on ANGLE) |
| Vulkan features (`android.hardware.vulkan.*`) | **Absent** on default `sku=angle` (present only on `--gfx-backend vulkan`, `D2`) | Filters out Vulkan-required games until `7B.6` promotes Vulkan 1.3 | **7B.6** |
| `android.hardware.microphone` | **Absent** (removed in `7A.5 S3.2`) | Filters out voice-chat games (**PUBG Mobile**) and voice/call social apps | **7B.3** (WASAPI mic capture) |
| `android.hardware.location.gps` | **Absent** (only `location` + `location.network`) | Filters out GPS-requiring social/maps/AR apps (**Facebook** check-ins/integrity) | **7B.2** (`IGnss` HAL) |
| `android.hardware.camera.autofocus` | **Absent** (`camera`, `camera.any`, `camera.front` present) | Filters out apps declaring `<uses-feature android:name="android.hardware.camera.autofocus"/>` | **7B.1** |
| `android.hardware.bluetooth` / `bluetooth_le` | **Absent** | Filters out apps requiring Bluetooth/BLE feature flags | **7B.1 / 7B.2** |
| Display DPI & Form Factor | **`1920x1080` @ `280 dpi` (`sw617dp`)** | Non-standard DPI bucket + Play Store selects **Tablet** chip (visible in both Facebook & PUBG Mobile screenshots) instead of standard Phone `420`/`480 dpi` | **7B.1** |
| Refresh Rate (`DisplayModeRecord`) | **Single `60.0 Hz` mode (`mRefreshRateChangeable=false`)** | Locks high-FPS games to 60 Hz; no 90/120 Hz mode | **7B.4** |
| Present Fences (`HWC3`) | **`presentFence = -1`** (`SurfaceFlinger: trackPendingFrame: Invalid present fence` 60×/s) | `DisplayPresentTime=-1`, `DequeueBufferDuration` `4.1–7.6 ms`, `High input latency` on `85.6%` of YouTube frames | **7B.4 / 7B.6** |
| Audio Output Flags (`AudioFlinger`) | **Legacy path only (`frameCount=8192`, ~170 ms)** | `AAudio` falls back to `Legacy` (`perf=NO, burst=480`) in Modern Ops | **7B.3** |
| EGL MSAA Configs | **MSAA 2× unsupported** | Unity logs `RenderSurface requested MSAA samples count (2) is unsupported` | **7B.4** |
| 32-bit ABI (`ro.product.cpu.abilist32`) | **Empty (`64-bit` only: `x86_64,arm64-v8a`)** | Blocks 32-bit `armeabi-v7a` apps and triggers legacy Chrome 101 `x86` crash (`crbug.com/1303857`) | **7B.7** (Chrome/WebView) & **7C** (`armeabi-v7a`) |
| Build Flavour & Keys | **`userdebug` / `test-keys` + `QivPlayer` identity** | Triggers Promon SHIELD anti-tamper (`Clash of Clans` `xjsxw.r: 02`) and Play Integrity `MEETS_DEVICE_INTEGRITY` failure | **`D8` shipping `user` build** / **Non-Goal (attestation)** |

---

## 3. Flagship 10-App Triage Matrix

All live installs and launches ran on isolated `%TEMP%\qiv_7b0_triage` (Android 16 `dev` image, ANGLE default, `x86_64,arm64-v8a`). Rows 1–6 were live-tested on Play Store in this session; rows 7–10 record baseline capability-filter audit status (not live-installed in this session).

| # | App (`Package`) | Session Mode | Play Store Status | Downloaded ABI / Version | Runtime Result | Exact Observed Signature / Root Cause | Assigned Bucket |
|---|---|---|---|---|---|---|---|
| 1 | **Google Chrome** (`com.android.chrome`) | **Live tested** | Installable | **`x86_64`** (`101.0.4951.61`, `vc=495106126`, `targetSdk=31` — legacy Monochrome AAB containing `lib/x86/` + `lib/x86_64/libmonochrome.so`) | **FAIL (launch crash)** | `java.lang.RuntimeException: Starting in 64-bit mode requires the 64-bit native library` (`crbug.com/1303857#c7`) in `FirstRunActivity`; `0` AVCs, `0` tombstones. *(AOSP `org.chromium.chrome` x86_64 runs cleanly with `sandboxed_process0`.)* | **Phase 7B.7** (and ABI preference / Trichrome WebView audit) |
| 2 | **Clash of Clans** (`com.supercell.clashofclans`) | **Live tested** | Installable | **`x86_64`** (`19.32.21`, `vc=190032022`, `targetSdk=36`, `split_config.x86_64.apk`) | **FAIL (launch crash in 68 ms)** | `E Report: xjsxw.r: 02` inside `libsupercell_clashofclans.so` `JNI_OnLoad` (`CoreComponentFactory.<clinit>`) immediately after probing `/proc/net/unix`, `ro.debuggable`, and `/sys/fs/selinux/enforce` (Promon SHIELD root/`userdebug`/`test-keys` check). `0` tombstones. | **`D8` signed `user` build** + **Play Integrity / Anti-Tamper Non-Goal** |
| 3 | **Modern Ops** (`com.edkongames.mobs`, ~800 MB 3D FPS) | **Live tested** | Installable | **`x86_64`** (`10.20`, `vc=1020`, `targetSdk=36`, Unity `6000.3.30f1` IL2CPP + `config.astc` asset packs) | **PASS (launches cleanly, 0 crashes)** | `PID=9744` (`633 MB` RSS), `3× 1920×1080` SurfaceView buffers, `AAudio` `AAUDIO_OK`. Warnings: `MSAA(2)` unsupported (fallback `1`), `AudioFlinger` flags mismatch (`Legacy` 8192-frame buffer), `SurfaceFlinger` `Invalid present fence` 60×/s. | **Phase 7B.3** (low-latency AAudio) + **Phase 7B.4** (MSAA/HWC3 fences/120 Hz) |
| 4 | **YouTube** (`com.google.android.youtube`) | **Live tested** | Installable | **`x86_64`** (`split_config.x86_64.apk`, `libgoogle3.so`, `libcronet`, `libdav1dJNI.so`, `libvpx.so`) | **PASS (launches cleanly, 0 crashes)** | `PID=10189` (`327 MB` RSS), `97` frames rendered, p50 `8 ms`, p90 `17 ms`, p95 `36 ms`, p99 `129 ms`, **`83/97` frames `High input latency`**, `DisplayPresentTime=-1`, `SurfaceFlinger` `Invalid present fence` 60×/s. | **Phase 7B.4** (HWC3 present fences / VSync) + **Phase 7B.5** (hardware Codec2/Widevine) |
| 5 | **Facebook** (`com.facebook.katana`) | **Live tested** | **Blocked:** *"Your device isn't compatible with this version."* (Tablet chip selected; Play Store suggests Facebook Lite) | Not downloadable from Play Store | Blocked pre-install | Missing `android.hardware.location.gps`, `android.hardware.microphone`, `android.hardware.camera.autofocus`, `android.hardware.bluetooth*`; `280 dpi` / `sw617dp` Tablet classification; uncertified `userdebug/test-keys` fingerprint; IPv6 timeout risk now resolved in `7B.0`. | **Phase 7B.1** (features + Phone DPI) + **7B.2** (`IGnss`) + **7B.3** (mic) + **7B.5** (Codec2 for Reels) |
| 6 | **PUBG Mobile** (`com.tencent.ig`) | **Live tested** | **Blocked:** *"Your device isn't compatible with this version."* (Tablet chip selected) | Not downloadable from Play Store | Blocked pre-install | `reqGlEsVersion=0x30000` (GLES 3.0 only; no GLES 3.1/3.2 and no Vulkan on `sku=angle`), missing `android.hardware.microphone`, missing `android.hardware.location.gps`, `280 dpi` Tablet layout, `userdebug/test-keys` uncertified fingerprint. | **Phase 7B.1** (features + DPI) + **7B.3** (mic) + **7B.4** (GLES 3.2/120 Hz/ASTC) + **7B.6** (Vulkan 1.3) |
| 7 | **WhatsApp** (`com.whatsapp`) | Baseline audit (`not run` live) | Not installed in this session | Ships `arm64-v8a` / `x86_64` | Not run | Requires `android.hardware.microphone` (voice notes/calls), `camera.autofocus` (QR), `location.gps`; benefits from `7B.0` IPv6 fast fallback. | **Phase 7B.1 / 7B.2 / 7B.3** |
| 8 | **Instagram** (`com.instagram.android`) | Baseline audit (`not run` live) | Not installed in this session | Ships `arm64-v8a` (Meta native stack) | Not run | Same Meta feature/DPI/Codec2/IPv6 requirements as Facebook (`location.gps`, `microphone`, `camera.autofocus`, H.264/HEVC Codec2 for Reels). | **Phase 7B.1 / 7B.2 / 7B.3 / 7B.5** |
| 9 | **Genshin Impact** (`com.miHoYo.GenshinImpact`) | Baseline audit (`not run` live) | Not installed in this session | `arm64-v8a` only (Unity + ASTC + Vulkan/GLES 3.2) | Not run | Requires GLES 3.1+/3.2 or Vulkan 1.1+ (`reqGlEsVersion=0x30000` blocks), GPU-accelerated ASTC compute transcoding (`7B.4`), and per-UID Vulkan 1.3 (`7B.6`). | **Phase 7B.1 / 7B.4 / 7B.6** |
| 10 | **Call of Duty: Mobile** (`com.activision.callofduty.shooter`) | Baseline audit (`not run` live) | Not installed in this session | `arm64-v8a` (Unity + ASTC + anti-cheat) | Not run | Requires GLES 3.1+/3.2, `microphone`, 90/120 Hz (`7B.1`/`7B.3`/`7B.4`), plus server-side anti-cheat / Play Integrity checks outside emulation scope. | **Phase 7B.1 / 7B.3 / 7B.4** + **Anti-Tamper Non-Goal** |

> **Direct answer on Play Store ABI selection:** Every app Play Store allowed us to install (`com.android.chrome`, `com.supercell.clashofclans`, `com.edkongames.mobs`, `com.google.android.youtube`) received its **`x86_64`** split — **not `arm64-v8a`** — because `ro.product.cpu.abilist=x86_64,arm64-v8a` lists `x86_64` first, and those four publishers upload `x86_64` artifacts to Google Play. `arm64-v8a` (Digitalis) is only selected by Play Store when a publisher omits `x86_64` (e.g. Facebook, PUBG Mobile, Instagram, Genshin Impact).

---

## 4. Dedicated Launch-Crash Dossiers

### 4.1 `com.android.chrome` Launch-Crash Dossier (`FOLLOW-UPS.md` #11 -> Target: `Phase 7B.7`)

- **Installed Package:** `com.android.chrome` `versionName=101.0.4951.61` (`versionCode=495106126`, `minSdk=24`, `targetSdk=31`, `primaryCpuAbi=x86_64`).
- **APK Native Slices:** `base.apk` bundles `lib/x86/libmonochrome.so` (116.7 MB), `lib/x86_64/libmonochrome.so` (102.6 MB), `lib/x86/libelements.so`, `lib/x86/libyoga.so` — **no `arm64-v8a` libraries and no `TrichromeLibrary` static shared library installed**.
- **Exact Crash Stack (`logcat -b crash`, 0 tombstones, 0 SELinux AVCs):**
  ```text
  FATAL EXCEPTION: main
  Process: com.android.chrome, PID: 9297
  java.lang.RuntimeException: Unable to start activity ComponentInfo{com.android.chrome/org.chromium.chrome.browser.firstrun.FirstRunActivity}
  Caused by: java.lang.RuntimeException: Starting in 64-bit mode requires the 64-bit native library. If the device is 64-bit only, see alternatives here: https://crbug.com/1303857#c7.
      at E10.c(chromium-Monochrome.aab-stable-495106126:332)
      at pq.onCreate(chromium-Monochrome.aab-stable-495106126:371)
  ```
- **Root Cause:** On Google Play, Chrome's `x86`/`x86_64` track only offers legacy **Monochrome 101** (`targetSdk=31`), which runs Chrome's browser process in **32-bit `x86`** (`use32bitAbi`) and reserves its `x86_64` library for 64-bit WebView clients only. Because QivPlayer is 64-bit-only (`ro.product.cpu.abilist32` is empty), Android 16 starts `com.android.chrome` in a 64-bit `x86_64` Zygote process; Monochrome 101 detects the 64-bit process without a 64-bit browser library and intentionally throws `crbug.com/1303857`. By contrast, the built-in AOSP `org.chromium.chrome` (`x86_64` 64-bit) runs cleanly with `org.chromium.chrome_zygote` and `sandboxed_process0`.
- **Target Fix Plan (`Phase 7B.7`):**
  1. Ship an up-to-date 64-bit WebView / Trichrome configuration (`config_webview_packages.xml`) and investigate Chrome 64-bit compatibility: verify whether Play Store serves modern 64-bit `TrichromeChrome` (134+) once device features/fingerprint/ABI priority are updated in `7B.1`, or whether `x86_64` Play Store devices require either `32-bit x86` secondary ABI (`Phase 7C`) or `arm64-v8a` Chrome 64-bit Trichrome.
  2. Eliminate the `eglCreateContext: Requested version is not supported` log observed in `org.chromium.chrome:privileged_process0` by exposing GLES 3.1/3.2 cleanly in `7B.4`.

### 4.2 `com.supercell.clashofclans` Launch-Crash Dossier

- **Installed Package:** `com.supercell.clashofclans` `versionName=19.32.21` (`versionCode=190032022`, `targetSdk=36`, `primaryCpuAbi=x86_64`, `split_config.x86_64.apk`).
- **Exact Launch Sequence (68 ms total, 0 native tombstones):**
  1. `23:27:34.508` — `nativeloader` loads `lib/x86_64/libsupercell_clashofclans.so` cleanly (`ok`).
  2. `23:27:34.540` — `avc: denied { read } name="unix" dev="proc"` (app probing `/proc/net/unix`).
  3. `23:27:34.556` — `avc: denied { read } name="enforce" dev="selinuxfs"` (app probing SELinux status).
  4. `23:27:34.561` — `W libc: Access denied finding property "ro.debuggable"`.
  5. `23:27:34.576` — `E Report: xjsxw.r: 02` -> `FATAL EXCEPTION: main` thrown from `JNI_OnLoad` (`CoreComponentFactory.<clinit>` -> `System.loadLibrary`).
- **Root Cause:** Supercell bundles **Promon SHIELD** inside `libsupercell_clashofclans.so`. Error `02` is Promon SHIELD's runtime environment integrity failure triggered on our `userdebug` / `test-keys` / `su`-present development build (and potentially non-certified device checks). It is **not** a Digitalis translation crash, **not** an ANGLE/Vulkan crash, and **not** a QivPlayer SELinux regression (`untrusted_app` is supposed to be denied `proc_net` and `selinuxfs` under standard AOSP SELinux).
- **Target Action:** Re-test Clash of Clans on a `D8` signed **`shipping` (`user` / `release-keys`, no `su`, `ro.debuggable=0`)** image once the owner generates release keys. Per `S3.6` Q2, QivPlayer will **not** spoof hardware attestation or build anti-cheat bypass hooks.

---

## 5. Graphics & Frame-Pacing Lag Root-Cause Profile

Measured directly via `dumpsys gfxinfo <pkg> framestats`, `dumpsys SurfaceFlinger --latency`, `dumpsys display`, and Unity/AudioFlinger logs on the RTX 3060 host (ANGLE D3D11 default):

| Signal | Measured Value | Diagnosis & Owner Workstream |
|---|---|---|
| `SurfaceFlinger` error log | **`E SurfaceFlinger: trackPendingFrame: Invalid present fence`** emitted every `~16.7 ms` (60×/sec continuously) | `QivHwc3` returns `presentFence = -1` (no real guest sync-file fence). SurfaceFlinger's `FrameTimeline` loses hardware present timing (`DisplayPresentTime = -1`) -> **Phase 7B.4 / 7B.6** (`FOLLOW-UPS.md` #6). |
| YouTube `gfxinfo` (`97` frames) | p50 `8 ms`, p90 `17 ms`, p95 `36 ms`, **p99 `129 ms`**, **`83/97` (`85.6%`) `High input latency`**, `DequeueBufferDuration` `4.2–6.4 ms` | App thread stalls waiting in `dequeueBuffer` + synthetic VSync phase drift without hardware VBlank sync -> **Phase 7B.4** (DXGI Flip-Discard + host VBlank sync + HWC3 present timing). |
| Settings `gfxinfo` (`38` frames) | p50 `7 ms`, p90 `10 ms`, **p95 `81 ms`**, `11/38` (`28.9%`) `High input latency`, `DequeueBufferDuration` `4.1–7.6 ms` | Confirms the compositor/VSync stall occurs even on pure 2D x86_64 system UI (independent of Digitalis ARM64 translation). |
| Display refresh rate | Fixed `60.0 Hz` (`supportedModes=[60.0]`, `mRefreshRateChangeable=false`) | Needs 60/90/120 Hz mode table in HWC3 + host monitor VBlank synchronization -> **Phase 7B.4**. |
| Modern Ops (Unity 6000.3) | `MSAA(2)` unsupported -> fallback `1`; `AAudio` fell back to `Legacy` (`frameCount=8192`, ~170 ms) | Needs EGL MSAA config exposure (**7B.4**) and low-latency `AUDIO_OUTPUT_FLAG_FAST` + WASAPI MMCSS Pro Audio 10 ms period (**7B.3**). |

---

## 6. Failure Partition Table (Every Finding Mapped to Exactly One Bucket)

| Finding | Bucket | Rationale |
|---|---|---|
| Guest IPv6 probes stalling silently before IPv4 fallback (`FOLLOW-UPS.md` #3) | **Phase 7B.0 (FIXED)** | Immediate RFC 4443 ICMPv6 Destination Unreachable (`95.1 ms` live on WHPX, fuzzed 20k runs under ASan/UBSan). |
| Play Store Tablet classification (`280 dpi` / `sw617dp`) & missing `camera.autofocus` / `bluetooth*` feature XMLs | **Phase 7B.1** | Standard mobile DPI buckets (`320`/`420`/`480`), Phone portrait/landscape presets, and complete `feature_evidence.tsv`-backed feature declarations. |
| Missing `android.hardware.location.gps` & realistic battery/sensor variance | **Phase 7B.2** | Virtual `IGnss` HAL (`QivGnss`) + realistic non-static Battery/Sensor variance HALs. |
| Missing `android.hardware.microphone` & 170 ms `Legacy` AAudio buffer in Unity FPS games | **Phase 7B.3** | Bidirectional WASAPI microphone capture (`android.hardware.microphone`) + MMCSS Pro Audio `FAST` 10–20 ms output path. |
| `reqGlEsVersion=0x30000` (GLES 3.0), unsupported MSAA(2), fixed 60 Hz, `Invalid present fence` lag (`High input latency`), ASTC CPU decode overhead | **Phase 7B.4** | GLES 3.1/3.2 + MSAA on ANGLE, 90/120 Hz HWC3 + DXGI Flip-Discard / host VBlank sync, GPU compute ASTC transcoding. |
| Software-only video decoding for YouTube/Facebook Reels & Widevine L3 DRM for streaming apps | **Phase 7B.5** | Hardware-backed Codec2 HAL (NVDEC/AMF/QSV) + Widevine L3 DRM research/integration + updated WebView. |
| Missing `android.hardware.vulkan.*` on default backend, real guest sync-file present fences, shared `VkDevice` / `angle_mutex_` contention | **Phase 7B.6** | Out-of-process `qiv_gpu_worker.exe`, per-UID `VkDevice`, honest Vulkan 1.3 promotion, guest `sync_file` fences (`FOLLOW-UPS.md` #1, #2, #6, #13, #14, #21). |
| `com.android.chrome` `crbug.com/1303857` (Monochrome 101 32-bit browser served on `x86_64`) & in-app WebView login verification | **Phase 7B.7** | WebView/Trichrome 64-bit packaging + Chrome ABI selection / compatibility validation + flagship re-verification gate. |
| Legacy 32-bit-only `armeabi-v7a` / `x86` APKs (`ro.product.cpu.abilist32` empty) | **Phase 7C (`armeabi-v7a` handoff)** | Deferred intentionally out of 64-bit Phase 7B to avoid expanding translator attack surface prematurely. |
| `com.supercell.clashofclans` Promon SHIELD `xjsxw.r: 02` (after `D8` signed `user` re-test) & Play Integrity `MEETS_DEVICE_INTEGRITY` / hardware attestation | **Play Integrity / Anti-Tamper Non-Goal** | Re-test on owner-signed `D8` `user` image first; per `S3.6` Q2, QivPlayer never spoofs hardware attestation or bypasses DRM/anti-cheat. |

---

## 7. Dual-Stack IPv6 SSRF Scope Specification (`FOLLOW-UPS.md` #3)

Phase 7B.0 keeps `QivNetDevice` **strictly IPv4-only on host egress** (zero `AF_INET6` sockets opened on Windows) while rejecting guest unicast IPv6 probes immediately via RFC 4443 ICMPv6 Destination Unreachable (Type 1, Code 0). If a future phase enables real dual-stack IPv6 NAT forwarding in `QivNetDevice`, **all five security controls below are mandatory before opening the first host `AF_INET6` socket**:

1. **Mandatory Static IPv6 Egress CIDR Denylist** (checked on every destination IPv6 address before any `WSASocketW(AF_INET6, ...)` / `connect()` / `sendto()`, mirroring `is_blocked_egress_ipv4`):
   - `::/128` — Unspecified address.
   - `::1/128` — Host IPv6 loopback (RFC 4291).
   - `fe80::/10` — Link-local unicast (host LAN neighbors, hypervisor virtual switches).
   - `fc00::/7` — Unique Local Addresses (ULA / private RFC 4193 LANs).
   - `ff00::/8` — IPv6 multicast (mDNS, SSDP, NDP, host LAN discovery).
   - `::ffff:0:0/96` — IPv4-mapped IPv6 addresses (**critical SSRF bypass vector**: must either be denied outright or unwrapped and passed through the full IPv4 `is_blocked_egress_ipv4` + `HostAddressSet` policy; denying outright is preferred to prevent dual-stack socket confusion).
   - `64:ff9b::/96` and `64:ff9b:1::/48` — NAT64 well-known & local-use prefixes (RFC 6052 / RFC 8215; prevents smuggling blocked IPv4 destinations via NAT64).
   - `2002::/16` — 6to4 (RFC 3056; embeds arbitrary IPv4 addresses including `127.0.0.1` / `169.254.169.254`).
   - `2001::/32` — Teredo tunneling (RFC 4380; embeds obfuscated IPv4 endpoints).
   - `::/96` (deprecated IPv4-compatible), `::ffff:0:0:0/96` (RFC 2765 IPv4-translated), and `fec0::/10` (deprecated site-local).
   - `2001:db8::/32` and `100::/64` — Documentation & discard-only prefixes (RFC 3849 / RFC 6666).
2. **Dynamic Host IPv6 Interface Enumeration (`HostAddressSet` Extension):**
   - Extend `HostAddressSet` (`GetAdaptersAddresses(AF_UNSPEC, ...)` + `NotifyIpInterfaceChange`) to track every local unicast IPv6 address assigned to every Windows host NIC (including global unicast `/128` addresses from ISP SLAAC/DHCPv6 and VPN/WSL2/Hyper-V virtual adapters) and block guest egress to all of them (preventing guest access to host services listening on public IPv6 interfaces).
   - Fail closed on `HostAddressSet` enumeration failure (refuse all IPv6 egress if local IPv6 interfaces cannot be enumerated).
3. **Socket Hardening:**
   - Set `IPV6_V6ONLY = 1` unconditionally on every `AF_INET6` NAT socket so Windows dual-stack sockets can never implicitly dial IPv4 destinations.
   - Apply the same flow-table cap (`max_nat_sockets` shared across IPv4 + IPv6), per-protocol `NatTokenBucket` rate limits, and `WSA_FLAG_NO_HANDLE_INHERIT` discipline.
4. **NDP / SLAAC / DNS64 Boundary:**
   - Never bridge raw guest NDP/RA packets to the host NIC; synthesize a minimal guest-only `/64` ULA or link-local RA inside `QivNetDevice` with strict RFC 4443 error suppression and rate limiting.
   - Preserve DNS reply matching (`dns_question_hash` + `dns_reply_matches`) for `AAAA` queries, and never allow guest-directed DNS queries to bypass the IPv6 SSRF table.
5. **Mandatory Verification Gates Before Enabling Dual-Stack IPv6:**
   - Unit tests for every CIDR prefix above (including `::ffff:127.0.0.1`, `::ffff:169.254.169.254`, `64:ff9b::7f00:1`, `2002:7f00:0001::1`), live host IPv6 listener SSRF hardware gate (`[phase7b][hw]`), and 20,000+ run `libFuzzer` + ASan/UBSan coverage of the IPv6 NAT decoder.
