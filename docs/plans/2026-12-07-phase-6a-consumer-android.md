# Phase 6A: Consumer Android Experience Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Transform QivPlayer's stripped AOSP 16 build into a MuMu-class consumer Android 16 emulator featuring a modern Fluent Dear ImGui management shell, Multi-Instance Manager, Virtual Wi-Fi (`virt_wifi`) with realistic persisted router SSIDs, Virtual SIM/Carrier (`minradio`), Chromium 141 System WebView + Browser/Gallery/Contacts, native Android 16 App Cloner, clean `QivPlayer` branding, and a Genymotion-style 1-click Google Play Store local read-only overlay installer.

**Architecture:** Phase 6A splits cleanly into two sequential tiers: **Tier A (Tasks 1–4, pure Windows C++23)** builds the Multi-Instance Manager, pure-Windows WinHTTP 1-click Play Store installer engine, Fluent Dear ImGui shell (non-overlapping 36 px top bar, Device Manager cards, left-sidebar Device Settings modal, APK installer, WIC PNG screenshot), and CLI/host wiring; **Tier B (Tasks 5–9, Linux 6.1 LTS + AOSP 16 on NVMe `J:\qiv-aosp\`)** adds `virt_wifi` with `virt_wifi.ssid=` kernel cmdline support + tiny GMS packer initramfs, AOSP 16 `wlan0` Wi-Fi + `QivPlayer` branding, `minradio` AIDL virtual SIM HAL, WebView 141 + Browser2/Gallery2/Contacts + `QivAppCloner` + read-only `qiv_blk3` GMS `overlayfs` mount, and full hardware + local Play Store verification.

**Tech Stack:** C++23 (`clang-cl` `/W4 /WX`, `clang-tidy`), Win32/WinHTTP/BCrypt/WIC/Comdlg32, D3D11 + Dear ImGui (`segoeui.ttf`), Catch2 v3, Linux `6.1.193` LTS (`CONFIG_VIRT_WIFI`, `CONFIG_OVERLAY_FS`), AOSP 16 QPR2 (`android16-qpr2-release`, Soong/Ninja on WSL2 NVMe `J:\qiv-aosp\`), AIDL `libminradio`, Android `USER_TYPE_PROFILE_CLONE`.

**Spec:** [docs/design/2026-12-07-phase-6a-consumer-android-design.md](../design/2026-12-07-phase-6a-consumer-android-design.md)

## Global Constraints

- **Clean-room & legal compliance:** Zero files, binaries, or configs from NetEase MuMu Player or proprietary Google GMS APKs may ever enter the Git repository, `system.erofs.img`, or `vendor.erofs.img`.
- **SPDX boundaries:** Host C++23 (`PolyForm-Noncommercial-1.0.0`), guest kernel (`GPL-2.0-only`), dual-licensed ABI headers (`PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`), adapted AOSP `minradio` vendor code (`Apache-2.0`).
- **Build hygiene:** Zero `/W4 /WX` warnings on `clang-cl-relwithdebinfo` and `clang-cl-asan`; zero `clang-tidy` warnings across all host C++ files; all Linux hygiene/SPDX/ShellCheck/ASan+UBSan checks green.
- **Hard runtime invariants:** Base GMS-free AOSP image idle host CPU `< 1.0%`, `0` HLT exits, `0` presentation CPU readbacks, ADB strictly `127.0.0.1:<port>` with `ro.adb.secure=1`, `qiv_net` SSRF blocklist enforced unchanged beneath `virt_wifi`.
- **Storage & display scope:** All AOSP volumes stay strictly on NVMe `J:\qiv-aosp\`. Guest HWC3 framebuffer stays fixed at `1280x720 @ 60 Hz, 240 dpi` in Phase 6A (dynamic guest HWC3 resolution/DPI belongs to Phase 6B).
- **Clean branding:** `Build.MODEL` / `ro.product.model` is `"QivPlayer"` (zero `x86_64` in user-visible device names); per-instance friendly display name sets `Settings.Global.DEVICE_NAME` & `net.hostname`.

## Review Focus

1. **Kernel cmdline injection via untrusted instance metadata:** Spaces, quotes, semicolons, or control chars in `wifi_ssid`, `device_name`, `carrier_name`, `mcc_mnc`, or `imei` must be rejected/sanitized before building the Linux cmdline — pinned by `test_instance_manager.cpp` (Task 1).
2. **Concurrent dual-launch of the same instance:** Launching two `qivplayer.exe` processes targeting the same instance ID must fail immediately on the second process via exclusive `instance.lock` without corrupting `userdata.ext4.img` — pinned by `test_instance_manager.cpp` (Task 1) and `test_phase6a_consumer_android.cpp` (Task 9).
3. **1-click Play Store installer consent, URL & integrity enforcement:** Rejects any non-HTTPS or non-`dl.google.com` download URL, refuses to start network I/O before explicit disclaimer acceptance, rejects SHA-1 mismatches, and deletes partial temporary files on failure/cancel — pinned by `test_gms_installer.cpp` (Task 2).
4. **36 px top control bar viewport & touch-coordinate isolation:** Guest frames composite strictly below `y = 36`, clicks inside `y < 36` never leak into guest `QivTouchDevice`, and clicks below `y = 36` normalize accurately to `[0.0, 1.0]` across the guest viewport — pinned by `test_fluent_shell.cpp` (Task 3).
5. **Play Store disable safety on previously GMS-booted instances:** Disabling GMS on an instance with `gms_ever_booted == true` is blocked from silent detach and requires explicit user wipe-userdata or new-instance action, preventing crash-looping orphaned `/data/app` Google APKs — pinned by `test_instance_manager.cpp` (Task 1) and Task 4 CLI/UI checks.

---

## File Map

| Layer | Files | Responsibility |
|---|---|---|
| Host Instance & Launch | `host/app/instance_manager.{hpp,cpp}`, `host/app/android_profile.hpp`, `host/tests/test_instance_manager.cpp` | Per-instance `instance.json`, sparse `userdata.ext4.img` cloning, `instance.lock`, CSPRNG SSID/IMEI/MAC generators, cmdline sanitization, template protection |
| Host 1-Click GMS Engine | `host/app/gms_installer.{hpp,cpp}`, `host/tests/test_gms_installer.cpp`, `tools/install_playstore_overlay.ps1` | WinHTTP `sys-img2-3.xml` parser & downloader, BCrypt SHA-1 verification, local ZIP picker, headless Linux 6.1 microVM overlay packer orchestrator |
| Host Fluent UI & Shell | `host/shell/fluent_theme.{hpp,cpp}`, `host/shell/screenshot.{hpp,cpp}`, `host/shell/imgui_overlay.{hpp,cpp}`, `host/shell/d3d11_compositor.{hpp,cpp}`, `host/tests/test_fluent_shell.cpp` | `segoeui.ttf` Fluent Light/Dark theme, non-overlapping 36 px top bar, Device Manager view, left-sidebar Device Settings modal, Win32 APK picker, WIC PNG screenshot |
| Host App & Net Wiring | `host/app/main.cpp`, `host/devices/qiv_net.{hpp,cpp}`, `host/app/CMakeLists.txt`, `host/shell/CMakeLists.txt` | `--manager`, `--instance`, `--gms-overlay`, `--net-mode`, per-instance MAC, live APK install, screenshot, Play Store background worker |
| Guest Kernel & Packer | `guest/kernel/patches/virt_wifi_ssid.patch`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`, `guest/kernel/scripts/build_kernel.sh`, `guest/initramfs/build_gms_packer_initramfs.sh` | `CONFIG_VIRT_WIFI` + `virt_wifi.ssid=` cmdline override, zero `MAC80211`, tiny BusyBox GMS overlay packer initramfs |
| Guest AOSP Wi-Fi & Brand | `guest/android/hardware/qiv/wifi/{Android.bp,qiv_setup_wifi.cpp}`, `guest/android/device/qiv/qivplayer/{qivplayer_x86_64.mk,init.qivplayer.rc,wpa_supplicant.conf,sepolicy/*}` | `PRODUCT_MODEL := QivPlayer`, `buried_eth0 -> wlan0` `virt_wifi`, `wpa_supplicant` + `wificond` + auto-connect, `DEVICE_NAME`/`net.hostname` |
| Guest AOSP Virtual SIM | `guest/android/hardware/qiv/radio/{Android.bp,service.cpp,qiv_radio_config.hpp,impl/*}`, `guest/android/device/qiv/qivplayer/manifest_qiv.xml` | Event-driven AIDL `minradio` HAL (`IRadioConfig/Modem/Network/Sim/Data`), configurable carrier/MCC/MNC/IMEI |
| Guest Apps & GMS Mount | `guest/android/packages/apps/QivAppCloner/*`, `guest/android/device/qiv/qivplayer/{ueventd.qivplayer.rc,sepolicy/file_contexts,init.qivplayer.rc,qivplayer_x86_64.mk}` | Chromium 141 `webview`, `Browser2`, `Gallery2`, `Contacts`, `QivAppCloner` (`USER_TYPE_PROFILE_CLONE`), read-only `qiv_blk3` `overlayfs` mount |
| Phase 6A Gate & Docs | `host/tests/test_phase6a_consumer_android.cpp`, `README.md`, `docs/plans/2026-12-05-roadmap-phases-0-to-6.md` | Strict `[phase6a]` hardware gate, local Play Store verification, updated docs |

---

## Tier A — Host Foundation & Modern Fluent Control Shell (Windows C++23)

### Task 1: Multi-Instance Manager, Identity Generators & Template-Safe Launch Plan

**Files:**
- Create: `host/app/instance_manager.hpp`
- Create: `host/app/instance_manager.cpp`
- Modify: `host/app/android_profile.hpp`
- Modify: `host/app/CMakeLists.txt` (create static library `qiv_app_core` shared by `qivplayer` and `qiv_host_tests`)
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_instance_manager.cpp`

**Interfaces:**
- Consumes: `qiv::app::AndroidProfile`, `qiv::app::AndroidLaunchPlan`, Windows `BCryptGenRandom` (`Bcrypt.lib`), Win32 `CreateFileW` exclusive locking.
- Produces:
  - `enum class NetMode : uint8_t { Wifi, Ethernet };`
  - `struct InstanceConfig { std::string id; std::string name; AndroidProfile profile; uint32_t vcpu_count; uint32_t ram_mb; uint32_t width; uint32_t height; uint32_t dpi; std::string device_name; std::string wifi_ssid; std::string carrier_name; std::string mcc_mnc; std::string imei; std::array<uint8_t, 6> mac_addr; uint16_t adb_port; NetMode net_mode; std::string gfx_backend; bool smart_memory_reclaim; bool audio_muted; bool gms_enabled; bool gms_ever_booted; };`
  - `class InstanceLock` (RAII exclusive handle on `<instance_dir>/instance.lock`).
  - `class InstanceManager` with `ensure_default_instance(...)`, `create_instance(...)`, `clone_instance(...)`, `rename_instance(...)`, `delete_instance(...)`, `load_instance(...)`, `save_instance(...)`, `list_instances()`, `acquire_lock(id)`, `disable_gms_safe(id, bool wipe_userdata, template_userdata)`.
  - Pure helpers: `generate_realistic_router_ssid()`, `generate_luhn_imei()`, `is_valid_luhn_imei(sv)`, `generate_local_unicast_mac()`, `sanitize_cmdline_token(sv, max_len)`.
  - Extended `build_android_launch_plan(android_dir, kernel_path, const InstanceConfig&, userdata_path, gms_overlay_path)`.

- [ ] **Step 1: Write failing tests in `host/tests/test_instance_manager.cpp`**

Cover:
1. `generate_realistic_router_ssid()` matches allowed router prefixes (`TP-Link_`, `TP-Link_5G_`, `Tenda_`, `ASUS_5G_`, `NETGEAR_`, `Linksys_`), length 12..32, strictly `[A-Za-z0-9_-]`.
2. `generate_luhn_imei()` produces 15 numeric digits passing `is_valid_luhn_imei()` (and flipping any digit fails Luhn check).
3. `generate_local_unicast_mac()` has bit 1 (locally administered) set and bit 0 (multicast) clear (`(mac[0] & 0x03) == 0x02`).
4. **Review Focus #1:** `sanitize_cmdline_token()` rejects spaces, quotes, semicolons, backticks, newlines, and `=` injection attempts; `build_android_launch_plan()` rejects unsafe SSID/carrier/device_name/IMEI and never emits unescaped tokens.
5. `InstanceManager::ensure_default_instance()` creates `<root>/default/instance.json` and copies template `userdata.ext4.img` without modifying the template; `create_instance()` / `clone_instance()` assign unique `adb_port` (`5555`, `5557`, `5559`), unique SSID, unique IMEI, unique MAC; `save_instance()` / `load_instance()` round-trip cleanly.
6. **Review Focus #2:** `acquire_lock("default")` succeeds once, a second concurrent `acquire_lock("default")` returns an error, and after releasing the first RAII `InstanceLock` a subsequent lock succeeds.
7. **Review Focus #5:** `disable_gms_safe(id, /*wipe_userdata=*/false, tpl)` returns an error when `gms_ever_booted == true` (refusing silent detach); passing `wipe_userdata = true` replaces `userdata.ext4.img` from template, sets `gms_enabled = false`, and resets `gms_ever_booted = false`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (missing `instance_manager.hpp` and new `build_android_launch_plan` overload).

- [ ] **Step 3: Implement `InstanceManager`, identity generators, and extended `build_android_launch_plan`**

- Create `host/app/instance_manager.hpp` and `host/app/instance_manager.cpp` using `nlohmann::json` (or lightweight repo JSON parser already used by `keymap_profile.cpp` — check `host/input/keymap_profile.cpp` and reuse the exact same JSON style/dependency!), `BCryptGenRandom`, and Win32 `CreateFileW(..., 0 /*exclusive*/, ...)` for `InstanceLock`.
- Keep existing 4-arg `build_android_launch_plan(android_dir, kernel_path, profile, adb_port)` overload in `host/app/android_profile.hpp` intact so all Phase 4 & 5 tests compile unchanged; add the new `InstanceConfig` overload emitting `virt_wifi.ssid=<ssid>`, `androidboot.qiv_net_mode=wifi|eth`, `androidboot.qiv_device_name=<name>`, `androidboot.qiv_carrier=<carrier>`, `androidboot.qiv_mcc_mnc=<mcc_mnc>`, `androidboot.qiv_imei=<imei>`, and `androidboot.qiv_gms_overlay=1` when `gms_overlay_img` is non-empty.
- Add `qiv_app_core` static library in `host/app/CMakeLists.txt` and link it to both `qivplayer` and `qiv_host_tests`.

- [ ] **Step 4: Build & run tests to verify PASS**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance]"`
Expected: 0 `/W4 /WX` warnings, all `[instance]` tests PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/app/android_profile.hpp host/app/CMakeLists.txt host/tests/CMakeLists.txt host/tests/test_instance_manager.cpp
git commit -m "feat(phase6a): add Multi-Instance Manager, CSPRNG device identity generators, and template-safe launch plan"
```

---

### Task 2: Host 1-Click Play Store / GMS Overlay Installer Engine

**Files:**
- Create: `host/app/gms_installer.hpp`
- Create: `host/app/gms_installer.cpp`
- Modify: `host/app/CMakeLists.txt` (add `gms_installer.cpp`, link `winhttp`, `bcrypt`)
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_gms_installer.cpp`
- Create: `tools/install_playstore_overlay.ps1`

**Interfaces:**
- Consumes: `qiv::vmm::Vm`, `qiv::devices::DeviceSet` (for launching the 3–5 s headless Linux 6.1 microVM packer worker), Windows `WinHttp` (`winhttp.lib`), `BCrypt` (`bcrypt.lib`).
- Produces:
  - `struct SdkImageDescriptor { std::string api_level; std::string abi; std::string url; std::string sha1_hex; uint64_t size_bytes; };`
  - `enum class GmsInstallStage : uint8_t { Idle, ResolvingManifest, Downloading, VerifyingChecksum, ExtractingArchive, PackingOverlay, Completed, Cancelled, Failed };`
  - `struct GmsInstallProgress { GmsInstallStage stage; uint64_t bytes_done; uint64_t bytes_total; std::string status_text; std::string error_text; };`
  - Pure testable functions:
    - `std::expected<SdkImageDescriptor, std::string> parse_sdk_playstore_manifest(std::string_view xml, std::string_view api_level = "36", std::string_view abi = "x86_64");`
    - `bool is_trusted_google_sdk_url(std::string_view url) noexcept;`
    - `std::expected<std::string, std::string> compute_file_sha1_hex(const std::filesystem::path& path);`
    - `std::expected<void, std::string> verify_file_sha1(const std::filesystem::path& path, std::string_view expected_sha1_hex);`
  - `class GmsOverlayInstaller`:
    - `start_sdk_install(const GmsInstallRequest& req)` (REQUIRES `req.disclaimer_accepted == true` — returns error immediately if false!).
    - `start_local_zip_install(const GmsInstallRequest& req)` (REQUIRES `req.disclaimer_accepted == true`).
    - `cancel()`, `progress()` (thread-safe snapshot), `is_running()`.
    - Helper `pack_gms_overlay_via_microvm(kernel_path, packer_initramfs_path, source_img_or_zip, out_overlay_img, cancel_flag, on_status)` that creates a sparse 512 MiB `gms_overlay.ext4.img.tmp`, boots a headless microVM with `[source:ro, tmp_overlay:rw]`, waits for `QIV_GMS_PACK_OK` on COM1 serial, atomically renames `gms_overlay.ext4.img.tmp` → `gms_overlay.ext4.img`, and deletes temporary files in an RAII cleanup guard.

- [ ] **Step 1: Write failing tests in `host/tests/test_gms_installer.cpp`**

Cover:
1. `parse_sdk_playstore_manifest()` parses a realistic `sys-img2-3.xml` snippet containing multiple API levels/ABIs and selects the exact `android-36` + `x86_64` entry, full `https://dl.google.com/android/repository/sys-img/google_apis_playstore/<filename>` URL, size, and SHA-1.
2. **Review Focus #3 (URL allowlist):** `is_trusted_google_sdk_url()` accepts `https://dl.google.com/android/repository/...` and rejects `http://dl.google.com/...`, `https://evil.example.com/dl.google.com/...`, `file:///...`, and `https://127.0.0.1/...`.
3. **Review Focus #3 (SHA-1 verification & cleanup):** `verify_file_sha1()` passes on exact SHA-1 match and fails on 1-byte tamper; `GmsOverlayInstaller::start_sdk_install()` with `disclaimer_accepted = false` fails synchronously without starting any thread or network request.
4. `GmsOverlayInstaller::start_local_zip_install()` with nonexistent path fails cleanly with diagnostic and cleans up any staging directory.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (missing `gms_installer.hpp`).

- [ ] **Step 3: Implement `host/app/gms_installer.{hpp,cpp}` and `tools/install_playstore_overlay.ps1`**

- Implement XML parsing with bounded tag scanning (zero external XML library dependency!), WinHTTP streaming download with `WINHTTP_OPTION_SECURE_PROTOCOLS` (TLS 1.2+), progress callback, and cancellation check every 64 KiB chunk.
- Use Windows native PowerShell/Shell `Expand-Archive` or minimal built-in ZIP central-directory + DEFLATE reader (using `zlib` already fetched or Win32/zlib) to extract `system.img`/`product.img` from the SDK ZIP without spawning external third-party tools.
- Implement `pack_gms_overlay_via_microvm(...)` invoking `qiv::vmm::Vm` + `qiv::devices::DeviceSet` (headless, 2 vCPUs, 256 MiB RAM, `bzImage` + `gms_packer_initramfs.cpio.gz`).
- Create `tools/install_playstore_overlay.ps1` as a clean CLI wrapper calling `qivplayer.exe --install-gms --accept-gms-disclaimer` for scripted developer verification.

- [ ] **Step 4: Build & run tests to verify PASS**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gms]"`
Expected: 0 warnings, all `[gms]` tests PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/app/gms_installer.hpp host/app/gms_installer.cpp host/app/CMakeLists.txt host/tests/CMakeLists.txt host/tests/test_gms_installer.cpp tools/install_playstore_overlay.ps1
git commit -m "feat(phase6a): add pure-Windows 1-click Google Play Store WinHTTP installer and microVM overlay packer"
```

---

### Task 3: Modern Fluent Dear ImGui Control Shell, Non-Overlapping Top Bar, Device Manager, Device Settings & WIC Screenshot

**Files:**
- Create: `host/shell/fluent_theme.hpp`
- Create: `host/shell/fluent_theme.cpp`
- Create: `host/shell/screenshot.hpp`
- Create: `host/shell/screenshot.cpp`
- Modify: `host/shell/d3d11_compositor.hpp`
- Modify: `host/shell/d3d11_compositor.cpp`
- Modify: `host/shell/imgui_overlay.hpp`
- Modify: `host/shell/imgui_overlay.cpp`
- Modify: `host/shell/CMakeLists.txt` (link `comdlg32`, `windowscodecs`, `ole32`, `shell32`)
- Create: `host/tests/test_fluent_shell.cpp`
- Modify: `host/tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `qiv::shell::HudState`, `qiv::app::InstanceConfig` summary DTO (`HudInstanceCard`, `HudSettingsDraft`, `HudGmsUiState` defined in `imgui_overlay.hpp` so `qiv_shell` stays cleanly decoupled from `qiv_app_core`!).
- Produces:
  - `struct GuestViewportRect { uint32_t x; uint32_t y; uint32_t width; uint32_t height; };`
  - `GuestViewportRect compute_guest_viewport(uint32_t client_w, uint32_t client_h, uint32_t top_bar_h) noexcept;`
  - `std::optional<std::pair<float, float>> map_window_point_to_guest_uv(int32_t px, int32_t py, const GuestViewportRect& vp) noexcept;`
  - Extended `D3D11Compositor::draw(..., uint32_t dst_y_offset = 0u)` (defaulting to `0u` so all Phase 3/4/5 tests work unchanged!).
  - `void apply_fluent_theme(bool dark_mode) noexcept;` and `bool load_fluent_fonts(float dpi_scale) noexcept;` (loads `C:\Windows\Fonts\segoeui.ttf` with crisp fallback).
  - `std::expected<std::filesystem::path, std::string> save_rgba_png(const std::filesystem::path& path, uint32_t width, uint32_t height, std::span<const uint8_t> rgba);` (pure Win32 WIC `CLSID_WICPngEncoder`, zero extra third-party PNG deps!) + `capture_texture_to_png(...)`.
  - `std::optional<std::filesystem::path> pick_apk_file_dialog(HWND owner);` (Win32 `GetOpenFileNameW` filtered to `*.apk`).
  - `ImGuiOverlay::render(HudState& state)` rendering:
    1. **Player Mode:** Slim 36 px Fluent Top Control Bar (`Back`/`Home`/`Apps`, `Aim`, `Vol`, `Google Play`, `Instances`, `⋮` Tools menu with `APK Installation...`, `Screenshot (F12)`, `Device Settings`, `Telemetry HUD (F2)`, `Restart Device`), optional collapsible Telemetry HUD (`F2`, default hidden in consumer mode until toggled!), Device Settings modal (left sidebar: `Performance`, `Display`, `Sound`, `Disk`, `Network`, `Model`, `Google Play`, `Shortcuts`), and Google Play 1-click disclaimer/progress modal.
    2. **Device Manager Mode (`state.manager_mode == true` or `Instances` overlay):** MuMu-style `+ New`, `Batch`, Search, Fluent Light/Dark toggle, rounded instance cards (`#0`, `#1`, `Android 16`, cores/RAM/res/Wi-Fi/Play Store pills, `▶` Launch, `⋮` context menu: `Device Settings`, `Disk Cleanup`, `Rename`, `Copy / Clone`, `Delete`).

