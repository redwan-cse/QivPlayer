<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.7 Audit Report: Flagship 64-Bit App/Game Compatibility, Upright Orientation & 120+ Hz VSync, AIDL Camera & QR/Video Injection, Split-APK Bundles, Voice `AudioEffect`, Map Picker & Developer Options

**Date:** 2026-12-31 (Merged into `main` @ `30635c6` via PR `#50` and promoted to live `aosp16` on 2027-01-01)
**Branch:** `feat/phase-7b7-compat-camera-location` → merged `main` (`30635c6`; candidate AOSP build bound to `30e1ba2`)
**Candidate Stage:** `J:\DevDrive\qiv-deps\stage\aosp16-7b7` (`repo_dirty=false`) → promoted to live `J:\DevDrive\qiv-deps\stage\aosp16`

---

## 1. Candidate Image Provenance (`aosp16-7b7`)

| Field | Value |
|---|---|
| `lunch_target` | `qivplayer_x86_64-bp4a-userdebug` (`flavour=dev`) |
| `repo_commit` | `30e1ba2a03236151d79783177b72d2ba558935f8` (`repo_dirty=false`) |
| `aosp_manifest_sha256` | `b9bddab071ea9f2845e88899b1ac795fa5ae8b470942e987da719c32339c3025` |
| `kernel` | Linux `6.1.193` (`bzImage` SHA-256 `32767c092d8669f25e870ddc7f41986b3deaeb50b868d0e6b7215b5399`) |
| `system.erofs.img` | `a89232097367230b015662bcf12dec53758b53f7e2a5edc647bfa4230ba7a64b` |
| `vendor.erofs.img` | `3415c2f182af98cb56c264505f05d015ec9080e0fbe6ff1bded92f6d52df0b9a` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| ABI Pins | `asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12` |
| `dump.erofs` Vendor Checks | `android.hardware.camera.autofocus.xml` + `android.hardware.camera.front.xml` present; `0` Bluetooth XMLs; `0` Phase 7B test APKs in `/system/app`; all `apex_sepolicy_tests` PASS |

---

## 2. Implemented Deliverables & Root-Cause Fixes

1. **Upright Orientation Lock & 120–240 Hz VSync Phase Tuning (`4e24231`):**
   - Added framework letterbox overlay `guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/values/config.xml` (`config_letterboxIsPolicyForIgnoringRequestedOrientationEnabled=true`, `config_letterboxBackgroundType=0`, `config_letterboxIsEducationEnabled=false`).
   - Enforced `cmd window fixed-to-user-rotation enabled`, `cmd window user-rotation lock 0`, and `cmd window set-ignore-orientation-request true` both in `qiv_boot_complete.sh` and inside `host/app/display_runtime.cpp` (`build_live_rotate_adb_commands`) so Tablet watch/Shorts and Phone Fullscreen modes (YouTube, TikTok, Instagram) never rotate 90° sideways on PC monitors.
   - Tightened `ro.surface_flinger.vsync_event_phase_offset_ns` and `ro.surface_flinger.vsync_sf_event_phase_offset_ns` from `6000000` (6 ms) to `1000000` (1 ms) to provide clean 120–240 Hz composition headroom.
2. **100% AIDL HAL Verification, Honest GL ETC1 & Camera2 Autofocus / Orientation / Zoom (`4e24231`, `abd422e`):**
   - Empirically verified on live Android 16 that `android.hardware.camera.provider@2.7-service-google` registers AIDL V3 `android.hardware.camera.provider.ICameraProvider/internal/0` with **zero** legacy HIDL (`format="hidl"`) vendor VINTF entries.
   - Fixed front-camera `rotate_and_crop` 180° inversion bug (`compute_sensor_prerotation_deg(270, true, true) == 0`), added `CaptureRGB` orientation handling, and added clamped digital `zoom_ratio` `[1.0..8.0]` in `QIV_CAMERA_HAL_PATCH_V5`.
   - Honestly upgraded `android.hardware.camera.xml` → `android.hardware.camera.autofocus.xml` (backed by real `EmulatedRequestState::ProcessAF()`, `minimumFocusDistance=20.0`, `5` AF modes, updated `feature_evidence.tsv`, and exact golden `features_{angle,vk11,vk12,vk13}.txt`) and exposed `GL_OES_compressed_ETC1_RGB8_texture` in `libGLESv2_qiv.so`.
   - Added WIC static QR-image injection (`image_file`, `<= 32 MiB`, `<= 8192×8192`, `fit_contain` letterbox with `border_luma=240` preserving all four QR corner finder squares) and runtime-loaded Media Foundation looping MP4 injection (`video_file`, `<= 2 GiB`, `<= 250 ms` stop release, `0%` idle CPU) in `host/devices/media_camera_capture.*`.
