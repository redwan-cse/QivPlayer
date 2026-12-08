# Phase 6C: Modern Windows 11 Fluent GUI Overhaul & Visual Keymap Editor Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Upgrade QivPlayer's Windows host shell to a crisp Windows 11 Fluent desktop experience (`SegoeIcons.ttf` iconography, 40 px top control bar, collapsible 44 px right quick-tool dock, live `320x180` thumbnail Device Manager with Batch Stop/Sort, end-to-end Display/Performance/Graphics Device Settings, and an interactive drag-and-drop Keymap Editor with hot-reloaded JSON profiles).

**Architecture:** Keep the zero-dependency C++23 + Win32 + D3D11 + Dear ImGui + WIC shell architecture and split new UI subsystems into focused modules (`fluent_icons.hpp`, `thumbnail_cache.{hpp,cpp}`, `keymap_editor.{hpp,cpp}`) rather than bloating `imgui_overlay.cpp`. Coordinate viewport insets (`top_bar_h`, `right_dock_w`) from a single math source of truth (`fluent_theme.hpp`) consumed uniformly by `D3D11Compositor`, `RawInputBridge`, `ImGuiOverlay`, and `KeymapEditor`, and use lightweight Win32 named stop events (`Local\QivPlayer_Stop_<id>`) for cross-process graceful instance shutdown with zero background ADB polling.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 `/W4 /WX`, CMake + Ninja), Win32 / WIC (`windowscodecs`), D3D11 / DXGI 1.3, Dear ImGui (vendored `qiv_imgui`), Catch2 v3 (`qiv_host_tests.exe`), Windows PowerShell 5.1 (`tools/build.ps1`, `tools/ci-check.ps1`).