- [ ] **Step 1: Write failing tests in `host/tests/test_fluent_shell.cpp`**

Cover:
1. **Review Focus #4:** `compute_guest_viewport(1280, 756, 36)` returns `{0, 36, 1280, 720}`; `map_window_point_to_guest_uv(640, 18, vp)` returns `std::nullopt` (click inside 36 px top bar MUST NOT leak to Android!); `map_window_point_to_guest_uv(0, 36, vp)` returns `(0.0f, 0.0f)` and `(1280, 756)` returns `(1.0f, 1.0f)`.
2. `save_rgba_png()` writes a valid PNG file (starts with PNG magic `\x89PNG\r\n\x1a\n`, non-zero size) and rejects mismatched buffer sizes cleanly.
3. `compute_guest_viewport()` handles minimized (`0x0`) and small (`< 36px` height) windows safely without unsigned underflow.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (missing `fluent_theme.hpp` / `screenshot.hpp`).

- [ ] **Step 3: Implement Fluent theme, WIC PNG screenshot, viewport offset in `D3D11Compositor`, and upgraded `ImGuiOverlay`**

- Implement `fluent_theme.{hpp,cpp}` (Fluent Light default matching the user's MuMu screenshots + Fluent Dark toggle, `segoeui.ttf` 16px regular + 20px title font).
- Implement `screenshot.{hpp,cpp}` via WIC (`IWICImagingFactory` + `GUID_ContainerFormatPng`) with `CoInitializeEx` guard.
- Update `D3D11Compositor::draw()` to accept `uint32_t dst_y_offset = 0u` so `D3D11_VIEWPORT` starts at `TopLeftY = static_cast<float>(dst_y_offset)` with height `dst_height - dst_y_offset`.
- Upgrade `ImGuiOverlay` to render the clean 36 px top bar, Device Manager card view, Left-Sidebar Device Settings modal, and Google Play 1-click consent/progress modal.

- [ ] **Step 4: Build & run tests to verify PASS**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell],[fluent]"`
Expected: 0 warnings, all `[shell]` and `[fluent]` tests PASS (including existing Pre-D3D11 memory `< 20 MiB` budget test!).

