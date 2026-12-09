# QivPlayer Phase 6G Implementation Plan: Independent Manager & Settings Windows, MuMu-Style Full-App Tabs & Focused 4-Tier GPU Catalog

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver a standalone Multi-Device Manager launch hub, an independent resizable Device Settings OS window with live Win32 IPC sync, MuMu-style full-app tabs in the emulator top bar, and a streamlined 4-tier Adreno GPU + matching popular device model catalog.

**Architecture:** Keep emulator rendering, Manager UI, and Device Settings isolated in lightweight Win32 processes (`qivplayer.exe`, `--settings --instance <id>`, `--instance <id>`) coordinated via session-local `Local\` named mutexes, HWND handoff shared memory, and `Reload`/`Restart`/`MgrRefresh` events. Utility windows render strictly on-demand via `MsgWaitForMultipleObjectsEx` (`0.0%` idle CPU), while the emulator's top bar observes full running Android apps through an event-driven `AppTabBridge` worker blocked on `logcat -b events` over `127.0.0.1:<adb_port>`.

**Tech Stack:** C++23 (`clang-cl` `/W4 /WX`), Win32 / D3D11 / DXGI / Dear ImGui (Fluent theme), Catch2 v3.7.1, AOSP 16 ADB `logcat -b events` / `dumpsys activity recents` / `cmd activity`.

**Spec:** [2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md](../design/2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md)

## Global Constraints

- C++23 with `clang-cl` `/W4 /WX` (`clang-cl-relwithdebinfo` and `clang-cl-asan`) — `0` compiler warnings, `0` `clang-tidy` warnings, `0` CodeQL alerts.
- SPDX header `// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on every new/modified source file; pure LF on any `guest/` or `.sh` files.
- All Win32 named mutexes, events, and HWND handoff shared memory live strictly in `Local\` session namespace, keyed by canonical `FNV-1a 64-bit` hash of `instances_root` + sanitized `instance_id`.
- Idle Manager & Settings windows: `< 0.5%` CPU (10 s), `< 20 MiB` pre-D3D11 Private WS, `<= 80 MiB` Private WS (`private_working_set_bytes`).
- Running AOSP 16 emulator with `AppTabBridge`: `< 1.0%` host idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `127.0.0.1` loopback ADB with `ro.adb.secure=1`, `androidboot.selinux=enforcing`.
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\default` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` during automated tests (always isolate under `$env:TEMP`).
- Preserve all existing CLI flags (`--instance`, `--android-dir`, `--kernel`, `--manager`, `--headless`, `--benchmark-frames`, `--probe-interop`, `--dump-metrics`, `--list-instances`, `--create-instance`, etc.).

## Review Focus

1. **Stale PID / crashed-window HWND handoff:** If a prior Manager or Settings process crashed without releasing its shared-memory HWND slot (or Windows recycled the PID), a fresh launch MUST verify mutex ownership / `IsWindow` / `GetWindowThreadProcessId` instead of posting `BringToFront` to a dead or unrelated window and exiting silently. *(Pinned in Task 2)*
2. **Legacy removed GPU/device preset IDs in existing `instance.json`:** Existing instances saved with `adreno_750`, `adreno_830`, `mali_g715`, `maleoon_910`, `samsung_s24_ultra`, or `custom` GPU MUST auto-migrate cleanly on load without failing validation, losing userdata, or wiping user-edited `device_name`. *(Pinned in Task 1)*
3. **Malicious or malformed Android package names / task IDs in `dumpsys activity recents`:** A third-party APK or crafted logcat/dumpsys line containing shell metacharacters (`;`, `&`, `|`, `$()`, spaces, negative `taskId`) MUST be rejected by `AppTabBridge` before ever forming an ADB command line. *(Pinned in Task 5)*
4. **Narrow Portrait window (`540x960`) with 8+ open Android apps:** The top bar MUST never clip or push right-side action buttons (`Play OK`, `Devices`, `Settings`, `...`) off-screen; excess tabs MUST collapse cleanly into the `[▾ N]` overflow selector. *(Pinned in Task 6)*
5. **Concurrent `Reload` + `Save & Restart` race:** Clicking **Save & Restart** in standalone Settings while the emulator is already shutting down (or clicking **Save** when the instance just stopped) MUST never hang Settings, leave orphaned `.tmp` `instance.json` files, or spawn duplicate emulator processes. *(Pinned in Task 4)*

---

### Task 1: Focus GPU Catalog on 4 Canonical Adreno Tiers (+ Default) & Curated Matching Popular Device Models

**Files:**
- Modify: `host/app/device_presets.hpp:14-69`
- Modify: `host/app/device_presets.cpp:8-548`
- Modify: `host/app/instance_manager.cpp:475-525`
- Modify: `host/shell/imgui_overlay.cpp:1750-1915, 2578-2628`
- Modify: `host/tests/test_phase6f_unit.cpp`, `host/tests/test_instance_manager.cpp`, `host/tests/test_fluent_shell.cpp`, `host/tests/test_phase6e_consumer_polish.cpp`, `host/tests/test_phase6f_hw.cpp`

**Interfaces:**
- Produces:
  - `enum class GpuPresetTier : uint8_t { Default = 0, Low, Medium, High, Ultra };`
  - `std::span<const GpuModelPreset> gpu_model_presets() noexcept;` — returns **exactly 5** presets (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`).
  - `std::span<const DeviceModelPreset> device_model_presets() noexcept;` — returns **exactly 14** presets (`qivplayer` + 3 Low, 3 Medium, 4 High, 3 Ultra).
  - `std::string_view migrate_legacy_gpu_preset_id(std::string_view legacy_id) noexcept;`
  - `std::string_view migrate_legacy_model_preset_id(std::string_view legacy_id) noexcept;`