**Spec:** [docs/design/2026-12-07-phase-6b-6c-6d-master-design.md](file:///j:/DevDrive/QivPlayer/docs/design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 2 — Phase 6C, Sections 6C.1–6C.4 and Section 5 Part 2 Done Gate).

## Global Constraints

- SPDX license header `// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on line 1 of every new `.hpp`/`.cpp` file; LF line endings on all guest/shell scripts.
- Zero warnings under `clang-cl` `/W4 /WX` (`clang-cl-relwithdebinfo` and `clang-cl-asan`), zero `clang-tidy` warnings, Linux CI 5/5 PASS.
- Pre-D3D11 shell private working set `< 20 MiB` (`qivplayer.exe --benchmark-frames 60 --uncapped`, `d3d11_imgui_ws_mb <= 110 MiB`, `interop_ok=true`).
- Idle Android host CPU `< 1.0%` and `0` presentation-path CPU readbacks (`angle->cpu_readback_count() + vk->cpu_readback_count() == 0`; thumbnail capture is strictly out-of-band shell snapshot and disabled in `--benchmark-frames` mode).
- Zero background `adb` foreground polling for keymap switching (user manually selects/saves/loads named profiles under `%LOCALAPPDATA%\QivPlayer\keymaps\<profile>.json`).
- Shared Folder UI is intentionally deferred to a future `qiv_fs` paravirtual filesystem phase (do not add an ADB push/pull Shared Folder button).
- Never push `main` to `origin/main` without explicit user approval.

## Review Focus

1. **Right-dock & letterbox viewport desync / click leak:** Expanding or collapsing the 44 px right quick-tool dock changes the guest viewport width (`client_w - right_dock_w`), which must update `D3D11Compositor::draw`, `RawInputBridge::set_viewport` (including Aim-Lock `ClipCursor`), and `KeymapEditor` inner letterbox projection identically so dock clicks never leak to Android and dragged controls align pixel-for-pixel. *(Pinned in Task 1 & Task 5 tests.)*
2. **Missing `SegoeIcons.ttf` & non-100% DPI scaling (`125%`–`200%`):** Systems without `SegoeIcons.ttf` must never display empty PUA tofu squares (`[]`), falling back to clean ASCII labels via `FluentFonts::has_segoe_icons`, and `dpi_scale` from `GetDpiForWindow(hwnd) / 96.0f` must clamp safely to `[1.0f, 2.5f]`. *(Pinned in Task 1 tests.)*
3. **Corrupt, truncated, or oversized `thumb.png` in Device Manager:** A half-written, non-PNG, or `>4 MiB` `thumb.png` must be rejected cleanly by `ThumbnailCache` without crashing or leaking D3D11 SRVs, falling back to the gradient placeholder; thumbnail writes must be atomic (`.tmp` + `MoveFileExW`). *(Pinned in Task 2 tests.)*
4. **Keymap path traversal, invalid VK bindings & Aim-Lock collision:** Profile names containing `..`, `/`, `\`, `:`, or control characters must be rejected by `sanitize_keymap_profile_name`; opening Keymap Editor while `AimLocked` must immediately call `force_release_and_unlock()`, and pressing `Esc` cancels key capture without forwarding `KEY_BACK` to Android. *(Pinned in Task 4 & Task 5 tests.)*
5. **Cross-process Batch Stop & Rotate on mixed/inactive instances:** Calling `signal_instance_stop` on a non-running or invalid instance ID must return `false` cleanly (no handle leaks/exceptions), and `rotate_instance_display` must reject invalid IDs, swap `width` ↔ `height` atomically in `instance.json`, and preserve all other identity fields. *(Pinned in Task 3 tests.)*

## File Structure

- **Create:**
  - `host/shell/fluent_icons.hpp` — UTF-8 Segoe Fluent Icons PUA constants (`0xE700..0xF8FF`) + `icon_or_fallback(bool has_icons, const char* glyph, const char* fallback)` helper.
  - `host/shell/thumbnail_cache.hpp` / `host/shell/thumbnail_cache.cpp` — WIC PNG decoder + bounded D3D11 `ID3D11ShaderResourceView` cache with `last_write_time` invalidation for Device Manager instance cards.
  - `host/shell/keymap_editor.hpp` / `host/shell/keymap_editor.cpp` — Letterbox-aware coordinate helpers + interactive Dear ImGui drag-and-drop Keymap Editor overlay (WASD D-Pad, Aim Crosshair, Slots 2..9 Tap Keys, profile picker/save).
- **Modify:**
  - `host/shell/CMakeLists.txt` — Add `thumbnail_cache.cpp` and `keymap_editor.cpp` to `qiv_shell` (link `qiv_input` for `KeymapProfile`).
  - `host/shell/fluent_theme.hpp` / `host/shell/fluent_theme.cpp` — `kDefaultTopBarHeight = 40u`, `kDefaultRightDockWidth = 44u`, `right_dock_w` support in `compute_guest_viewport` & `compute_fitted_window_client_size`, `compute_letterboxed_guest_rect`, `SegoeIcons.ttf` PUA merge + `seguisb.ttf` semibold font, elevated Fluent Light/Dark theme.
  - `host/shell/d3d11_compositor.hpp` / `host/shell/d3d11_compositor.cpp` — `dst_right_inset` parameter in `D3D11Compositor::draw`.
  - `host/shell/screenshot.hpp` / `host/shell/screenshot.cpp` — `save_rgba_thumbnail_png` and `capture_texture_to_thumbnail_png` (`<= 320x180` WIC Fant downscale + atomic `.tmp` rename).
  - `host/app/instance_manager.hpp` / `host/app/instance_manager.cpp` — `thumbnail_path`, RAII `InstanceStopSignal`, `create_stop_signal`, `signal_instance_stop`, `rotate_instance_display`.
  - `host/input/keymap_profile.hpp` / `host/input/keymap_profile.cpp` — `serialize_keymap_json`, `save_keymap_file`, `sanitize_keymap_profile_name`, `default_keymaps_dir`, `list_keymap_profiles`, `format_vk_label`.
  - `host/input/raw_input_bridge.hpp` / `host/input/raw_input_bridge.cpp` — `right_inset` in `set_viewport` + `ClipCursor`, plus `set_profile(KeymapProfile)` / `profile()` hot-reload.
  - `host/shell/imgui_overlay.hpp` / `host/shell/imgui_overlay.cpp` — 40 px Fluent top control bar, collapsible 44 px right quick-tool dock, live thumbnail Device Manager cards + Sort + Batch Stop, full Display/Performance/Graphics Device Settings, integrated `KeymapEditor` overlay.
  - `host/app/main.cpp` — Wire DPI font scale, right-dock viewport inset, `InstanceStopSignal` poll + `StopInstance`, `RotateDevice`, periodic/exit `320x180` thumbnail capture, `KeymapEditor` hot-reload, and full `SaveSettings` (`refresh_hz`, `gfx_backend`, `profile`).
  - `host/tests/test_fluent_shell.cpp`, `host/tests/test_instance_manager.cpp`, `host/tests/test_input_mapper.cpp` — Unit tests covering all 7 tasks and all 5 Review Focus items.

---

### Task 1: Native Windows 11 Fluent Iconography, DPI Fonts & Right-Dock Viewport Math

**Files:**
- Create: `host/shell/fluent_icons.hpp`
- Modify: `host/shell/fluent_theme.hpp:1-54`
- Modify: `host/shell/fluent_theme.cpp:1-182`
- Modify: `host/shell/d3d11_compositor.hpp:30-40`
- Modify: `host/shell/d3d11_compositor.cpp:172-258`
- Modify: `host/input/raw_input_bridge.hpp:62-100`
- Modify: `host/input/raw_input_bridge.cpp:61-93`
- Test: `host/tests/test_fluent_shell.cpp:35-97`

**Interfaces:**
- Consumes: `ImGui` (`qiv_imgui`), Win32 `GetDpiForWindow`.
- Produces:
  - `qiv::shell::kDefaultTopBarHeight = 40u`, `qiv::shell::kDefaultRightDockWidth = 44u`
  - `qiv::shell::compute_guest_viewport(uint32_t client_w, uint32_t client_h, uint32_t top_bar_h = kDefaultTopBarHeight, uint32_t right_dock_w = 0u) noexcept -> GuestViewportRect`
  - `qiv::shell::compute_letterboxed_guest_rect(const GuestViewportRect& vp, uint32_t guest_w, uint32_t guest_h) noexcept -> GuestViewportRect`
  - `qiv::shell::compute_fitted_window_client_size(uint32_t guest_w, uint32_t guest_h, uint32_t top_bar_h, uint32_t work_w, uint32_t work_h, uint32_t right_dock_w = 0u) noexcept -> std::pair<uint32_t, uint32_t>`
  - `qiv::shell::FluentFonts { ImFont* body; ImFont* semibold; ImFont* title; bool has_segoe_icons; }`
  - `qiv::shell::icon_or_fallback(bool has_icons, const char* glyph, const char* fallback) noexcept -> const char*`
  - `D3D11Compositor::draw(..., uint32_t dst_y_offset = 0u, uint32_t dst_right_inset = 0u) noexcept`
  - `RawInputBridge::set_viewport(uint32_t win_w, uint32_t win_h, uint32_t guest_w, uint32_t guest_h, uint32_t y_offset = 0u, uint32_t right_inset = 0u) noexcept`

- [ ] **Step 1: Write failing unit tests in `host/tests/test_fluent_shell.cpp`**

Add assertions to the `[shell][fluent]` test case (and a new `TEST_CASE` for `fluent_icons.hpp` fallback + letterboxed guest rect):
```cpp
REQUIRE(qiv::shell::kDefaultTopBarHeight == 40u);
REQUIRE(qiv::shell::kDefaultRightDockWidth == 44u);

const auto vp_dock = qiv::shell::compute_guest_viewport(1324u, 760u, 40u, 44u);
REQUIRE(vp_dock.x == 0u);
REQUIRE(vp_dock.y == 40u);
REQUIRE(vp_dock.width == 1280u);
REQUIRE(vp_dock.height == 720u);
// Clicks inside the 44px right dock MUST return nullopt (Review Focus #1).
REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(1281, 400, vp_dock).has_value());
REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(1323, 400, vp_dock).has_value());
// Undersized width <= right_dock_w MUST NOT underflow.
REQUIRE(qiv::shell::compute_guest_viewport(40u, 760u, 40u, 44u).width == 0u);