- [ ] **Step 5: Commit**

```powershell
git add host/shell/ host/tests/test_fluent_shell.cpp host/tests/CMakeLists.txt
git commit -m "feat(phase6a): add Fluent Dear ImGui management shell, 36px top bar, Device Manager, Device Settings, and WIC screenshot"
```

---

### Task 4: Wire Multi-Instance CLI, `--manager`, `--gms-overlay`, Per-Instance MAC, Live APK Install & 1-Click Play Store Worker in `host/app/main.cpp`

**Files:**
- Modify: `host/devices/qiv_net.hpp`
- Modify: `host/devices/qiv_net.cpp`
- Modify: `host/devices/device_set.hpp`
- Modify: `host/devices/device_set.cpp`
- Modify: `host/app/main.cpp`
- Modify: `host/tests/test_qiv_audio_and_net.cpp`

**Interfaces:**
- Consumes: `InstanceManager`, `InstanceLock`, `GmsOverlayInstaller`, `ImGuiOverlay`, `save_rgba_png`, `capture_texture_to_png`, `pick_apk_file_dialog`, `compute_guest_viewport`, `map_window_point_to_guest_uv`.
- Produces:
  - `QivNetConfig::guest_mac` (6-byte per-instance MAC passed through `DeviceSetConfig::net_cfg`).
  - CLI options: `--manager`, `--instance <id>`, `--instances-dir <dir>`, `--list-instances`, `--create-instance <name>`, `--clone-instance <src> <dst>`, `--delete-instance <id>`, `--gms-overlay <path>`, `--install-gms`, `--accept-gms-disclaimer`, `--net-mode <wifi|ethernet>`, `--userdata-img <path>`.
  - Standalone `--manager` window loop (zero WHPX VM started until user clicks `▶` Launch, which spawns `qivplayer.exe --android-dir ... --instance <id>` in a new process!).
  - Player window height defaults to `1280 x (720 + 36) = 1280x756` so the guest viewport is pixel-exact 1:1 `1280x720` right beneath the 36 px top bar!