- [ ] **Step 1: Write failing unit tests for the curated 5-GPU / 14-model catalog and legacy `instance.json` auto-migration**

In `host/tests/test_phase6f_unit.cpp`, replace the old 15-GPU / Maleoon / Mali assertions and add a dedicated `TEST_CASE("Phase 6G Catalog: focused 4-tier Adreno GPUs, matching popular models, and legacy migration", "[phase6g][catalog]")` asserting:
- `gpu_model_presets().size() == 5u` with exact IDs `{"default", "adreno_540", "adreno_640", "adreno_740", "adreno_840"}`.
- `find_gpu_model_preset("adreno_750") == nullptr`, `find_gpu_model_preset("mali_g615_mc2") == nullptr`, `find_gpu_model_preset("maleoon_910") == nullptr`.
- `device_model_presets().size() == 14u` and every model's `default_gpu_preset_id` resolves in `find_gpu_model_preset(...)` and matches its `gpu_tier`.
- `migrate_legacy_gpu_preset_id`: `"adreno_830" -> "adreno_840"`, `"adreno_750" -> "adreno_740"`, `"adreno_650" -> "adreno_640"`, `"adreno_618" -> "adreno_640"`, `"adreno_530" -> "adreno_540"`, `"mali_g715" -> "default"`, `"mali_g615_mc2" -> "default"`, `"immortalis_g720" -> "default"`, `"xclipse_530" -> "default"`, `"maleoon_910" -> "default"`, `"custom" -> "default"`.
- `migrate_legacy_model_preset_id`: `"samsung_s25_ultra" -> "samsung_s26_ultra"`, `"samsung_s24_ultra" -> "samsung_s23_ultra"`, `"oneplus_13" -> "oneplus_15"`, `"oneplus_12" -> "oneplus_11"`, `"xiaomi_14_ultra" -> "xiaomi_17"`, `"pixel_9_pro_xl" -> "pixel_4"`, `"pixel_8a" -> "pixel_4"`, `"huawei_mate_x5" -> "qivplayer"`, unknown -> `"qivplayer"`.
- Loading a synthetic `instance.json` containing `"model_preset_id": "samsung_s24_ultra"`, `"gpu_preset_id": "adreno_750"`, `"device_name": "My Custom Phone"` via `InstanceManager::load_instance` yields `model_preset_id == "samsung_s23_ultra"`, `gpu_preset_id == "adreno_740"`, `gpu_vendor == "Qualcomm"`, `gpu_renderer == "Adreno (TM) 740"`, and preserves `device_name == "My Custom Phone"` *(Review Focus #2)*.

- [ ] **Step 2: Run unit test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][catalog]"`
Expected: FAIL (compile error / assertion failure because 15 GPUs & 26 models still exist and migration helpers are undefined).

- [ ] **Step 3: Prune `device_presets.{hpp,cpp}`, wire migration in `instance_manager.cpp`, and simplify Model/GPU dropdowns in `imgui_overlay.cpp`**

- Remove `Additional` and `Advanced` from `GpuPresetTier` and remove `is_advanced` from `GpuModelPreset`.
- Trim `kGpuModelPresets` to the 5 canonical entries and `kDeviceModelPresets` to the 14 canonical entries.
- Implement `migrate_legacy_gpu_preset_id` and `migrate_legacy_model_preset_id` in `host/app/device_presets.cpp`.
- In `InstanceManager::load_instance(...)` (`host/app/instance_manager.cpp`), normalize deprecated `gpu_preset_id` (updating `gpu_vendor`/`gpu_renderer` to match the migrated preset) and deprecated `model_preset_id` (updating `device_brand`/`device_manufacturer`/`device_model`/`device_code` only when the old ID was removed and not `"custom"`, while never overwriting user `device_name`).
- In `host/shell/imgui_overlay.cpp`, remove `"Other Verified Models"`, `"Advanced Models"`, `"Additional GPUs"`, `"Advanced"`, and `"Custom GPU..."` UI sections; `apply_gpu_preset_to_draft` falls back to `"default"` on unknown IDs.
- Update stale references in `test_instance_manager.cpp`, `test_fluent_shell.cpp`, `test_phase6e_consumer_polish.cpp` (switch `samsung_s24_ultra`/`adreno_750` test fixtures to `samsung_s23_ultra`/`adreno_740`), and `test_phase6f_hw.cpp` (replace `mali_g615_mc2` slot with `adreno_640` so the 4-tier hardware test verifies all 4 canonical Adreno tiers `540/640/740/840`).