// Letterbox rect: 1080x1920 portrait inside 1280x720 viewport -> centered pillarbox (405x720).
const auto lb = qiv::shell::compute_letterboxed_guest_rect(vp_dock, 1080u, 1920u);
REQUIRE(lb.y == 40u);
REQUIRE(lb.height == 720u);
REQUIRE(lb.width == 405u);
REQUIRE(lb.x == 437u);

// Review Focus #2: icon fallback returns ASCII when SegoeIcons.ttf is unavailable.
REQUIRE(std::string_view(qiv::shell::icon_or_fallback(false, qiv::shell::icons::kBack, "Back")) == "Back");
REQUIRE(std::string_view(qiv::shell::icon_or_fallback(true, qiv::shell::icons::kBack, "Back")) == qiv::shell::icons::kBack);
```

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL to compile (`fluent_icons.hpp` missing, `kDefaultRightDockWidth` / `compute_letterboxed_guest_rect` undefined).

- [ ] **Step 3: Implement `fluent_icons.hpp`, upgraded `fluent_theme.{hpp,cpp}`, `D3D11Compositor`, and `RawInputBridge` right-inset**

- Create `host/shell/fluent_icons.hpp` with UTF-8 encoded Segoe Fluent Icons constants (`kBack` `U+E72B`, `kHome` `U+E80F`, `kApps` `U+E74C`, `kAim` `U+E81D`, `kVolUp` `U+E995`, `kVolDown` `U+E993`, `kRotate` `U+E7AD`, `kCamera` `U+E722`, `kInstall` `U+E896`, `kKeyboard` `U+E765`, `kDevices` `U+E8EA`, `kSettings` `U+E713`, `kMore` `U+E712`, `kPlay` `U+E768`, `kStop` `U+E71A`, `kAdd` `U+E710`, `kRefresh` `U+E72C`, `kChevronRight` `U+E76C`, `kChevronLeft` `U+E76B`, `kStore` `U+E719`, `kTheme` `U+E793`, `kPower` `U+E7E8`, `kTrash` `U+E74D`, `kCopy` `U+E8C8`, `kEdit` `U+E70F`, `kCheck` `U+E73E`) and `constexpr const char* icon_or_fallback(...) noexcept`.
- In `fluent_theme.{hpp,cpp}`:
  - Update `kDefaultTopBarHeight = 40u`, add `kDefaultRightDockWidth = 44u`.
  - Add `right_dock_w` to `compute_guest_viewport` (guards `client_w <= right_dock_w || client_h <= top_bar_h`) and `compute_fitted_window_client_size` (accounts for `right_dock_w` inside 88% of `work_w`).
  - Implement `compute_letterboxed_guest_rect(vp, guest_w, guest_h)` matching `D3D11Compositor`'s exact aspect-fit math.
  - Update `load_fluent_fonts(float dpi_scale)` to load `segoeui.ttf` (15 px * scale) as `body`, `seguisb.ttf` (15 px * scale) as `semibold`, `seguisb.ttf` (22 px * scale) as `title`, and when `C:\Windows\Fonts\SegoeIcons.ttf` exists, merge PUA range `{0xE700, 0xF8FF, 0}` (`MergeMode = true`, `PixelSnapH = true`, `GlyphOffset = ImVec2(0.0f, 1.0f)`) into `body` and `semibold` (using static `ImWchar` range storage so Dear ImGui's font atlas build reads valid memory!) and set `out.has_segoe_icons = true`.
  - Refine `apply_fluent_theme(bool dark_mode)` for Windows 11 Fluent Light/Dark card surfaces, hairline borders, and `#2563EB` accents.
- In `D3D11Compositor::draw`, accept `uint32_t dst_right_inset = 0u`, guard `dst_width <= dst_right_inset`, set `view_w = dst_width - dst_right_inset`, and restore full viewport when `dst_y_offset > 0u || dst_right_inset > 0u`.
- In `RawInputBridge`, store `viewport_right_inset_` in `set_viewport` and subtract it from `rc.right` inside `sync_cursor_capture()`.

- [ ] **Step 4: Build and run `[shell][fluent]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][fluent]"`
Expected: PASS (0 warnings).

- [ ] **Step 5: Commit**

```powershell
git add host/shell/fluent_icons.hpp host/shell/fluent_theme.hpp host/shell/fluent_theme.cpp host/shell/d3d11_compositor.hpp host/shell/d3d11_compositor.cpp host/input/raw_input_bridge.hpp host/input/raw_input_bridge.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6c): add SegoeIcons Fluent typography, 40px/44px dock viewport math, and compositor right inset"
```

---

### Task 2: Live `320x180` Thumbnail Capture & D3D11 `ThumbnailCache`

**Files:**
- Create: `host/shell/thumbnail_cache.hpp`
- Create: `host/shell/thumbnail_cache.cpp`
- Modify: `host/shell/screenshot.hpp:15-38`
- Modify: `host/shell/screenshot.cpp:33-183`
- Modify: `host/app/instance_manager.hpp:114-120`
- Modify: `host/app/instance_manager.cpp` (add `thumbnail_path`)
- Modify: `host/shell/CMakeLists.txt:1-31`
- Test: `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: WIC (`IWICImagingFactory`, `IWICBitmapScaler`, `IWICBitmapDecoder`), D3D11 (`ID3D11Device`, `ID3D11ShaderResourceView`).
- Produces:
  - `InstanceManager::thumbnail_path(std::string_view id) const -> std::filesystem::path` (`<instance_dir>/thumb.png`)
  - `qiv::shell::save_rgba_thumbnail_png(const std::filesystem::path& output_path, uint32_t src_w, uint32_t src_h, std::span<const uint8_t> rgba_pixels, uint32_t max_w = 320u, uint32_t max_h = 180u) -> std::expected<std::filesystem::path, std::string>`
  - `qiv::shell::capture_texture_to_thumbnail_png(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture, IDXGIKeyedMutex* keyed_mutex, const std::filesystem::path& output_path, uint32_t max_w = 320u, uint32_t max_h = 180u) -> std::expected<std::filesystem::path, std::string>`
  - `class qiv::shell::ThumbnailCache` with `struct Entry { ID3D11ShaderResourceView* srv; uint32_t width; uint32_t height; }`, `get_or_load(ID3D11Device* device, std::string_view instance_id, const std::filesystem::path& png_path) -> std::optional<Entry>`, `evict(std::string_view instance_id) noexcept`, `clear() noexcept`, `size() const noexcept -> size_t`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_fluent_shell.cpp`**