- [ ] **Step 1: Write failing tests in `host/tests/test_qiv_audio_and_net.cpp` & `host/tests/test_instance_manager.cpp`**

Cover:
1. `QivNetDevice::create()` propagates custom `QivNetConfig::guest_mac` into `QivNetControlPage::mac_addr` and uses it for DHCP/TCP/UDP RX destination frames.
2. CLI helper test confirming `--net-mode wifi` / `ethernet`, `--gms-overlay`, and `--instance` argument parsing and validation.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`QivNetConfig::guest_mac` missing).

- [ ] **Step 3: Wire `QivNetConfig::guest_mac`, `DeviceSetConfig`, and `host/app/main.cpp`**

- Add `std::array<uint8_t, 6> guest_mac{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};` to `QivNetConfig` and `QivNetConfig net_cfg{};` to `DeviceSetConfig`.
- Update `host/app/main.cpp`:
  - Support bare `--android-dir <dir>` routing automatically through `InstanceManager::ensure_default_instance()` (protecting template `<android-dir>/userdata.ext4.img`) unless explicit `--userdata-img <path>` is passed.
  - Attach optional 4th read-only `QivBlk` disk (`gms_overlay.ext4.img`) whenever `gms_enabled` or `--gms-overlay` is set, and mark `gms_ever_booted = true` in `instance.json` on first GMS boot.
  - Handle live `HudState` actions: `Back`/`Home`/`Apps`/`Vol`/`Power`, `APK Installation...` (background `adb -s 127.0.0.1:<port> install -r` with toast status), `Screenshot (F12)` (saves PNG to `%USERPROFILE%\Pictures\QivPlayer\QivPlayer_YYYYMMDD_HHMMSS.png`), `Disk Cleanup` (`adb shell sm fstrim`), `Device Settings` save/apply, `Launch Instance in New Window` (`CreateProcessW`), and `Google Play` 1-click installer modal + restart prompt!
  - Pass `top_bar_height = 36u` into `D3D11Compositor::draw()` and subtract `top_bar_height` before forwarding mouse coordinates to `InputMapper`.