- [ ] **Step 4: Build and run targeted tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][catalog],[phase6f][unit],[phase6e],[fluent],[instances]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/device_presets.hpp host/app/device_presets.cpp host/app/instance_manager.cpp host/shell/imgui_overlay.cpp host/tests/test_phase6f_unit.cpp host/tests/test_instance_manager.cpp host/tests/test_fluent_shell.cpp host/tests/test_phase6e_consumer_polish.cpp host/tests/test_phase6f_hw.cpp
git commit -m "refactor(phase6g): focus GPU catalog on 4 Adreno tiers and curated matching device models"
```

---

### Task 2: Session-Local Win32 IPC, Single-Instance Focus Handoff & Shared UI Preferences

**Files:**
- Create: `host/app/instance_ipc.hpp`
- Create: `host/app/instance_ipc.cpp`
- Create: `host/app/ui_prefs.hpp`
- Create: `host/app/ui_prefs.cpp`
- Modify: `host/app/CMakeLists.txt`
- Create: `host/tests/test_phase6g_unit.cpp`
- Modify: `host/tests/CMakeLists.txt`

**Interfaces:**
- Produces (`namespace qiv::app`):
  - `std::string compute_instances_root_hash(const std::filesystem::path& instances_root);` (lowercase canonical `FNV-1a 64-bit` 16-char hex)
  - `std::wstring ipc_manager_mutex_name(const std::filesystem::path& root);` (`Local\QivPlayer_Manager_<hash>`)
  - `std::wstring ipc_settings_mutex_name(const std::filesystem::path& root, std::string_view instance_id);` (`Local\QivPlayer_Settings_<hash>_<id>`)
  - `std::wstring ipc_reload_event_name(const std::filesystem::path& root, std::string_view instance_id);`
  - `std::wstring ipc_restart_event_name(const std::filesystem::path& root, std::string_view instance_id);`
  - `std::wstring ipc_manager_refresh_event_name(const std::filesystem::path& root);`
  - `UINT ipc_bring_to_front_message() noexcept;` (`RegisterWindowMessageW(L"QivPlayer.BringToFront")`)
  - `class WindowSingletonGuard` — RAII mutex + 16-byte `Local\` shared-memory HWND/PID slot:
    - `static std::optional<WindowSingletonGuard> try_acquire_or_focus(const std::wstring& mutex_name, const std::wstring& shm_name, bool* focused_existing = nullptr);`
    - `void publish_hwnd(HWND hwnd) noexcept;`
  - `class IpcSignalListener` — RAII named auto-reset `CreateEventW`:
    - `static IpcSignalListener create(const std::wstring& event_name);`
    - `HANDLE native_handle() const noexcept;`
    - `bool consume() noexcept;` (non-blocking `WaitForSingleObject(0) == WAIT_OBJECT_0`)
  - `bool pulse_ipc_event(const std::wstring& event_name) noexcept;` (`OpenEventW(EVENT_MODIFY_STATE)` + `SetEvent`, returns `false` cleanly if listener absent)
  - `struct UiPreferences { bool dark_theme = false; };`
  - `UiPreferences load_ui_preferences(const std::filesystem::path& instances_root);`
  - `bool save_ui_preferences(const std::filesystem::path& instances_root, const UiPreferences& prefs);` (atomic temp-file + `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`)

- [ ] **Step 1: Write failing unit tests in `host/tests/test_phase6g_unit.cpp`**

Add tests for:
- All IPC object names start with `L"Local\\QivPlayer_"`, contain 16-hex-digit canonical root hash, and differ across distinct `instances_root` directories or instance IDs.
- `WindowSingletonGuard::try_acquire_or_focus` succeeds on first call; publishing a real hidden message-only HWND lets a second call return `std::nullopt` with `*focused_existing == true` and delivers `ipc_bring_to_front_message()` to that HWND.
- **Stale/dead PID recovery *(Review Focus #1)***: Pre-populate the shared-memory slot with an invalid/dead HWND (`0x1234`) and stale PID (`0xFFFFFFFFu`) without holding the mutex; `try_acquire_or_focus` MUST acquire cleanly and overwrite the stale slot instead of failing.
- `IpcSignalListener` + `pulse_ipc_event` wakes `WaitForSingleObject` once and resets cleanly; pulsing a non-existent event returns `false` without error.
- `save_ui_preferences` + `load_ui_preferences` round-trips `dark_theme` atomically under `$env:TEMP` and defaults to `false` when missing/corrupt.

- [ ] **Step 2: Run test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests`
Expected: FAIL (missing `instance_ipc.hpp` / `ui_prefs.hpp`).