Add `TEST_CASE("WIC thumbnail encoder downscales to <=320x180 atomically and ThumbnailCache loads/reloads/rejects corrupt PNGs", "[shell][fluent][thumb]")`:
- Encode a `640x360` RGBA buffer via `save_rgba_thumbnail_png(thumb_path, 640u, 360u, rgba)` -> verify `thumb_path` exists and no `.tmp` file remains.
- Create a headless D3D11 device (`D3D_DRIVER_TYPE_WARP` or hardware), call `ThumbnailCache::get_or_load(dev, "inst0", thumb_path)` -> verify returned `Entry` has `srv != nullptr`, `width == 320u`, `height == 180u`.
- Overwrite with a `180x360` portrait RGBA buffer -> verify `width == 90u`, `height == 180u` and `ThumbnailCache` reloads cleanly when file mtime/size changes.
- **Review Focus #3:** Write garbage bytes `"NOT_A_PNG"` to `bad.png` and an oversized `>4 MiB` file to `huge.png` -> `get_or_load` returns `std::nullopt` without throwing or leaking SRVs; `clear()` drops `size()` to `0`.

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL (`thumbnail_cache.hpp` / `save_rgba_thumbnail_png` missing).

- [ ] **Step 3: Implement `thumbnail_path`, WIC Fant scaler + atomic save, and `ThumbnailCache`**

- Add `InstanceManager::thumbnail_path(id)` returning `instance_dir(id) / "thumb.png"`.
- In `screenshot.cpp`, implement `save_rgba_thumbnail_png`: compute aspect-preserving `(dst_w, dst_h)` within `(max_w, max_h)`, swizzle RGBA→BGRA into `IWICBitmap`, scale with `IWICBitmapScaler` (`WICBitmapInterpolationModeFant`), write to `<output_path>.tmp`, commit, and atomically move via `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` (cleaning `.tmp` on failure). Implement `capture_texture_to_thumbnail_png` reusing staging readback + `save_rgba_thumbnail_png`.
- In `thumbnail_cache.{hpp,cpp}`, cap cache at 64 entries and max file size at `4 MiB` (`kMaxThumbnailFileBytes = 4u * 1024u * 1024u`) and decoded dimensions at `<= 1024x1024`. Decode PNG via `IWICBitmapDecoder` -> `IWICFormatConverter` (`GUID_WICPixelFormat32bppRGBA`), upload to immutable `ID3D11Texture2D` (`DXGI_FORMAT_R8G8B8A8_UNORM`) + `ID3D11ShaderResourceView`, cache keyed by `instance_id` with `(last_write_time, file_size)` change check.
- Register `thumbnail_cache.cpp` in `host/shell/CMakeLists.txt`.