- [ ] **Step 4: Build & run all non-AOSP tests + `clang-tidy` to verify Tier A is 100% green**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[phase4]~[phase5]"`
Expected: 0 `/W4 /WX` warnings, 0 `clang-tidy` warnings, all tests PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/devices/qiv_net.hpp host/devices/qiv_net.cpp host/devices/device_set.hpp host/devices/device_set.cpp host/app/main.cpp host/tests/test_qiv_audio_and_net.cpp host/tests/test_instance_manager.cpp
git commit -m "feat(phase6a): wire Multi-Instance CLI, Device Manager launcher, per-instance MAC, APK installer, screenshot, and 1-click GMS widget"
```

---

## Tier B — Linux 6.1 `virt_wifi`, AOSP 16 Consumer Stack & Local Play Store Verification

### Task 5: Linux 6.1 `virt_wifi` Cmdline SSID Patch & Headless GMS Packer Initramfs

**Files:**
- Create: `guest/kernel/patches/virt_wifi_ssid.patch`
- Modify: `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`
- Modify: `guest/kernel/scripts/build_kernel.sh`
- Create: `guest/initramfs/build_gms_packer_initramfs.sh`
- Modify: `host/tests/test_qiv_audio_and_net.cpp`

**Interfaces:**
- Consumes: Linux `6.1.193` `drivers/net/wireless/virt_wifi.c`, `guest/kernel/scripts/build_kernel.sh`.
- Produces:
  - Kernel cmdline parameter `virt_wifi.ssid=<1..32 ASCII chars>` (readable via `/sys/module/virt_wifi/parameters/ssid`), used by `virt_wifi_inform_bss()` and `virt_wifi_connect()`.
  - `build/guest/bzImage` with `CONFIG_WIRELESS=y`, `CONFIG_CFG80211=y`, `CONFIG_WLAN=y`, `CONFIG_VIRT_WIFI=y`, and `CONFIG_MAC80211` strictly disabled.
  - `build/guest/gms_packer_initramfs.cpio.gz` (tiny BusyBox + `e2fsprogs`/`mke2fs` initramfs script that mounts `/dev/qiv_blk0` source `:ro`, formats `/dev/qiv_blk1` as `ext4`, copies the allowlisted Play Store + GMS Core + GSF + privapp/sysconfig XMLs preserving xattrs, syncs, prints `QIV_GMS_PACK_OK`, and halts cleanly!).

- [ ] **Step 1: Add kernel `virt_wifi` live test to `host/tests/test_qiv_audio_and_net.cpp`**

Extend the live Linux 6.1 test (or add a dedicated `[net][wifi][hw]` test) booting `bzImage` with `virt_wifi.ssid=Tenda_092f08c1f0ea`:
- Assert `/sys/module/virt_wifi/parameters/ssid` equals `"Tenda_092f08c1f0ea"`.
- Run `ip link set eth0 name buried_eth0 && ip link add link buried_eth0 name wlan0 type virt_wifi && ip link set buried_eth0 up && ip link set wlan0 up && ip addr add 10.0.2.15/24 dev wlan0 && ping -c 1 -W 2 10.0.2.2` → assert PASS.
- Assert `< 1.0%` idle CPU and `0` HLT exits.

- [ ] **Step 2: Run new test before kernel rebuild to confirm RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[wifi][hw]"`
Expected: FAIL (kernel lacks `CONFIG_VIRT_WIFI` / `virt_wifi.ssid`).

