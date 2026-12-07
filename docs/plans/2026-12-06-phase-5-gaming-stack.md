# Phase 5: Gaming Stack — Input, Audio, Net Proxy, BC Transcoding, Vulkan & Digitalis ARM64 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Transform QivPlayer from a developer UI MVP into a full low-latency Android 16 gaming stack featuring interactive mouse/touch/keyboard & 360° FPS input (`qiv_touch`), low-latency WASAPI `IAudioClient3` audio (`qiv_audio`), driverless user-space internet (`qiv_net`), GPU compute **ASTC/ETC2 → BC1/BC3/BC7** texture transcoding, switchable zero-copy **native Vulkan** (`gfxstream` `VkDecoder` + `vulkan.qiv.so` + `SyncThread`), and **Digitalis ARM64** binary translation with persistent `berberis.pcache`.

**Architecture:** Phase 5 splits cleanly into two execution tiers with a mandatory user storage checkpoint between them. **Tier A (Tasks 1–5)** delivers all Windows host subsystems, Linux 6.1 paravirtual drivers (`qiv_touch.c`, `qiv_audio.c`, `qiv_net.c`), Win32 Raw Input + 2-state gaming keymapper (`UI_CURSOR_FREE` / `AIM_LOCKED`), D3D11 compute ASTC/ETC2→BC transcoding, and the switchable host `VulkanBackend` + `SyncThread` with **zero AOSP rebuild**—immediately unlocking live mouse/touch/keyboard GUI control inside the existing Phase 4 Android 16 preview after Task 2. **Mandatory Pause before Tier B:** After Tier A passes `ci-check.ps1` and live interactive verification, execution pauses so the user can manually free up NVMe SSD drive `J:` and retire the HDD AOSP VHDX. **Tier B (Tasks 6–9)** migrates the AOSP 16 build lab strictly onto NVMe SSD `J:`, adds Android guest HALs (IDC/keylayout, AIDL Audio HAL PCM sink, `qiv0` networking, `vulkan.qiv.so` ICD, keep-awake & virtual AC battery polish), integrates Digitalis ARM64 (`libberberis_arm64.so` + OpenBook `berberis.pcache` patches), and closes with the end-to-end ARM64 3D gaming verification gate and a fresh Pro whole-branch code review.

**Tech Stack:** C++23 (`clang-cl 19.1.5` + Ninja + CMake 3.31), C11 shared ABI headers, WHPX (`WHvCreateNotificationPort`, `WHvCreateTrigger`), Win32 Raw Input (`GetRawInputBuffer`), WASAPI `IAudioClient3` + MMCSS (`avrt.lib`), Winsock2 non-blocking user-space NAT proxy, D3D11 `cs_5_0` compute shaders (`D3DCompile`), Vulkan 1.3 (`C:\VulkanSDK\1.4.363.0`, `VK_KHR_external_memory_win32`, `VK_KHR_timeline_semaphore`, `IDXGIKeyedMutex`), `gfxstream` Khronos XML Vulkan codegen (`VkDecoder` / `vulkan_enc`), Linux 6.1 LTS (`x86_64`, clang/lld in WSL2), AOSP 16 (`android16-qpr2-release`, NVMe SSD `J:` only), Digitalis (`DigitalisX64/platform_frameworks_libs_binary_translation` + OpenBook patches), Catch2 v3.

**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)

## Global Constraints

- **Mandatory Tier A → Tier B storage checkpoint:** Complete and verify **Tier A (Tasks 1–5)** before starting Tier B. Pause before Tier B so the user can manually free up space on NVMe SSD `J:` and move/delete old HDD AOSP files; all Tier B AOSP 16 rebuilds MUST run strictly on NVMe SSD `J:` with zero HDD VHDX dependency and zero AOSP/Digitalis files committed inside `j:\DevDrive\QivPlayer\`.
- **Idle CPU invariant (Pitfall #1):** `LocalApicEmulationMode` stays configured before `WHvSetupPartition`; `0` guest HLT exits; all new host worker threads (`QivTouchDevice`, `QivAudioDevice`, `QivNetDevice`, `VulkanSyncThread`) sleep on Win32 wait handles (`WaitForMultipleObjects` / `WSAEventSelect` / Dekker `host_sleeping`) at **`< 1.0%`** idle host CPU.
- **Zero hand-written GLES/Vulkan wire codecs (Pitfall #2):** All Vulkan host decoders and guest encoders MUST be generated from Khronos XML via `gfxstream`'s codegen pipeline (`tools/gen_vk_codecs.ps1`)—never hand-written wire parsers.
- **True 64 MiB commit release preserved (Pitfall #3):** `qiv_balloon` (`WHvUnmapGpaRange` + `VirtualFree(..., MEM_DECOMMIT)`) MUST continue reclaiming full 64 MiB slabs after heavy ARM64/Vulkan app exit.
- **GPU compressed texture transcoding only (Pitfall #4):** Never decode ASTC/ETC2 compressed textures to uncompressed RGBA8 on GPU; transcode via GPU compute shader into desktop **BC1/BC3/BC7** (`DXGI_FORMAT_BC1_UNORM` / `BC3_UNORM` / `BC7_UNORM`).
- **AOSP 16 Digitalis baseline (Pitfall #5):** Track pinned `android16-qpr2-release` (`BP4A.251205.006`) for Digitalis (`ro.product.cpu.abilist=x86_64,arm64-v8a`, `libberberis_arm64.so`, 57 NDK proxy libs, `binfmt_misc`).
- **Single-threaded Zygote `LoadNativeBridge` (Pitfall #6):** Digitalis MUST NOT spawn background JIT or worker threads during `LoadNativeBridge` inside Zygote; defer all thread/JIT startup strictly until `DidForkFromZygote(kInitialize)`.
- **Vulkan↔D3D11 interop safety (Pitfall #7):** Initialize all DXGI-imported `VkImage`s strictly from `VK_IMAGE_LAYOUT_GENERAL` (never `VK_IMAGE_LAYOUT_UNDEFINED`), synchronize with `IDXGIKeyedMutex` + **atomic submitted serials** (never cross-thread `CommandQueue::waitIdle` / `vkQueueWaitIdle`), and keep presentation strictly zero-copy (`cpu_readback_count() == 0`).
- **Loopback ADB security & network isolation (Pitfall #8):** Keep host ADB strictly on `127.0.0.1:5555` (`ro.adb.secure=1`) over `/dev/qiv_adb`; `QivNetDevice` MUST block guest-originated SSRF traffic targeting host loopback (`127.0.0.0/8`) or link-local (`169.254.0.0/16`) addresses by default.
- **Fixed GPA & IRQ assignments (`common/include/qiv/abi/qiv_bus_abi.h`):** Use reserved `qiv_bus` slots without breaking Phases 1–4: `QIV_DEV_TOUCH = 2` (GSI `10`, vector `0x42`, 64 KiB ring), `QIV_DEV_AUDIO = 3` (GSI `11`, vector `0x43`, 32 KiB ring), `QIV_DEV_NET = 6` (GSI `14`, vector `0x46`, 512 KiB ring), `QIV_DEV_ASG = 4` (GSI `12`, vector `0x44` for `SyncThread` fence IRQs).
- **SPDX, CI, ASan & CodeQL compatibility:** Maintain SPDX boundaries (`tools/check_hygiene.py`), zero `/W4 /WX` warnings, zero `.clang-tidy` warnings, zero CodeQL alerts, ShellCheck-clean LF `.sh` scripts, PSScriptAnalyzer-clean `.ps1` scripts, and 100% green `~[hw]` CI tests without local ANGLE, Vulkan SDK, AOSP, or Digitalis trees.

## Review Focus

1. **Stuck touch/WASD slots, cursor trap, and 360° camera snap-back:** Losing window focus (`WM_KILLFOCUS` / `Alt+Tab` / UAC), toggling `AIM_LOCKED` ↔ `UI_CURSOR_FREE`, or clicking the Dear ImGui HUD MUST immediately release `ClipCursor`, restore cursor visibility, emit clean touch-UP for all active slots (`0..9`), and never leak HUD clicks into Android; continuous mouse drag near screen margins MUST perform atomic lift/re-touch without jumping the camera. *(Pinned in Tasks 1 & 2)*
2. **`qiv_net` host SSRF / socket exhaustion & WASAPI endpoint hot-unplug:** Malicious guest packets targeting `127.0.0.0/8` or `169.254.0.0/16`, truncated IP/TCP/UDP headers, or connection floods (`> kMaxNatSockets`) MUST be dropped cleanly without exhausting host Winsock handles; audio device removal (`AUDCLNT_E_DEVICE_INVALIDATED`) or headless/no-endpoint hosts MUST fall back silently without crashing or busy-spinning. *(Pinned in Task 3)*
3. **Malformed ASTC/ETC2 compressed uploads & integer overflow in GPU transcoder:** Oversized dimensions (`> 8192`), zero dims, truncated byte counts (`src_len < expected_blocks * block_bytes`), or unsupported formats MUST fail cleanly before staging/dispatching compute shaders with zero OOB reads. *(Pinned in Task 4)*
4. **Vulkan↔D3D11 sync hazard, guest `SIGKILL` mid-submit, and non-Vulkan fallback:** Abrupt guest process death while `SyncThread` tracks in-flight fences or `IDXGIKeyedMutex` acquisitions MUST release all handles without deadlocking or causing DXGI `DEVICE_LOST`; systems lacking Vulkan 1.3 or Win32 external memory MUST seamlessly fall back to `AngleBackend` under `--gfx-backend auto`. *(Pinned in Tasks 5 & 7)*
5. **Zygote multi-thread violation, corrupt `berberis.pcache`, and CI portability:** Spawning any thread during `LoadNativeBridge` breaks Zygote; truncated/corrupted `berberis.pcache` blobs on `/data/misc/berberis/` MUST safely invalidate and re-translate; every GitHub Actions workflow MUST pass `~[hw]` with zero local SDK/AOSP/Digitalis dependencies. *(Pinned in Tasks 5, 6, 8 & 9)*

---

## File Structure

- **Task 1 — Paravirt Touch & Keyboard (`qiv_touch`):**
  - `common/include/qiv/abi/qiv_touch_abi.h` — C11/C++23 64-byte `QivInputEvent` / `QivTouchSlot` / `QivTouchControlPage` ABI (`64 KiB` SPSC ring).
  - `host/devices/qiv_touch.{hpp,cpp}` — Host `QivTouchDevice` (`QIV_DEV_TOUCH`, GSI `10`, vector `0x42`).
  - `host/devices/device_set.{hpp,cpp}`, `host/devices/CMakeLists.txt` — Wire `enable_touch` & `touch_device()`.
  - `guest/kernel/drivers/qiv/qiv_touch.c`, `guest/kernel/drivers/qiv/{Kconfig,Makefile}`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` — Built-in `CONFIG_QIV_TOUCH=y` dual `evdev` (`qiv_touch` 10-slot `INPUT_PROP_DIRECT` + `qiv_kbd`).
  - `host/tests/test_abi_c11.c`, `host/tests/test_qiv_touch.cpp` — C11 layout, `~[hw]` framing, and live WHPX `[input][hw]` delivery tests.