- [ ] **Step 4: Build and run thumbnail tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][fluent][thumb]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/thumbnail_cache.hpp host/shell/thumbnail_cache.cpp host/shell/screenshot.hpp host/shell/screenshot.cpp host/shell/CMakeLists.txt host/app/instance_manager.hpp host/app/instance_manager.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6c): add atomic 320x180 WIC thumbnail capture and D3D11 ThumbnailCache"
```

---

### Task 3: Cross-Process Graceful Stop Signal & Instance Display Rotation

**Files:**
- Modify: `host/app/instance_manager.hpp:88-159`
- Modify: `host/app/instance_manager.cpp`
- Test: `host/tests/test_instance_manager.cpp`

**Interfaces:**
- Consumes: Win32 named event (`CreateEventW`, `OpenEventW`, `SetEvent`, `WaitForSingleObject`), `InstanceManager::load_instance` / `save_instance`, `is_valid_instance_id`.
- Produces:
  - `class qiv::app::InstanceStopSignal` (RAII move-only handle wrapper; `valid() const noexcept`, `is_signaled() const noexcept`, `release() noexcept`)
  - `InstanceManager::stop_event_name(std::string_view id) -> std::wstring` (`L"Local\\QivPlayer_Stop_<id>"`)
  - `InstanceManager::create_stop_signal(std::string_view id) const -> std::expected<InstanceStopSignal, std::string>`
  - `InstanceManager::signal_instance_stop(std::string_view id) const noexcept -> bool`
  - `InstanceManager::rotate_instance_display(std::string_view id) -> std::expected<InstanceConfig, std::string>`

- [ ] **Step 1: Write failing unit tests in `host/tests/test_instance_manager.cpp`**

Add `TEST_CASE("InstanceManager stop signal triggers cross-process shutdown cleanly and rotate swaps width/height", "[app][instances]")`:
- Create a valid instance via `InstanceManager::create_instance("RotTest", template_ud, AndroidProfile::Desktop)` (`1920x1080`).
- **Review Focus #5:** `mgr.signal_instance_stop("nonexistent_id")` and `mgr.signal_instance_stop("../bad")` both return `false`.
- Acquire `auto sig = mgr.create_stop_signal(cfg.id); REQUIRE(sig.has_value()); REQUIRE_FALSE(sig->is_signaled());`.
- Call `REQUIRE(mgr.signal_instance_stop(cfg.id));` -> verify `REQUIRE(sig->is_signaled());`.
- Release `sig`, verify subsequent `mgr.signal_instance_stop(cfg.id)` returns `false`.
- Call `auto rot1 = mgr.rotate_instance_display(cfg.id);` -> verify `rot1->width == 1080u && rot1->height == 1920u`, persisted on disk via `load_instance(cfg.id)`, and `imei` / `wifi_ssid` / `adb_port` are unchanged; call a second time -> back to `1920x1080`.
- Verify `mgr.rotate_instance_display("missing_id")` returns `std::unexpected`.

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL (`create_stop_signal` / `rotate_instance_display` undefined).

- [ ] **Step 3: Implement `InstanceStopSignal`, `signal_instance_stop`, and `rotate_instance_display`**

- Validate `is_valid_instance_id(id)` in all three methods.
- `stop_event_name(id)` builds `L"Local\\QivPlayer_Stop_" + std::wstring(id.begin(), id.end())`.
- `create_stop_signal(id)` calls `CreateEventW(nullptr, TRUE, FALSE, name.c_str())` and resets it (`ResetEvent`) so stale signals never pre-trigger a freshly launched instance.
- `is_signaled()` returns `valid() && WaitForSingleObject(handle_, 0u) == WAIT_OBJECT_0`.
- `signal_instance_stop(id)` calls `OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str())`; if non-null, calls `SetEvent`, `CloseHandle`, returns `true`; otherwise returns `false`.
- `rotate_instance_display(id)` loads `InstanceConfig`, swaps `cfg.width` and `cfg.height`, calls `save_instance(cfg)`, and returns `cfg`.

- [ ] **Step 4: Build and run `[app][instances]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[app][instances]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/tests/test_instance_manager.cpp
git commit -m "feat(phase6c): add cross-process InstanceStopSignal and InstanceManager::rotate_instance_display"
```

---

### Task 4: Keymap JSON Serialization, Sanitized Profile Store & `RawInputBridge::set_profile` Hot-Reload

**Files:**
- Modify: `host/input/keymap_profile.hpp:1-39`
- Modify: `host/input/keymap_profile.cpp:197-341`
- Modify: `host/input/raw_input_bridge.hpp:72-85`
- Modify: `host/input/raw_input_bridge.cpp:95-128`
- Test: `host/tests/test_input_mapper.cpp`

**Interfaces:**
- Consumes: `KeymapProfile`, `parse_keymap_json`, `InputMapper::set_profile`.
- Produces:
  - `qiv::input::serialize_keymap_json(const KeymapProfile& profile) -> std::string`
  - `qiv::input::save_keymap_file(const std::filesystem::path& path, const KeymapProfile& profile) -> std::expected<void, std::string>`
  - `qiv::input::sanitize_keymap_profile_name(std::string_view raw) noexcept -> std::optional<std::string>`
  - `qiv::input::default_keymaps_dir() -> std::filesystem::path` (`%LOCALAPPDATA%\QivPlayer\keymaps`)
  - `qiv::input::list_keymap_profiles(const std::filesystem::path& dir) -> std::vector<std::string>` (sorted basenames without `.json`)
  - `qiv::input::format_vk_label(uint32_t win_vk) -> std::string`
  - `RawInputBridge::set_profile(KeymapProfile profile) noexcept` and `RawInputBridge::profile() const noexcept -> const KeymapProfile&`

- [ ] **Step 1: Write failing unit tests in `host/tests/test_input_mapper.cpp`**

Add `TEST_CASE("KeymapProfile JSON serialization round-trips cleanly and sanitizes profile names", "[input][keymap]")`:
- Mutate a `KeymapProfile` (custom `toggle_aim_vk = 0x72`, `wasd_center_x = 0.22f`, `wasd_radius = 0.13f`, `aim_sensitivity = 0.0025f`, 4 non-zero tap slots including Slot 9), call `save_keymap_file` + `load_keymap_file` -> verify every field matches within `1e-4f` and unbound slots remain `win_vk == 0u`.
- **Review Focus #4:** Verify `sanitize_keymap_profile_name` rejects `""`, `"..\\"`, `"../evil"`, `"foo/bar"`, `"a:b"`, `"CON\n"`, strings `>40` chars, while accepting `"PUBG_Mobile-1"` and `"Genshin Impact"`.
- Verify `list_keymap_profiles(tmp_dir)` returns sorted profile names ignoring non-`.json` files and unsafe names.
- Verify `format_vk_label` returns `"Space"`, `"F1"`, `"R"`, `"1"`, `"Shift"`, `"Ctrl"`, `"Tab"` cleanly.

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL (`serialize_keymap_json` / `sanitize_keymap_profile_name` undefined).

- [ ] **Step 3: Implement Keymap serialization, store helpers, and `RawInputBridge::set_profile`**

- `serialize_keymap_json` formats clean indented JSON using `std::snprintf` with `"%.4f"` (clamping coordinates to `[0.0f, 1.0f]`, `wasd_radius` to `[0.01f, 0.45f]`, `aim_sensitivity` to `[0.0001f, 0.1f]`, `aim_margin` to `[0.01f, 0.45f]`) and emits only slots with `win_vk >= 1 && win_vk <= 255` as `{"slot": N, "vk": V, "x": X, "y": Y}`.
- `save_keymap_file` creates parent directories, writes `<path>.tmp`, flushes, and atomically replaces `<path>` via `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`.
- `sanitize_keymap_profile_name` trims outer spaces, rejects empty/`>40` chars/`"."`/`".."` or any character outside `[A-Za-z0-9 _-]`.
- `RawInputBridge::set_profile(KeymapProfile profile)` calls `mapper_.set_profile(std::move(profile), now_us())` (which safely releases held slots if needed) and syncs cursor capture.

- [ ] **Step 4: Build and run `[input]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[input]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/input/keymap_profile.hpp host/input/keymap_profile.cpp host/input/raw_input_bridge.hpp host/input/raw_input_bridge.cpp host/tests/test_input_mapper.cpp
git commit -m "feat(phase6c): add keymap JSON serialization, sanitized profile store, and RawInputBridge hot-reload"
```

---

### Task 5: Visual Drag-and-Drop Keymap Editor Overlay (`KeymapEditor`)

**Files:**
- Create: `host/shell/keymap_editor.hpp`
- Create: `host/shell/keymap_editor.cpp`
- Modify: `host/shell/CMakeLists.txt:1-31` (add `keymap_editor.cpp`, link `qiv_input`)
- Test: `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: `qiv::shell::GuestViewportRect`, `qiv::shell::compute_letterboxed_guest_rect`, `qiv::shell::FluentFonts`, `qiv::input::KeymapProfile`, `qiv::input::format_vk_label`, `qiv::input::sanitize_keymap_profile_name`.
- Produces:
  - `qiv::shell::guest_norm_to_screen_pos(const GuestViewportRect& letterbox_rect, float nx, float ny) noexcept -> std::pair<float, float>`
  - `qiv::shell::screen_pos_to_guest_norm(const GuestViewportRect& letterbox_rect, float sx, float sy) noexcept -> std::pair<float, float>` (clamped `[0.0f, 1.0f]`)
  - `struct qiv::shell::KeymapEditorResult { bool apply_live; bool request_save; bool request_load; bool request_close; std::string profile_name; qiv::input::KeymapProfile profile; }`
  - `class qiv::shell::KeymapEditor`:
    - `void open(const qiv::input::KeymapProfile& active_profile, std::string_view active_profile_name, std::vector<std::string> available_profiles)`
    - `void set_available_profiles(std::vector<std::string> profiles)`
    - `void close() noexcept`
    - `[[nodiscard]] bool is_open() const noexcept`
    - `[[nodiscard]] bool capturing_key() const noexcept`
    - `[[nodiscard]] bool on_key_capture(uint32_t win_vk) noexcept` (returns `true` if consumed; `VK_ESCAPE` cancels capture without touching Android!)
    - `[[nodiscard]] KeymapEditorResult render(const GuestViewportRect& guest_vp, uint32_t guest_w, uint32_t guest_h, const FluentFonts& fonts, bool dark_theme)`