3. **Privacy-First Interactive Virtual Location Map Picker (`2bcbfea`, `3ed7c3a`, closes `FOLLOW-UPS.md` #26):**
   - Added pure C++23 Web Mercator projection, strict HTTPS allowlist (`{tile.openstreetmap.org, nominatim.openstreetmap.org, get.geojs.io}`), bounded JSON parsers (`<= 64 KiB` Nominatim, `<= 16 KiB` IP-geo), `MapGeoClient` (WinHTTP TLS 1.2+, zero redirects, `<= 512 KiB` tile cap, `<= 64 MiB` 7-day disk cache, `>= 1100 ms` Nominatim pacing, zero Windows OS geolocation APIs, `0` background sockets when closed), and WSL2 ASan/UBSan fuzzer `fuzz_map_geo_json` (20,000 runs clean).
   - Added native D3D11 + ImGui `--location-picker --instance <id>` utility window (`host/shell/map_picker.*`) with pan, zoom-around-cursor, click-vs-drag (`> 5 px`) blue pin, address search, one-click / opt-in (`gnss_use_ip_center=false` default) **Approximate IP Location**, offline vector graticule + city markers fallback, mandatory `© OpenStreetMap contributors` attribution, top-bar `...` → `"Virtual Location..."` shortcut, and Settings → Location & Sound/Camera pickers.
4. **Developer Options Settings Tab & `adb_enabled=false` Runtime Isolation (`8222464`):**
   - Added Settings Tab #10 `"Developer options"` with loopback-only `ADB debug` (`Disabled` vs `Enable local connection (127.0.0.1)` + Copy address; zero `0.0.0.0` / LAN exposure), read-only `Disk sharing` indicator (`Read-only shared system disk`), and reserved disabled Phase 7B.8 `Root access` slot (`Stock — Unrooted`).
   - Persisted `InstanceConfig::adb_enabled` (default `true`, preserves `adb_port`, `boot_only_changed=true`), added `--no-adb` CLI override, and verified `QivAdbBridge == nullptr` + `AppTabBridge` dormant + TCP loopback refused when disabled.
5. **Hardened Split-APK / `.apks` / `.xapk` / `.apkm` + OBB Bundle Installer (`33e0dc1`):**
   - Added pure C++23 ZIP32/ZIP64 Central Directory pre-validator (`host/app/apk_bundle.*`) rejecting zip-slip (`..`), absolute/UNC/drive/ADS paths, Unix symlinks (`0120000`) & Windows reparse points (`0x0400`), `> 512` entries, and `> 4 GiB` decompression bombs **before** invoking `System32\tar.exe`, with ABI-aware 64-bit split selection (`x86_64` preferred over `arm64-v8a`, skipping 32-bit splits and failing closed on 32-bit-only bundles), RAII temp cleanup, post-extraction canonical path + non-reparse verification, `adb install-multiple -r` + OBB push, and WSL2 ASan/UBSan fuzzer `fuzz_apk_bundle_zip` (20,000 runs clean).
6. **Voice Call `AudioEffect` (`VOICE_COMMUNICATION` + AEC + NS) (`d5d122c`, `2360526`):**
   - Extended `QivHalProbe` with `camera` (AF retry convergence + Back/Front YUV luma stats) and `voice_comm` (`AudioSource.VOICE_COMMUNICATION` + `AcousticEchoCanceler` + `NoiseSuppressor`), verified live end-to-end on the `7B.3` WASAPI capture ring (`aec_avail=1, aec_on=1, ns_avail=1, ns_on=1, samples>=9600, rms>0.05`, `<= 250 ms` release, `0` AVCs).

---

## 3. Automated Hardware, Unit, Static-Analysis & Fuzz Verification Evidence

| Gate / Check | Command / Scope | Result | Key Metrics |
|---|---|---|---|
| **Phase 7B.7 Live WHPX Gate** | `[phase7b][hw][compat_7b7]` on `aosp16-7b7` (`30e1ba2`) | **PASS** (`111/111` asserts) | Part A: `aidl=100%`, `upright=locked` (persists across live Rotate), `vsync_sf=1ms`, `etc1=1`, `cam_af=1`, asymmetric QR `qr_std=104.7`, `mp4_ok=1`, `vc_aec=1`, `vc_ns=1`, `xapk=ok`, `WebView=134.0.6998.135`, `Adreno 740` ES 3.2 `x86_64`+`arm64-v8a` PASS, `idle=0.896%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop=501.3ms`; Part B (`adb_enabled=false`, `Adreno 840`): `adb_bridge=null`, `tcp_refused=1`, `serial_bc=1`, `frames=167`, `readbacks=0`, `hlt=0`, `stop=172.1ms` |
| **Golden Features Gate** | `[phase7a5][hw][features]` on `aosp16-7b7` | **PASS** (`57/57` asserts) | `sku=angle` (`60` exact golden), `sku=vk13` (`63` exact golden), `readbacks=0`, `hlt=0` |
| **Camera Regression Gate** | `[phase6h][camera][hw]` on `aosp16-7b7` (`30e1ba2`) | **PASS** (`68/68` asserts) | `jpg=1392x1856`, `total_stop=181.9ms`, `idle_cpu=0.078%`, single-attempt corrupt-media fail-closed (`0` retries over 750 ms), `avcs=0` |
| **Audio Capture Gate** | `[phase7b][hw][audio_capture]` on `aosp16-7b7` | **PASS** (`68/68` asserts) | `fast_perf=12`, `cap_frames=14400`, `rms=0.345`, `sigkill_stop_ms=0.0`, `idle=0.664%`, `avcs=0` |
| **GNSS Regression Gate** | `[phase7b][hw][gnss]` on `aosp16-7b7` | **PASS** (`57/57` asserts) | Tokyo + London live hot-switch, keyguard-dismissal race fixed, `pre_idle=0.469%`, `post_idle=0.508%`, `avcs=0` |
| **GPU Worker / Vk 1.3 Gate** | `[phase7b][hw][gpu_proc]` on `aosp16-7b7` | **PASS** (`81/81` asserts) | `low_il=0x1000`, `vk_api=1.3`, `deqp_mf=PASS`, `memtrack=PASS`, `restarts=1`, `idle=0.195%`, `avcs=0` |
| **GLES 3.2 / dEQP Gate** | `[phase7b][hw][gles32]` on `aosp16-7b7` | **PASS** (`100/100` asserts) | `196610`, `x86_64`+`arm64` PASS, `dEQP` `98` Pass / `2` NotSup / `0` Fail, D3D11 `196608` PASS, `idle=0.000%` |
| **Windows RelWithDebInfo** | `clang-cl-relwithdebinfo -WarningsAsErrors` + `~[hw]` | **PASS** (`245/245`, `124,496` asserts) | `/W4 /WX` `0` warnings (includes 6 Important + 9 Minor review hardening regression tests) |
| **Windows Release** | `clang-cl-release -WarningsAsErrors` + `~[hw]` | **PASS** (`243/243`, `124,422` asserts) | `/W4 /WX` `0` warnings |
| **Static Analysis** | `tools/run_clang_tidy.ps1` | **PASS** (`69/69` files, `0` warnings) | Clean after Important + Minor review fix passes |
| **Nightly Inventory** | `tools/run_hw_nightly.ps1` vs `[hw]~[soak]` | **PASS** (`62` filters, `134/134` tests) | `0` duplicates, `0` missing, `0` extra |
| **Linux CI + Fuzzing** | `WSL2 tools/ci_linux_check.sh` (8/8) + post-minor fuzzers | **PASS** (all 8 stages) | Includes `fuzz_map_geo_json` (20k), `fuzz_apk_bundle_zip` (20k), `check_hygiene.py`, `check_feature_evidence.py` (`24` XMLs), Mesa Lavapipe+VVL oracle (`0` aborts) |

### Post-Review Hardening Fixes Applied (6 Important + 9 Deferred Minors)
- **ZIP CD vs LFH & `bsdtar` extraction hardening (`host/app/apk_bundle.*`, `host/app/main.cpp`):** Rejected glob metacharacters (`* ? [ ]`), trailing `.`/` `, Win32 reserved device names (`CON`, `PRN`, `AUX`, `NUL`, `COM1`–`9`, `LPT1`–`9`), invalid UTF-8 (`MB_ERR_INVALID_CHARS`), duplicate/case-colliding CD entries, and unsupported compression methods (`!= 0, 8`); added pre-extraction Local File Header cross-check (`verify_zip_local_file_header`), live 4 GiB extraction budget watchdog, exact on-disk size verification against CD `uncompressed_size`, unexpected-file staging tree audit, `BCryptGenRandom` 64-bit hex staging nonce, and Win32 `32,700`-char `CreateProcessW` command-line cap guards (`apk_bundle.cpp` + `main.cpp`).
- **Zero-idle-CPU map picker & strict URL/JSON/cache hardening (`host/app/map_tile_math.hpp`, `host/app/map_geo_client.*`, `host/shell/map_picker.*`, `host/app/main.cpp`):** Replaced manual `map_picker_pending_net` counter with `MapGeoClient::has_pending_work()`, added `poll_failed_tiles()`, and added bounded failed-tile cooldown in `MapPickerView`; enforced 3 non-empty bounded numeric `z/x/y` tile segments (`z` in `[2, 18]`, `x,y < 2^z`), skipped unpaired UTF-16 surrogates in `parse_json_string()`, restricted IP-geo `city`/`country` to JSON string or `null`, neutralized ImGui `##` delimiters with `PushID`, tightened disk cache pruning (`% 8u`), added `FILE_ATTRIBUTE_REPARSE_POINT`/symlink guards on cache I/O, used overflow-safe `max_bytes - body.size()`, and added checked WinHTTP TLS 1.2+ fallback (`enforce_tls12_or_newer_policy()`).
- **Camera media, HAL stride widening, Developer UI & test isolation (`host/devices/media_camera_capture.*`, `host/devices/qiv_camera.*`, `guest/android/patches/camera/qiv_camera_client.hpp`, `host/app/instance_manager.cpp`, `host/shell/imgui_overlay.*`, `host/tests/camera_media_test_helpers.*`, `host/tests/test_phase7b_hw.cpp`):** Added straight-BGRA alpha compositing over `border_luma` for transparent QR PNGs, `normalize_mf_video_format()` for mid-stream `CURRENTMEDIATYPECHANGED`, single-attempt `failed_media_gen` fail-closed sleep on corrupt/missing media, `uint64_t` stride overflow checks in `qiv_camera_client.hpp` (compiled into rebuilt `aosp16-7b7`), strict `MB_ERR_INVALID_CHARS` in `validate_camera_media_file()`, `adb_port == 0` guard in Developer options (`format_local_adb_endpoint()`), moved test PNG/MP4 fixture writers out of production `qiv_devices` into test-only `camera_media_test_helpers.*`, upgraded live QR probe to an asymmetric 3-finder pattern, and wrapped Part B Winsock/socket cleanup in RAII guards.

---

## 4. Conditional Policies & Clean Phase Handoffs (`7B.9` & `7C`)

### Conditional Virtual Bluetooth Policy
- **Decision:** Keep `android.hardware.bluetooth` and `android.hardware.bluetooth_le` honestly in `qiv_unavailable_features.xml` (zero unbacked Bluetooth XMLs in `vendor.erofs.img`).
- **Rationale:** Faking Bluetooth XMLs without a real virtual BT HCI HAL crash-loops `com.android.bluetooth` and triggers RescueParty. None of the automated compatibility gates require Bluetooth; if owner live Play Store testing on `aosp16-7b7` proves Bluetooth is the sole remaining blocker for a target app, a real zero-idle virtual BT HCI HAL can be scoped separately.

### Widevine DRM Policy (`S3.6` Legal Boundary)
- Proprietary Widevine binaries (`libwvdrmengine.so` / `android.hardware.drm@1.4-service.widevine`) are **not** committed to Git and **not** bundled into base `system.erofs.img` or `vendor.erofs.img`. AOSP ClearKey DRM remains present for standard non-proprietary media playback.

### Phase 7B.8 (`QivRoot` Companion Integration) Entry Handoff
- With `7B.0`–`7B.7` merged at `main` `30635c6`, promoted to live `aosp16`, and Settings Tab #10 (`Developer options`) carrying the reserved `Root access` card slot (`Stock — Unrooted`), all preceding QivPlayer prerequisites for **Phase 7B.8** are complete.
- Companion repository `..\QivRoot\` has reached verified standalone offline baseline **`QivRoot 0.1.1`** (`c8a700e`, `T0`–`T7` offline complete; **`G0` live boot and `G1` device qualification remain UNTESTED**). Phase 7B.8 execution remains gated on clean NVMe candidate provenance, unified private loopback ADB supervision (`FOLLOW-UPS.md` `#20`, `#25`), guarded host requalification, and explicit owner approval gates; see [7B8-QIVROOT-WORKSTREAM.md](7B8-QIVROOT-WORKSTREAM.md).

### Phase 7B.9 (`D8` Owner-Signed `user` / `release-keys`) Handoff
| Flagship App | Status on `dev` (`userdebug`/`test-keys`) | Expected Resolution in **7B.9 (`D8` Signed `user`)** |
|---|---|---|
| **WhatsApp** | Launches and runs; displays *"You have a custom ROM installed"* alert because `ro.build.tags=test-keys` / `ro.debuggable=1` | Owner-signed `QIV_IMAGE_FLAVOUR=shipping` (`user`/`release-keys`, `ro.debuggable=0`, zero `su`, Issue `#10`) removes the test-keys/userdebug signal honestly without spoofing attestation |
| **Clash of Clans** | `Promon SHIELD` (`libg.so`) terminates on `userdebug`/`test-keys` (`7B0-TRIAGE-REPORT.md`) | Re-test honestly on `D8` signed `user`/`release-keys` build; hardware TEE attestation bypass remains an explicit non-goal (`S3.6` Q2) |

### Phase 7C (`x86` + `armeabi-v7a` 32-Bit Multilib ABI) Entry Matrix
| Flagship App / Category | Why Handed Off to **Phase 7C** | Phase 7C Deliverable |
|---|---|---|
| **Google Chrome (`com.android.chrome`)** | Play Store serves legacy 32-bit Monochrome slice (`crbug.com/1303857`) on x86_64 devices; 64-bit `com.android.webview` (`134.0.6998.135`) & built-in 64-bit Chromium work cleanly in Phase 7B | `TARGET_2ND_ARCH := x86`, `zygote32`, `CONFIG_IA32_EMULATION=y` |
| **32-Bit-Only Games / Legacy APKs** | Split bundles containing only `armeabi-v7a` or `x86` native libraries (now cleanly diagnosed with a Phase 7C message by `plan_split_apk_bundle`) | 32-bit `x86` + `armeabi-v7a` multilib binary translation |
| **Facebook / PUBG Mobile / Free Fire (Play Store vs `.xapk`)** | Play Store catalog may still report *"Your device isn't compatible"* on uncertified AOSP builds under `S3.6` Q2 (zero Play Integrity keybox spoofing); QivPlayer's new hardened `.xapk`/`.apks` split-APK + OBB installer enables direct `arm64-v8a` runtime verification on `aosp16-7b7` independently of Play Protect | Owner interactive live verification checkpoint on `aosp16-7b7` (YouTube upright Tablet/Phone Fullscreen + Codec2 playback, WhatsApp, Modern Ops, and `.xapk`/`.apks` `arm64-v8a` bundles for Facebook / PUBG Mobile / Free Fire) |
