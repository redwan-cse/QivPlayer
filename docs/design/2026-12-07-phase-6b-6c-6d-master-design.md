# QivPlayer Master Design Specification: Phases 6B, 6C & 6D

**Date:** 2026-12-07  
**Status:** Implemented & Verified (Phases 6B, 6C & 6D Complete on `main`)  
**Scope:** Sequenced 3-part completion of QivPlayer's Consumer Reliability & App Ecosystem (**Phase 6B**), Modern Windows 11 Fluent GUI Overhaul (**Phase 6C**), and Dual-Target Scaling, Persistent Shader Cache, Full BISE ASTC, SELinux Enforcing & 2-Hour Soak Gates (**Phase 6D**), plus modular separation of custom Android apps into standalone clean-room repositories.

---

## 1. Intent & Why Now

Phase 6A delivered Virtual Wi-Fi (`virt_wifi`), Virtual SIM (`minradio` AIDL V4), clean `QivPlayer` branding, Multi-Instance management, and the 1-click read-only Google Play Store overlay. Live end-user testing of Phase 6A revealed six concrete gaps that keep QivPlayer from feeling like a finished consumer emulator, alongside the uncompleted original Phase 6 performance/scaling deliverables:

1. **Startup Freeze ("Not Responding"):** `main.cpp` shows the Win32 window *before* executing ~14 seconds of synchronous `userdata` prep, ANGLE/Vulkan interop probing, and WHPX VM loading on the UI thread, triggering Windows' white ghost window and `(Not Responding)` titlebar.
2. **Play Store Infinite `"Updating Google apps..."` & Blank Sign-In WebView:** `host/devices/qiv_net.cpp` forwards Winsock TCP receive bytes into the guest without tracking Linux's advertised receive window (`RCV.WND`) or retaining unacknowledged segments for retransmission. Any HTTPS download larger than ~64 KiB silently overruns Linux's receive window and deadlocks—stalling both Play Store self-updates and Google Sign-In (`MinuteMaidActivity`) JS bundles. Combined with hardcoded `1280x720 @ 240 dpi` landscape HWC3, Google Sign-In renders blank/unresponsive and clips controls.
3. **Broken/Placeholder Consumer Apps:** AOSP's legacy `Gallery2` crashes immediately on Android 16; `Browser2` is only Android's bare-bones `"WebView Browser Tester"` rather than a full Chromium browser.
4. **Modular Custom App Repos (`QivAppCloner`):** Major custom Android apps should live in dedicated standalone GitHub repositories rather than inside QivPlayer's core repository, with QivPlayer staging prebuilt/built APKs cleanly out-of-tree via `qiv-deps/apps/`.
5. **Host GUI Visual Polish:** The Phase 6A Dear ImGui top bar uses plain rectangular text buttons without native icons, lacks a quick right-edge tool dock and live thumbnail previews in Device Manager, and has no visual keymap editor.
6. **Original Phase 6 Scaling & Soak Deliverables:** Auto-detected ≤8 GB Laptop vs ≥16 GB Desktop profiles (`WHvAdviseGpaRangeCodePin` with unpin-on-minimize), dynamic HWC3 1080p/1440p/4K 60/120 Hz display modes, persistent ANGLE/Vulkan shader disk cache, full multi-partition BISE ASTC compute expansion, SELinux `enforcing` AVC cleanup, and 2-hour laptop/desktop soak gates remain unimplemented.

---

## 2. Goals, Non-Goals & Anti-Goals