- [ ] **Step 1: Write failing unit tests in `host/tests/test_fluent_shell.cpp`**

Add `TEST_CASE("KeymapEditor letterbox coordinate projection and key capture cancellation behave deterministically", "[shell][fluent][keymap_editor]")`:
- Verify `guest_norm_to_screen_pos` and `screen_pos_to_guest_norm` round-trip `(0.18f, 0.76f)` and `(0.92f, 0.72f)` accurately for both landscape (`1920x1080` in `1280x720` shifted by `y=40`) and portrait (`1080x1920` pillarboxed inside `1280x720` with `right_dock_w=44`), and clamp out-of-bounds drags strictly to `[0.0f, 1.0f]`.
- **Review Focus #4:** Open `KeymapEditor`, simulate capture state on a slot, send `VK_ESCAPE` (`0x1Bu`) to `on_key_capture` -> verify it returns `true` (consumed), exits capture mode, and leaves the slot's previous `win_vk` intact; send `0x46u` (`'F'`) -> binds slot to `0x46u` and sets `dirty`.

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL (`keymap_editor.hpp` missing).

- [ ] **Step 3: Implement `keymap_editor.{hpp,cpp}` and update `host/shell/CMakeLists.txt`**

- Render a full-viewport semi-transparent ImGui overlay pinned strictly to `guest_vp` (`ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings`).
- Compute `lb = compute_letterboxed_guest_rect(guest_vp, guest_w, guest_h)` so every control sits directly over the rendered Android game buttons regardless of window aspect ratio or right-dock width.
- Draw top floating palette bar inside the overlay: Profile selector combo, Profile Name input + `Save`, `Reset FPS`, `+ Add Key` (allocates first unbound slot in `slot_bindings[0..7]` at `(0.50f, 0.50f)` with default key `'F'`/`'G'`/`'Q'`/`'V'`/`'3'`/`'4'`), `Sensitivity` slider (`0.0005..0.0050`), `Opacity` slider (`0.25..0.85`), and `Done` primary button.
- Render interactive `ImDrawList` + `ImGui::InvisibleButton` drag handles:
  1. **WASD D-Pad:** Dashed outer circle of radius `wasd_radius * min(lb.width, lb.height)` with `W/A/S/D` labels, center drag handle moving `(wasd_center_x, wasd_center_y)`, and right-edge resize dot adjusting `wasd_radius` in `[0.04f, 0.35f]`.
  2. **Aim Crosshair:** Reticle at `(aim_anchor_x, aim_anchor_y)` with drag handle + clickable hotkey pill (`format_vk_label(toggle_aim_vk)`) that enters capture mode.
  3. **Tap Keys (Slots 2..9):** Crisp circular badges showing `format_vk_label(slot.win_vk)`; dragging repositions `(x, y)` in `[0.0f, 1.0f]`; clicking enters `"Press key..."` capture mode (`VK_ESCAPE` cancels, `VK_DELETE`/`VK_BACK` unbinds slot); tiny hover `x` corner dot clears slot (`win_vk = 0`).
- Live drag/rebind sets `result.apply_live = true` on mouse release / rebind so `RawInputBridge::set_profile` stays synced without lag.

- [ ] **Step 4: Build and run `[shell][fluent]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][fluent]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/keymap_editor.hpp host/shell/keymap_editor.cpp host/shell/CMakeLists.txt host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6c): add letterbox-aware visual drag-and-drop KeymapEditor overlay"
```

---

### Task 6: Sleek 40 px Top Bar, Collapsible 44 px Right Quick-Tool Dock, Live Thumbnail Device Manager & Full Device Settings

**Files:**
- Modify: `host/shell/imgui_overlay.hpp:59-247`
- Modify: `host/shell/imgui_overlay.cpp:1-1417`
- Test: `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: `fluent_icons.hpp`, `fluent_theme.hpp`, `thumbnail_cache.hpp`, `keymap_editor.hpp`.
- Produces:
  - New `HudUiActionKind` values: `RotateDevice`, `StopInstance`, `SaveKeymapProfile`, `LoadKeymapProfile`, `ApplyKeymapLive`; extend `HudUiAction` with `std::string keymap_profile_name;` and `qiv::input::KeymapProfile keymap_profile{};`.
  - Extended `HudInstanceCard` (`uint32_t refresh_hz`, `std::string gfx_backend`, `std::string profile_name`, `std::filesystem::path thumbnail_path`) and `HudSettingsDraft` (`uint32_t refresh_hz`, `std::string gfx_backend`, `std::string profile_name`).
  - Extended `HudState` (`bool right_dock_collapsed = false`, `uint32_t right_dock_width = kDefaultRightDockWidth`, `bool show_keymap_editor = false`, `std::string active_keymap_name`, `std::vector<std::string> keymap_profiles`, `qiv::input::KeymapProfile active_keymap`, `bool request_open_keymap_editor = false`).
  - `ImGuiOverlay::effective_right_dock_width(const HudState& state) const noexcept -> uint32_t` (`0u` when `manager_mode`, `!toolbar_visible`, or `right_dock_collapsed`; else `state.right_dock_width`).
  - `ImGuiOverlay::open_keymap_editor(...)` / `is_keymap_editor_open() const noexcept` / `on_keymap_key_capture(uint32_t win_vk) noexcept` / `invalidate_thumbnail(std::string_view id) noexcept`.
  - Pure helper `qiv::shell::sort_instance_cards(std::vector<HudInstanceCard>& cards, int sort_mode) noexcept` (`0 = Index`, `1 = Name`, `2 = Running first`) for deterministic unit testing.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_fluent_shell.cpp`**