- **Task 2 — Win32 Raw Input, 2-State Keymapper & Live Window Control:**
  - `host/input/keymap_profile.{hpp,cpp}` — Pure C++23 JSON keymap parser & bounds validator (WASD stick, aim-lock anchor, Slots 2–9).
  - `host/input/input_mapper.{hpp,cpp}` — Deterministic `UI_CURSOR_FREE` / `AIM_LOCKED` state machine with letterbox inverse transform, atomic 360° edge lift/re-touch, and `release_all()`.
  - `host/input/raw_input_bridge.{hpp,cpp}` — Win32 `RegisterRawInputDevices` + `GetRawInputBuffer` + `ClipCursor` bridge.
  - `host/input/CMakeLists.txt`, `CMakeLists.txt`, `host/app/main.cpp`, `host/shell/imgui_overlay.{hpp,cpp}` — Wire live window input, `--keymap`, `F1` aim-lock toggle, `F2` HUD toggle, and HUD offset below status bar (`y = 44`).
  - `host/tests/test_input_mapper.cpp` — `~[hw]` unit tests pinning every keymapper and focus-loss invariant.
- **Task 3 — Low-Latency Audio (`qiv_audio`) & User-Space Internet Proxy (`qiv_net`):**
  - `common/include/qiv/abi/qiv_audio_abi.h`, `common/include/qiv/abi/qiv_net_abi.h` — C11/C++23 ABIs (`32 KiB` PCM ring, `512 KiB` packet ring).
  - `host/devices/qiv_audio.{hpp,cpp}` — WASAPI `IAudioClient3` (`Pro Audio` MMCSS, 128-frame min period + 10 ms fallback + silent fallback on headless/invalidated device).
  - `host/devices/qiv_net.{hpp,cpp}` — Driverless user-space IPv4 DHCP/ARP/DNS/TCP/UDP NAT proxy with SSRF loopback/link-local filter & max-socket caps.
  - `guest/kernel/drivers/qiv/qiv_audio.c`, `guest/kernel/drivers/qiv/qiv_net.c` — Built-in `/dev/qiv_audio` (zero `CONFIG_SOUND`) and `qiv0` NAPI `net_device`.
  - `host/tests/test_qiv_audio_and_net.cpp` — C11 ABI + `~[hw]` NAT/SSRF/audio-fallback tests + live WHPX `[audio][net][hw]` tests.
- **Task 4 — Host GPU Compute Texture Transcoding (ASTC/ETC2 → BC1/BC3/BC7):**
  - `host/gfx/texture_transcoder.{hpp,cpp}` — D3D11 `cs_5_0` compute shader transcoder (ETC2→BC1/BC3, ASTC 4×4/6×6/8×8→BC7) + strict block-bounds validator & VRAM savings telemetry.
  - `host/gfx/angle_backend.{hpp,cpp}`, `host/gfx/render_thread.cpp`, `guest/android/hardware/qiv/gl/gles2_android.cpp` — Route compressed ASTC/ETC2 uploads through `TextureTranscoder` and advertise `GL_KHR_texture_compression_astc_ldr`.
  - `host/tests/test_texture_transcoder.cpp` — `~[hw]` bounds/overflow tests + `[gfx][transcode][hw]` PSNR ≥ 32 dB & BC VRAM-footprint verification.
- **Task 5 — Switchable Native Vulkan Host Backend & `SyncThread`:**
  - `tools/gen_vk_codecs.ps1`, `common/generated/vk/` — Automated `gfxstream` Khronos XML Vulkan decoder/encoder generation.
  - `host/gfx/vulkan_sync_thread.{hpp,cpp}` — Host `SyncThread` waiting on `VkFence`/timeline semaphores and raising `QIV_DEV_ASG` IRQ `0x44`.
  - `host/gfx/vulkan_backend.{hpp,cpp}` — Switchable Vulkan 1.3 backend (`--gfx-backend auto|angle|vulkan`) using `VK_IMAGE_LAYOUT_GENERAL` + `VK_KHR_external_memory_win32` + `IDXGIKeyedMutex` + atomic submitted serials (zero `vkQueueWaitIdle`, `cpu_readback_count() == 0`).
  - `host/app/main.cpp`, `host/shell/imgui_overlay.{hpp,cpp}` — `--gfx-backend` CLI flag + active backend & transcoder HUD telemetry.
  - `host/tests/test_vulkan_backend.cpp` — `~[hw]` serial/fallback/bounds tests + `[gfx][vulkan][hw]` RTX 3060 zero-copy Vulkan→D3D11 render test.