- [ ] **Step 3: Patch `virt_wifi.c`, update kernel config + `build_kernel.sh`, and create `build_gms_packer_initramfs.sh`**

- Update `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`: enable `CONFIG_WIRELESS=y`, `CONFIG_CFG80211=y`, `CONFIG_WLAN=y`, `CONFIG_VIRT_WIFI=y`; explicitly disable `# CONFIG_MAC80211 is not set` and `# CONFIG_CFG80211_WEXT is not set`.
- Create `guest/kernel/patches/virt_wifi_ssid.patch` (idempotently applied in `build_kernel.sh`) adding `module_param_string(ssid, virt_wifi_ssid, sizeof(virt_wifi_ssid), 0444)` defaulting to `"VirtWifi"` and validated to 1..32 printable non-control ASCII bytes in `virt_wifi_inform_bss()` & `virt_wifi_connect()`.
- Update `build_kernel.sh` `REQUIRED_Y` (`CONFIG_CFG80211`, `CONFIG_VIRT_WIFI`) and `REQUIRED_DISABLED` (replace `CONFIG_WIRELESS` with `CONFIG_MAC80211`).
- Build `build/guest/bzImage` and `build/guest/gms_packer_initramfs.cpio.gz` via WSL2.

- [ ] **Step 4: Run `[wifi][hw]` and `[audio][net][hw]` tests to verify PASS**

Run: `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[audio][net][hw],[wifi][hw]"`
Expected: PASS, `0` HLT exits, `< 1.0%` idle CPU.

- [ ] **Step 5: Commit**

```powershell
git add guest/kernel/patches/virt_wifi_ssid.patch guest/kernel/configs/linux-6.1-qiv-x86_64.fragment guest/kernel/scripts/build_kernel.sh guest/initramfs/build_gms_packer_initramfs.sh host/tests/test_qiv_audio_and_net.cpp
git commit -m "feat(phase6a): enable Linux 6.1 virt_wifi with cmdline SSID override and add headless GMS packer initramfs"
```

---

### Task 6: AOSP 16 Virtual Wi-Fi (`qiv_setup_wifi` + `wpa_supplicant` + `WifiService`) & Clean `QivPlayer` Branding

**Files:**
- Create: `guest/android/hardware/qiv/wifi/Android.bp`
- Create: `guest/android/hardware/qiv/wifi/qiv_setup_wifi.cpp`
- Create: `guest/android/device/qiv/qivplayer/wpa_supplicant.conf`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.rc`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/file_contexts`
- Modify: `host/tests/test_android_hal_logic.cpp`
- Modify: `host/tests/test_phase5_gaming_stack.cpp` (append `androidboot.qiv_net_mode=eth` to keep Phase 5 Ethernet gate orthogonal to Phase 6A Wi-Fi gate)

**Interfaces:**
- Consumes: Kernel `virt_wifi` (`virt_wifi.ssid=`), `ro.boot.qiv_net_mode`, `ro.boot.qiv_device_name`.
- Produces:
  - `/vendor/bin/qiv_setup_wifi`: pure Linux `NETLINK_ROUTE` helper renaming `eth0 -> buried_eth0`, creating `wlan0` (`IFLA_INFO_KIND = "virt_wifi"`), setting `buried_eth0` UP.
  - `PRODUCT_MODEL := QivPlayer` (zero `x86_64`), plus boot script setting `settings put global device_name` and `setprop net.hostname` from `ro.boot.qiv_device_name`.
  - Android `WifiService` + `wificond` + `wpa_supplicant` + `com.android.hardware.wifi` auto-connecting to `/sys/module/virt_wifi/parameters/ssid` on boot (`TRANSPORT_WIFI`, `VALIDATED`).

- [ ] **Step 1: Add config assertions in `host/tests/test_android_hal_logic.cpp`**

Assert:
- `qivplayer_x86_64.mk` contains `PRODUCT_MODEL := QivPlayer` (and does NOT contain `QivPlayer x86_64`), `android.hardware.wifi.xml`, `wificond`, `qiv_setup_wifi`.
- `init.qivplayer.rc` invokes `qiv_setup_wifi` when `ro.boot.qiv_net_mode` is not `eth`, and preserves `ifup eth0` fallback when `ro.boot.qiv_net_mode=eth`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]"`
Expected: FAIL.

- [ ] **Step 3: Implement `qiv_setup_wifi`, Wi-Fi packages, SELinux rules, and clean branding**

- Write `guest/android/hardware/qiv/wifi/qiv_setup_wifi.cpp` (~120 lines of pure `NETLINK_ROUTE` `RTM_SETLINK`/`RTM_NEWLINK`, zero Cuttlefish library dependency!).
- Add `android.hardware.wifi.xml`, `wpa_supplicant.conf`, `wificond`, `wpa_supplicant`, `com.android.hardware.wifi`, `wifi.interface=wlan0`, and `qiv_setup_wifi` to `qivplayer_x86_64.mk`.
- Update `PRODUCT_MODEL := QivPlayer` and wire `init.qivplayer.rc` to run `qiv_setup_wifi` on `boot` (default Wi-Fi mode) and auto-connect `cmd wifi connect-network "$(cat /sys/module/virt_wifi/parameters/ssid)" open` once `sys.boot_completed=1`.
- Append `androidboot.qiv_net_mode=eth` to `vcfg.cmdline` in `host/tests/test_phase5_gaming_stack.cpp` so the Phase 5 gate continues testing direct `eth0` Ethernet mode cleanly while Phase 6A tests default `wlan0` Wi-Fi mode.