Add `TEST_CASE("Device Manager card sorting orders by Index, Name, and Running state cleanly", "[shell][fluent][manager]")`:
- Build 3 `HudInstanceCard` entries (`#2 "Beta" running=false`, `#0 "Gamma" running=true`, `#1 "alpha" running=false`).
- Verify `sort_instance_cards(cards, 0)` -> `#0, #1, #2`; `sort_instance_cards(cards, 1)` -> `"alpha", "Beta", "Gamma"` (case-insensitive); `sort_instance_cards(cards, 2)` -> running `#0` first then index order.

- [ ] **Step 2: Run test build to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo`
Expected: FAIL (`sort_instance_cards` undefined).

- [ ] **Step 3: Upgrade `ImGuiOverlay` (`imgui_overlay.{hpp,cpp}`)**

- Pass `GetDpiForWindow(hwnd) / 96.0f` into `load_fluent_fonts(dpi_scale)` during `ImGuiOverlay::init` and store `ID3D11Device* device_` for `ThumbnailCache` (cleared cleanly in `shutdown()` BEFORE `ImGui_ImplDX11_Shutdown()`).
- **40 px Top Control Bar (`render_top_control_bar`):**
  - Left: Instance avatar/pill with green/amber active status dot + semibold instance display name + subtle status chip (`Wi-Fi` / `Ethernet` + live FPS when running).
  - Right: Ghost-styled `SegoeIcons` icon buttons with crisp tooltips — **Google Play** status pill, **Rotate** (`HudUiActionKind::RotateDevice`), **Screenshot** (`F12`), **APK Install**, **Keymap Editor** (accent-highlighted when active), **Instances**, **Settings**, **More (`...`)** dropdown (**Disk Cleanup**, **Right Quick Dock** toggle, **Telemetry HUD `F2`**, **Dark Theme**, **Wake / Power**, **Restart Device**).
- **Collapsible 44 px Right Quick-Tool Dock (`render_right_quick_dock`):**
  - When `!state.right_dock_collapsed`: docked 44 px vertical strip along the right edge beneath the 40 px top bar containing stacked icon buttons with tooltips: **Back**, **Home**, **Apps/Recents**, **Aim Lock (`F1`)** (accent highlight when locked), **Vol+**, **Vol-**, **Screenshot**, **Keymap**, bottom-pinned **Collapse (`>`)**.
  - When `state.right_dock_collapsed`: slim floating 18x44 expand chevron tab (`<`) at top-right edge (`effective_right_dock_width == 0u` so full guest width is free!).
- **Upgraded MuMu-Quality Device Manager (`render_device_manager_content`):**
  - Top toolbar: `+ New`, `Batch` toggle, `Refresh`, when batch-selected show `Launch Selected (N)` AND `Stop Selected (M)` (emitting `HudUiActionKind::StopInstance` with `batch_instance_ids`), Search box, Sort dropdown (`Index`, `Name`, `Running`), Light/Dark toggle.
  - Cards (`108 px` tall): Left `144x81` `16:9` thumbnail via `thumbnail_cache_.get_or_load(device_, card.id, card.thumbnail_path)` rendered with rounded border via `ImDrawList::AddImageRounded` (or crisp Fluent gradient + `Android 16` emblem fallback), `#index` top-left pill, `Running` (green) / `Powered Off` bottom-left pill; Center semibold title + crisp pill chips (`Android 16`, `N Cores`, `X.X GB`, `WxH`, `DPI`, `Hz`, `Wi-Fi`/`Ethernet`, `Play Store`); Right Play (`LaunchInstance`) or Stop (`StopInstance`, red-tinted hover) button + `...` overflow menu.
- **Full Left-Sidebar `Device Settings` (`render_settings_modal`):**
  - **Performance tab:** One-click tier presets (`Low-RAM Laptop` = 2c/2GB/Low, `Balanced` = 4c/4GB/Desktop, `Desktop High` = 6c/6GB/Desktop, `Custom`), CPU slider (`2..8`), RAM slider (`2..8 GB`), Graphics backend combo (`Auto (Recommended)`, `Native Vulkan 1.3`, `ANGLE D3D11`).
  - **Display tab:** Resolution preset combo (`1280x720`, `1920x1080`, `2560x1440`, `3840x2160`, `720x1280 Portrait`, `1080x1920 Portrait`, `Custom` with even-aligned width/height inputs), Landscape/Portrait swap button, Refresh Rate (`60 Hz` / `120 Hz`), DPI presets (`240` / `280` / `320` / `420`) + slider (`160..480`), VSync checkbox, Dark Mode checkbox, Right Quick-Tool Dock toggle.
- Render `keymap_editor_.render(...)` when open, mapping its `KeymapEditorResult` into `HudUiActionKind` (`ApplyKeymapLive`, `SaveKeymapProfile`, `LoadKeymapProfile`).
- Ensure `wants_mouse()` and `wants_keyboard()` also return `true` whenever `keymap_editor_.is_open()`.

- [ ] **Step 4: Build and run `[shell][fluent]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][fluent]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6c): overhaul ImGuiOverlay with 40px top bar, 44px right dock, thumbnail Device Manager, and full Device Settings"
```

---

### Task 7: Wire Phase 6C into `main.cpp` & Run Full Verification Gates

**Files:**
- Modify: `host/app/main.cpp`
- Modify: `README.md` (update Phase 6C status upon passing all gates)