- **Task 6 (Tier B) — NVMe SSD `J:` AOSP Lab Migration, IDC/Keylayout, Audio HAL, `qiv0` Net & UX Polish:**
  - `tools/setup_phase4_aosp_env.ps1` (add `-NvmeSingleVhdPath` / `J:` NVMe-only mode), `tools/build_aosp16.sh`.
  - `guest/android/device/qiv/qivplayer/{qiv_touch.idc,qiv_kbd.kl,init.qivplayer.rc,qivplayer_x86_64.mk,sepolicy/*}` — Explicit IDC/keylayout, `qiv0` network init, default keep-awake, virtual AC battery status, SELinux rules.
  - `guest/android/hardware/qiv/audio/` — Real AIDL Audio HAL PCM output stream backed by `/dev/qiv_audio`.
- **Task 7 (Tier B) — Guest Vulkan ICD (`vulkan.qiv.so`) & Native Vulkan Test APK:**
  - `guest/android/hardware/qiv/vulkan/` — Android Vulkan 1.3 ICD (`vulkan.qiv.so`) using generated `gfxstream` encoder + `ResourceTracker` + `CommandBufferStagingStream` over `/dev/qiv_asg`.
  - `guest/tests/qiv_vk_test_apk/` — Minimal native Vulkan 1.3 + ASTC/ETC2 compressed texture test APK.
- **Task 8 (Tier B) — Digitalis ARM64 Binary Translation & OpenBook `berberis.pcache`:**
  - `tools/sync_digitalis.sh`, `guest/android/patches/digitalis/` — Reproducible pinned Digitalis + OpenBook (`berberis.pcache`, word-aligned `ClearExecutable`, TBL/TBX, ANAL-200) integration scripts.
  - `guest/android/device/qiv/qivplayer/{qivplayer_x86_64.mk,init.qivplayer.rc}` — `enable_arm64_to_x86_64.mk`, `ro.product.cpu.abilist=x86_64,arm64-v8a`, `libberberis_arm64.so`, `binfmt_misc`.
  - `guest/tests/qiv_arm64_game_apk/` — ARM64-only (`arm64-v8a`) 3D ES 3.0/Vulkan + ASTC/ETC2 + touch/WASD + audio test APK.
- **Task 9 (Tier B) — Phase 5 Gaming Stack Verification Gate & Pro Whole-Branch Code Review:**
  - `host/tests/test_phase5_gaming_stack.cpp` — End-to-end `[phase5][hw]` gate verifying ARM64-only APK install/run, `berberis.pcache` second-launch hit rate, single-threaded Zygote `LoadNativeBridge`, live touch/WASD/360° input latency, BC3/BC7 transcoding, Vulkan zero-copy + ANGLE fallback, audio, NAT+SSRF guard, balloon reclaim, and `<1.0%` idle CPU.

---

## Tier A: Host Subsystems, Linux 6.1 Drivers & Instant GUI Control (Tasks 1–5)

### Task 1: Paravirtual Multi-Touch & Keyboard Transport (`qiv_touch` ABI, Host Device & Linux 6.1 Driver)

**Files:**
- Create: `common/include/qiv/abi/qiv_touch_abi.h`
- Create: `host/devices/qiv_touch.hpp`, `host/devices/qiv_touch.cpp`
- Create: `guest/kernel/drivers/qiv/qiv_touch.c`
- Modify: `host/devices/device_set.hpp`, `host/devices/device_set.cpp`, `host/devices/CMakeLists.txt`
- Modify: `guest/kernel/drivers/qiv/Kconfig`, `guest/kernel/drivers/qiv/Makefile`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`, `guest/kernel/scripts/build_kernel.sh`
- Modify: `host/tests/test_abi_c11.c`, `host/tests/CMakeLists.txt`
- Test: `host/tests/test_qiv_touch.cpp`

**Interfaces:**
- Consumes: `QivBus::register_device(QIV_DEV_TOUCH, ...)`, `QivBus::raise_device_irq()`, `SpscRingView`, `QIV_DEV_TOUCH = 2` (GSI `10`, vector `0x42`).
- Produces:
  - `common/include/qiv/abi/qiv_touch_abi.h`:
    - `QIV_TOUCH_MAGIC = 0x51544348u ("QTCH")`, `QIV_TOUCH_VERSION = 1u`, `QIV_TOUCH_MAX_SLOTS = 10u`, `QIV_TOUCH_ABS_MAX = 32767u`, `QIV_TOUCH_RING_TOTAL_SIZE = 65536u` (64 KiB single host→guest ring + 4 KiB control page).
    - `QivTouchSlot` (16 B: `int32_t tracking_id` (`-1` = UP, `>= 0` = active), `uint16_t x`, `uint16_t y`, `uint16_t pressure`, `uint16_t touch_major`, `uint32_t reserved`).
    - `QivInputEvent` (192 B fixed packet: `uint32_t kind` (`1 = TOUCH_FRAME`, `2 = KEY`, `3 = SCROLL`), `uint32_t slot_mask`, `uint64_t timestamp_us`, `uint32_t key_code`, `int32_t key_value`, `int32_t scroll_x`, `int32_t scroll_y`, `QivTouchSlot slots[10]`).
  - `host/devices/qiv_touch.hpp`:
    - `QivTouchDevice::create(QivBus&)`
    - `void start()`, `void stop()`
    - `bool push_touch_frame(uint32_t active_mask, std::span<const QivTouchSlot, 10> slots, uint64_t timestamp_us) noexcept`
    - `bool push_key_event(uint32_t linux_keycode, int32_t value, uint64_t timestamp_us) noexcept`
    - `bool push_scroll_event(int32_t delta_x, int32_t delta_y, uint64_t timestamp_us) noexcept`
    - `uint64_t events_pushed() const noexcept`, `uint64_t events_dropped() const noexcept`
  - `DeviceSetConfig::enable_touch`, `DeviceSet::touch_device() const noexcept`.

- [ ] **Step 1: Add C11 ABI assertions (`test_abi_c11.c`) and failing `[input]` unit + live WHPX tests (`test_qiv_touch.cpp`)**
  - Assert `sizeof(QivTouchSlot) == 16`, `sizeof(QivInputEvent) == 192`, `QIV_TOUCH_MAX_SLOTS == 10`, and `QIV_TOUCH_ABS_MAX == 32767` in C11 and C++23.
  - Add `~[hw]` tests verifying ring bounds clamping (`x/y > 32767` rejected/clamped), full-ring drop counter (non-blocking), and clean `release_all` frame encoding.
  - Add live WHPX `[input][hw]` test booting Linux 6.1, waiting for `/dev/input/event*` (`qiv_touch` and `qiv_kbd`), pushing a 2-finger MT frame (Slot 0 down + Slot 1 down + Slot 0 up + Slot 1 up) and a `KEY_ENTER` press/release, verifying guest `evdev` receives exact `ABS_MT_SLOT`/`ABS_MT_TRACKING_ID`/`ABS_MT_POSITION_X`/`EV_KEY` events with `< 1.0%` idle host CPU and `0` HLT exits.
- [ ] **Step 2: Run `[input]` tests to verify RED**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`qiv_touch_abi.h` / `QivTouchDevice` missing).
- [ ] **Step 3: Implement `qiv_touch_abi.h`, `QivTouchDevice`, `DeviceSet` wiring, and Linux 6.1 `qiv_touch.c`**
  - In `host/devices/qiv_touch.cpp`: lock-free/mutex-guarded producer writing 192-byte `QivInputEvent`s into the host→guest SPSC ring and pulsing `QivBus::raise_device_irq()` (`WHvCreateTrigger`, vector `0x42`) without spinning any host thread.
  - In `guest/kernel/drivers/qiv/qiv_touch.c`: register `qiv_touch` (`INPUT_PROP_DIRECT`, `input_mt_init_slots(dev, 10, INPUT_MT_DIRECT)`, `ABS_MT_POSITION_X/Y` `[0, 32767]`, `BTN_TOUCH`) and `qiv_kbd` (`EV_KEY` standard keys + Android nav keys `KEY_BACK`, `KEY_HOMEPAGE`, `KEY_APPSELECT`, `KEY_POWER`, `KEY_VOLUMEUP/DOWN`); drain ring in threaded IRQ / workqueue and emit `input_mt_sync_frame()` + `input_sync()`. Add `CONFIG_QIV_TOUCH=y` to `linux-6.1-qiv-x86_64.fragment` and `REQUIRED_Y` in `build_kernel.sh`.
- [ ] **Step 4: Rebuild `build/guest/bzImage` (0 warnings) and run tests to verify GREEN**
  - Run: `.\tools\wsl-kernel.ps1; .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[input]"`
  - Expected: PASS (C11 ABI, `~[hw]` tests, and live WHPX `evdev` delivery test all green; `< 1.0%` idle host CPU).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add qiv_touch ABI, host device, and Linux 6.1 multi-touch/kbd evdev driver"`