- [ ] **Step 3: Implement `instance_ipc.{hpp,cpp}` and `ui_prefs.{hpp,cpp}` and register in CMake**

In `try_acquire_or_focus`: acquire named mutex with `CreateMutexW`; if `GetLastError() == ERROR_ALREADY_EXISTS`, open the `Local\` file mapping, verify `magic == 0x51495648u`, `pid != 0`, `IsWindow(hwnd)`, and `GetWindowThreadProcessId(hwnd, &owner_pid) != 0 && owner_pid == pid`, then call `AllowSetForegroundWindow(pid)` + `PostMessageW(hwnd, ipc_bring_to_front_message(), 0, 0)`.

- [ ] **Step 4: Build and run tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][ipc]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_ipc.hpp host/app/instance_ipc.cpp host/app/ui_prefs.hpp host/app/ui_prefs.cpp host/app/CMakeLists.txt host/tests/test_phase6g_unit.cpp host/tests/CMakeLists.txt
git commit -m "feat(phase6g): add session-local Win32 IPC, singleton focus handoff, and shared ui_prefs"
```

---

### Task 3: CLI Launch-Mode Classifier, Per-Instance Shell Prefs & On-Demand Zero-Idle-CPU Utility Loop

**Files:**
- Create: `host/app/cli_mode.hpp`
- Create: `host/app/cli_mode.cpp`
- Modify: `host/app/instance_manager.hpp:25-62` (add `vsync`, `show_right_dock`, `always_on_top` fields)
- Modify: `host/app/instance_manager.cpp:395-530` (serialize/parse the 3 live-safe shell fields)
- Modify: `host/shell/win32_window.hpp` & `host/shell/win32_window.cpp` (handle `WM_QIV_BRING_TO_FRONT` -> restore if minimized + `SetForegroundWindow`, track `last_input_tick_ms()` + `min_track_width`/`min_track_height` via `WM_GETMINMAXINFO`)
- Modify: `host/app/main.cpp` (wire `--settings`, default launch -> Manager, `WindowSingletonGuard`, `MsgWaitForMultipleObjectsEx` on-demand utility loop)
- Modify: `host/app/CMakeLists.txt`
- Modify: `host/tests/test_phase6g_unit.cpp`

**Interfaces:**
- Consumes: `WindowSingletonGuard`, `IpcSignalListener`, `load_ui_preferences`, `save_ui_preferences` (Task 2).
- Produces (`namespace qiv::app`):
  - `enum class LaunchMode : uint8_t { Manager = 0, Settings, Emulator, CliUtility };`
  - `struct LaunchModeInputs { bool explicit_manager = false; bool explicit_settings = false; bool has_instance = false; bool has_android_dir = false; bool has_kernel = false; bool headless = false; bool benchmark = false; bool probe_interop = false; bool dump_metrics = false; bool cli_command = false; };`
  - `LaunchMode resolve_launch_mode(const LaunchModeInputs& in) noexcept;`
  - `Win32Window::wait_for_ui_event(HANDLE ipc_event, uint32_t timeout_ms) noexcept;` (wraps `MsgWaitForMultipleObjectsEx` on `QS_ALLINPUT` + optional IPC event handle).

- [ ] **Step 1: Write failing unit tests for `resolve_launch_mode` and per-instance shell prefs persistence**

In `host/tests/test_phase6g_unit.cpp`, add `TEST_CASE("Phase 6G CLI: default launch opens Manager while --instance and --settings route cleanly", "[phase6g][cli]")`:
- Default empty `LaunchModeInputs{}` -> `LaunchMode::Manager`.
- `explicit_manager = true` -> `LaunchMode::Manager`.
- `explicit_settings = true, has_instance = true` -> `LaunchMode::Settings`.
- `has_instance = true` -> `LaunchMode::Emulator`.
- `has_android_dir = true` or `has_kernel = true` or `benchmark = true` or `probe_interop = true` -> `LaunchMode::Emulator`.
- `cli_command = true` or `headless = true` -> `LaunchMode::CliUtility`.
- Round-trip `InstanceConfig::{vsync, show_right_dock, always_on_top}` through `InstanceManager::save_instance` / `load_instance` (defaults: `vsync=true`, `show_right_dock=true`, `always_on_top=false`).

