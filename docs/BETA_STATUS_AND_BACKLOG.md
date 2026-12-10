<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# QivPlayer Pre-Release / Beta Status, Known Issues & Backlog

**Last Updated:** 2026-12-10  
**Release Stage:** Pre-Release / Beta (`Phases 0–5` + `Phases 6A–6H` + Post-6H Fixes complete on `main`)  
**Guest OS Baseline:** Stripped, GMS-free **Android 16 (`android16-qpr2-release`, Baklava, `BUILD_ID=BP4A.251205.006`, `user`/`release-keys`, `SELinux Enforcing`)** on Linux `6.1.193` LTS (`x86_64`) with **Digitalis ARM64** binary translation.

---

## 1. What Works Today (Beta Feature Matrix)

| Area | Current Beta Capability | Status |
|---|---|---|
| **WHPX MicroVM & Memory** | Direct 64-bit Linux 6.1 boot (`<1 s` headless, `~7–12 s` Android 16), x2APIC, 64 MiB dynamic slabs (`MEM_DECOMMIT` shrink via `qiv_balloon`), 3-tier hardware scaling, `<1.0%` idle host CPU, `0` HLT exits | ✅ Working |
| **Zero-Copy Graphics** | ANGLE Direct3D 11 + Native Vulkan 1.3 (`--gfx-backend auto\|angle\|vulkan\|software`), DXGI flip-model swapchain, `0` presentation CPU readbacks, 256 MiB persistent LRU `ShaderDiskCache`, full BISE ASTC/ETC2→BC1/BC3/BC7 GPU compute transcoding, 4-tap supersampled downscaling | ✅ Working |
| **Virtual GPU Tiers & Device Identity** | `Default (Native QivPlayer)` + 4 canonical Adreno tiers (`Adreno 540`, `640`, `740`, `840`) paired with 14 curated matching OEM device presets, auto-synced editable Device Name, IBO shadow cache & clean `GL_VERSION` / Vulkan ID parity | ✅ Working (Beta — see Known Issues #4) |
| **Multi-Window Shell & UX** | Standalone **Multi-Device Manager** default launch hub (`qivplayer.exe`), independent resizable **Device Settings** OS window (`--settings --instance <id>`), session-local Win32 IPC (`Reload`/`Restart`/`MgrRefresh`), shared Light/Dark theme, live `320x180` thumbnails, **MuMu-style Full-App Tabs**, flexible instance deletion (any stopped instance—including `default`—deletable when `≥2` instances exist) | ✅ Working |
| **Storage, Networking & Audio** | Grow-only NTFS sparse `userdata.ext4.img` (`64 / 128 / 256 GB` decimal sizing, offline `e2fsck`/`resize2fs`, `ext4 project,quota` + `nodelalloc`), driverless RFC TCP/UDP/DHCP NAT with strict SSRF blocklist, `virt_wifi` realistic router SSIDs, AIDL V4 Virtual SIM, low-latency 48 kHz WASAPI `IAudioClient3` audio output | ✅ Working |
| **Consumer Apps & Optional Play Store** | Base image 100% GMS-free & GPLv3-free: upstream **Chromium M153** (`org.chromium.chrome`, BSD-3-Clause, sign-in disabled via `DevicePolicyEngine`), AOSP **Gallery2**, **Camera2**, **Contacts**, **Files**, **StorageManager**, **Settings**. Optional 1-click user-consented read-only **Google Play Store** overlay (`dl.google.com` WinHTTP + SHA-1 + microVM packer). Play Store **Firefox** and 3D/2D games (e.g., Candy Crush) run cleanly | ✅ Working (Beta — see Known Issues #1–#2, #5–#6) |
| **Input & Camera** | Win32 Raw Input multi-touch keymapper (`F1` `UI_CURSOR_FREE`↔`AIM_LOCKED`), visual drag-and-drop `KeymapEditor`, `/dev/qiv_camera` paravirtual camera with on-demand Windows Media Foundation webcam (`V4` full-res upright) + draggable `WDA_EXCLUDEFROMCAPTURE` screen-region capture + AOSP Virtual Scene fallback | ✅ Working (Beta — see Known Issues #3, #8) |
| **Security & ADB** | `androidboot.selinux=enforcing` (`0` permissive domains), unrooted `release-keys` (`su` removed), loopback-only `127.0.0.1:<port>` ADB with `ro.adb.secure=1` + local-owner CPIO `/adb_keys` auto-auth | ✅ Working |

---

## 2. Known Issues & Unsolved Items (Recorded for Next Cycle)

The following issues are known to remain open or require further live testing and hardening before a v1.0 release:

### P0 — High-Priority App Compatibility & Stability
1. **Google Chrome (`com.android.chrome`) Play Store Crash on Launch**
   - **Symptom:** Installing Google Chrome from Play Store succeeds, but opening `com.android.chrome` crashes/closes immediately (*"Chrome keeps stopping"*). Meanwhile, bundled upstream **Chromium M153** (`org.chromium.chrome`) and Play Store **Mozilla Firefox** (`org.mozilla.firefox`) launch and browse normally.
   - **Next Action:** Capture live isolated `adb logcat -b all`, `/data/tombstones/`, and `dmesg` SELinux AVCs specifically for `com.android.chrome` (suspected TrichromeLibrary / `isolated_app` / `webview_zygote` / seccomp-BPF / Chrome-specific GPU sandbox interaction) and patch at the root cause.
2. **Google Play Store App Compatibility (Facebook `com.facebook.katana` & Mainstream Catalog)**
   - **Symptom:** Prior to commit `a9bc6e7`, Google Play Store reported *"Your device isn't compatible with this version"* for Facebook despite switching away from Android Go. Commit `a9bc6e7` switched the AOSP 16 build metadata to production `bp4a` / `REL` (`ro.build.version.codename=REL`, `ro.build.version.preview_sdk=0`, standard handheld features + AIDL Sensors).
   - **Next Action:** Perform live end-to-end verification in Play Store with a fresh Play Store data/cache refresh (and check Play Store Device Certification / ABI filtering / `armeabi-v7a` requirements) to confirm whether Facebook and other flagship Play Store apps are now installable, and diagnose any remaining Play server-side rejection criteria.
3. **Physical Host Webcam & Camera App Real-World Polish**
   - **Symptom:** Early webcam capture showed coarse/blocky/rotated output; commit `a9bc6e7` rewrote `QivCameraClient` (V4 full-resolution upright NV12) and `WebcamCapture` (preferring high-resolution `NV12`/`YUY2` media types with upright orientation), verified via unit tests and synthetic `Camera2` JPEG tests.
   - **Next Action:** Perform live interactive testing with physical Windows webcams across **AOSP Camera2** (photo + video), **WhatsApp**, **Facebook**, and QR scanners; investigate camera facing selection (front vs. back lens mapping), aspect-ratio cropping in Portrait vs. Landscape, and camera-with-audio recording once guest microphone support lands.
4. **4-Tier Adreno Virtual GPU Edge Cases (`Adreno 540 / 640 / 740 / 840`)**
   - **Symptom:** Commit `a9bc6e7` fixed blank Chromium/Skia text under Adreno profiles (`IBO shadow cache` + `GL_VENDOR`/`GL_VERSION`/EGL hardening), verified in automated 5-mode GPU checks.
   - **Next Action:** Run extended interactive testing of heavy web apps (Chromium/Firefox WebGL, YouTube web, Facebook web) and popular 3D Android games across all 4 Adreno tiers (`540`/`640`/`740`/`840`) on both ANGLE D3D11 and Native Vulkan backends to flush out any remaining shader/VBO/EBO/framebuffer edge cases.
5. **YouTube App Video & Shorts Playback Reliability**
   - **Symptom:** Native software Codec2 (`media.c2.hal.selection=aidl`) + Clearkey DRM + Gralloc5 YUV420 passes automated H.264/AAC decode gates and browser playback works, but live YouTube app video/Shorts playback has been intermittent across Portrait/Landscape and RAM configurations.
   - **Next Action:** Capture live YouTube app `MediaCodec` / `ExoPlayer` / `SurfaceTexture` / `AudioTrack` logcat traces on both Portrait and Landscape boots; evaluate Widevine/DRM fallback behavior, VP9/AV1 software decode performance, and future host hardware decode offload (Media Foundation / DXVA2).
6. **WhatsApp Stability & Custom-ROM / Integrity Detection**
   - **Symptom:** Live testing previously encountered WhatsApp showing a *"custom ROM"* notice, occasional crashes, or broken UI repair prompts.
   - **Next Action:** Re-test WhatsApp cleanly on the post-`a9bc6e7` build (`REL` + `nodelalloc` + `project,quota` + Adreno IBO fix) to separate actual graphics/storage/crash bugs (which we **will** fix) from Play Integrity / emulator attestation checks (attestation spoofing remains an explicit non-goal).

### P1 — Missing Platform Features (Beta → v1.0)
7. **Guest Microphone / Audio Input (`QIV_DEV_AUDIO` Capture Stream)**
   - WASAPI playback output works at 48 kHz stereo, but there is currently no paravirtual microphone input path. Needed for WhatsApp/Discord voice calls, voice messages, speech search, and Camera2 video recording with audio.
8. **Full Vulkan 1.3 Command-Buffer / Pipeline / RenderPass Forwarding**
   - `vulkan.qiv.so` and 233-opcode wire codecs exist for host interop and basic Vulkan apps (`QivVkTestApk`), while unbacked extensions (`VK_KHR_synchronization2`, `VK_KHR_dynamic_rendering`) were honestly removed in Phase 6H. Heavy Vulkan-only Android games and Skia-Vulkan rendering require completing full Vulkan command-buffer/pipeline/descriptor/sync forwarding.
9. **Hardware Video Decode Acceleration (Host Media Foundation / D3D11VA)**
   - Video decoding currently runs via AOSP `mediaswcodec` on guest vCPUs. Offloading H.264/HEVC/VP9/AV1 decode to host GPU (zero-copy D3D11 NV12 textures) will substantially cut CPU usage during 1080p/4K video playback.
10. **32-bit ARM (`armeabi-v7a`) Binary Translation (Optional / Evaluate)**
    - Digitalis translates 64-bit `arm64-v8a` only. Legacy 32-bit-only ARM apps/games cannot run until an A32 translator (or explicit policy decision to stay 64-bit only) is made.
11. **Multi-Android Version Support (Android 11 / 12 Alongside Android 16)**
    - Settings, GPU identity, and instance schemas were designed to stay compatible with future Android 11/12 guest images, but only Android 16 (`android16-qpr2-release`) images are built and shipped today.

### P2 — Tooling, CI & Consumer Packaging
12. **Windows 11 26H2 `clang-cl-asan` Runtime Interception**
    - `clang-cl-asan` compiles and links cleanly (`/W4 /WX`, 0 warnings), but executing LLVM 19 ASan-instrumented binaries locally on Windows 11 26H2 aborts inside `interception_win` due to newer `ntdll.dll` prologues. Runtime ASan+UBSan verification currently runs in Linux CI (`tools/ci_linux_check.sh`) and GitHub Actions (`windows-2022`). Re-test once LLVM/clang-cl updates fix Win11 26H2 interception.
13. **End-User Packaging & Distribution (v1.0 Readiness)**
    - Currently built from source via CMake + WSL2/Docker. Consumer distribution still needs: Windows installer (MSIX / Inno Setup / WiX), bundled redistributables (`libEGL.dll`, `libGLESv2.dll`, `d3dcompiler_47.dll`, stripped Linux `bzImage`, prebuilt AOSP 16 EROFS images + template `userdata.ext4.img`), crash-dump collection, and optional update check.

---

## 3. Proposed Next Development Roadmap (Post-Beta)

| Next Phase | Focus | Key Deliverables |
|---|---|---|
| **Phase 7A** | **Flagship App Parity & Live Stability** | Root-cause fix for Play Store Chrome (`com.android.chrome`), verified Facebook/WhatsApp/YouTube live playback & rendering across all 4 Adreno tiers, live physical webcam verification across Portrait & Landscape |
| **Phase 7B** | **Guest Microphone & Media Acceleration** | Bidirectional `QIV_DEV_AUDIO` WASAPI capture stream (Android Audio HAL input), Camera2 video+audio recording, host GPU H.264/VP9/AV1 hardware decode bridge |
| **Phase 7C** | **Full Vulkan 1.3 Graphics Pipeline** | Complete Vulkan 1.3 command buffer, graphics/compute pipeline, renderpass, and synchronization2 forwarding for high-end Vulkan Android games |
| **Phase 7D** | **Packaging, Release Engineering & Multi-OS Images** | Standalone Windows installer, signed binaries, versioned prebuilt AOSP 16 (and optional Android 12) image packs, automated release pipeline |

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
  - Staged consumer APKs (Chromium M153): `..\qiv-deps\apps\user\Chromium.apk`
  - External NVMe AOSP source & build volumes: `J:\qiv-aosp\aosp16.vhdx` & `J:\qiv-aosp\aosp16-out.vhdx`
  - User instances & local GMS overlay: `%LOCALAPPDATA%\QivPlayer\instances\` and `%LOCALAPPDATA%\QivPlayer\gms\`
  - Companion clean-room repo (`QivAppCloner`): `..\QivAppCloner\`