---

### Task 2: Win32 Raw Input, 2-State Gaming Keymapper & Instant Interactive Window Control

**Files:**
- Create: `host/input/CMakeLists.txt`
- Create: `host/input/keymap_profile.hpp`, `host/input/keymap_profile.cpp`
- Create: `host/input/input_mapper.hpp`, `host/input/input_mapper.cpp`
- Create: `host/input/raw_input_bridge.hpp`, `host/input/raw_input_bridge.cpp`
- Modify: `CMakeLists.txt`, `host/app/CMakeLists.txt`, `host/app/main.cpp`, `host/shell/imgui_overlay.hpp`, `host/shell/imgui_overlay.cpp`, `host/tests/CMakeLists.txt`
- Test: `host/tests/test_input_mapper.cpp`

**Interfaces:**
- Consumes: `QivTouchDevice` (Task 1), `Win32Window::set_wndproc_hook()`, `ImGuiOverlay::wndproc()`, `D3D11Compositor` aspect-ratio letterbox math.
- Produces:
  - `qiv::input::KeymapProfile`: `load_from_json(std::string_view json)` / `default_fps_profile()`, fields: `toggle_aim_vk`, `wasd_center_x/y`, `wasd_radius`, `aim_anchor_x/y`, `aim_sensitivity`, `aim_margin`, `std::array<KeyTapBinding, 8> slot_bindings` (Slots `2..9`).
  - `qiv::input::InputMapper`:
    - `enum class InputMode { UiCursorFree, AimLocked };`
    - `void set_viewport(uint32_t win_w, uint32_t win_h, uint32_t guest_w, uint32_t guest_h) noexcept`
    - `void set_mode(InputMode mode, uint64_t now_us)`
    - `void on_mouse_button(int button, bool down, int32_t client_x, int32_t client_y, uint64_t now_us)`
    - `void on_mouse_move(int32_t client_x, int32_t client_y, uint64_t now_us)`
    - `void on_raw_mouse_delta(int32_t dx, int32_t dy, uint64_t now_us)`
    - `void on_mouse_wheel(int32_t delta_y, int32_t client_x, int32_t client_y, uint64_t now_us)`
    - `void on_key(uint32_t win_vk, uint16_t scancode, bool extended, bool down, uint64_t now_us)`
    - `void release_all(uint64_t now_us)` — emits clean UP for every active touch slot (`0..9`) and held key.
  - `qiv::input::RawInputBridge`: Win32 `RegisterRawInputDevices` (`RIM_TYPEMOUSE` + `RIM_TYPEKEYBOARD`), batched `GetRawInputBuffer`, safe `ClipCursor` + cursor hide in `AimLocked` only, automatic unclip + `release_all()` on `WM_KILLFOCUS` / `WM_ACTIVATE(WA_INACTIVE)` / destructor.

- [ ] **Step 1: Write failing `~[hw]` tests (`host/tests/test_input_mapper.cpp`)**
  - Pin **Review Focus #1**:
    1. Letterbox coordinate transform maps client pixel `(x, y)` inside a 16:9 guest in a 4:3 window accurately to `[0, 32767]` and ignores clicks inside black letterbox bars.
    2. `UI_CURSOR_FREE`: mouse down/move/up drives Slot 0 cleanly; keyboard events map Win32 VKs (`Esc -> KEY_BACK`, `Home -> KEY_HOMEPAGE`, ASCII keys, arrows) to `qiv_kbd`.
    3. `AIM_LOCKED`: simultaneous `W+D` produces normalized 45° vector on Slot 0 (`hypot == wasd_radius`); large raw mouse delta exceeding `aim_margin` emits **atomic lift (`tracking_id = -1`) -> recenter (`new tracking_id`, anchor)** sequence on Slot 1 with zero snap-back; hotkeys fire independently on Slots `2..9`.
    4. `release_all()` on `WM_KILLFOCUS` or mode switch emits UP for every held slot and key (0 stuck slots).
    5. Malformed/oversized JSON keymaps (`> 256 KiB`, out-of-range coords, NaN/Inf) fail cleanly with `std::unexpected`.
