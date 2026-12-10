# QivPlayer Phase 6G Design Specification: Independent Multi-Device Manager & Settings Windows, MuMu-Style Full-App Tabs & Curated 4-Tier GPU/Device Catalog

> **Date:** 2026-12-09
> **Status:** Implemented & Verified (Phase 6G Complete on `main`)
> **Prerequisite:** Phase 6F (`a31da57`) + Chromium M153 / AOSP Gallery2 / Camera2 / Contacts fixes (`5325f1a`) complete and verified on `main`.
> **Follow-up Phase:** Phase 6H ([2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md](2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md)) hardens these 4 target Adreno GPU tiers, Play Store app compatibility, Chrome/Firefox runtime stability, and real Windows Webcam passthrough.

---

## 1. Intent & Why

Currently, QivPlayer renders both the **Multi-Device Manager** and **Device Settings** as ImGui modal popups *inside* the running emulator window (`host/shell/imgui_overlay.cpp`), launches the `default` VM immediately when running `qivplayer.exe`, exposes 15 virtual GPU presets (10 beyond our 4 core tiers) alongside 26 device models, and has no top-bar full-app switcher. Live user testing exposed four concrete usability and reliability gaps compared to MuMu Player 12:

1. **Portrait windows clip Device Manager & Device Settings modals:** When an instance runs in Phone/Portrait orientation (e.g., `540x960` client window), modal popups inside the emulator viewport are severely cramped, require awkward scrolling, and share the emulator's 120 FPS presentation loop.
2. **No standalone Multi-Device Manager launch hub:** Users managing multiple instances expect launching `qivplayer.exe` directly to open the **Multi-Device Manager** desktop window (like MuMu Player 12 Manager), where they can start, stop, clone, configure, and monitor multiple Android instances independently — while still being able to launch any instance directly via `--instance <id>`.
3. **No MuMu-style Full-App Tabs in the emulator top bar:** In MuMu Player (`[ Android Device ] [ Gallery x ] [ Camera x ]`), each open Android app gets its own **full-app tab** in the emulator title/tab strip so users can run and switch between full Android apps (Gallery, Camera, Settings, Play Store, YouTube, Chromium, games) with a single click — NOT browser webpage tabs, but one full Android app per tab.
4. **Too many untested GPU presets dilute stability:** Exposing 15 GPU identities (`Adreno 830/750/650/618/530`, `Mali-G715/G615`, `Immortalis-G720`, `Xclipse 530`, `Maleoon 910`) creates a huge driver-workaround surface. Focusing strictly on **Default (Native QivPlayer)** plus our **4 canonical Adreno tiers** (`Low: Adreno 540`, `Medium: Adreno 640`, `High: Adreno 740`, `Ultra: Adreno 840`) — and showing **only** popular verified device models that genuinely ship with those 4 GPUs (plus base `QivPlayer`) — eliminates clutter now and sets up a rock-solid matrix to harden in Phase 6H.

---

## 2. Goals, Non-Goals & Anti-Goals

### Goals
- **Standalone Multi-Device Manager as Default Launch Hub:**
  - Launching `qivplayer.exe` with no instance/kernel/headless/benchmark flags opens a dedicated, resizable Fluent Win32 **QivPlayer Multi-Device Manager** window (`980x640` default, DPI-scaled).
  - Launching `qivplayer.exe --instance <id>` (or `--android-dir` / `--kernel`) continues to boot that emulator directly (100% preserving desktop shortcuts, power-user CLI flows, and all automated hardware test gates).
  - Clicking **Multi-Device Manager** from inside any running emulator opens or brings to foreground the **single-instance** Manager window (zero duplicate Manager windows).
  - Closing the Manager window leaves all running emulator instances alive and undisturbed.