**Interfaces:**
- Consumes: All Task 1–6 interfaces (`compute_guest_viewport(..., right_dock_w)`, `D3D11Compositor::draw(..., right_dock_w)`, `RawInputBridge::set_viewport(..., right_dock_w)` + `set_profile`, `InstanceStopSignal` + `signal_instance_stop` + `rotate_instance_display` + `thumbnail_path`, `capture_texture_to_thumbnail_png`, `save_keymap_file` / `load_keymap_file` / `list_keymap_profiles` / `default_keymaps_dir`).
- Produces: Complete wired `qivplayer.exe` executable passing all Phase 0–6C verification gates.

- [ ] **Step 1: Wire Phase 6C features into `host/app/main.cpp`**

- Track `bool gfx_backend_explicit = false;` in `CliOptions`; when `!gfx_backend_explicit`, apply `InstanceConfig::gfx_backend` (`"vulkan"` / `"angle"` / `"auto"`) before booting graphics backends.
- Include `right_dock_w` (`kDefaultRightDockWidth` when `show_fluent_top_bar`) in initial `compute_fitted_window_client_size(...)` and every frame in `compute_guest_viewport(...)`, `compositor->draw(..., bar_h, right_dock_w)`, and `input_bridge->set_viewport(vp.width, vp.height, gw, gh, vp.y, right_dock_w)`.
- Populate `card.refresh_hz`, `card.gfx_backend`, `card.profile_name`, and `card.thumbnail_path = mgr.thumbnail_path(cfg.id)` in `build_instance_cards(...)`.
- Create `InstanceStopSignal` for `active_instance->id` after acquiring `InstanceLock`; poll `stop_signal.is_signaled()` once per frame -> `PostMessageW(window.hwnd(), WM_CLOSE, 0, 0)`.
- Handle new `HudUiActionKind` cases:
  - `StopInstance`: for each target ID (single or `batch_instance_ids`), if `id == active_id` post `WM_CLOSE`, else call `instance_mgr.signal_instance_stop(id)`; refresh cards and show toast.
  - `RotateDevice`: if `active_instance` exists, call `instance_mgr.rotate_instance_display(active_instance->id)`, save, set `restart_on_exit = true`, and post `WM_CLOSE` (clean native HWC3 Portrait/Landscape restart).
  - `SaveSettings`: persist `refresh_hz` (`60` or `120`), `gfx_backend` (`"auto"`/`"vulkan"`/`"angle"`), and `profile` (`Low` / `Desktop`) in addition to existing fields.
  - `ApplyKeymapLive`: call `input_bridge->set_profile(act.keymap_profile)` immediately.
  - `SaveKeymapProfile`: sanitize name via `sanitize_keymap_profile_name`, save to `default_keymaps_dir() / (clean_name + ".json")` via `save_keymap_file`, hot-reload `input_bridge->set_profile(...)`, refresh `hud.keymap_profiles`, show toast.
  - `LoadKeymapProfile`: load selected profile JSON via `load_keymap_file` (or `default_fps_profile()` for `"Default FPS"`), hot-reload `input_bridge->set_profile(...)`, update editor state.
- When `hud.request_open_keymap_editor` triggers: call `input_bridge->force_release_and_unlock()` first (Review Focus #4), refresh `list_keymap_profiles(default_keymaps_dir())`, and call `overlay.open_keymap_editor(...)`. Route `WM_KEYDOWN`/`WM_SYSKEYDOWN` to `overlay.on_keymap_key_capture(vk)` BEFORE `input_bridge` while `overlay.is_keymap_editor_open()`.
- Add automatic out-of-band `320x180` thumbnail capture in interactive mode (`!benchmark_mode && active_instance.has_value() && latest_gframe.srv != nullptr`): once 3 s after first presented frame, every 15 s while running, and once on clean exit right before `compositor.reset()` — invalidating `overlay.invalidate_thumbnail(active_instance->id)` after write.

- [ ] **Step 2: Verify `<20 MiB` Pre-D3D11 shell budget & interop gate**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped`
Expected: Exit code `0`, `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `avg_fps >= 120.0`, `interop_ok=true`.

- [ ] **Step 3: Run full `.\tools\ci-check.ps1` + live `[phase6b][hw]` Reliability Gate**

Run:
```powershell
.\tools\ci-check.ps1
$env:QIV_REQUIRE_PHASE6B_RELIABILITY='1'
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "Phase 6B Reliability Gate*"
```
Expected: Linux CI 5/5 PASS, `clang-cl-relwithdebinfo` & `clang-cl-asan` `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, all CTests PASS, Phase 6B Reliability Gate PASS (`readbacks=0`, `idle_cpu < 1.0%`).

- [ ] **Step 4: Update `README.md` roadmap status and commit**

```powershell
git add host/app/main.cpp README.md
git commit -m "feat(phase6c): wire Fluent chrome, thumbnail capture, graceful Batch Stop, Rotate, and live Keymap Editor"
```

---

## Self-Review Notes
- **Spec coverage:** Every requirement in Sections 6C.1 (`SegoeIcons.ttf` PUA merge, `segoeui.ttf`/`seguisb.ttf` DPI fonts, elevated Light/Dark Fluent theme), 6C.2 (40 px top bar with Rotate/Screenshot/APK/Keymap/Instances/Settings/More + collapsible 44 px right quick-tool dock), 6C.3 (`320x180` WIC `thumb.png` + D3D11 `ThumbnailCache`, rich cards, Search/Sort, Batch Launch + graceful Batch Stop), and 6C.4 (Display/Performance/Graphics Settings wired end-to-end + visual drag-and-drop Keymap Editor saving named JSON profiles with instant `RawInputBridge` hot-reload) maps directly to Tasks 1–7.
- **Review Focus coverage:** All 5 failure modes are explicitly pinned by unit tests in Tasks 1, 2, 3, 4, and 5.
- **Type consistency:** `GuestViewportRect`, `FluentFonts`, `ThumbnailCache::Entry`, `InstanceStopSignal`, `KeymapProfile`, `KeymapEditorResult`, and `HudUiActionKind` signatures match across producer and consumer tasks.
