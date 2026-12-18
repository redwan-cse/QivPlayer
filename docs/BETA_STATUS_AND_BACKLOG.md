<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# QivPlayer Pre-Release / Beta Status, Known Issues & Backlog

**Last Updated:** 2026-12-19  
**Release Stage:** Pre-Release / Beta (`Phases 0–5` + `Phases 6A–6I` + `Phase 7A` + **`Phase 7A.5 W0–W6` merged to `main` at `6bf75db` via PR `#38`**; standalone **`QivAppCloner v1.0`** integration PR `#39` verified on isolated AOSP 16 boot; followed by **Phase 7B** Flagship App/Game Compatibility & HAL Realism Polish and **Phase 7C** `armeabi-v7a` 32-bit ARM Binary Translation)  
**Guest OS Baseline:** Stripped, GMS-free **Android 16 (`android16-qpr2-release`, Baklava, `BUILD_ID=BP4A.251205.006`, honest `dev` `userdebug`/`test-keys` + owner-signed `shipping` `user`/`release-keys` pipeline, `SELinux Enforcing`)** on Linux `6.1.193` LTS (`x86_64`) with hardened **Digitalis ARM64** binary translation (silent hot-path `logd` + per-UID private `qiv_pcache`), 10-user multi-user quota (`fw.max_users=10`), and `com.android.hardware.gatekeeper.nonsecure` vendor APEX.

---

## 1. What Works Today (Beta Feature Matrix)