- [ ] **Step 2: Run test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests`
Expected: FAIL (missing `cli_mode.hpp` / new `InstanceConfig` fields).

- [ ] **Step 3: Implement `cli_mode.{hpp,cpp}`, `InstanceConfig` shell fields, `Win32Window` min-size/bring-to-front/`wait_for_ui_event`, and `main.cpp` mode routing**

- Add `--settings` flag parsing in `main.cpp` (defaults `--instance` to `"default"` if omitted with `--settings`).
- Use `resolve_launch_mode(...)`:
  - `LaunchMode::Manager`: acquire `WindowSingletonGuard` (`ipc_manager_mutex_name`); if already open, exit `0` after focusing existing window; create `980x640` window (min `780x520`), call `publish_hwnd`, listen to `MgrRefresh` event, run on-demand loop (`16 ms` timeout within `350 ms` of input or while toast/GMS install active, else `5000 ms` wait in `wait_for_ui_event`).
  - `LaunchMode::Settings`: acquire per-instance `WindowSingletonGuard` (`ipc_settings_mutex_name`); if already open, exit `0` after focusing; create `960x680` resizable window (min `760x540`), call `publish_hwnd`, listen to `Reload` event, run on-demand loop (`16 ms` while interacting/toast active, else `INFINITE` wait in `wait_for_ui_event`).
  - `LaunchMode::Emulator`: unchanged VM startup path, plus `Reload` and `Restart` `IpcSignalListener` handles checked each frame.

- [ ] **Step 4: Build and run unit tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qivplayer qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][cli],[instances]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/cli_mode.hpp host/app/cli_mode.cpp host/app/instance_manager.hpp host/app/instance_manager.cpp host/shell/win32_window.hpp host/shell/win32_window.cpp host/app/main.cpp host/app/CMakeLists.txt host/tests/test_phase6g_unit.cpp
git commit -m "feat(phase6g): route default launch to Manager, add --settings mode and on-demand idle loop"
```

---

### Task 4: Standalone Full-Window Device Settings UI, Live IPC Sync & Removal of In-Viewport Modals

**Files:**
- Modify: `host/shell/imgui_overlay.hpp:84-110, 274-322, 364-374`
- Modify: `host/shell/imgui_overlay.cpp` (add `settings_mode` full-window renderer, remove `show_instances_modal` / `show_settings_modal` modal popups, emit `OpenManagerWindow` / `OpenSettingsWindow` actions)
- Modify: `host/app/main.cpp` (spawn/focus independent Manager & Settings processes; implement `Reload` / `Restart` / `Save & Start` handlers; remove dead modal handlers)
- Modify: `host/tests/test_fluent_shell.cpp` & `host/tests/test_phase6g_unit.cpp`

**Interfaces:**
- Consumes: `WindowSingletonGuard`, `IpcSignalListener`, `pulse_ipc_event`, `save_ui_preferences`, `load_ui_preferences` (Tasks 2–3).
- Produces:
  - `HudUiActionKind::{OpenManagerWindow, OpenSettingsWindow, SaveSettingsAndStart, ToggleTheme}`
  - `HudState::settings_mode` (`bool`, true in `--settings` window), `HudState::target_instance_running` (`bool`, drives **Save & Restart** vs **Save & Start** button label).
  - Helper `spawn_helper_window(const std::filesystem::path& instances_root, const std::filesystem::path& android_dir, std::wstring_view extra_args)` in `main.cpp`.

- [ ] **Step 1: Write failing tests for live-safe vs boot-only diff classification and standalone Settings action routing**