- [ ] **Step 2: Run `[input]` tests to verify RED**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`keymap_profile.hpp` / `input_mapper.hpp` missing).
- [ ] **Step 3: Implement `KeymapProfile`, `InputMapper`, `RawInputBridge`, and wire into `qivplayer.exe` + `ImGuiOverlay`**
  - In `host/app/main.cpp`: chain `ImGuiOverlay::wndproc` BEFORE `RawInputBridge` and check `ImGui::GetIO().WantCaptureMouse` / `WantCaptureKeyboard` in `UI_CURSOR_FREE` so clicking HUD buttons/checkboxes never injects touches into Android (**Review Focus #1**); add `--keymap <path>` CLI option and `F2` HUD show/hide toggle; position HUD initially at `(16, 44)` (below the 36 px Android status bar) and display active input mode (`UI Cursor` vs `AIM LOCKED [F1]`) + active touch count.
- [ ] **Step 4: Build, run `~[hw]` + `clang-tidy` + full `ci-check.ps1`, and smoke-test live Android 16 mouse/keyboard control**
  - Run: `.\tools\ci-check.ps1`
  - Expected: PASS (all `[input]` tests green, 0 `/W4 /WX` warnings, 0 `clang-tidy` warnings).
  - **Live usability milestone:** Existing Phase 4 AOSP 16 image + rebuilt `bzImage` now responds immediately to host mouse clicks, swipe-up app drawer, Settings navigation, keyboard typing, and `F1` aim-lock!
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add Win32 Raw Input, 2-state gaming keymapper, and live window GUI control"`

---

### Task 3: Low-Latency Audio (`qiv_audio` + WASAPI `IAudioClient3`) & User-Space Internet Proxy (`qiv_net`)

**Files:**
- Create: `common/include/qiv/abi/qiv_audio_abi.h`, `common/include/qiv/abi/qiv_net_abi.h`
- Create: `host/devices/qiv_audio.hpp`, `host/devices/qiv_audio.cpp`
- Create: `host/devices/qiv_net.hpp`, `host/devices/qiv_net.cpp`
- Create: `guest/kernel/drivers/qiv/qiv_audio.c`, `guest/kernel/drivers/qiv/qiv_net.c`
- Modify: `host/devices/device_set.hpp`, `host/devices/device_set.cpp`, `host/devices/CMakeLists.txt`
- Modify: `guest/kernel/drivers/qiv/Kconfig`, `guest/kernel/drivers/qiv/Makefile`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`, `guest/kernel/scripts/build_kernel.sh`
- Modify: `host/app/main.cpp`, `host/tests/test_abi_c11.c`, `host/tests/CMakeLists.txt`
- Test: `host/tests/test_qiv_audio_and_net.cpp`

**Interfaces:**
- Consumes: `QivBus::register_device(QIV_DEV_AUDIO, ...)` (GSI `11`, vector `0x43`), `QivBus::register_device(QIV_DEV_NET, ...)` (GSI `14`, vector `0x46`), `SpscRingView`.
- Produces:
  - `common/include/qiv/abi/qiv_audio_abi.h`: `QIV_AUDIO_MAGIC = 0x51415544u ("QAUD")`, `QIV_AUDIO_SAMPLE_RATE = 48000u`, `QIV_AUDIO_CHANNELS = 2u`, `QIV_AUDIO_RING_TOTAL_SIZE = 32768u`, `QivAudioControlPage` (state `{STOPPED, RUNNING}`, `sample_rate`, `channels`, `format`, `period_frames`, `underrun_count`).
  - `host/devices/qiv_audio.hpp`: `QivAudioDevice::create(QivBus&, const QivAudioConfig&)` (`enable_wasapi`, `prefer_low_latency = true`), `active_period_frames()`, `underrun_count()`, `using_silent_sink()`.
  - `common/include/qiv/abi/qiv_net_abi.h`: `QIV_NET_MAGIC = 0x514E4554u ("QNET")`, `QIV_NET_MTU = 1500u`, `QIV_NET_MAX_FRAME = 1536u`, `QIV_NET_RING_TOTAL_SIZE = 524288u` (256 KiB TX + 256 KiB RX), `QivNetFrameHeader` (8 B: `uint32_t frame_len`, `uint32_t flags`).
  - `host/devices/qiv_net.hpp`: `QivNetDevice::create(QivBus&, const QivNetConfig&)` (`block_host_loopback = true`, `max_nat_sockets = 256u`, `guest_ip = 10.0.2.15`, `gateway_ip = 10.0.2.2`, `dns_ip = 10.0.2.3`), `dropped_ssrf_packets()`, `active_sockets()`.
  - `DeviceSetConfig::enable_audio`, `DeviceSetConfig::enable_net`.

- [ ] **Step 1: Add C11 ABI checks (`test_abi_c11.c`) and failing `[audio]` / `[net]` unit + live WHPX tests (`test_qiv_audio_and_net.cpp`)**
  - Pin **Review Focus #2**:
    1. `~[hw]` NAT packet tests: malformed/truncated Ethernet/IPv4/TCP/UDP headers dropped cleanly; guest packets targeting `127.0.0.1`, `127.1.2.3`, or `169.254.169.254` increment `dropped_ssrf_packets()` and NEVER open a host socket; opening `> max_nat_sockets` drops excess cleanly without leaking Winsock handles.
    2. `~[hw]` Audio period negotiation & silent-sink fallback tests: verifies `128`-frame `IAudioClient3` min period selection when supported, clean fallback to 10 ms period on `AUDCLNT_E_ENGINE_PERIODICITY_LOCKED`, and clean transition to silent drain on `AUDCLNT_E_DEVICE_INVALIDATED` with 0% idle CPU.
    3. Live WHPX `[audio][net][hw]` test: boots Linux 6.1, writes a 100 ms 440 Hz 48 kHz stereo PCM buffer to `/dev/qiv_audio` (asserts clean drain, 0 errors), brings up `qiv0` via DHCP (`10.0.2.15`), verifies SSRF block to `127.0.0.1` from guest, and verifies `< 1.0%` idle host CPU + `0` HLT exits.
- [ ] **Step 2: Run `[audio],[net]` tests to verify RED**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`qiv_audio_abi.h` / `qiv_net_abi.h` missing).
- [ ] **Step 3: Implement `qiv_audio` (host WASAPI `IAudioClient3` + guest `/dev/qiv_audio`) and `qiv_net` (host user-space NAT proxy + guest `qiv0` NAPI netdev)**
  - Keep `CONFIG_SOUND` disabled in `linux-6.1-qiv-x86_64.fragment` (`REQUIRED_N`) while adding `CONFIG_QIV_AUDIO=y` and `CONFIG_QIV_NET=y` to `REQUIRED_Y`.
  - In `host/devices/qiv_audio.cpp`: link `avrt.lib` / `ole32.lib`, use `AvSetMmThreadCharacteristicsW(L"Pro Audio")` only while stream is `RUNNING`, sleep on doorbell event at 0% CPU when `STOPPED`, and gracefully drop to silent drain when running headless or if endpoint is unplugged (**Review Focus #2**).
  - In `host/devices/qiv_net.cpp`: implement ARP responder (`10.0.2.2`, `10.0.2.3`), minimal DHCP server (`10.0.2.15/24`), DNS UDP forwarder, and non-blocking Winsock2 TCP/UDP NAT table with `WSAEventSelect` + `WaitForMultipleObjects` (0% idle CPU), idle timeout eviction, `max_nat_sockets` cap, and mandatory SSRF destination blocklist (`127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`).
- [ ] **Step 4: Rebuild `build/guest/bzImage` (0 warnings) and run `[audio],[net]` + `ci-check.ps1` to verify GREEN**
  - Run: `.\tools\wsl-kernel.ps1; .\tools\ci-check.ps1`
  - Expected: PASS (all `[audio]`/`[net]` unit + live WHPX tests green, 0 `/W4 /WX` warnings, 0 `clang-tidy` warnings, `< 1.0%` idle CPU).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add qiv_audio WASAPI IAudioClient3 and driverless qiv_net user-space NAT proxy"`

---

### Task 4: Host GPU Compute Texture Transcoding (ASTC / ETC2 → BC1 / BC3 / BC7)

**Files:**
- Create: `host/gfx/texture_transcoder.hpp`, `host/gfx/texture_transcoder.cpp`
- Modify: `host/gfx/CMakeLists.txt`, `host/gfx/angle_backend.hpp`, `host/gfx/angle_backend.cpp`, `host/gfx/render_thread.cpp`
- Modify: `guest/android/hardware/qiv/gl/gles2_android.cpp`, `host/tests/CMakeLists.txt`
- Test: `host/tests/test_texture_transcoder.cpp`

**Interfaces:**
- Consumes: `ID3D11Device` / `ID3D11DeviceContext` (`AngleBackend::angle_device_`), `D3DCompile` (`cs_5_0`), `common/include/qiv/gfx/pixel_bounds.hpp`.
- Produces:
  - `qiv::gfx::CompressedTexFormat` enum (`Etc2Rgb8`, `Etc2Srgb8`, `Etc2Rgba8Eac`, `Etc2Srgb8Alpha8Eac`, `Astc4x4`, `Astc6x6`, `Astc8x8` + sRGB variants).
  - `qiv::gfx::validate_compressed_upload(uint32_t gl_internalformat, uint32_t width, uint32_t height, uint32_t image_size)` -> `std::expected<CompressedTexPlan, std::string>` (pure C++23, zero D3D11 deps, checks dims `1..8192`, block counts, overflow-safe `expected_bytes <= image_size`).
  - `qiv::gfx::TextureTranscoder`:
    - `static std::expected<std::unique_ptr<TextureTranscoder>, std::string> create(ID3D11Device* device)`
    - `std::expected<TranscodedTexture, std::string> transcode(ID3D11DeviceContext* ctx, const CompressedTexPlan& plan, const void* src_bytes, size_t src_len)` -> returns `DXGI_FORMAT_BC1_UNORM` / `BC3_UNORM` / `BC7_UNORM` (or `_SRGB`) `ID3D11Texture2D` (never uncompressed RGBA8 — **Pitfall #4**!).
    - `uint64_t transcoded_count() const noexcept`, `uint64_t vram_saved_bytes() const noexcept`.

- [ ] **Step 1: Write failing `~[hw]` bounds tests and `[gfx][transcode][hw]` GPU tests (`host/tests/test_texture_transcoder.cpp`)**
  - Pin **Review Focus #3**: `validate_compressed_upload()` rejects `width=0`, `width=16384`, `image_size < expected_bytes`, integer-overflowing `width*height`, and unknown compressed enums.
  - Pin **Pitfall #4**: GPU test transcodes synthetic ETC2 RGB8 (64×64), ETC2 RGBA8 EAC (64×64), and ASTC 4×4 & 8×8 LDR (64×64) compressed blocks via `TextureTranscoder::transcode()`, asserts output `D3D11_TEXTURE2D_DESC::Format` is `DXGI_FORMAT_BC1_UNORM` / `BC3_UNORM` / `BC7_UNORM` (NOT `R8G8B8A8_UNORM`), asserts `vram_saved_bytes() > 0` (≥ 75% VRAM reduction vs RGBA8), and verifies decoded reference PSNR ≥ 32 dB!
- [ ] **Step 2: Run `[transcode]` tests to verify RED**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`texture_transcoder.hpp` missing).
- [ ] **Step 3: Implement `TextureTranscoder` HLSL `cs_5_0` compute pipelines and wire into `AngleBackend` / `render_thread.cpp`**
  - Implement clean HLSL `cs_5_0` compute shaders (one 4×4 block per thread) decoding ETC2/EAC/ASTC LDR blocks into registers and encoding directly into BC1 (64-bit), BC3 (128-bit), or BC7 Mode 6 (128-bit) blocks in a `RWByteAddressBuffer` -> `CopySubresourceRegion` into a `DXGI_FORMAT_BC*_UNORM` texture on GPU (zero CPU decompression and zero RGBA8 VRAM allocation!).
  - Wire `rt_glCompressedTexImage2D` / `rt_glCompressedTexSubImage2D` in `host/gfx/render_thread.cpp` to transcode ASTC/ETC2 inputs into ANGLE BC1/BC3/BC7 textures (`GL_EXT_texture_compression_s3tc` / `GL_EXT_texture_compression_bptc`) and advertise `GL_KHR_texture_compression_astc_ldr` in `guest/android/hardware/qiv/gl/gles2_android.cpp`.
- [ ] **Step 4: Build and run `[gfx]` + `ci-check.ps1` to verify GREEN**
  - Run: `.\tools\ci-check.ps1`
  - Expected: PASS (all `[transcode]` & `[angle]` tests green, 0 warnings, VRAM saved > 0, PSNR ≥ 32 dB).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add D3D11 GPU compute ASTC/ETC2 to BC1/BC3/BC7 texture transcoder"`

---

### Task 5: Switchable Native Vulkan Host Backend (`VulkanBackend`, `VkDecoder` Codegen & `SyncThread`)

**Files:**
- Create: `tools/gen_vk_codecs.ps1`
- Generate: `common/generated/vk/` (via `gfxstream` Khronos XML cereal generator — **Pitfall #2**)
- Create: `host/gfx/vulkan_sync_thread.hpp`, `host/gfx/vulkan_sync_thread.cpp`
- Create: `host/gfx/vulkan_backend.hpp`, `host/gfx/vulkan_backend.cpp`
- Modify: `host/gfx/CMakeLists.txt`, `host/devices/qiv_asg.hpp`, `host/devices/qiv_asg.cpp`, `host/app/main.cpp`, `host/shell/imgui_overlay.hpp`, `host/shell/imgui_overlay.cpp`, `host/tests/CMakeLists.txt`
- Test: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: `probe_dxgi_vulkan_interop()` (`host/gfx/interop_probe.hpp`), `FramePresenter` (`host/gfx/angle_backend.hpp`), `QivAsgDevice` (`host/devices/qiv_asg.hpp`), `TextureTranscoder` (Task 4), `J:\DevDrive\qiv-deps\gfxstream\scripts\generate-gfxstream-vulkan.sh`.
- Produces:
  - `QivAsgDevice::signal_sync_irq(uint64_t sync_id)` — fires `QIV_DEV_ASG` IRQ `0x44` via `WHvCreateTrigger` for async Vulkan fence completions.
  - `qiv::gfx::VulkanSyncThread`:
    - `enqueue_fence(VkFence fence, uint64_t sync_id, uint64_t submitted_serial, std::function<void()> on_complete)`
    - `uint64_t completed_serial() const noexcept` — atomic monotonic serial (zero `vkQueueWaitIdle`! **Pitfall #7**).
    - `void stop()` — cancels/drains cleanly without deadlocking even on guest `SIGKILL` (**Review Focus #4**).
  - `qiv::gfx::GfxBackendChoice` (`Auto`, `Angle`, `Vulkan`) + `resolve_gfx_backend(GfxBackendChoice requested, bool vulkan_interop_ok)` (pure `~[hw]` selector).
  - `qiv::gfx::VulkanBackend`:
    - `static std::expected<std::unique_ptr<VulkanBackend>, std::string> create(ID3D11Device* ui_device, LUID adapter_luid, FramePresenter* presenter, QivAsgDevice* asg_device)` — loads `vulkan-1.dll` dynamically (zero compile-time Vulkan SDK link dependency on CI — **Review Focus #5**!).
    - Zero-copy shared `VkImage` ↔ `ID3D11Texture2D` `ColorBuffer` allocation strictly transitioning from `VK_IMAGE_LAYOUT_GENERAL` (**Pitfall #7**) with `IDXGIKeyedMutex` + `FramePresenter::publish()` (`cpu_readback_count() == 0`).
    - `create_session_factory()` multiplexing ANGLE GLES + `VkDecoder` ASG streams cleanly.
  - `qivplayer.exe` CLI: `--gfx-backend <auto|angle|vulkan>`, HUD displays active graphics backend (`ANGLE D3D11` vs `Native Vulkan 1.3`) + transcoded texture count / VRAM saved.

- [ ] **Step 1: Write failing `~[hw]` tests and `[gfx][vulkan][hw]` RTX 3060 tests (`host/tests/test_vulkan_backend.cpp`)**
  - Pin **Review Focus #4 & #5**:
    1. `~[hw]` tests: `resolve_gfx_backend(Auto, false)` cleanly selects `Angle`; `resolve_gfx_backend(Auto, true)` selects `Vulkan`; `VulkanSyncThread` monotonic `completed_serial()` ordering and non-deadlocking `stop()` under abrupt teardown; malformed Vulkan wire packet length/opcode rejection.
    2. `[gfx][vulkan][hw]` RTX 3060 test: creates `VulkanBackend` matching `D3D11SwapChain` LUID, allocates a shared DXGI↔Vulkan `ColorBuffer` initialized from `VK_IMAGE_LAYOUT_GENERAL`, submits a real Vulkan render pass clearing to distinct top/bottom colors (RED top / BLUE bottom) via `SyncThread` fence (asserting `completed_serial() >= 1` with zero `vkQueueWaitIdle`), publishes to `FramePresenter`, composites via `D3D11Compositor`, verifies exact top-down pixels and `cpu_readback_count() == 0`, and verifies clean `SIGKILL` teardown with 0 leaked Vulkan handles!
- [ ] **Step 2: Run `[vulkan]` tests to verify RED**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`vulkan_backend.hpp` / `vulkan_sync_thread.hpp` missing).
- [ ] **Step 3: Add `tools/gen_vk_codecs.ps1`, implement `VulkanSyncThread`, `VulkanBackend`, `QivAsgDevice::signal_sync_irq`, and wire `--gfx-backend` into `main.cpp` + `ImGuiOverlay`**
  - Dynamically load `vulkan-1.dll` (matching `interop_probe.cpp`) so `windows-2022` CI builds and runs `~[hw]` with zero Vulkan SDK requirement (**Review Focus #5**).
  - Never call `vkQueueWaitIdle` or `VK_IMAGE_LAYOUT_UNDEFINED` on imported DXGI textures (**Pitfall #7**).
- [ ] **Step 4: Build and run `[vulkan]` + full `.\tools\ci-check.ps1` to verify GREEN**
  - Run: `.\tools\ci-check.ps1`
  - Expected: PASS (all Tier A tests, `/W4 /WX`, `clang-tidy`, Linux ASan/UBSan, and Phase 1–4 gates 100% green).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add switchable native Vulkan backend, SyncThread, and DXGI-Vulkan zero-copy presentation"`

---

## Mandatory User Checkpoint: Tier A Complete → Prepare NVMe SSD `J:` for Tier B

> **STOP AND CHECKPOINT WITH USER HERE:**
> 1. Confirm Tier A (`Tasks 1–5`) passed `.\tools\ci-check.ps1` and let the user preview live interactive mouse/touch/keyboard GUI control, audio, networking, and `--gfx-backend vulkan` on the existing AOSP 16 image.
> 2. Ask the user to manually free up space on NVMe SSD drive `J:` (target ≥ 420 GB free on `J:` for single-NVMe AOSP 16 `src/` + `out/`, retiring `D:\qiv-aosp\aosp16.vhdx` HDD completely) and confirm when ready to begin Tier B.

---

## Tier B: NVMe SSD AOSP 16 Migration, Guest Gaming HALs, Digitalis ARM64 & Phase 5 Gate (Tasks 6–9)

### Task 6: NVMe SSD `J:` AOSP Lab Migration + Guest IDC/Keylayout, Audio HAL, `qiv0` Net & UX Polish

**Files:**
- Modify: `tools/setup_phase4_aosp_env.ps1`, `tools/build_aosp16.sh`
- Create: `guest/android/device/qiv/qivplayer/qiv_touch.idc`, `guest/android/device/qiv/qivplayer/qiv_kbd.kl`
- Create: `guest/android/hardware/qiv/audio/{qiv_audio_hal.hpp,qiv_audio_hal.cpp,Android.bp}`
- Modify: `guest/android/device/qiv/qivplayer/{qivplayer_x86_64.mk,init.qivplayer.rc,ueventd.qivplayer.rc,sepolicy/file_contexts,sepolicy/device.te,sepolicy/qiv_hal.te}`
- Modify: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `qiv_touch_abi.h` (Task 1), `qiv_audio_abi.h` & `qiv_net_abi.h` (Task 3).
- Produces:
  - NVMe-only `setup_phase4_aosp_env.ps1` flow targeting `J:\qiv-aosp\aosp16.vhdx` (verifying `BusType == NVMe`, zero HDD dependency).
  - `/vendor/usr/idc/qiv_touch.idc` (`touch.deviceType = touchScreen`, `touch.orientationAware = 1`) and `/vendor/usr/keylayout/qiv_kbd.kl`.
  - Vendor AIDL Audio HAL PCM output sink writing 48 kHz stereo frames directly to `/dev/qiv_audio` (replacing Phase 4 stub sink).
  - `init.qivplayer.rc` bringing up `qiv0` (`10.0.2.15/24`, gw `10.0.2.2`, dns `10.0.2.3`), setting fresh-boot `screen_off_timeout = 2147483647` keep-awake, and configuring virtual AC-powered 100% battery status (replacing the `?` status bar icon).

- [ ] **Step 1: Add `~[hw]` unit tests in `test_android_hal_logic.cpp` for `qiv_audio_hal` PCM framing, IDC syntax, and `qiv0` init config validation**
- [ ] **Step 2: Run `[hal]` tests to verify RED**
  - Run: `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal]"`
  - Expected: FAIL (`qiv_audio_hal.hpp` missing).
- [ ] **Step 3: Implement NVMe-only `J:` lab script updates, IDC/keylayout, AIDL Audio HAL PCM sink, `qiv0` init, keep-awake, and virtual AC battery status**
  - Keep all `.sh` files ShellCheck-clean (LF) and `.ps1` files PSScriptAnalyzer-clean (**Review Focus #5**).
- [ ] **Step 4: Run `.\tools\ci-check.ps1` and incremental NVMe `vendorimage` build check**
  - Expected: PASS (`[hal]` tests green, 0 hygiene/ShellCheck/PSScriptAnalyzer warnings).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add NVMe AOSP lab config, Android touch IDC, AIDL Audio HAL, qiv0 net, and UX polish"`

---

### Task 7: Guest Android Vulkan 1.3 ICD (`vulkan.qiv.so`) & Native Vulkan Test APK

**Files:**
- Create: `guest/android/hardware/qiv/vulkan/{vulkan_qiv_icd.cpp,resource_tracker_qiv.hpp,Android.bp}`
- Create: `guest/tests/qiv_vk_test_apk/{Android.bp,AndroidManifest.xml,jni/main.cpp}`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`, `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `common/generated/vk/` (Task 5), `guest/libs/qiv_gfx/qiv_asg_client.*`, `guest/android/hardware/qiv/gralloc/qiv_gralloc_handle.h`.
- Produces:
  - `/vendor/lib64/hw/vulkan.qiv.so` implementing Android Vulkan 1.3 ICD (`HAL_MODULE_INFO_SYM` / `vk_icdGetInstanceProcAddr`, `VK_ANDROID_native_buffer`, `VK_KHR_timeline_semaphore`, ASTC/ETC2 format advertising routed to host `TextureTranscoder`, `QivAsgClient` command stream + `SyncThread` fence wait).
  - `qivplayer_x86_64.mk` additions: `ro.hardware.vulkan=qiv`, `android.hardware.vulkan.level-1.xml`, `android.hardware.vulkan.version-1_3.xml`, `vulkan.qiv`, `QivVkTestApk`.
  - `qiv_vk_test_apk.apk`: native Vulkan 1.3 APK rendering a recognizable split-color frame + ASTC/ETC2 compressed texture through `vulkan.qiv.so`.

- [ ] **Step 1: Add `~[hw]` unit tests in `test_android_hal_logic.cpp` for `resource_tracker_qiv` handle tracking, `VK_ANDROID_native_buffer` Gralloc `hostHandle` resolution, and ASTC/ETC2 feature flag reporting**
- [ ] **Step 2: Run `[hal]` tests to verify RED**
  - Run: `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal]"`
  - Expected: FAIL (`resource_tracker_qiv.hpp` missing).
- [ ] **Step 3: Implement `vulkan.qiv.so` ICD, `QivVkTestApk`, and wire into `qivplayer_x86_64.mk`**
  - Use generated `gfxstream` Vulkan encoders (**Pitfall #2**); never hand-write per-command Vulkan wire serializers.
- [ ] **Step 4: Build `vendorimage` + `QivVkTestApk` on NVMe `J:`, run `ci-check.ps1` and verify Vulkan APK renders zero-copy**
  - Expected: PASS (0 warnings, `vulkan.qiv.so` loads cleanly in Android 16, `QivVkTestApk` renders with `cpu_readback_count() == 0`).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): add Android Vulkan 1.3 ICD (vulkan.qiv.so) and native Vulkan test APK"`

---

### Task 8: Digitalis ARM64 Binary Translation (`libberberis_arm64.so`) & OpenBook `berberis.pcache`

**Files:**
- Create: `tools/sync_digitalis.sh`
- Create: `guest/android/patches/digitalis/{apply_digitalis_patches.sh,README.md}` (reproducible patch application for OpenBook `berberis.pcache`, word-aligned `ClearExecutable`, TBL/TBX lowering, ANAL-200 MRS/FP fixes)
- Create: `guest/tests/qiv_arm64_game_apk/{Android.bp,AndroidManifest.xml,jni/main.cpp}` (strictly `arm64-v8a`-only native 3D + ASTC/ETC2 + WASD/touch + audio test APK)
- Modify: `tools/build_aosp16.sh`, `guest/android/device/qiv/qivplayer/{qivplayer_x86_64.mk,init.qivplayer.rc,BoardConfig.mk}`

**Interfaces:**
- Consumes: Pinned `android16-qpr2-release` AOSP 16 tree on NVMe `J:`, `DigitalisX64/platform_frameworks_libs_binary_translation` (Apache-2.0, staged outside Git repo).
- Produces:
  - `qivplayer_x86_64.mk` inheriting `enable_arm64_to_x86_64.mk`, setting `ro.product.cpu.abilist=x86_64,arm64-v8a`, `ro.product.cpu.abilist64=x86_64,arm64-v8a`, `ro.dalvik.vm.native.bridge=libberberis_arm64.so`, and shipping 57 guest NDK proxy libraries.
  - `init.qivplayer.rc` mounting `/proc/sys/fs/binfmt_misc`, registering ARM64 ELF handler, and creating `/data/misc/berberis` (`0771 system system`) for persistent `berberis.pcache`.
  - `qiv_arm64_game_apk.apk` (verified `arm64-v8a`-only via `aapt2`/`unzip -l` — zero `x86_64` `.so` inside APK!): exercises ARM64 NEON/TBL/FP codegen, ASTC/ETC2 texture sampling, WASD + 360° touch camera response (logging received coordinates), and 48 kHz audio playback via Android `AudioTrack`/`AAudio`.

- [ ] **Step 1: Author `tools/sync_digitalis.sh`, `guest/android/patches/digitalis/apply_digitalis_patches.sh`, and `qiv_arm64_game_apk`**
  - Verify `sync_digitalis.sh` pins an exact Digitalis commit SHA (reproducible builds!) and stages Digitalis strictly inside `/mnt/aosp/src` on NVMe `J:` (zero external source committed to Git).
  - Verify OpenBook patch enforces single-threaded `LoadNativeBridge` in Zygote (**Pitfall #6**) and validates `berberis.pcache` magic/checksum so corrupt cache files safely regenerate (**Review Focus #5**).
- [ ] **Step 2: Run ShellCheck, hygiene check, and dry-run patch verification**
  - Run: `wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"`
  - Expected: PASS (0 ShellCheck / hygiene warnings).
- [ ] **Step 3: Sync Digitalis, apply OpenBook patches, and build updated AOSP 16 images + `qiv_arm64_game_apk.apk` on NVMe `J:`**
  - Run: `wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/sync_digitalis.sh && bash tools/build_aosp16.sh -j 12"`
  - Expected: `system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, `qiv_vk_test_apk.apk`, and `qiv_arm64_game_apk.apk` staged cleanly to `J:\DevDrive\qiv-deps\stage\aosp16\`.
- [ ] **Step 4: Verify Zygote single-threaded `LoadNativeBridge` (`Threads: 1`), `ro.product.cpu.abilist`, and ARM64 APK cold + warm (`berberis.pcache`) execution**
  - Expected: `adb install qiv_arm64_game_apk.apk` succeeds, renders 3D frame on cold launch, populates `/data/misc/berberis/*.pcache`, and logs measurable cache hits on second launch; corrupting a `.pcache` file cleanly recovers without crash (**Review Focus #5**).
- [ ] **Step 5: Commit**
  - `git commit -m "feat(phase5): integrate Digitalis ARM64 native bridge, OpenBook berberis.pcache, and ARM64 test APK"`

---

### Task 9: Phase 5 Gaming Stack Verification Gate (`[phase5][hw]`) & Pro Whole-Branch Code Review

**Files:**
- Create: `host/tests/test_phase5_gaming_stack.cpp`
- Modify: `host/tests/CMakeLists.txt`, `README.md`, `docs/plans/2026-12-05-roadmap-phases-0-to-6.md`, `docs/plans/2026-12-06-phase-5-gaming-stack.md`

**Interfaces:**
- Consumes: All Tier A & Tier B subsystems (`QivTouchDevice`, `InputMapper`, `QivAudioDevice`, `QivNetDevice`, `TextureTranscoder`, `VulkanBackend` + `AngleBackend`, `QivBalloonDevice`, staged NVMe AOSP 16 + Digitalis images, `qiv_vk_test_apk.apk`, `qiv_arm64_game_apk.apk`).
- Produces:
  - End-to-end Catch2 `[phase5][hw]` gate (`QIV_REQUIRE_PHASE5_GAMING=1` for strict mode, auto-skips cleanly on CI without staged images — **Review Focus #5**).

- [ ] **Step 1: Write `host/tests/test_phase5_gaming_stack.cpp` (`[phase5][hw]`) asserting every Phase 5 exit criterion**
  1. Boots AOSP 16 with `QivTouchDevice`, `QivAudioDevice`, `QivNetDevice`, `TextureTranscoder`, `VulkanBackend`, and `QivBalloonDevice`; verifies `ro.product.cpu.abilist` contains `arm64-v8a` and Zygote `LoadNativeBridge` stayed single-threaded.
  2. Installs & runs ARM64-only `qiv_arm64_game_apk.apk` over loopback-only `127.0.0.1:5555` (`ro.adb.secure=1`), verifies rendered pixels differ from Launcher (`cpu_readback_count() == 0`), verifies ASTC/ETC2 → BC3/BC7 GPU transcoding (`transcoded_count() > 0`, `vram_saved_bytes() > 0`).
  3. Injects live WASD (Slot 0) + 360° camera drag (Slot 1, crossing margin to exercise atomic lift/re-touch) + Slot 2 tap via `InputMapper` -> `QivTouchDevice`; asserts guest APK logs exact received motion/camera deltas and frame pixels change cleanly, followed by `release_all()` leaving 0 stuck slots.
  4. Verifies guest audio playback over `/dev/qiv_audio` completes cleanly and `qiv0` network stack passes NAT connectivity while blocking SSRF to `127.0.0.1`.
  5. Relaunches `qiv_arm64_game_apk.apk` and asserts persistent **`berberis.pcache` hit rate > 0%** (and verifies recovery after intentional `.pcache` corruption).
  6. Exits ARM64 APK, triggers `QivBalloonDevice::request_reclaim_slabs()`, verifies `PrivateUsage` drops by `>= 64 MiB`, settled idle host CPU `< 1.0%`, `0` HLT exits, and clean VM stop `< 1000 ms` with `0` leaked contexts/handles.
  7. Runs a second quick boot under `--gfx-backend angle` confirming universal ANGLE D3D11 fallback remains 100% green alongside native Vulkan.
- [ ] **Step 2: Run full `.\tools\ci-check.ps1` and strict `QIV_REQUIRE_PHASE5_GAMING=1` gate to verify GREEN**
  - Run: `.\tools\ci-check.ps1; $env:QIV_REQUIRE_PHASE5_GAMING="1"; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase5]"`
  - Expected: 100% CTests PASS, 0 `/W4 /WX` warnings, 0 `clang-tidy` warnings, Linux CI PASS, strict `[phase5]` gate 100% PASS.
- [ ] **Step 3: Perform ONE fresh-context Pro whole-branch code review (`b716345..HEAD`)**
  - Audit all Phase 5 commits for security, concurrency, Vulkan/DXGI synchronization, memory/handle lifetime, NAT SSRF, Zygote threading, and CI portability; apply one consolidated TDD fix pass and re-run `ci-check.ps1` + strict `[phase5]` gate.
- [x] **Step 4: Update `README.md` and roadmap with verified Phase 5 metrics and commit**
  - `git commit -m "feat(phase5): add end-to-end Phase 5 gaming stack verification gate and update docs"`

---

## Verified Phase 5 Completion Summary (2026-12-07)

- **Status:** ✅ **ALL TASKS (1–9) COMPLETED & VERIFIED**
- **Strict Hardware Gate (`QIV_REQUIRE_PHASE5_GAMING=1`, `[phase5]`):** `65/65` assertions PASSED (both Native Vulkan 1.3 and universal ANGLE D3D11 fallback boots).
- **Full Local CI (`.\tools\ci-check.ps1`):** `79/79` CTests PASSED (`211.51 s`), `0` `/W4 /WX` warnings (`clang-cl-relwithdebinfo` + `clang-cl-asan`), `0` `clang-tidy` warnings (`35/35` host C++ files), Linux hygiene (`spdx_files=91, lf_files=13, adb_loopback_verified=1`), ShellCheck, and Clang-21 ASan/UBSan PASSED.
- **Fresh-Context Pro Whole-Branch Code Review (`b716345..HEAD`):** Completed with all Critical/High and Medium/Low hardening fixes applied & regression-tested (`RawInputBridge` `WM_CAPTURECHANGED` / `SIZE_MINIMIZED`, `VulkanBackend` `cmd_pool_mutex` + `vkDeviceWaitIdle` shutdown ordering + `on_abort` zero-leak cleanup + Dekker 0%-CPU `VulkanAsgSession`, per-UID `O_EXCL|O_NOFOLLOW` `qiv_pcache.hpp`, `QivNetDevice` atomic `peek` framing / TCP `seq` / RX backpressure / IPv4 fragment & gateway egress filter, WASAPI `AUTOCONVERTPCM`, `vulkan.qiv.so` command-buffer & Gralloc handle bounds hardening).