| Area | Current Beta Capability | Status |
|---|---|---|
| **WHPX MicroVM & Memory** | Direct 64-bit Linux 6.1 boot (`<1 s` headless, `~7–12 s` Android 16), x2APIC, 64 MiB dynamic slabs (`MEM_DECOMMIT` shrink via `qiv_balloon`), 3-tier hardware scaling, `<1.0%` idle host CPU, `0` HLT exits | ✅ Working |
| **Zero-CPU-Readback Graphics (Vulkan + ANGLE D3D11 Dual-Path)** | Full paravirtual **Vulkan** pipeline (`vulkan.qiv.so` ↔ `/dev/qiv_asg` `kAsgFlagVulkanStream` ↔ host `VulkanBackend` + `VulkanSyncThread` async fences/timeline semaphores + DXGI↔Vulkan shared-texture presentation with zero CPU readback and one GPU-to-GPU copy per frame) + **ANGLE Direct3D 11** GLES 3.0 (`--gfx-backend auto\|vulkan\|angle\|software`), DXGI flip-model swapchain, `0` presentation CPU readbacks, `0` leaked Vulkan handles on `SIGKILL`/stop, clean ANGLE-only `0`-GPU graceful degradation, 256 MiB persistent LRU `ShaderDiskCache` + `VkPipelineCache`, full BISE ASTC/ETC2/EAC→BC1/BC3/BC4/BC5/BC7 GPU compute transcoding, 4-tap supersampled downscaling | ✅ Working |
| **Digitalis ARM64 Binary Translation** | `ro.product.cpu.abilist=x86_64,arm64-v8a`, `libberberis_proxy_libvulkan.so` Vulkan 1.3 thunking, single-threaded `zygote64` (`Threads: 1`, `0` `berberis` threads), silenced hot-path `logd` (`0` `berberis: dispatch#`/`trans#`/`interp #` lines by default), single `binfmt_misc` mount, real v2 Hot-PC Gear-2 `qiv_pcache` (`QIV_PCACHE_POPULATED` → `QIV_PCACHE_HIT` + `QIV_PCACHE_WARM_PROMOTED` + `QIV_PCACHE_CORRUPT_RECOVERED` with ASLR-relative offsets and strict per-UID ownership enforcement) | ✅ Working |
| **Virtual GPU Tiers & Device Identity** | Three Adreno tiers (`Low: Adreno 710`, `Medium (Default): Adreno 740`, `High: Adreno 840`) + `Custom...` GPU paired with eight curated matching OEM device presets (new instances start as Samsung Galaxy S23 Ultra with `Adreno (TM) 740`; neutral identity kept only as engineering baseline; see [GPU Tiers & Device Models](GPU_TIERS_AND_DEVICES.md)), auto-synced editable Device Name, IBO shadow cache & guest GL/Vulkan metadata for Adreno `530`/`540`/`640`/`710`/`740`/`840` | ✅ Working (Beta — see Known Issues #4) |
| **Multi-Window Shell & UX** | Standalone **Multi-Device Manager** default launch hub (`qivplayer.exe`), independent resizable **Device Settings** OS window (`--settings --instance <id>`), session-local Win32 IPC (`Reload`/`Restart`/`MgrRefresh`), shared Light/Dark theme, live `320x180` thumbnails, **Full-App Tabs**, flexible instance deletion (any stopped instance—including `default`—deletable when `≥2` instances exist) | ✅ Working |
| **Storage, Networking & Audio** | Grow-only NTFS sparse `userdata.ext4.img` (`64 / 128 / 256 GB` decimal sizing, offline `e2fsck`/`resize2fs`, `ext4 project,quota` + `nodelalloc`), driverless RFC TCP/UDP/DHCP NAT with strict SSRF blocklist, `virt_wifi` realistic router SSIDs, AIDL V4 Virtual SIM, low-latency 48 kHz WASAPI `IAudioClient3` audio output | ✅ Working |
| **Consumer Apps & Optional Play Store** | Base image 100% GMS-free & GPLv3-free: upstream **Chromium M153** (`org.chromium.chrome`, BSD-3-Clause, sign-in disabled via `DevicePolicyEngine`), AOSP **Gallery2**, **Camera2**, **Contacts**, **Files**, **StorageManager**, **Settings**, plus optional out-of-tree standalone **`QivAppCloner` v1.0** (`..\qiv-deps\apps\priv\`, `fw.max_users=10`, `com.android.hardware.gatekeeper.nonsecure` vendor APEX). Experimental Google Play Store overlay is disabled in public `Release` builds (`QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=OFF`) pending licensing review and dev-only opt-in where permitted. Play Store **Firefox** and 3D/2D games run cleanly | ✅ Working (Beta — see Known Issues #1–#2, #5–#6) |
| **Input & Camera** | Win32 Raw Input multi-touch keymapper (`F1` `UI_CURSOR_FREE`↔`AIM_LOCKED`), visual drag-and-drop `KeymapEditor`, `/dev/qiv_camera` paravirtual camera with on-demand Windows Media Foundation webcam (`V4` full-res upright) + draggable `WDA_EXCLUDEFROMCAPTURE` screen-region capture + AOSP Virtual Scene fallback | ✅ Working (Beta — see Known Issues #3, #8) |
| **Security & ADB** | `androidboot.selinux=enforcing` (`0` permissive domains, `0` QivPlayer AVCs including `gpuservice` `/dev/qiv_asg` least-privilege access), unrooted `release-keys` (`su` removed), loopback-only `127.0.0.1:<port>` ADB with `ro.adb.secure=1` + local-owner CPIO `/adb_keys` auto-auth | ✅ Working |

### Phase 7A Verified Live WHPX Gate Metrics & Closed Audit Gaps

Phase 7A closed all three Phase 7A codebase audit items (**Audit Gap #1:** stubbed guest Vulkan 1.3 ICD & host wire decoder; **Audit Gap #2:** Digitalis hot-path `logd` spam & duplicate `binfmt_misc` mount; **Audit Gap #3:** synthetic `qiv_pcache` scaffold replaced with real Hot-PC Gear-2 profile cache) plus all pre-merge security, correctness & CI hardening items (**#6 F1** wire protocol v2 + opcode-table hash handshake, refcounted deferred destruction, bind/descriptor/command-replay bounds, fail-closed session poisoning, host `SPIRV-Tools` validation, global quotas & bounded per-session teardown; **#14 F9** dropped failed DXGI shared copies, explicit `WAIT_ABANDONED`/device-removed handling & non-blocking app-thread present wait; **#9 F4** `androidboot.product.vendor.sku`-gated `/vendor/etc/permissions/sku_vk/`, removed unbacked `deqp.level` XMLs & zeroed `conformanceVersion`; **#7 F2 & #19** Linux `libFuzzer` + Mesa Lavapipe + `VK_LAYER_KHRONOS_validation` CI, manual releases only) and passed every live WHPX hardware & CI gate on `NVIDIA GeForce RTX 3060`:

- **Local CI & Static Analysis (`.\tools\ci-check.ps1 -Quick` + `VK_LAYER_KHRONOS_validation` + `.\tools\test.ps1`):** Linux CI `7/7 PASS` (hygiene/SPDX/LF, ShellCheck, Clang-21 ASan+UBSan on ABI/SPSC + Vulkan wire codec + Hot-PC `qiv_pcache`, `qiv_adbd`, guest GLES, 20,000-run `fuzz_vulkan_wire` libFuzzer+ASan/UBSan `0` crashes/leaks/UB, live Mesa Lavapipe `VK_LAYER_KHRONOS_validation` `0` validation errors / `0` leaked handles), Windows `clang-cl-relwithdebinfo` (`/W4 /WX`, `0` warnings) & `clang-cl-asan`, `clang-tidy` `0` warnings (`56` host files), Khronos validation tests (`22,714` assertions / `27` test cases, `0` validation errors), `199` registered CTests (`109` non-HW unit test cases / `20,152` assertions passed).
- **Phase 7A Live Vulkan 1.3 + ARM64 Digitalis Gate (`[phase7a][hw]`, `19,761` assertions / `11` test cases):**
  - `qiv_vk3d_x86_64.apk` (`x86_64`) & `qiv_vk3d_arm64.apk` (`arm64-v8a`): `QIV_VK3D_CAPS`, `QIV_VK3D_COMPUTE_OK`, `QIV_VK3D_HOTLOOP_OK`, `QIV_VK3D_READY`, deterministic cyan/magenta rendered ASTC pixels verified in DXGI swapchain (`x86_diff=921588`, `arm_diff=921560`), `submissions=256`, `transcoded=4` (ASTC 4x4→BC7 GPU compute), `SIGKILL` `vk_active_sessions_count() == 0`, live `sku=vk` `pm list features` exposing Vulkan 1.3 cleanly with zero `deqp.level` flags.
  - Digitalis ARM64 runtime: `QIV_PCACHE_POPULATED` (cold) → `QIV_PCACHE_HIT` + `QIV_PCACHE_WARM_PROMOTED` (warm) → `QIV_PCACHE_CORRUPT_RECOVERED` (corrupt recovery preserving UID ownership), `0` `berberis: dispatch#`/`trans#`/`interp #` logcat lines, `zygote64` `Threads: 1` (`0` `berberis` threads).
  - System & Fallback invariants: `idle_cpu=0.781%`, `hlt=0`, `readbacks=0/0`, `stop_ms=25.5`, `leaked_vk=0`, `avcs=0` (`SELinux Enforcing`, `ro.adb.secure=1` on `127.0.0.1`); ANGLE-only secondary boot `zero_gpu_degrade=1`, `sku=angle` `pm list features` with zero `android.hardware.vulkan.*` / `deqp.level` flags, `hlt=0`, `readbacks=0`, `stop_ms=32.1`.
- **Phase 5 Gaming Stack Non-Regression (`[phase5][hw]`):** `71` assertions passed.
- **Phase 6H 5-Mode GPU Non-Regression (`[phase6h][gpu][hw]`, `211` assertions):** All 5 GPU profiles (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`) passed `cmd gpu vkjson`, `QivVkTestApk`, Settings, and Chromium M153 (`ink=6132`, `idle_cpu=0.781–0.937%`, `hlt_delta=0`, `readbacks=0`, `avcs=0`).

---

## 2. Known Issues & Unsolved Items (Recorded for Next Cycle)

The following issues are known to remain open or require further live testing and hardening before a v1.0 release:

### P0 — High-Priority App Compatibility & Stability
1. **Google Chrome (`com.android.chrome`) Play Store Crash on Launch**
   - **Symptom:** Installing Google Chrome from Play Store succeeds, but opening `com.android.chrome` crashes/closes immediately (*"Chrome keeps stopping"*). Meanwhile, bundled upstream **Chromium M153** (`org.chromium.chrome`) and Play Store **Mozilla Firefox** (`org.mozilla.firefox`) launch and browse normally.
   - **Next Action:** Capture live isolated `adb logcat -b all`, `/data/tombstones/`, and `dmesg` SELinux AVCs specifically for `com.android.chrome` (suspected TrichromeLibrary / `isolated_app` / `webview_zygote` / seccomp-BPF / Chrome-specific GPU sandbox interaction) and patch at the root cause.
2. **Google Play Store App Compatibility (Facebook `com.facebook.katana` & Modern Games)**
   - **Symptom:** Prior to commit `a9bc6e7`, Google Play Store reported *"Your device isn't compatible with this version"* for Facebook despite switching away from Android Go, and modern games/apps remain unavailable or unverified on the Play Store catalog. Known contributing gaps include: unbacked `android.hardware.location.gps.xml` (no real GNSS HAL; removed in 7A.5 `S3.2` until Phase 7B.2 builds a real virtual GNSS HAL), `ro.opengles.version=196608` (OpenGL ES 3.0 only vs. ES 3.1/3.2), Vulkan 1.2 shared-device cap (vs. isolated Vulkan 1.3), static AOSP example Battery/Sensors HALs, single-mode HWC3 display config, `userdebug` test-key signing (solved in 7A.5 `S3.5b`), and 32-bit-only `armeabi-v7a` slices (Phase 7C).
   - **Next Action:** **Phase 7A.5 (`W0–W6`)** is complete and merged (`6bf75db`); next execute **Phase 7B** ([Plan](plans/2026-12-15-phase-7b-app-game-compat-polish.md)) upon owner approval to triage live Play Store rejections and land Virtual GNSS, realistic Battery/Sensors, multi-mode 60/90/120 Hz HWC3, hardware Codec2 decode, and GPU-process Vulkan 1.3 + ES 3.2; hand any strictly 32-bit-only apps to **Phase 7C**.
3. **Physical Host Webcam & Camera App Real-World Polish**
   - **Symptom:** Early webcam capture showed coarse/blocky/rotated output; commit `a9bc6e7` rewrote `QivCameraClient` (V4 full-resolution upright NV12) and `WebcamCapture` (preferring high-resolution `NV12`/`YUY2` media types with upright orientation), verified via unit tests and synthetic `Camera2` JPEG tests.
   - **Next Action:** Perform live interactive testing with physical Windows webcams across **AOSP Camera2** (photo + video), **WhatsApp**, **Facebook**, and QR scanners; investigate camera facing selection (front vs. back lens mapping), aspect-ratio cropping in Portrait vs. Landscape, and camera-with-audio recording once guest microphone support lands.
4. **Adreno Virtual GPU Edge Cases (`Adreno 710 / 740 / 840` + Custom `530 / 540 / 640`)**
   - **Symptom:** Commit `a9bc6e7` fixed blank Chromium/Skia text under Adreno profiles (`IBO shadow cache` + `GL_VENDOR`/`GL_VERSION`/EGL hardening), verified in automated GPU matrix checks.
   - **Next Action:** Run extended interactive testing of heavy web apps (Chromium/Firefox WebGL, YouTube web, Facebook web) and popular 3D Android games across the three catalog tiers (`710`/`740`/`840`) and Custom (`530`/`540`/`640`) on both ANGLE D3D11 and Native Vulkan backends to flush out any remaining shader/VBO/EBO/framebuffer edge cases.
5. **YouTube App Video & Shorts Playback Reliability**
   - **Symptom:** Native software Codec2 (`media.c2.hal.selection=aidl`) + Clearkey DRM + Gralloc5 YUV420 passes automated H.264/AAC decode gates and browser playback works, but live YouTube app video/Shorts playback has been intermittent across Portrait/Landscape and RAM configurations.
   - **Next Action:** Capture live YouTube app `MediaCodec` / `ExoPlayer` / `SurfaceTexture` / `AudioTrack` logcat traces on both Portrait and Landscape boots; evaluate Widevine/DRM fallback behavior, VP9/AV1 software decode performance, and future host hardware decode offload (Media Foundation / DXVA2).
6. **WhatsApp Stability & Custom-ROM / Integrity Detection**
   - **Symptom:** Live testing previously encountered WhatsApp showing a *"custom ROM"* notice, occasional crashes, or broken UI repair prompts.
   - **Next Action:** Re-test WhatsApp cleanly on the post-`a9bc6e7` build (`REL` + `nodelalloc` + `project,quota` + Adreno IBO fix) to separate actual graphics/storage/crash bugs (which we **will** fix) from Play Integrity / emulator attestation checks (attestation spoofing remains an explicit non-goal).

### P1 — Missing Platform Features (Beta → v1.0)
7. **Guest Microphone / Audio Input (`QIV_DEV_AUDIO` Capture Stream)**
   - WASAPI playback output works at 48 kHz stereo, but there is currently no paravirtual microphone input path. Needed for WhatsApp/Discord voice calls, voice messages, speech search, and Camera2 video recording with audio.
8. ~~**Full Vulkan 1.3 Command-Buffer / Pipeline / RenderPass Forwarding**~~ *(Resolved in Phase 7A — full guest↔host Vulkan 1.3 paravirtual pipeline, ASTC/ETC2/EAC→BC1/BC3/BC4/BC5/BC7 GPU compute transcoding, non-blocking DXGI↔Vulkan swapchain bridge, and Digitalis Hot-PC Gear-2 `qiv_pcache` + silent hot-path `logd` verified live on WHPX across `x86_64` and `arm64-v8a`. Optional post-7A graduation items such as `VK_ANDROID_external_memory_android_hardware_buffer` / `skiavk` HWUI remain deferred.)*
9. **Hardware Video Decode Acceleration (Host Media Foundation / D3D11VA — Scheduled in Phase 7B.5)**
   - Video decoding currently runs via AOSP `mediaswcodec` on guest vCPUs (`media_codecs.xml`), causing high CPU load and stutter on Facebook Reels, YouTube 1080p/4K/Shorts, and WhatsApp video. Scheduled in **Phase 7B.5** as a paravirtual AIDL Codec2 HAL (`c2.qiv.{avc,hevc,vp9,av1}.decoder`) backed by Windows D3D11VA / Media Foundation outputting directly to zero-CPU-readback D3D11 NV12 textures.
10. **Virtual GNSS (GPS) HAL, Realistic Battery/Sensors HALs, Multi-Mode 60/90/120 Hz HWC3 & GPU-Process Vulkan 1.3 / ES 3.2 (Scheduled in Phase 7B)**
    - No virtual GNSS HAL exists yet (`android.hardware.location.gps.xml` is removed in 7A.5 `S3.2` until **Phase 7B.2** adds `android.hardware.gnss-service.qiv`), Battery/Sensors use static AOSP example/default HALs (**Phase 7B.3**), HWC3 exposes only a single static refresh config (**Phase 7B.4**), `ro.opengles.version=196608` advertises ES 3.0 only, and Vulkan is honestly capped at 1.2 until out-of-process GPU isolation + per-UID `VkDevice` (**Phase 7B.6**).
11. **32-bit ARM (`armeabi-v7a`) Binary Translation & Multilib Support (Renamed to Phase 7C — After Phase 7B)**
    - Digitalis currently translates 64-bit `arm64-v8a` only (native 4 KB pages on Linux 6.1 x86_64) and QivPlayer's AOSP 16 image is 64-bit-only (`core_64_bit_only.mk`). Legacy 32-bit-only ARM apps/games (and 32-bit companion libraries in Play Store apps) require dedicated **Phase 7C** (renamed from old Phase 7B) `armeabi-v7a` binary translation + multilib AOSP 16 support, starting after **Phase 7B** on the guest/host ABI frozen by **Phase 7A.5**.
12. **Android 10 Light Image Alongside Android 16 (After Phase 7C)**
    - Planned after **Phase 7C** (Phase 6I decision D19): a lighter Android 10 guest image alongside Android 16 targeting tiers `Adreno (TM) 530`, `Adreno (TM) 640`, and `Adreno (TM) 650` and adding the Google Pixel XL to the catalog. Starts with a feasibility proof first; Android 11 and Android 12 are dropped. Until then, Android 16 supports Pixel XL + `Adreno (TM) 530` via Custom device + Custom GPU.

### P2 — Tooling, CI & Consumer Packaging
13. **Windows 11 26H2 `clang-cl-asan` Runtime Interception**
    - `clang-cl-asan` compiles and links cleanly (`/W4 /WX`, 0 warnings), but executing LLVM 19 ASan-instrumented binaries locally on Windows 11 26H2 aborts inside `interception_win` due to newer `ntdll.dll` prologues. Runtime ASan+UBSan verification currently runs in Linux CI (`tools/ci_linux_check.sh`) and GitHub Actions (`windows-2022`). Re-test once LLVM/clang-cl updates fix Win11 26H2 interception.
14. **End-User Packaging & Distribution (v1.0 Readiness)**
    - Currently built from source via CMake + WSL2/Docker. Consumer distribution still needs: Windows installer (MSIX / Inno Setup / WiX), bundled redistributables (`libEGL.dll`, `libGLESv2.dll`, `d3dcompiler_47.dll`, stripped Linux `bzImage`, prebuilt AOSP 16 EROFS images + template `userdata.ext4.img`), crash-dump collection, and optional update check.

---

## 3. Development Roadmap (Post-Phase 7A)

| Phase | Focus | Status / Key Deliverables |
|---|---|---|
| **Phase 7A** | **Full Vulkan 1.3 Paravirtual Pipeline & Digitalis ARM64 Hardening** | ✅ **Completed** — Hybrid Vulkan 1.3 guest↔host pipeline (`vulkan.qiv.so` ↔ `VulkanBackend`), zero-CPU-readback DXGI↔Vulkan presentation (one GPU-to-GPU copy per frame), ASTC/ETC2/EAC→BC1/BC3/BC4/BC5/BC7 GPU compute transcoding, silenced Digitalis hot-path `logd`, duplicate `binfmt_misc` cleanup, real v2 Hot-PC Gear-2 `qiv_pcache`, verified live across `[phase7a][hw]`, `[phase5][hw]`, and 5-mode `[phase6h][gpu][hw]` |
| **Phase 6I** | **GPU Tiers v2 & Device Catalog** ([Design](design/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog-design.md), [Plan](plans/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog.md), [Guide](GPU_TIERS_AND_DEVICES.md)) | ✅ **Completed** (`f24d2d8`, PR `#28`) — Replaced the five-GPU / fourteen-device catalog with three Adreno tiers (`710`, `740`, `840`), eight devices, and `Custom...` GPU (new instances start as Samsung Galaxy S23 Ultra with `Adreno (TM) 740`), added guest table rows for Adreno `530` & `710`, and verified on hardware (`pre-w1-6i-f24d2d8` backup saved). |
| **Phase 7A.5 (`W0–W6` Merged, `6bf75db`)** | **Hardening & ABI Freeze** ([Design](design/2026-12-12-phase-7a5-hardening-design.md), [Plan](plans/2026-12-12-phase-7a5-hardening.md), [Issue Map](plans/phase-7a5/ISSUE-MAP.md), [Proof Gate](plans/phase-7a5/PROOF.md)) | ✅ **Completed & Merged (`6bf75db`, PR `#38`)** — `W0` (`3efa9d1`), `W1` (`9b36703`), `W2` (`385a0aa` + `16136b5`), `W3` (`43e3f16` + `S3.6` `91b7ddc` + `485aa6b`), `W4` (`838192c`), `W5` (`a5469d5`), and `W6` (`6bf75db`) merged; `W6` passed `dEQP-VK` (`17/19` info incl. `device_mandatory_features` **Pass** + `6/6` smoke), 3 real `arm64-v8a` Vulkan apps (`Sascha gears`, `Godot 4.8`, `Khronos Sponza`), `8.41` CPU-h Lavapipe+VVL oracle (`50.0M` units, `0` findings, `106` fixed / `0` open / `0` waived, `73.75%`/`71.11%` coverage), `11/11` hosted CI & CodeQL, clean unsigned Release package `#15` (`14/14` verified), `19/19` `user-dryrun` + `shipping` kernel, and quiet D16 `dev` + 15m laptop/desktop soak gates (`handles -19 / -5`, `p99=3.60 ms`, `0` readbacks). Closed 16/19 issues (`#6`, `#8`, `#9`, `#11`–`#18`, `#20`, `#22`–`#25`); owner-only `#7`, `#10`, `#19` remain open intentionally; owner finalized `D2` (ANGLE D3D11 default / Vulkan 1.2 opt-in until Phase 7B.6) and promoted `aosp16-w6-dev` -> live `aosp16` (`pre-7b-w6-6bf75db` backup). |
| **Phase 7B (Next After 7A.5)** | **Flagship App & Modern Game Compatibility, Graphics/Media Offload, HAL Realism & Device Settings Polish** ([Plan](plans/2026-12-15-phase-7b-app-game-compat-polish.md)) | ⏳ **Planned** — Starts from the frozen Phase 7A.5 ABI (**`asg=2`**, **`vk_wire=4`**, **`vk_opcode_hash=0x4794dda3ad649715`**, **`gralloc_handle_ints=12`**, `render_control_sha256=b88860b288254e44c32025a48db300898b0a33c531bda9016d3928014b20418a`) and resolves remaining Play Store / flagship app & modern game blockers: post-7A.5 triage, IPv6 instant-fallback (`ICMPv6 Destination Unreachable`), & `com.android.chrome` crash fix; Digitalis ARM64 proxy, 4 KB/16 KB page-size & WebView audit; Virtual GNSS (GPS) HAL (`android.hardware.gnss-service.qiv`); realistic Battery (`health`), on-demand MEMS-noise Sensors, bidirectional WASAPI **Guest Microphone Capture** + low-latency `FAST` audio + Sound Settings UX; multi-mode `60/90/120/144 Hz` HWC3 + host VBlank sync + standard `320/420/480` DPI/`20:9` presets + runtime rotation + P-core `SetThreadSelectedCpuSets` + Display/FPS/Idle-FPS Settings UX; paravirtual Codec2 → Windows D3D11VA/Media Foundation **Hardware Video Decode + Encode** (`c2.qiv.*`); sandboxed out-of-process **`qiv_gpu_worker.exe`** + per-UID `VkDevice` unlocking honest **Vulkan 1.3** + **OpenGL ES 3.1/3.2** + cross-vendor GPU auto-routing (NVIDIA/AMD/Intel) + `qiv_blk` `TRIM`/`DISCARD`; and live Facebook / YouTube / WhatsApp / modern game & webcam/QR/video-injection verification. |
| **Phase 7C (Renamed from old 7B — After 7B)** | **`armeabi-v7a` 32-bit ARM Binary Translation & Multilib Support** | ⏳ **Planned** — Starts after Phase 7B on the frozen ABI. Dedicated design & implementation for 32-bit ARM (`armeabi-v7a`) binary translation + multilib Android 16 support (enabling legacy 32-bit-only Android games and 32-bit Play Store libraries identified in 7B.0/7B.7 without compromising zero-proprietary-in-Git or `< 1.0%` idle host CPU). |
| **Phase 7D** | **Host-Guest QoL & Controller Bridges** | ⏳ **Planned** — Bidirectional host↔guest text/image clipboard, drag-and-drop (`WM_DROPFILES` APK install & media to `/sdcard/Download` + `MediaScanner`), Windows `.apk`/`.xapk`/`.apks` file association, `XInput` Gamepad auto-connection → kernel `evdev`, background app retention & quit-confirmation Settings. |
| **Phase 7E** | **Packaging, Release Engineering & Android 10 Light Image** | ⏳ **Planned** — Standalone Windows installer, pre-flight VT-x/WHPX/GPU diagnostics UI, opt-in symbolicated crash minidumps, signed binaries, versioned prebuilt AOSP 16 image packs with manual-release `zstd` delta updates, clone `ANDROID_ID` rotation, and the Android 10 light image (after Phase 7C; feasibility proof first; tiers `Adreno 530`/`640`/`650` + Pixel XL; Android 11/12 dropped per D19). |

---

## 4. Quick Resume & Rebuild Reference

For picking work back up quickly on this workstation (or a fresh clone):

- **Host Clean Build & Tests (Windows PowerShell):**
  ```powershell
  .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
  .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]"
  .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
  ```
- **Full Local CI (Linux Hygiene/ASan/UBSan + Windows Builds + `clang-tidy` + Tests):**
  ```powershell
  .\tools\ci-check.ps1 -Quick        # Fast unit + static CI (~3 min)
  .\tools\ci-check.ps1               # Full CI including hardware gates
  ```
- **Guest Linux 6.1 Kernel + Initramfs Rebuild (WSL2):**
  ```powershell
  .\tools\wsl-kernel.ps1
  ```
- **AOSP 16 Incremental / Full Image Rebuild (WSL2 + Docker, NVMe VHDX):**
  ```powershell
  wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh -j 12"
  ```
- **Important Local Paths (Outside Git):**
  - Staged AOSP 16 + ANGLE runtime artifacts: `..\qiv-deps\stage\aosp16\` and `..\qiv-deps\stage\angle\bin\`
  - Staged consumer APKs (Chromium M153 + optional standalone `QivAppCloner` v1.0): `..\qiv-deps\apps\user\Chromium.apk` and `..\qiv-deps\apps\priv\{QivAppCloner.apk,privapp-permissions-qivappcloner.xml}`
  - External NVMe AOSP source & build volumes: `J:\qiv-aosp\aosp16.vhdx` & `J:\qiv-aosp\aosp16-out.vhdx`
  - User instances & local GMS overlay: `%LOCALAPPDATA%\QivPlayer\instances\` and `%LOCALAPPDATA%\QivPlayer\gms\`
  - Companion clean-room repo (`QivAppCloner`): `..\QivAppCloner\`