In `host/tests/test_phase6g_unit.cpp`, add `TEST_CASE("Phase 6G Settings IPC: live-safe vs boot-only diff detection and Settings window button state", "[phase6g][settings]")`:
- Add pure helper `struct SettingsDiff { bool live_changed = false; bool boot_only_changed = false; }; SettingsDiff classify_settings_diff(const InstanceConfig& before, const InstanceConfig& after) noexcept;` in `host/app/instance_ipc.{hpp,cpp}`.
- Assert changing `audio_muted`, `name`, `smart_memory_reclaim`, `vsync`, `show_right_dock`, or `always_on_top` sets `live_changed == true, boot_only_changed == false`.
- Assert changing `ram_mb`, `vcpu_count`, `storage_gb`, `width`, `height`, `dpi`, `refresh_hz`, `gpu_preset_id`, `model_preset_id`, or `net_mode` sets `boot_only_changed == true`.
- Assert concurrent save + restart when `is_instance_running == false` does NOT pulse `Restart` and leaves zero `.tmp` files behind *(Review Focus #5)*.

- [ ] **Step 2: Run test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests`
Expected: FAIL (`classify_settings_diff` undefined).

- [ ] **Step 3: Implement full-window Settings rendering, live `Reload`/`Restart`/`Save & Start` sync, and dead modal cleanup**

- In `host/shell/imgui_overlay.{hpp,cpp}`:
  - Remove `show_instances_modal` and `show_settings_modal` from `HudState` and delete the in-viewport modal popup wrappers.
  - Render `render_settings_view(HudState& state)` filling `ImGui::GetMainViewport()` cleanly when `state.settings_mode == true`, with bottom sticky bar showing **Save** + (**Save & Restart** if `target_instance_running` else **Save & Start**) + **Close**.
  - Clicking **Devices** in emulator top bar emits `HudUiActionKind::OpenManagerWindow`. Clicking **Settings** in emulator top bar or on a Manager card emits `HudUiActionKind::OpenSettingsWindow` with `target_instance_id`.
  - Include Light/Dark theme toggle + per-instance `VSync`, `Show Right Dock`, `Always on Top` in the Settings window Display/General section (keeping `Borderless Fullscreen (F11)` strictly in the emulator's `...` menu).
- In `host/app/main.cpp`:
  - `OpenManagerWindow`: spawns `qivplayer.exe --manager --instances-dir <root> [--android-dir <dir>]` (singleton guard focuses existing Manager and exits `0` if already open).
  - `OpenSettingsWindow`: spawns `qivplayer.exe --settings --instance <id> --instances-dir <root> [--android-dir <dir>]` (per-instance singleton guard focuses existing Settings window if already open).
  - In Settings mode on **Save**: atomically save `instance.json` (+ `ui_prefs.json` if theme changed), pulse `MgrRefresh`, and if running pulse `Reload`. On **Save & Restart**: save, pulse `MgrRefresh` + `Restart`, close Settings window cleanly. On **Save & Start**: save, pulse `MgrRefresh`, spawn emulator `--instance <id>`, close Settings window cleanly.
  - In Emulator mode: when `Reload` event fires, reload `instance.json` & `ui_prefs.json`, apply live fields (`audio_muted` -> audio sink mute, `name` -> Win32 title & Home tab title, `smart_memory_reclaim`, `vsync`, `show_right_dock`, `always_on_top`, `dark_theme`), and show toast (`"Settings updated"` or `"Settings saved — restart to apply hardware changes"`). When `Restart` event fires, set `restart_on_exit = true` and close the emulator window cleanly for `--wait-pid` relaunch.

- [ ] **Step 4: Build and run unit tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qivplayer qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g],[fluent]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_ipc.hpp host/app/instance_ipc.cpp host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/test_fluent_shell.cpp host/tests/test_phase6g_unit.cpp
git commit -m "feat(phase6g): render Device Settings in independent OS window with live Reload/Restart IPC"
```

---

### Task 5: Event-Driven Zero-Idle-CPU `AppTabBridge` (Parser, Sanitizer & Async Task Actions)

**Files:**
- Create: `host/app/app_tab_bridge.hpp`
- Create: `host/app/app_tab_bridge.cpp`
- Modify: `host/app/CMakeLists.txt`
- Modify: `host/tests/test_phase6g_unit.cpp`

**Interfaces:**
- Produces (`namespace qiv::app`):
  - `struct AppTabEntry { int32_t task_id = -1; std::string package_name; std::string title; bool active = false; };`
  - `bool is_valid_android_package_name(std::string_view pkg) noexcept;` (strict `^[A-Za-z0-9._]+$`, length `3..128`, no leading/trailing `.`, no `..`)
  - `bool is_excluded_system_tab_package(std::string_view pkg) noexcept;` (excludes `com.android.launcher3`, `com.android.systemui`, `*permissioncontroller`, `*packageinstaller`, `com.android.provision`, `android`)
  - `std::string friendly_app_tab_label(std::string_view pkg);` (curated map for `com.android.gallery3d -> "Gallery"`, `com.android.camera2 -> "Camera"`, `org.chromium.chrome -> "Chromium"`, `com.android.chrome -> "Chrome"`, `org.mozilla.firefox -> "Firefox"`, `com.android.contacts -> "Contacts"`, `com.android.documentsui -> "Files"`, `com.android.settings -> "Settings"`, `com.android.vending -> "Play Store"`, `com.google.android.youtube -> "YouTube"`, `com.whatsapp -> "WhatsApp"`, `com.facebook.katana -> "Facebook"`, etc., plus clean title-cased tail fallback)
  - `std::vector<AppTabEntry> parse_aosp16_recent_tasks(std::string_view dumpsys_recents_output, std::string_view resumed_pkg = {});`
  - `class AppTabBridge`:
    - `void start(uint16_t adb_port, std::filesystem::path adb_exe = {});`
    - `void stop() noexcept;` (terminates child `logcat` pipe cleanly via Job Object / handle close + thread join)
    - `void notify_user_interaction() noexcept;` (triggers 400 ms debounced fallback refresh only if event stream dropped)
    - `void request_activate_tab(int32_t task_id, std::string package_name);`
    - `void request_close_tab(int32_t task_id, std::string package_name);`
    - `std::vector<AppTabEntry> snapshot_tabs() const;`
    - `uint64_t revision() const noexcept;`

- [ ] **Step 1: Write failing unit tests for `AppTabBridge` parsing, filtering, sanitization, and label resolution**

In `host/tests/test_phase6g_unit.cpp`, add `TEST_CASE("Phase 6G AppTabs: AOSP 16 recents parser, package sanitizer, and friendly labels", "[phase6g][tabs]")`:
- Sanitizer rejects `""`, `"com.foo;rm -rf /"`, `"com.foo && id"`, `"com.foo$(id)"`, `"com.foo bar"`, `"../etc/passwd"`, `"com..foo"` *(Review Focus #3)* and accepts `"com.android.gallery3d"`, `"org.chromium.chrome"`, `"com.android.camera2"`.
- Exclusion filter drops `com.android.launcher3`, `com.android.systemui`, `com.android.permissioncontroller`, `com.android.packageinstaller`, `android`, and retains `com.android.gallery3d`, `com.android.camera2`, `org.chromium.chrome`, `com.android.settings`.
- Feed realistic AOSP 16 `dumpsys activity recents` multi-task text (with `Task{... #12 type=standard A=10099:com.android.gallery3d ...}`, `#13 com.android.camera2`, `#1 com.android.launcher3`, plus a malformed injected task line with `;touch /data/local/tmp/pwn`) into `parse_aosp16_recent_tasks(...)` and assert exact ordered `AppTabEntry` output with friendly titles (`"Gallery"`, `"Camera"`), active flag on top resumed task, and malformed line silently dropped.

- [ ] **Step 2: Run test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests`
Expected: FAIL (`app_tab_bridge.hpp` missing).

- [ ] **Step 3: Implement `host/app/app_tab_bridge.{hpp,cpp}`**

- Worker thread runs `adb connect 127.0.0.1:<port>` once after start, opens blocking `adb -s 127.0.0.1:<port> shell logcat -b events -T 1 -s wm_set_resumed_activity:I wm_task_removed:I wm_task_created:I wm_task_moved:I` via `CreateProcessW` with `CREATE_NO_WINDOW` and a `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` handle so zero orphan `adb.exe` processes can survive emulator exit.
- Action queue executes `activate_tab` (`cmd activity start-activity --task <id>` with `monkey -p <pkg> -c android.intent.category.LAUNCHER 1` fallback) and `close_tab` (`am stack remove <id>` / `cmd activity` + `am force-stop <pkg>`) strictly after re-validating `task_id > 0` and `is_valid_android_package_name(pkg)`.
- Dormant (`0.0%` CPU, zero error spam) when `adb.exe` is unavailable.

- [ ] **Step 4: Build and run tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][tabs]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/app_tab_bridge.hpp host/app/app_tab_bridge.cpp host/app/CMakeLists.txt host/tests/test_phase6g_unit.cpp
git commit -m "feat(phase6g): add zero-idle-CPU event-driven AppTabBridge with AOSP 16 task parser"
```

---

### Task 6: MuMu-Style Full-App Tab Strip in Emulator Top Bar & Responsive Overflow

**Files:**
- Modify: `host/shell/imgui_overlay.hpp` (add `HudAppTab`, `HudState::app_tabs`, `HudUiActionKind::{ActivateAppTab, CloseAppTab}`, `HudUiAction::target_task_id` / `target_package_name`, pure layout helper `compute_visible_app_tab_count`)
- Modify: `host/shell/imgui_overlay.cpp` (render MuMu-style full-app tab strip in `render_top_control_bar` with pinned Home/Instance tab, closable app tabs, and `[▾ N]` overflow popup)
- Modify: `host/app/main.cpp` (start `AppTabBridge` after guest `boot_completed`, feed `hud.app_tabs`, wire `ActivateAppTab` / `CloseAppTab` / Home tab click, call `notify_user_interaction` on input up)
- Modify: `host/tests/test_phase6g_unit.cpp` & `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: `AppTabBridge`, `AppTabEntry` (Task 5).
- Produces (`namespace qiv::shell`):
  - `struct AppTabBarLayout { size_t visible_count = 0u; size_t overflow_count = 0u; float tab_width = 0.0f; bool show_overflow_button = false; };`
  - `AppTabBarLayout compute_app_tab_bar_layout(float available_width_px, size_t total_app_tabs, float dpi_scale) noexcept;`

- [ ] **Step 1: Write failing unit tests for responsive top-bar tab overflow across Portrait (`540 px`) to `4K` (`3840 px`)**

In `host/tests/test_phase6g_unit.cpp`, add `TEST_CASE("Phase 6G TopBar: responsive MuMu full-app tab strip never clips right actions at 540px..4K", "[phase6g][topbar]")` *(Review Focus #4)*:
- At `available_width_px = 180.0f` (narrow `540 px` Portrait top bar after Home pill & right buttons) with `8` open apps: `visible_count >= 1 && visible_count <= 2`, `show_overflow_button == true`, `visible_count + overflow_count == 8u`, and total width `<= available_width_px`.
- At `available_width_px = 900.0f` (`1920x1080` Landscape) with `4` open apps: `visible_count == 4u`, `overflow_count == 0u`, `show_overflow_button == false`.
- At `available_width_px = 40.0f` (extreme narrow resize) with `5` open apps: `visible_count == 0u`, `show_overflow_button == true`, `overflow_count == 5u`.

- [ ] **Step 2: Run test to verify failure**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qiv_host_tests`
Expected: FAIL (`compute_app_tab_bar_layout` undefined).

- [ ] **Step 3: Implement `compute_app_tab_bar_layout`, MuMu-style full-app tab strip rendering, and `main.cpp` bridge wiring**

- Render pinned Home/Instance tab (`● <InstanceName>`) on the left — active when no app tab is active; clicking sends `HudNavAction::Home` (`KEY_HOMEPAGE`).
- Render up to `layout.visible_count` full-app tabs (`[ Title   × ]`), prioritizing keeping the currently active app tab visible even in narrow Portrait windows, with hover tooltip showing full app title + package name, active pill elevation + Fluent accent underline, and 1-click `×` close button.
- Render `[▾ +N]` overflow dropdown button whenever `layout.show_overflow_button` is true, listing hidden open apps with 1-click switch and `×` close.
- In `main.cpp`, sync `hud.app_tabs` whenever `app_tab_bridge.revision()` advances, forward `ActivateAppTab` / `CloseAppTab` to `app_tab_bridge`, and stop `app_tab_bridge` cleanly on VM teardown/restart.

- [ ] **Step 4: Build and run tests**

Run: `cmake --build build/clang-cl-relwithdebinfo --target qivplayer qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g],[fluent]"`
Expected: 100% PASS, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/test_phase6g_unit.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6g): add MuMu-style full-app tab strip with responsive Portrait/Landscape overflow"
```

---

### Task 7: Phase 6G Live Hardware & Multi-Window IPC Gates + Full CI Sign-Off

**Files:**
- Create: `host/tests/test_phase6g_hw.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `README.md` (document standalone Manager default launch, independent Settings window, MuMu-style Full-App Tabs, and focused 4-tier Adreno GPU catalog)

**Interfaces:**
- Consumes: `qivplayer.exe`, `AppTabBridge`, `WindowSingletonGuard`, `IpcSignalListener` (Tasks 1–6).

- [ ] **Step 1: Add automated Phase 6G integration & hardware tests in `host/tests/test_phase6g_hw.cpp`**

Add two CTest-registered test cases (gated by `[.][phase6g][multiwindow]` and `[.][phase6g][tabs][hw]` matching existing hardware gate tags):
1. **Multi-Window Singleton, Live IPC & Idle Resource Gate (`[phase6g][multiwindow]`):**
   - Spawns `qivplayer.exe --instances-dir <temp_root>` (no `--manager`/`--instance` flags -> verifies Manager opens without booting a VM), waits for `Local\QivPlayer_Manager_<hash>` mutex, samples 10 s idle CPU (`< 0.5%`) and `private_working_set_bytes` (`<= 80 MiB`).
   - Spawns a second `qivplayer.exe --manager --instances-dir <temp_root>` and asserts it exits `0` within `3 s` (singleton focus handoff).
   - Spawns `qivplayer.exe --settings --instance default --instances-dir <temp_root>`, waits for `Local\QivPlayer_Settings_<hash>_default`, samples 10 s idle CPU (`< 0.5%`) and Private WS (`<= 80 MiB`), verifies second launch exits `0`, and terminates cleanly via `WM_CLOSE`.
2. **Live MuMu Full-App Tabs & Idle CPU Gate (`[phase6g][tabs][hw]`):**
   - Boots staged AOSP 16 on an isolated temp userdata copy, starts `AppTabBridge` on `127.0.0.1:<adb_port>`, launches `com.android.gallery3d`, `com.android.camera2`, and `com.android.settings`, verifies all 3 appear as tabs (with `Launcher3QuickStep` & `SystemUI` excluded), calls `request_activate_tab` to switch back to `Gallery` and confirms resumed foreground package via `dumpsys activity`, calls `request_close_tab` on `Camera` and verifies removal, and samples 10 s idle CPU (`< 1.0%`), `0` HLT exits, `0` presentation CPU readbacks, `Enforcing`.

- [ ] **Step 2: Run Phase 6G live gates**

Run:
```powershell
cmake --build build/clang-cl-relwithdebinfo --target qivplayer qiv_host_tests
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][multiwindow]" -d yes
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][tabs][hw]" -d yes
```
Expected: Both gates PASS 100%, verifying `< 0.5%` utility idle CPU, `<= 80 MiB` Private WS, `< 1.0%` emulator idle CPU, and live tab switch/close.

- [ ] **Step 3: Run full CI check & verify protected user data**

Run:
```powershell
.\tools\ci-check.ps1
```
Expected: `CI_EXIT=0`, Linux CI `5/5`, `clang-cl` RelWithDebInfo + ASan `0` warnings, `clang-tidy` `0` warnings, `100%` CTests passed, and `%LOCALAPPDATA%\QivPlayer\instances\default` + `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` untouched.

- [ ] **Step 4: Commit**

```powershell
git add host/tests/test_phase6g_hw.cpp host/tests/CMakeLists.txt README.md
git commit -m "test(phase6g): add multi-window IPC and live MuMu full-app tabs hardware verification gates"
```