- [ ] **Step 4: Run `[hal][config]` test to verify PASS**

Run: `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/hardware/qiv/wifi/ guest/android/device/qiv/qivplayer/ host/tests/test_android_hal_logic.cpp
git commit -m "feat(phase6a): add AOSP 16 virt_wifi bringup, Wi-Fi auto-connect, and clean QivPlayer branding"
```

---

### Task 7: AOSP 16 Virtual SIM & Carrier AIDL Radio HAL (`minradio`)

**Files:**
- Create: `guest/android/hardware/qiv/radio/Android.bp`
- Create: `guest/android/hardware/qiv/radio/qiv_radio_identity.hpp` (pure header unit-tested on host!)
- Create: `guest/android/hardware/qiv/radio/service.cpp`
- Create: `guest/android/hardware/qiv/radio/qiv-radio.rc`
- Modify: `guest/android/device/qiv/qivplayer/manifest_qiv.xml`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/file_contexts`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`
- Modify: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: AOSP 16 `android.hardware.radio-library.minradio` (`hardware/interfaces/radio/aidl/minradio`), boot props `ro.boot.qiv_carrier`, `ro.boot.qiv_mcc_mnc`, `ro.boot.qiv_imei`.
- Produces:
  - Pure header `qiv::radio::parse_radio_identity(carrier, mcc_mnc, imei)` validating MCC (3 digits), MNC (2–3 digits), carrier name (default `"T-Mobile"`), and Luhn-valid 15-digit IMEI, and deriving deterministic synthetic IMSI (`<mcc><mnc>000000001`) and ICCID (`8901<mcc><mnc>...`).
  - Vendor AIDL service `/vendor/bin/hw/android.hardware.radio-service.qiv` registering `IRadioConfig/default` plus `IRadioModem`, `IRadioNetwork`, `IRadioSim`, `IRadioData` (`slot1`) in VINTF `manifest_qiv.xml`.
  - Removes `ro.radio.noril=yes` and bundles `android.hardware.telephony.{gsm,data,subscription,radio.access}.xml` + `TeleService`.

- [ ] **Step 1: Add unit tests for `qiv_radio_identity.hpp` and telephony config in `host/tests/test_android_hal_logic.cpp`**

Test:
- Default identity returns `carrier="T-Mobile"`, `mcc="310"`, `mnc="260"`, valid 15-digit IMSI starting with `"310260"`, valid 19-digit ICCID starting with `"89"`.
- Custom carrier (`"Vodafone"`, `"23415"`) parses 3-digit MCC `"234"` and 2-digit MNC `"15"`.
- Malformed MCC/MNC (`"abc"`, `"12"`) falls back safely to `"310260"`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`qiv_radio_identity.hpp` missing).

- [ ] **Step 3: Implement `qiv_radio_identity.hpp`, `android.hardware.radio-service.qiv`, VINTF manifest & device makefile**

- Adapt AOSP 16's Apache-2.0 `hardware/interfaces/radio/aidl/minradio/minradio-example` cleanly into `guest/android/hardware/qiv/radio/` (explicit `SPDX-License-Identifier: Apache-2.0`), wiring `qiv_radio_identity.hpp` into `RadioSim` (`CARDSTATE_PRESENT`, `APPSTATE_READY`, IMSI/ICCID) and `RadioNetwork` (`REG_STATE_HOME`, operator name/MCC+MNC, LTE/5G signal bars) with purely event-driven Binder responses (0 background polling threads!).
- Register AIDL Radio interfaces in `manifest_qiv.xml`, add `hal_radio_default` exec context in `file_contexts`, remove `ro.radio.noril=yes` in `qivplayer_x86_64.mk`, and add telephony feature XMLs + `TeleService`.

- [ ] **Step 4: Run `[hal]` tests to verify PASS**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/hardware/qiv/radio/ guest/android/device/qiv/qivplayer/ host/tests/test_android_hal_logic.cpp
git commit -m "feat(phase6a): add event-driven AOSP 16 minradio AIDL virtual SIM and carrier HAL"
```

---

### Task 8: Consumer Apps (Chromium 141 WebView, Browser2, Gallery2, Contacts), In-Guest `QivAppCloner`, Read-Only `qiv_blk3` GMS Overlay Mount & Full AOSP 16 Rebuild

**Files:**
- Create: `guest/android/packages/apps/QivAppCloner/Android.bp`
- Create: `guest/android/packages/apps/QivAppCloner/AndroidManifest.xml`
- Create: `guest/android/packages/apps/QivAppCloner/privapp-permissions-qivappcloner.xml`
- Create: `guest/android/packages/apps/QivAppCloner/src/com/qivplayer/appcloner/MainActivity.java`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`
- Modify: `guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc`
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.rc`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/file_contexts`
- Modify: `tools/build_aosp16.sh` (sync `guest/android/packages/apps/QivAppCloner` and `guest/android/hardware/qiv/{wifi,radio}`)

**Interfaces:**
- Consumes: AOSP 16 `external/chromium-webview`, `packages/apps/{Browser2,Gallery2,Contacts}`, Android 16 `USER_TYPE_PROFILE_CLONE`, Linux `overlayfs`, `/dev/block/qiv_blk3`.
- Produces:
  - Rebuilt staged `system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, `userdata.ext4.img` under `J:\DevDrive\qiv-deps\stage\aosp16\`.
  - Preinstalled `com.android.webview` (Chromium 141), `Browser2`, `Gallery2`, `Contacts`, `QivAppCloner`, `qiv_setup_wifi`, and `android.hardware.radio-service.qiv`.
  - Early `on fs` read-only `qiv_blk3` mount at `/mnt/qiv_gms` + read-only `overlayfs` onto `/system/product` (and `/system/system_ext` when present) strictly gated by `property:ro.boot.qiv_gms_overlay=1`.

- [ ] **Step 1: Add config assertions for WebView, Browser2, Gallery2, Contacts, QivAppCloner, and `qiv_blk3` overlayfs mount to `host/tests/test_android_hal_logic.cpp`**

Assert all five packages appear in `qivplayer_x86_64.mk`, `/dev/block/qiv_blk3` appears in `ueventd.qivplayer.rc` & `file_contexts`, and `ro.boot.qiv_gms_overlay=1` overlayfs mount appears in `init.qivplayer.rc`.

- [ ] **Step 2: Run `[hal][config]` test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]"`
Expected: FAIL.