- **Independent Resizable OS Window for Device Settings (`--settings --instance <id>`):**
  - Clicking **Settings** (from either the Manager OR a running emulator's top bar) spawns or focuses an independent Fluent Win32 **Device Settings** window (`960x680` default, resizable down to `760x540`) completely outside the emulator viewport.
  - **Single-instance focus per instance ID:** Clicking Settings twice for the same instance brings its existing Settings window to foreground instead of opening duplicate editors; editing Settings for two different instances simultaneously works cleanly.
  - **Live Win32 IPC Sync:** Saving changes in the Settings window atomically updates `instance.json` and signals both the running emulator (`Reload` event) and the Manager (`MgrRefresh` event) so live settings (`audio_muted`, `name` / Win32 window title, `smart_memory_reclaim`, `vsync`, `show_right_dock`, `always_on_top`) apply immediately without restart, and **Save & Restart** triggers a graceful `--wait-pid` restart on the running emulator. When the instance is stopped, the secondary button reads **Save & Start**.
- **MuMu-Style Full-App Tabs in the Emulator Top Bar:**
  - Display a clean Fluent full-app tab strip in the emulator's top bar matching MuMu Player: `[ Instance / Home ] [ Gallery × ] [ Camera × ] [ Settings × ] ...`, where **each tab represents one full running Android app** displayed full-viewport when selected.
  - Clicking the pinned first tab returns to the Android Home launcher (`KEY_HOMEPAGE`); clicking an app tab immediately switches the full viewport to that Android app; clicking `×` closes that Android app and removes its tab.
  - **Zero Idle CPU Overhead (`< 1.0%` idle CPU invariant):** Observe running Android tasks via an event-driven bridge (`logcat -b events` blocking kernel read on `wm_set_resumed_activity` / `wm_task_removed` / `wm_task_created` / `wm_task_moved` with input-activity-debounced fallback) — never a busy polling timer.
- **Focused 4-Tier GPU Catalog & Curated Matching Popular Device Models:**
  - Remove all 10 additional/advanced GPU presets (`adreno_830`, `adreno_750`, `adreno_650`, `adreno_618`, `adreno_530`, `immortalis_g720`, `mali_g715`, `mali_g615_mc2`, `xclipse_530`, `maleoon_910`) and remove the manual `"custom"` GPU override from the Settings UI.
  - Expose **only 5 selectable GPU options**:
    1. `default` — **Default (Native QivPlayer)** *(automatic/default)*
    2. `adreno_540` — **Low: Adreno (TM) 540** *(Snapdragon 835 · 2017)*
    3. `adreno_640` — **Medium: Adreno (TM) 640** *(Snapdragon 855/855+ · 2019)*
    4. `adreno_740` — **High: Adreno (TM) 740** *(Snapdragon 8 Gen 2 · 2022–2023)*
    5. `adreno_840` — **Ultra: Adreno (TM) 840** *(Snapdragon 8 Elite Gen 5 · 2025–2026)*
  - Expose **only** `QivPlayer (Default)` + popular verified real-world device models that genuinely ship with those 4 Adreno GPUs (14 total models):
    - **Base (`default`):** `QivPlayer (Default)`
    - **Low (`adreno_540`):** `Samsung Galaxy S8 (SM-G950U)`, `Google Pixel 2`, `OnePlus 5T (ONEPLUS A5010)`
    - **Medium (`adreno_640`):** `Samsung Galaxy S10 (SM-G973U)`, `Google Pixel 4`, `OnePlus 7T (HD1905)`
    - **High (`adreno_740`):** `Samsung Galaxy S23 Ultra (SM-S918B)`, `OnePlus 11 (CPH2449)`, `Xiaomi 13 (2211133G)`, `Samsung Galaxy Tab S9 Ultra (SM-X910)`
    - **Ultra (`adreno_840`):** `Samsung Galaxy S26 Ultra (SM-S948B)`, `OnePlus 15 (CPH2747)`, `Xiaomi 17 (25113PN0EG)`
  - **Non-Destructive Legacy Config Auto-Migration:** Existing saved `instance.json` files referencing a removed GPU or model ID (e.g., `adreno_750`, `mali_g715`, `samsung_s24_ultra`) automatically migrate on load to the nearest canonical tier GPU (`adreno_830 -> adreno_840`, `adreno_750 -> adreno_740`, `adreno_650/618 -> adreno_640`, `adreno_530 -> adreno_540`, non-Adreno -> `default`) and matching model (`samsung_s25_ultra -> samsung_s26_ultra`, `samsung_s24_ultra -> samsung_s23_ultra`, etc., or `qivplayer` fallback while preserving custom `device_name`).

### Non-Goals
- Multi-display / split-screen Android multi-window rendering inside one VM (each app tab displays one full Android app on the instance's single virtual display, matching MuMu Player's standard app tab bar).
- In-process multi-HWND Win32 message loop sharing one D3D11 device across emulator + Manager + Settings (rejected — separate lightweight OS processes give true isolation and zero 120 FPS render contention).
- Moving the visual Keymap Editor out of the emulator window (must stay overlaid directly on the live guest frame so users can drag key circles onto exact in-game buttons).
- Guest GPU driver/HAL hardening, Play Store compatibility fixes, Chrome/Firefox crash fixes, or Host Webcam passthrough (all scoped cleanly to **Phase 6H**).

### Anti-Goals
- Never break existing CLI commands (`qivplayer.exe --instance default`, `--android-dir`, `--manager`, `--headless`, `--benchmark-frames`, `--probe-interop`, `--dump-metrics`, `--list-instances`, etc.).
- Never hitch or drop frames in a running 120 FPS emulator window when opening, dragging, or resizing the Manager or Settings windows.
- Never violate `< 1.0%` idle CPU (neither the Manager window, Settings window, nor App Tabs worker may poll continuously while idle).
- Never allow two Settings windows to race-edit the same instance's `instance.json` concurrently.
- Never mutate or break existing `%LOCALAPPDATA%\QivPlayer\instances\default` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`.

---

## 3. Constraints & Hard Invariants

- **Process Memory & Idle CPU:**
  - Idle Manager window and idle Settings window render **on-demand** via `MsgWaitForMultipleObjectsEx` waking only on Windows input/paint/IPC events (plus 16 ms frames strictly while interacting/animating or showing a progress bar/toast), sleeping at `0.0%` idle CPU (`< 0.5%` measured over 10 s).
  - Each utility window (Manager / Settings) stays lightweight: `< 20 MiB` pre-D3D11 Private WS, `<= 80 MiB` Private Working Set (`private_working_set_bytes`) after D3D11 + ImGui.
  - Running AOSP 16 emulator with `AppTabBridge` active: `< 1.0%` host idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `androidboot.selinux=enforcing`.
- **Security & Isolation:**
  - All Win32 named mutexes, events, and HWND handoff shared memory live strictly under the current user's `Local\` session namespace, keyed by canonical `FNV-1a 64-bit` hash of `instances_root` + sanitized `instance_id`.
  - All guest package names and task IDs parsed from Android output are strictly validated (`^[A-Za-z0-9._]+$` for package names, positive decimal integers `task_id > 0`) before passing to any ADB command (zero shell injection).
- **Build & CI:** `0` `/W4 /WX` warnings (`clang-cl-relwithdebinfo` + `clang-cl-asan`), `0` `clang-tidy` warnings, `0` CodeQL alerts, Linux CI `5/5 PASS`, all CTests `100% PASS`.

---

## 4. Approaches Considered

| Approach | Description | Trade-offs | Decision |
|---|---|---|---|
| **Approach 6G-A: Independent Lightweight Win32 Processes + Named Win32 IPC + Event-Driven Full-App Tabs (Selected)** | Default launch opens standalone Manager (`qivplayer.exe` / `--manager`); Settings opens as its own resizable Win32 process (`qivplayer.exe --settings --instance <id>`) with single-instance focus mutex and named Win32 `Reload`/`Restart` IPC events; MuMu-style Full-App Tabs run on a zero-idle-CPU event-driven `AppTabBridge` worker. | Complete render-loop & crash isolation (dragging Settings never hitches a 120 FPS game); zero ImGui multi-context / multi-HWND DXGI contention; works identically whether Settings is launched from Manager or from a running emulator; tiny memory footprint via on-demand rendering. | **Selected** |
| **Approach 6G-B: Multi-HWND / Dear ImGui Viewports Inside One Process** | Enable ImGui multi-viewport or secondary HWNDs inside the emulator process. | Couples Settings/Manager lifecycle to one emulator; shares UI thread & D3D11 immediate context with the 120 FPS compositor; higher DXGI device-lost regression risk. | Rejected |

---

## 5. Technical Architecture

### 5.1 Entry-Point Modes & Single-Instance Window Coordination (`host/app/cli_mode.{hpp,cpp}`, `host/app/instance_ipc.{hpp,cpp}`, `host/app/ui_prefs.{hpp,cpp}`)

- **CLI Mode Resolution (Pure unit-tested classifier `resolve_launch_mode`):**
  - **Mode 1 — Multi-Device Manager Window (New Default):** Triggered by explicit `--manager` OR launching `qivplayer.exe` with none of `--instance`, `--android-dir`, `--kernel`, `--settings`, `--headless`, `--benchmark-frames`, `--probe-interop`, `--dump-metrics`, or CLI management verbs (`--list-instances`, `--create-instance`, `--clone-instance`, `--delete-instance`, `--rename-instance`, `--install-gms`, `--disable-gms`). Calls `ensure_default_instance(...)` when `instances_root` is empty so first-time users immediately see a ready-to-launch `QivPlayer (Default)` card.
  - **Mode 2 — Independent Device Settings Window (`--settings --instance <id>`):** Loads `InstanceConfig` for `<id>` (with live running check and dynamic host hardware limits), renders the full-window Fluent Device Settings UI filling 100% of the resizable Win32 client area (`960x680` default, minimum `760x540`).
  - **Mode 3 — Android Emulator Window:** Triggered by `--instance <id>`, `--android-dir <dir>`, or `--kernel <path>` (without `--manager` or `--settings`). Launches the WHPX VM + D3D11 compositor + Fluent top bar (with Full-App Tabs) + right quick dock.
- **Single-Instance Focus & Named IPC (`host/app/instance_ipc.{hpp,cpp}`):**
  - Uses canonical lowercased path + `FNV-1a 64-bit` hex hash (`root_hash`) strictly in `Local\` session namespace:
    - **Manager singleton:** Mutex `Local\QivPlayer_Manager_<root_hash>` + small 16-byte shared-memory slot `Local\QivPlayer_MgrHwnd_<root_hash>` storing `{uint64_t hwnd, uint32_t pid, uint32_t magic}` + registered message `RegisterWindowMessageW(L"QivPlayer.BringToFront")`. If another Manager already holds the mutex and its PID is alive, calls `AllowSetForegroundWindow(pid)` + `PostMessageW(hwnd, WM_QIV_BRING_TO_FRONT, 0, 0)` and exits `0`.
    - **Settings singleton per instance:** Same pattern keyed by `<root_hash>_<id>` (`Local\QivPlayer_Settings_<root_hash>_<id>` + `Local\QivPlayer_SetHwnd_<root_hash>_<id>`). Clicking Settings twice for `default` focuses the existing window; clicking Settings for `inst-2` opens a separate window for `inst-2`.
    - **Live Reload, Restart & Manager Refresh Events:**
      - `Local\QivPlayer_Reload_<root_hash>_<id>`: Pulsed by Settings on **Save** (and GMS installer on completion). Running emulator reloads `instance.json` + `ui_prefs.json`, immediately applies live-safe settings (`audio_muted`, `name` / window title, `smart_memory_reclaim`, `vsync`, `show_right_dock`, `always_on_top`, `dark_theme`), and shows a brief toast if boot-only fields changed.
      - `Local\QivPlayer_Restart_<root_hash>_<id>`: Pulsed by Settings on **Save & Restart** when instance is running; emulator performs its existing graceful `--wait-pid` restart. When stopped, Settings shows **Save & Start**, saves `instance.json`, spawns `--instance <id>`, and closes cleanly.
      - `Local\QivPlayer_MgrRefresh_<root_hash>`: Pulsed whenever any Settings/Emulator/GMS action updates `instance.json` or `ui_prefs.json` so an open Manager window refreshes immediately without polling.
    - **Shared UI Preferences (`host/app/ui_prefs.{hpp,cpp}`):** Persists `dark_theme` atomically in `<instances_root>/../ui_prefs.json` so Light/Dark mode syncs across Manager, Settings, and Emulators. Persists per-instance `vsync`, `show_right_dock`, and `always_on_top` in `instance.json`. Keeps `Borderless Fullscreen (F11)` strictly in the running emulator window.

### 5.2 On-Demand Zero-Idle-CPU Rendering Loop (`host/shell/win32_window.{hpp,cpp}`, `host/app/main.cpp`)

- Utility windows (**Manager** and **Settings**) use `MsgWaitForMultipleObjectsEx` waiting on:
  1. Win32 message queue (`QS_ALLINPUT`),
  2. Named IPC refresh event (`MgrRefresh` / `Reload`),
  3. Dynamic timeout: `16 ms` only while actively interacting (within `350 ms` of mouse/key/resize input) or while a toast/GMS install progress bar is active, then `INFINITE` (or `5000 ms` safety heartbeat in Manager to detect externally terminated VM locks).
- Result: `0.0%` steady-state idle CPU, instant `< 5 ms` wake on mouse/keyboard/IPC, smooth 60–120 Hz interaction during active editing.

### 5.3 MuMu-Style Full-App Tabs (`host/app/app_tab_bridge.{hpp,cpp}`, `host/shell/imgui_overlay.{hpp,cpp}`)

- **Mental Model (Matching MuMu Player 12):** Each tab in the emulator's top bar is **one full running Android application** (`[ QivPlayer ] [ Gallery × ] [ Camera × ] [ Settings × ]`), not a webpage tab. Selecting a tab fills the entire emulator screen with that Android app; selecting the pinned first tab returns to the Android Home desktop; clicking `×` closes that app.
- **Data Model (`HudAppTab`):**
  - `int32_t task_id = -1` (Android `ActivityTaskManager` positive task ID)
  - `std::string package_name` (strictly validated `^[A-Za-z0-9._]+$`)
  - `std::string title` (friendly app label: `"Gallery"`, `"Camera"`, `"Chromium"`, `"Contacts"`, `"Files"`, `"Settings"`, `"Play Store"`, `"YouTube"`, `"WhatsApp"`, `"Facebook"`, etc.)
  - `bool active = false`
  - `bool closable = true` (pinned first Home/Instance tab has `closable = false`)
- **Responsive Top Bar Layout (`render_top_control_bar`):**
  - **Landscape / Wide (`width >= 820 dp`):** Left pinned `[● InstanceName]` Home tab -> scrollable full-app tabs `[ App 1  × ] [ App 2  × ] ...` (max `148 dp` per tab with ellipsis, hover tooltip with full app name + package) -> Right compact action strip (`Play OK`, `Devices` [spawns/focuses Manager], `Settings` [spawns/focuses Settings], `...` overflow).
  - **Portrait / Narrow (`width < 820 dp`):** Compact `[●]` Home tab + active app tab (or up to 2 compact tabs) + `[▾ N]` overflow menu listing every open Android app with 1-click switch & `×` close — zero overlap or clipping from `540 px` wide up to `4K`.
- **Zero-Idle-CPU Event-Driven Observer (`host/app/app_tab_bridge.{hpp,cpp}`):**
  - Attaches silently over loopback `127.0.0.1:<adb_port>` after `boot_completed` using QivPlayer's local-owner `/adb_keys` auto-auth (`ro.adb.secure=1` preserved; dormant with zero CPU/errors if `adb.exe` is absent).
  - **Primary event stream:** Blocking `adb -s 127.0.0.1:<port> shell logcat -b events -T 1 -s wm_set_resumed_activity:I wm_task_removed:I wm_task_created:I wm_task_moved:I` — kernel-blocked inside `logd`, `0.0%` idle CPU.
  - **Debounced task snapshot:** On event arrival (`150 ms` coalesce debounce) or tab click, runs one `dumpsys activity recents` snapshot parsed by a pure, unit-tested AOSP 16 parser.
  - **Fallback:** If `logcat -b events` exits, switches to input-triggered refresh notified by `main.cpp` on pointer-up / key-up / nav-button click (`400 ms` debounce, never firing at idle).
  - **System-package exclusion:** Filters out `com.android.launcher3`, `com.android.systemui`, `com.android.permissioncontroller`, `com.google.android.permissioncontroller`, `com.android.packageinstaller`, `com.google.android.packageinstaller`, `com.android.provision`, `android`.
  - **Async Tab Actions (never blocks UI thread):**
    - Home tab -> existing HID `KEY_HOMEPAGE` (instant).
    - Activate app tab -> validated `task_id > 0` -> `adb -s 127.0.0.1:<port> shell cmd activity start-activity --task <task_id>` with `monkey -p <pkg> -c android.intent.category.LAUNCHER 1` fallback if reclaimed by `lmkd`.
    - Close app tab (`×`) -> optimistic UI removal + validated `adb -s 127.0.0.1:<port> shell am stack remove <task_id>` (or AOSP 16 `cmd activity` remove-task equivalent) + `am force-stop <pkg>`.

### 5.4 Focused 4-Tier GPU & Curated Device Model Catalog (`host/app/device_presets.{hpp,cpp}`, `host/app/instance_manager.cpp`, `host/shell/imgui_overlay.cpp`)

- **`GpuPresetTier` enum reduced to 5 canonical states:** `Default`, `Low`, `Medium`, `High`, `Ultra` (removing `Additional` and `Advanced`).
- **`kGpuModelPresets` (exactly 5 entries):** `default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`.
- **`kDeviceModelPresets` (exactly 14 entries):** `qivplayer` (`default`) + 3 Low (`samsung_s8`, `pixel_2`, `oneplus_5t`), 3 Medium (`samsung_s10`, `pixel_4`, `oneplus_7t`), 4 High (`samsung_s23_ultra`, `oneplus_11`, `xiaomi_13`, `samsung_tab_s9_ultra`), 3 Ultra (`samsung_s26_ultra`, `oneplus_15`, `xiaomi_17`).
- **Auto-migration helpers (`migrate_legacy_gpu_preset_id`, `migrate_legacy_model_preset_id`):** Invoked when loading `instance.json` in `InstanceManager::load_instance(...)` so pre-6G instances with removed GPUs/models load cleanly with valid tier presets without losing userdata or custom `device_name`.

---

## 6. What's Left to the Builder

- Exact Fluent visual styling (tab corner radius, elevated active tab pill, close `×` hover tint, subtle dividers) consistent with `host/shell/fluent_theme.{hpp,cpp}` in Light & Dark themes.
- Exact AOSP 16 `cmd activity` / `am` command spelling for bring-to-front and task removal verified live against our staged AOSP 16 image during Task 5.
- Clean removal of obsolete in-viewport modal flags (`show_instances_modal`, `show_settings_modal`) from `ImGuiOverlay` and `main.cpp`.

---

## 7. Verification Done Gate

Phase 6G is complete ONLY when every gate passes with fresh command output:

1. **Static & Unit Test Gate (`.\tools\ci-check.ps1`):**
   - Linux CI `5/5 PASS`, Windows RelWithDebInfo + ASan `/W4 /WX` `0` warnings, `clang-tidy` `0` warnings, 100% CTests PASS (including curated 5-GPU / 14-model catalog + legacy migration, `instance_ipc`, `ui_prefs`, `cli_mode`, `app_tab_bridge` parser/sanitizer, and responsive top-bar tab overflow tests).
2. **Independent Windows & Live IPC Gate (`[phase6g][multiwindow]`):**
   - `qivplayer.exe` (no args) opens standalone Manager (no VM boot); second `qivplayer.exe --manager` focuses existing window and exits `0`.
   - `qivplayer.exe --settings --instance default` opens independent resizable Settings window; second launch focuses it; launching for a second instance opens an independent sibling Settings window.
   - Saving live settings (`audio_muted`, `name`) updates a running emulator immediately via `Reload` IPC; **Save & Restart** cleanly restarts the emulator via `--wait-pid`; closing Manager leaves running emulators alive.
3. **Live MuMu-Style Full-App Tabs Gate (`[phase6g][tabs][hw]`):**
   - Boot AOSP 16, launch `Gallery2`, `Camera2`, and `Settings`; verify all 3 appear as named full-app tabs (excluding `Launcher3QuickStep`/`SystemUI`), 1-click switch changes foreground app cleanly, and `×` closes the app and removes its tab.
4. **Idle CPU & Memory Invariants Gate:**
   - Idle Manager window (10 s): `< 0.5%` CPU, `< 20 MiB` pre-D3D11 Private WS, `<= 80 MiB` Private WS.
   - Idle Settings window (10 s): `< 0.5%` CPU, `<= 80 MiB` Private WS.
   - Running AOSP 16 emulator with `AppTabBridge` active (10 s idle): `< 1.0%` host idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `androidboot.selinux=enforcing`.
5. **Protected Data:** `%LOCALAPPDATA%\QivPlayer\instances\default` and `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` untouched.