### Goals
- **Zero "Not Responding" on Launch:** Present a responsive Windows 11 Fluent loading splash within `<100 ms` while VM/GPU initialization runs off the UI thread.
- **Reliable High-Throughput Networking & Working Play Store:** Sustain multi-megabyte HTTPS downloads cleanly over `qiv_net` (`>20 MiB` verified), complete Play Store `"Updating Google apps..."` cleanly, and render responsive Google Sign-In with all buttons visible and interactive.
- **Dynamic Display & Scaling:** Support per-instance resolution, DPI, refresh rate, and portrait/landscape orientation (`720p`, `1080p`, `1440p`, `4K` at `60`/`120 Hz`) end-to-end across `Device Settings`, kernel cmdline/properties, and guest HWC3 V3.
- **Real Open-Source Consumer Apps & Clean Modularity:** Ship modern prebuilt open-source **Cromite (`x64_ChromePublic.apk`)** as the default Chromium browser and **Fossify Gallery (`org.fossify.gallery`)** as the default gallery via out-of-tree `qiv-deps/apps/` staging; decouple `QivAppCloner` out of QivPlayer's core repo and scaffold a standalone clean-room repository + plan at `J:\DevDrive\QivAppCloner`.
- **Modern Windows 11 Fluent Desktop Chrome:** Deliver native Windows 11 Fluent visuals (`SegoeIcons.ttf` + `segoeui.ttf`/`segoeuib.ttf`, sleek top bar + collapsible right quick-tool dock, live Device Manager thumbnail cards, polished Settings, visual drag-and-drop Keymap Editor) while preserving `<20 MiB` pre-D3D11 private working set.
- **Complete Dual-Target Scaling & Performance:** Enforce ≤8 GB Laptop vs ≥16 GB Desktop hardware profiles, persistent ANGLE + Vulkan shader disk cache, full BISE ASTC LDR compute decoding, SELinux `enforcing` boot, and 2-hour soak verification.

### Non-Goals
- **No Proprietary App Dumping / Reverse Engineering:** QivPlayer and any companion standalone repo (`QivAppCloner`) will **never** dump, extract, decompile, or copy proprietary APKs or logic from MuMuPlayer or any third-party commercial emulator.
- **No Bundled Proprietary Google Binaries in Git or Base Image:** `system.erofs.img` remains 100% clean GMS-free AOSP 16; Play Store remains strictly user-consented via the read-only `qiv_blk3` local overlay.
- **No Heavy Host UI Frameworks (Electron / WebView2 / WinUI 3):** Host chrome stays 100% native C++23 + D3D11 + Dear ImGui so host idle memory stays minimal.
- **No Virtual NIC Kernel Drivers (TAP/Wintun):** Networking remains 100% driverless user-space NAT over `/dev/qiv_net`.

### Anti-Goals (Failure Conditions)
- Regressing settled idle host CPU above `<1.0%`, introducing non-zero WHPX HLT exits, or adding CPU pixel readbacks (`cpu_readback_count > 0`) on the frame presentation path.
- Breaking strict loopback-only ADB (`127.0.0.1:<port>`, `ro.adb.secure=1`) or `qiv_net` SSRF protections (`127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`).
- Committing large third-party APKs or proprietary binaries into Git.

---

## 3. Architectural Approaches Considered

### 3.1 Networking Stack Upgrade (`qiv_net` TCP Reliability)
- **Option A — Upgrade built-in C++23 `QivNetDevice` TCP engine *(Selected)*:** Add per-flow RFC-compliant TCP flow control (`snd_una`, `snd_nxt`, guest `rcv_wnd` with RFC 7323 window scaling, MSS `1400` option negotiation, bounded sliding retransmission ring with fast-retransmit on 3 dup-ACKs and exponential RTO, and non-blocking `FD_WRITE` host TX queueing). Zero new external dependencies, compiles natively under `clang-cl` `/W4 /WX`, preserves existing SSRF filtering and 0%-idle-CPU `WSAWaitForMultipleEvents` loop, and is directly unit-testable.
- **Option B — Integrate `libslirp`:** Requires `glib-2.0` on Windows, adding substantial native `clang-cl`/CMake build friction and extra DLL dependencies.
- **Option C — Embed `lwIP`:** Pure C without GLib, but `lwIP` is designed as a local-IP host stack and requires transparent-proxy patching to intercept and terminate arbitrary remote IPv4 destinations for Winsock NAT forwarding.