- [ ] **Step 3: Implement `QivAppCloner`, wire apps + `qiv_blk3` overlayfs mount, and rebuild AOSP 16 on NVMe**

- Implement minimal native `QivAppCloner` priv-app (lists non-system installed apps, one-tap **Clone** / **Remove Clone** backed by Android 16's `UserManager` `android.os.usertype.profile.CLONE` + `PackageManager` `installExistingPackageAsUser`).
- Add `webview`, `Browser2`, `Gallery2`, `Contacts`, `QivAppCloner` + `privapp-permissions-qivappcloner.xml` to `qivplayer_x86_64.mk`.
- Add `/dev/block/qiv_blk3` to `ueventd.qivplayer.rc` & `file_contexts`, and add `on fs && property:ro.boot.qiv_gms_overlay=1` read-only `ext4` + `overlayfs` mount in `init.qivplayer.rc`.
- Update `tools/build_aosp16.sh` to sync `QivAppCloner`, `wifi`, and `radio` into the AOSP tree, then build on NVMe:
  `wsl.exe -d Ubuntu -- bash -lc 'cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh -j 12'`

- [ ] **Step 4: Run `[hal][config]` test & quick live smoke boot to verify Wi-Fi + SIM + WebView + Apps**

Run: `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]"`
Expected: PASS; live boot confirms `ro.product.model == QivPlayer`, `wlan0` connected to host router SSID, `SIM_STATE_READY` (`T-Mobile`), `dumpsys webviewupdate` Chromium 141, `Browser2` loads live HTTPS page!

- [ ] **Step 5: Commit**

```powershell
git add guest/android/ tools/build_aosp16.sh host/tests/test_android_hal_logic.cpp
git commit -m "feat(phase6a): add Chromium 141 WebView, Browser2, Gallery2, Contacts, QivAppCloner, and read-only qiv_blk3 GMS overlay mount"
```

---

### Task 9: Phase 6A End-to-End Hardware Gate (`[phase6a]`), Local 1-Click Play Store Verification, Whole-Branch Review & Docs

**Files:**
- Create: `host/tests/test_phase6a_consumer_android.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `.gitignore` (ensure `gms_overlay*.img` and temp SDK downloads are ignored)
- Modify: `README.md`
- Modify: `docs/plans/2026-12-05-roadmap-phases-0-to-6.md`

**Interfaces:**
- Consumes: All Phase 6A host & guest deliverables (`InstanceManager`, `GmsOverlayInstaller`, `virt_wifi`, `qiv-radio-service`, WebView 141, `Browser2`/`Gallery2`/`Contacts`/`QivAppCloner`, `qiv_blk3` GMS overlay).
- Produces:
  - Strict `[phase6a][hw]` Catch2 hardware gate (`QIV_REQUIRE_PHASE6A_CONSUMER=1`).
  - Live local 1-click Google Play Store verification record (with zero Google binaries committed to Git).
  - Updated `README.md` (with clear user instructions for the 1-click Google Play Store widget & Multi-Instance Manager) and roadmap.

- [ ] **Step 1: Write `host/tests/test_phase6a_consumer_android.cpp`**

Verify end-to-end on real WHPX + AOSP 16 hardware:
1. Create two managed instances (`inst_a`, `inst_b`) via `InstanceManager` — assert distinct persisted router SSIDs, IMEIs, MACs, ADB ports, immutable template `userdata.ext4.img`, and **Review Focus #2** exclusive `instance.lock`.
2. Boot `inst_a` with its generated `virt_wifi.ssid`, `T-Mobile`/`310260`, and `QivPlayer` branding:
   - `getprop ro.product.model` == `"QivPlayer"` (no `x86_64`).
   - `dumpsys wifi` & `dumpsys connectivity` show `TRANSPORT_WIFI`, `CONNECTED`, connected to `inst_a.wifi_ssid` (and live HTTP 204 over `wlan0`), plus `qiv_net` SSRF block (`dropped_ssrf_packets() > 0`).
   - `dumpsys telephony.registry` / `getprop gsm.sim.operator.alpha` reports `SIM_STATE_READY` and `"T-Mobile"` (`"310260"`).
   - `dumpsys webviewupdate` reports valid `com.android.webview` (Chromium 141); `pm list packages` includes `Browser2`, `Gallery2`, `Contacts`, `com.qivplayer.appcloner`.
   - Clone user profile (`USER_TYPE_PROFILE_CLONE`) creates cleanly and clones an installed APK (`QivTestApk`) into the cloned user without crash.
   - Launch `Browser2` + `QivArm64GameApk` → Home (`3`) → Recents (`187`) → assert zero `BadParcelableException` / Quickstep crash.
   - Base image settled idle host CPU `< 1.0%`, `0` HLT exits, `0` presentation CPU readbacks, clean stop `< 1000 ms`.

- [ ] **Step 2: Run full CI + strict `[phase5]` & `[phase6a]` gates**

Run:
```powershell
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6A_CONSUMER = '1'
.\tools\ci-check.ps1
```
Expected: 100% CTests PASS, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, Linux CI PASS.

- [ ] **Step 3: Run local 1-click Google Play Store live verification (never committed to Git)**

- Run the built-in 1-click installer (`tools/install_playstore_overlay.ps1` / GUI widget) locally against Google's official Android 16 `google_apis_playstore;x86_64` package → generates local `J:\DevDrive\qiv-deps\stage\aosp16\gms_overlay.ext4.img`.
- Boot an instance with `--gms-overlay`, verify via `adb` that `com.android.vending` and `com.google.android.gms` are installed as privileged system apps under `/product`, launch Play Store (`monkey -p com.android.vending 1`), verify zero crash loops and live HTTPS reachability, and verify a clean GMS-free instance has zero `com.android.vending` / `com.google.android.gms` packages.
- Verify `git status` shows zero proprietary files or `.img` files tracked.

- [ ] **Step 4: Dispatch fresh Pro whole-branch code reviewer & resolve any findings**

- Run a fresh `self` subagent reviewing the entire Phase 6A diff against `d311ad2..HEAD` for correctness, security, SPDX compliance, memory/handle leaks, and edge cases; fix any issues and re-run `.\tools\ci-check.ps1`.

- [ ] **Step 5: Update `README.md` & `docs/plans/2026-12-05-roadmap-phases-0-to-6.md` and commit**

```powershell
git add host/tests/test_phase6a_consumer_android.cpp host/tests/CMakeLists.txt .gitignore README.md docs/plans/2026-12-05-roadmap-phases-0-to-6.md
git commit -m "feat(phase6a): add Phase 6A Consumer Android verification gate, review fixes, and documentation"
```