### 3.2 Default Browser & Gallery Provisioning
- **Option A — Out-of-tree prebuilt open-source APKs staged via `qiv-deps/apps/` *(Selected)*:** Add an idempotent `tools/sync_consumer_apps.sh` script (run alongside `sync_aosp16.sh` / `build_aosp16.sh`) that fetches pinned, SHA-256-verified open-source release APKs into `J:\DevDrive\qiv-deps\apps\`:
  - **Browser:** Official open-source **Cromite** (`uazo/cromite`, `x64_ChromePublic.apk`, full modern Chromium `x86_64` with tabs, bookmarks, downloads, DevTools, adblock), installed as `/system/product/app/Chromium/Chromium.apk` (replacing `Browser2`).
  - **Gallery:** Official open-source **Fossify Gallery** (`FossifyOrg/Gallery`, `org.fossify.gallery`, lightweight Material 3 photo/video viewer, GPLv3), installed as `/system/product/app/FossifyGallery/FossifyGallery.apk` (replacing crashing `Gallery2`).
  - **Custom Companion Apps (`qiv-deps/apps/user/` & `qiv-deps/apps/priv/`):** `tools/build_aosp16.sh` automatically discovers and stages companion APKs built from external standalone repos without coupling their source code into QivPlayer's repository:
    - `qiv-deps/apps/user/*.apk` → imported as `/system/product/app/<Name>/` (`presigned: true`, e.g., Cromite Chromium, Fossify Gallery).
    - `qiv-deps/apps/priv/*.apk` (+ optional `privapp-permissions-<name>.xml`) → imported as `/system/priv-app/<Name>/` (`privileged: true`, `certificate: "platform"`) so standalone privileged apps such as `QivAppCloner` retain platform/privileged user-management permissions cleanly when staged.
- **Option B — Compile Chromium from source inside AOSP:** Adds >100 GB source + 4+ hours compile time on top of AOSP 16. Rejected.
- **Option C — Keep AOSP `Browser2` + patch legacy `Gallery2`:** `Browser2` lacks real browser UX (tabs/downloads/bookmarks), and `Gallery2` is unmaintained KitKat-era AOSP code. Rejected.

### 3.3 Host GUI Architecture (Phase 6C)
- **Option A — Native Dear ImGui + Windows 11 `SegoeIcons.ttf` + Custom Fluent DrawList Chrome *(Selected)*:** Merge `C:\Windows\Fonts\SegoeIcons.ttf` (`472 KB` verified present on Windows 11) into the Dear ImGui atlas alongside `segoeui.ttf` (Regular/Semibold/Bold), use ImGui `ImDrawList` for crisp pill badges, soft card borders, live GPU thumbnail SRVs loaded via WIC, a compact 40 px icon top bar, and a collapsible right-hand floating tool dock. Keeps pre-D3D11 footprint `<20 MiB` (`~3.5–5 MiB`) with zero extra runtimes.
- **Option B — WebView2 / WinUI 3 Shell:** Adds 150–250 MiB host RAM and multi-process browser overhead, violating QivPlayer's zero-bloat architecture. Rejected.

---

## 4. Sequenced 3-Part Master Blueprint

### Part 1 — Phase 6B: Core Reliability, Full TCP NAT, Working Play Store, Dynamic Display & Real Consumer Apps

#### 6B.1 Non-Blocking Startup & Animated Fluent Boot Splash
- **Lifecycle Refactor (`host/app/main.cpp`):**
  - Create Win32 window + D3D11SwapChain + ImGuiOverlay immediately (`<100 ms`), entering the `window.pump_messages()` + render loop *before* any heavy VM/GPU/disk initialization.
  - Spawn a dedicated `BootWorker` thread running through explicit observable stages (`BootStage`):
    1. `PreparingInstance` (`15%`): `ensure_default_instance` / sparse userdata verification + lock acquisition.
    2. `InitializingGraphics` (`35%`): `AngleBackend::create`, DXGI↔Vulkan interop probe, and `VulkanBackend::create` (using a dedicated background/deferred initialization path or thread-safe D3D11 multithread protection `ID3D11Multithread::SetMultithreadProtected(TRUE)` so the UI swapchain keeps rendering at 60 FPS smoothly while ANGLE/Vulkan initialize!).
    3. `StartingHypervisor` (`60%`): `Vm::create_and_load`, `DeviceSet::create`, `devices->start()`, `vm->start()`.
    4. `BootingAndroid` (`80% -> 98%`): Wait until `presenter.presented_frame_count() > 0` (first non-black Android frame arrives), then transition smoothly (`100%`) to the live Android viewport!
    5. `Failed`: Display actionable error card inside the Fluent window with a **Close / Open Device Manager** button instead of silently exiting.
  - **Cancellation Safety:** Clicking window Close (`WM_CLOSE`) at any point during boot cancels `BootWorker`, cleanly tears down any partially initialized VM/devices, and exits within `<1000 ms` with zero `(Not Responding)` state.

#### 6B.2 RFC-Compliant Flow-Controlled TCP NAT (`host/devices/qiv_net.{hpp,cpp}`)
- **Per-Flow Sliding Window & Retransmission (`NatFlow`):**
  - Parse TCP header options on guest `SYN`: extract guest **MSS** (default `1400`, clamped `536..1400`) and **Window Scale (`WSCALE`)** shift (`0..14`). Advertise host `MSS=1400` + `WSCALE=4` in `SYN|ACK`.
  - Track `snd_una` (highest sequence ACKed by guest), `snd_nxt` (next sequence to send), `guest_wnd_bytes` (scaled advertised receive window from every guest `ACK`), `dup_ack_count`, and an ordered `std::deque<TcpSegment>` `unacked_segments` (capped at `256 KiB` per flow).
  - **Window-Paced `recv()`:** Only call `recv(flow.sock, ...)` when `(snd_nxt - snd_una) < effective_window` (where `effective_window = std::min(guest_wnd_bytes, 256 KiB)`) AND `rx_ring_` has headroom! If `guest_wnd_bytes == 0`, pause `recv()` and send a periodic zero-window probe (every 500 ms) until the guest opens its window.
  - **Fast Retransmit & RTO:** On 3 duplicate ACKs matching `snd_una`, immediately retransmit the head unacked segment; on RTO (`250 ms` base, exponential backoff up to `4 s`, max 8 retries before `RST`), retransmit unacked segments cleanly.
  - **Non-Blocking Host TX Queue (`FD_WRITE`):** When `send(flow.sock, ...)` returns partial bytes or `WSAEWOULDBLOCK`, buffer unsent guest payload in `flow.tx_pending` (up to `256 KiB`), subscribe `FD_WRITE`, advertise reduced host `rcv_wnd` (`256 KiB - tx_pending.size()`) back to the guest for clean backpressure, and drain on `FD_WRITE`.
  - **Socket Limit & Cleanup:** Raise `max_nat_sockets` default from `256` to `512` (Play Store + Chromium open many parallel connections), handle `TIME_WAIT`/FIN gracefully, and keep `0%` idle host CPU when no flows have unacked timers (wake `WSAWaitForMultipleEvents` with `INFINITE` when idle, short timeout only while active flows have unacked data).

#### 6B.3 Working Google Play Store & Responsive Sign-In
- **GMS Overlay Packer Completeness (`guest/initramfs/gms_packer_init.sh`):**
  - Audit the official Android 16 API 36 `google_apis_playstore;x86_64` `system.img` manifest during implementation and ensure all required runtime packages/configs are allowlisted without breaking base AOSP WebView/services:
    - Core APKs: `Phonesky*`, `PrebuiltGmsCore*`, `GoogleServicesFramework*`, `GoogleLoginService*`, `GooglePartnerSetup*`, `GoogleOneTimeInitializer*`, `ConfigUpdater*`, `AndroidMigratePrebuilt*`, `GoogleFeedback*`, `PlayAutoInstallConfig*`, `GooglePlayServicesUpdater*`.
    - Required permissions/overlays/configs: `etc/permissions/*google*`, `*gms*`, `*vending*`, `*phonesky*`, `*play*`, `etc/sysconfig/*`, `etc/default-permissions/*`, `etc/preferred-apps/*`, `overlay/*Play*` / `*Gms*` / `*Google*` (excluding any overlay that breaks AOSP SystemUI/Launcher3).
  - Verify `gms_overlay.ext4.img` mounts cleanly via `/dev/block/qiv_blk3` (`context=u:object_r:system_file:s0`) and that Play Store completes `"Updating Google apps..."` over the upgraded `qiv_net` TCP stack and renders the interactive Google Sign-In email field + `Next` button cleanly.

#### 6B.4 Dynamic HWC3 Resolution, DPI & Refresh Rate
- **Guest HWC3 & Boot Config (`guest/android/hardware/qiv/hwc3/service.cpp`, `init.qivplayer.rc`, `host/app/instance_manager.cpp`):**
  - Propagate validated `InstanceConfig` display fields on kernel cmdline:
    - `androidboot.qiv_width=<W>` (`540..3840`), `androidboot.qiv_height=<H>` (`540..3840`), `androidboot.qiv_dpi=<DPI>` (`120..640`), `androidboot.qiv_refresh_hz=<HZ>` (`60` or `120`).
  - `init.qivplayer.rc` (`on early-init`) mirrors `ro.boot.qiv_dpi` into `ro.sf.lcd_density` (fallback `280` for 1080p / `240` for 720p) before SurfaceFlinger starts.
  - `QivComposerClient` reads `ro.boot.qiv_width`, `ro.boot.qiv_height`, `ro.boot.qiv_dpi`, and `ro.boot.qiv_refresh_hz` at construction and reports accurate `WIDTH`, `HEIGHT`, `DPI_X`/`DPI_Y` (`dpi * 1000`), and `VSYNC_PERIOD` (`1e9 / hz`) to SurfaceFlinger.
  - Default Desktop instance resolution upgrades to **`1920x1080 @ 280 dpi` (`120 Hz` on ≥15 GiB Desktop hosts, `60 Hz` on Balanced hosts)**—ensuring Google Sign-In and consumer apps render responsively with zero clipped controls; Low-RAM Laptop profile defaults to **`1280x720 @ 240 dpi @ 60 Hz`**.
  - Host `qivplayer.exe` scales its initial window cleanly to fit the desktop work area (`SystemParametersInfo(SPI_GETWORKAREA)`) while maintaining exact guest aspect ratio for both landscape (`1920x1080`, `2560x1440`, `3840x2160`) and portrait (`720x1280`, `1080x1920`) instances.

#### 6B.5 Real Chromium Browser, Lightweight Open-Source Gallery & Standalone `QivAppCloner` Repo
- **Out-of-Tree Consumer App Sync (`tools/sync_consumer_apps.sh` + `tools/build_aosp16.sh`):**
  - Fetch & SHA-256-verify pinned open-source APKs into `J:\DevDrive\qiv-deps\apps\`:
    1. **Chromium (`Cromite` `x64_ChromePublic.apk`):** Installed as `/system/product/app/Chromium/Chromium.apk` via Soong `android_app_import` (`presigned: true`, `dex_preopt: { enabled: false }` or verified compatible), replacing `Browser2`.
    2. **Fossify Gallery (`org.fossify.gallery`):** Installed as `/system/product/app/FossifyGallery/FossifyGallery.apk` via Soong `android_app_import` (`presigned: true`), replacing crashing `Gallery2`.
  - Add two clean out-of-tree staging hooks in `tools/build_aosp16.sh`: `qiv-deps/apps/user/*.apk` (`/system/product/app/`, `presigned: true`) and `qiv-deps/apps/priv/*.apk` (+ optional `privapp-permissions-*.xml`, `/system/priv-app/`, `privileged: true`, `certificate: "platform"`).
- **Standalone Clean-Room `QivAppCloner` Repository (`J:\DevDrive\QivAppCloner`) *(Architect Call)*:**
  - Remove `guest/android/packages/apps/QivAppCloner/` from QivPlayer's main repo (and its `qivplayer_x86_64.mk` entry; any future APK built by the standalone repo is staged automatically via `qiv-deps/apps/priv/`).
  - Update `host/tests/test_phase6a_consumer_android.cpp` (`[phase6a][hw]`) to assert `Chromium` (`Cromite`) and `Fossify Gallery` unconditionally, while guarding `com.qivplayer.appcloner` assertions so they run automatically whenever `com.qivplayer.appcloner` is staged in the image and skip cleanly when omitted.
  - Create a fresh, clean-room standalone Git repository at `J:\DevDrive\QivAppCloner` containing:
    - Standard Android Gradle project skeleton + AOSP/platform-staging build notes (clean-room Kotlin/Java + Material 3 UI, adaptive vector launcher icon),
    - Complete standalone architecture & implementation plan (`docs/plans/qiv-app-cloner-plan.md`) designing full multi-clone management (multi-user + `USER_TYPE_PROFILE_CLONE` support, real app icons, search/filter, custom clone labels/badges, pinned launcher shortcuts, per-clone storage stats, Launch / Force Stop / Clear Data / Uninstall controls) — ready for the user to develop/push independently on GitHub.

---

### Part 2 — Phase 6C: Modern Windows 11 Fluent GUI Overhaul & Visual Keymap Editor

#### 6C.1 Native Windows 11 Fluent Iconography & Visual System
- Load `C:\Windows\Fonts\SegoeIcons.ttf` merged into Dear ImGui (`ImFontConfig::MergeMode = true`, PUA glyph range `0xE700..0xF8FF`) alongside `segoeui.ttf` (15 px body), `seguisb.ttf` (15 px semibold buttons/headers, 22 px page titles), with crisp DPI scaling (`GetDpiForWindow`).
- Upgrade `fluent_theme.{hpp,cpp}` with elevated card surfaces, subtle 1 px hairline dividers, rounded pill status chips, crisp primary `#2563EB` accent buttons, muted icon buttons (no heavy grey boxes on idle, subtle hover fill), and cohesive Fluent Light + Fluent Dark themes.

#### 6C.2 Sleek Emulator Chrome (Top Bar + Collapsible Right Quick-Tool Dock)
- **Top Control Bar (40 px non-overlapping):**
  - Left: Instance avatar pill + display name + active status dot (Wi-Fi/SIM/FPS pill).
  - Right: Quick icon buttons with tooltips — **Google Play** status pill, **Rotate** *(Architect Call: swaps `width` ↔ `height` in `instance.json` and performs a clean `RestartDevice` so guest HWC3 boots at true native Portrait/Landscape panel dimensions without ADB dependency)*, **Screenshot** (`F12`), **APK Install**, **Keymap Editor**, **Instances**, **Settings**, **More (`...`)** dropdown (**Disk Cleanup**, **Theme**, **Telemetry HUD `F2`**, **Restart Device**; *Shared Folder is intentionally deferred to a future `qiv_fs` paravirtual filesystem phase rather than shipping a fragile ADB push/pull workaround*).
- **Collapsible Right-Edge Quick-Tool Dock (optional toggle, default slim 44 px icon rail or tucked pill):**
  - Crisp `SegoeIcons` vertical rail for frequent Android actions during play: **Back**, **Home**, **Recents**, **Aim Lock (`F1`)**, **Vol+**, **Vol-**, **Screenshot**, **Collapse `>`**. Respects `wants_mouse()` cleanly without blocking touch outside the rail.

#### 6C.3 MuMu-Quality Multi-Instance Device Manager (`--manager`)
- **Live Thumbnail Previews:** Automatically save a lightweight `320x180` PNG thumbnail (`<instance_dir>/thumb.png`) on guest frame intervals/clean exit, loaded as a cached `ID3D11ShaderResourceView` via WIC into each Device Manager card (with crisp gradient placeholder + Android 16 emblem when never booted).
- **Rich Instance Cards:** Left thumbnail with `Running` (green pill) / `Powered Off` overlay badge + index `#0`, `#1`; center bold title + crisp tag chips (`Android 16`, `4 Cores`, `2 GB`, `1920x1080`, `280 DPI`, Wi-Fi SSID); right circular Play/Stop accent icon button + `...` overflow menu (`Device Settings`, `Disk Cleanup`, `Rename`, `Clone`, `Delete`).
- **Functional Batch Toolbar:** Select multiple cards, **Batch Launch**, **Batch Stop** (graceful shutdown signal/ADB poweroff), Search filter, Sort dropdown (Index / Name / Running), and Light/Dark toggle.

#### 6C.4 Polished Left-Sidebar `Device Settings` & Visual Drag-and-Drop Keymap Editor
- **Device Settings:** Wire Display presets (`1280x720`, `1920x1080`, `2560x1440`, `3840x2160`, custom, Portrait/Landscape, `60`/`120 Hz`, DPI) directly into `InstanceConfig` & HWC3; wire Performance presets (`Low-RAM Laptop` / `Balanced` / `Desktop High` / `Custom`), Graphics (`Auto` / `Native Vulkan 1.3` / `ANGLE D3D11`), Network (`Wi-Fi` / `Ethernet` + SSID), Model & SIM, Google Play, Shortcuts.
- **Visual Keymap Editor Overlay *(Architect Call)*:** Toggleable semi-transparent overlay over the live Android viewport allowing users to drag-and-drop **WASD D-Pad**, **Aim Crosshair**, and **Tap Key** circles directly onto game HUD buttons, bind keys by pressing them, and manually select/save/load named JSON profiles under `%LOCALAPPDATA%\QivPlayer\keymaps\<profile>.json` with instant hot-reload into `RawInputBridge` (avoiding background `adb` foreground polling and preserving `<1.0%` idle host CPU).

---

### Part 3 — Phase 6D: Dual-Target Hardware Scaling, Persistent Shader Cache, BISE ASTC, SELinux & 2-Hour Soak Gates

#### 6D.1 Auto-Detected Dual-Target Hardware Scaling Profiles *(Architect Call on Thresholds & Guardrails)*
- Wire `qiv::shell::detect_host_hardware()` (`host/shell/telemetry.hpp`) end-to-end into `InstanceManager` defaults and `Vm` runtime policy across three clean `GlobalMemoryStatusEx`-aware tiers:
  - **Low-RAM Laptop (`< 9 GiB` usable host RAM, i.e., ≤8 GB machines, or `--android-profile low`):** `1280x720` (or `960x540`) `@ 60 Hz`, 2 vCPUs, 1024 MiB initial slabs expanding up to 2048 MiB, `ro.config.low_ram=true`, aggressive `qiv_balloon` `MEM_DECOMMIT` shrink after app exit, `pin_slabs=false`, and `gfx_backend="auto"` resolves to **ANGLE D3D11** by default. Runtime guardrail: `advise_pin_committed(true)` is never enabled on `< 9 GiB` hosts.
  - **Balanced (`9..<15 GiB` usable host RAM, e.g., 12 GB laptops):** `1920x1080 @ 60 Hz`, 4 vCPUs, 2048 MiB initial / 4096 MiB max slabs, `ro.config.low_ram=false`, `pin_slabs=false`, `gfx_backend="auto"` prefers Native Vulkan when interop passes.
  - **Desktop Performance (`>= 15 GiB` usable host RAM, i.e., ≥16 GB machines, or `--android-profile desktop`):** `1920x1080` default (selectable `2560x1440` / `3840x2160`) `@ 120 Hz`, 4 vCPUs default (up to 8 in `Desktop High` preset), 2048 MiB initial / 4096 MiB max slabs (4096 MiB initial in `Desktop High`), pre-committed slabs pinned via `SlabAllocator::advise_pin_committed(true)` (`WHvAdviseGpaRangeCodePopulate` + `WHvAdviseGpaRangeCodePin`), automatically **unpinned** on `WM_SIZE(SIZE_MINIMIZED)` / pause and re-pinned on window restore, `ro.config.low_ram=false`, `gfx_backend="auto"` prefers Native Vulkan 1.3. Explicit `--gfx-backend angle|vulkan` CLI flags always override `"auto"`.

#### 6D.2 Persistent Host GPU Shader & Pipeline Disk Cache *(Architect Call on Vulkan Cache Scope)*
- Create `host/gfx/shader_disk_cache.{hpp,cpp}` storing validated, size-capped (`256 MiB` LRU) binary cache files under `%LOCALAPPDATA%\QivPlayer\shader_cache\<adapter_luid>_<driver_ver>\`:
  - **ANGLE D3D11 (`AngleBackend`):** Wire `EGL_ANDROID_blob_cache` (`eglSetBlobCacheFuncsANDROID`) with thread-safe keyed reads/writes and checksum verification, persisting real Android ES 3.0 / SurfaceFlinger shaders across restarts.
  - **Native Vulkan 1.3 (`VulkanBackend`):** Load/save `VkPipelineCache` via `vkCreatePipelineCache` / `vkGetPipelineCacheData` (validating `VkPipelineCacheHeaderVersionOne` vendor/device/UUID match) and flush atomically on clean shutdown, verified via a host-side Vulkan pipeline cache round-trip test. *(Scope note: full guest-to-host Vulkan graphics pipeline/draw-call wire serialization across `vulkan.qiv.so` remains out of scope for Phase 6D; Android ES 3.0 / SurfaceFlinger rendering continues via `AngleBackend` D3D11 + `EGL_ANDROID_blob_cache`.)*

#### 6D.3 Full Multi-Partition BISE ASTC LDR Compute Expansion *(Architect Call on PSNR Gates)*
- Expand `TextureTranscoder` (`host/gfx/texture_transcoder.{hpp,cpp}`) HLSL `cs_5_0` ASTC compute shader to support full LDR multi-partition (`2`–`4` partitions), dual-plane weights, and BISE quint/trit decoding across standard block footprints (`4x4`, `5x4`, `5x5`, `6x5`, `6x6`, `8x5`, `8x6`, `8x8`, `10x8`, `10x10`, `12x12`), adding Mode 1 / Mode 6 BC7 selection in `CS_AstcToBc7` with zero RGBA8 VRAM expansion.
- **Quantitative PSNR unit-test gates:**
  - **ASTC LDR decode stage (`ASTC -> RGBA8` reference check):** `>= 45 dB` across 1–4 partition, dual-plane, and BISE quint/trit test blocks.
  - **End-to-end GPU transcode (`ASTC -> BC7` via `cs_5_0`):** `>= 40 dB` on 1-partition / smooth / gradient / void-extent blocks and `>= 34 dB` on high-contrast multi-partition / dual-plane blocks.

#### 6D.4 SELinux `enforcing` Domain Audit
- Collect every permissive AVC denial across clean boot, `virt_wifi`, `minradio`, `qiv_setup_wifi`, `qiv_boot_complete.sh`, Gralloc5/HWC3/Vulkan, ZRAM, `berberis.pcache`, Chromium, Fossify Gallery, and optional Play Store overlay.
- Author minimal, least-privilege vendor SELinux `.te` / `file_contexts` rules under `guest/android/device/qiv/qivplayer/sepolicy/` (dedicated `qiv_boot_setup`, `qiv_setup_wifi`, `hal_radio_qiv` domains — zero `permissive` domain hacks) and switch `androidboot.selinux=enforcing` as the default boot mode.

#### 6D.5 Automated Soak Verification Gates
- Add dedicated soak test harness (`tools/run_soak_gate.ps1` + Catch2 `[soak][hw]` targets, opt-in via env flag so normal CI stays fast):
  - **Laptop 4 GB Cap Soak (2 hours / configurable duration):** Runs under a Windows Job Object memory cap / Low-RAM profile at `720p @ 60 Hz`, verifying `<3.6 GB` total modeled system RAM, clean post-game `qiv_balloon` slab `MEM_DECOMMIT`, `<1.0%` idle CPU, and `0` leaks.
  - **Desktop 1440p/4K 120 FPS Soak (2 hours / configurable duration):** Runs on RTX 3060 at `2560x1440` / `3840x2160 @ 120 Hz` with Native Vulkan 1.3 + persistent shader cache, verifying flat `8.33 ms` frame pacing (`p99` tracked), `0` CPU readbacks, `0` leaked ASG/Vulkan/DXGI handles, and `0` slab leaks.

---

## 5. Verification Gates by Part

| Part | Quantitative "Done" Gate |
|---|---|
| **Part 1 (Phase 6B)** | Window renders Fluent loading splash in `<100 ms` with **0 `(Not Responding)`**; `qiv_net` passes **20 MiB sustained TCP/HTTPS throughput** + SSRF unit/HW tests; Play Store finishes `"Updating Google apps..."` and renders interactive Google Sign-In with visible inputs/buttons; dynamic HWC3 boots at `1920x1080 @ 280 dpi` and `1280x720 @ 240 dpi`; **Cromite (`Chromium`)** and **Fossify Gallery** launch cleanly with zero crashes; `J:\DevDrive\QivAppCloner` standalone clean-room repo & plan created; full `ci-check.ps1` GREEN (`0` `/W4 /WX`, `0` `clang-tidy`). |
| **Part 2 (Phase 6C)** | `SegoeIcons.ttf` + `segoeui.ttf` Fluent chrome, top bar + collapsible right dock, live Device Manager PNG thumbnails, functional batch launch/stop, Display/Performance Settings wired end-to-end, visual drag-and-drop Keymap Editor round-tripping JSON profiles; **`<20 MiB`** pre-D3D11 WS preserved; full `ci-check.ps1` GREEN. |
| **Part 3 (Phase 6D)** | Auto-detected Low-RAM (`<9 GiB`), Balanced (`9..<15 GiB`), and Desktop (`>=15 GiB`) profiles + `WHvAdviseGpaRangeCodePin` pin/unpin on minimize verified; persistent ANGLE `EGL_ANDROID_blob_cache` + Vulkan `VkPipelineCache` disk cache hits verified across restarts; multi-partition BISE ASTC decode `>=45 dB` and end-to-end ASTC->BC7 `>=40 dB` (1-part) / `>=34 dB` (multi-part); Android 16 boots cleanly with **`androidboot.selinux=enforcing`** (`0` blocking AVCs); 2-hour Laptop (`<3.6 GB`) and Desktop (`1440p/4K 120 FPS`, `0` leaks) soak gates PASS. |

---

## 6. Left to the Builder
- Exact CMake target structure, internal helper naming, and unit test decomposition inside each part's detailed implementation plan (`docs/plans/2026-12-07-phase-6b-...md`, `phase-6c`, `phase-6d`).
- Specific pinned version tags and SHA-256 digests of Cromite (`x64_ChromePublic.apk`) and Fossify Gallery fetched at Part 1 execution time.
- Exact pixel dimensions/padding curves of the Fluent Dear ImGui cards, splash animation timing, and right-dock collapse animation.
- Exact `tools/run_soak_gate.ps1` sampling intervals and CSV/JSON soak telemetry output format.
