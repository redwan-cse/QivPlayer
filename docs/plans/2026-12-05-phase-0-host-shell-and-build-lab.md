# Phase 0: Host Shell & Build Lab Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build the C++20 `QivPlayer` Windows host shell (`qivplayer.exe` with Win32, D3D11, DXGI 1.3 flip-model swapchain, Dear ImGui HUD, and telemetry), verify DXGI↔Vulkan zero-copy LUID interop on the host GPU, establish the shared ABI foundation, and stand up the WSL2 stripped Linux 6.1 LTS `bzImage` + static BusyBox `initramfs` build pipeline.

**Architecture:** A modular CMake + `clang-cl 19.1.5` + Ninja workspace separating header-only host/guest ABI contracts (`common/`), Win32/D3D11/ImGui host shell (`host/shell/`), GPU interop diagnostics (`host/gfx/`), and a reproducible WSL2 ext4 kernel/initramfs build pipeline (`guest/kernel/`, `guest/tests/initramfs/`). `depot_tools` and standalone Windows ANGLE are explicitly deferred to Phase 3.

**Tech Stack:** C++23 (`clang-cl 19.1.5` via VS 2022 Build Tools `vcvars64.bat`), CMake `3.31.6`, Ninja `1.12.1`, Windows 11 SDK `10.0.26100.0` (`d3d11.lib`, `dxgi.lib`, `psapi.lib`), LunarG Vulkan SDK `1.4.363.0` (`vulkan-1.lib`), Dear ImGui (FetchContent pinned release), Catch2 v3 (FetchContent pinned release), WSL2 Ubuntu (`clang 21`, `lld 21`, `make`, static `busybox`, `cpio`).

**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)

## Global Constraints

- Project/CMake name is `QivPlayer`, host executable is `qivplayer.exe`, C++20 root namespace is `qiv`, and guest device/module prefix is `qiv_`.
- Primary Windows C++23 compiler is `clang-cl 19.1.5` with Ninja invoked via `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat`.
- `depot_tools` and standalone ANGLE build are deferred to Phase 3; Phase 0 must NOT download Chromium `depot_tools`.
- Heavy out-of-tree artifacts (Linux 6.1 source tree) live outside the Git repo (WSL2 native ext4 `~/qiv-build/linux-6.1` for build speed; staged outputs in gitignored `build/guest/`).
- DXGI presentation MUST use `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, `SetMaximumFrameLatency(1)`, and wait on `GetFrameLatencyWaitableObject()`.
- Phase 0 memory gate measures BOTH pre-D3D11 Win32 shell private working set (**<20 MB**) and total process working set after D3D11/DXGI/ImGui load (**≤110 MB**).
- Vulkan↔D3D11 interop probe MUST match adapters by `AdapterLuid` ↔ `deviceLUID`, use `VK_KHR_external_memory_win32` + `VkMemoryDedicatedAllocateInfo`, initialize imported images from `VK_IMAGE_LAYOUT_GENERAL` (never `VK_IMAGE_LAYOUT_UNDEFINED`), and synchronize via `IDXGIKeyedMutex`.
- Linux 6.1 LTS guest kernel config MUST enable `CONFIG_PSI=y`, `CONFIG_ZRAM=y`, `CONFIG_ZRAM_DEF_COMP_LZ4=y`, `CONFIG_CRYPTO_LZ4=y`, `CONFIG_ANDROID_BINDER_IPC=y`, `CONFIG_MEMFD_CREATE=y`, `CONFIG_BINFMT_MISC=y`, `CONFIG_INPUT_EVDEV=y`, `CONFIG_EXT4_FS=y`, `CONFIG_EROFS_FS=y`, `CONFIG_SERIAL_8250=y`, `CONFIG_SERIAL_8250_CONSOLE=y`, and explicitly disable `CONFIG_KSM`, `CONFIG_USB_SUPPORT`, `CONFIG_BT`, `CONFIG_NFC`, `CONFIG_WIRELESS`, `CONFIG_DRM`, `CONFIG_SOUND`, `CONFIG_PCI`.

## Review Focus

- **Window minimized / zero-size client rect (`0x0`) during `WM_SIZE`:** `IDXGISwapChain::ResizeBuffers` fails with `DXGI_ERROR_INVALID_CALL` if passed width=0 or height=0; the swapchain must pause rendering cleanly while minimized and resume without leaking RTVs or crashing.
- **High-DPI / monitor-change scaling and `DXGI_ERROR_DEVICE_REMOVED`:** `qivplayer.exe` must declare Per-Monitor V2 DPI awareness so client dimensions match physical pixels, and handle `Present()` returning `DXGI_ERROR_DEVICE_REMOVED` / `DXGI_ERROR_DEVICE_RESET` cleanly with a diagnostic error rather than an infinite spin.
- **SPSC ring wrap-around at `UINT32_MAX` and partial-packet boundary splits:** `qiv_ring` indices must use unsigned modulo-2^32 arithmetic (capacity power-of-two, `write_idx - read_idx <= capacity`) and never miscompute free space across `0xFFFFFFFF -> 0` wrap-around.
- **Interop probe on hybrid/headless/legacy GPUs (missing LUID or rejected KMT/NT handle):** When Vulkan external memory import is unsupported for an adapter, `probe_dxgi_vulkan_interop()` must return a structured `InteropProbeResult` indicating fallback to ANGLE D3D11 rather than crashing or leaking handles.
- **WSL2 line endings & NTFS build slowness:** Kernel build scripts must have LF endings (enforced via `.gitattributes`), verify required WSL2 tools upfront, and compile on WSL2 ext4 (`~/qiv-build/`) rather than `/mnt/j/` so incremental kernel builds stay fast and case-sensitive.

---

## File Structure

| File | Responsibility |
|---|---|
| `CMakeLists.txt` | Top-level CMake 3.31 project `QivPlayer`, C++20 warnings/flags, FetchContent for Catch2 & Dear ImGui, subdirectories |
| `CMakePresets.json` | `clang-cl-debug`, `clang-cl-release`, `clang-cl-relwithdebinfo` Ninja presets |
| `tools/build.ps1` | Locates `vcvars64.bat`, initializes x64 VS + `clang-cl` + Ninja env, runs `cmake --preset` and `cmake --build` |
| `tools/test.ps1` | Runs `ctest --preset` and Phase 0 automated verification checks |
| `tools/wsl-kernel.ps1` | Invokes WSL2 `Ubuntu` kernel and initramfs build scripts and copies staged artifacts into `build/guest/` |
| `common/CMakeLists.txt` | Interface library `qiv_abi` exposing `common/include` |
| `common/include/qiv/abi/qiv_ring.h` | C11/C++20 lock-free SPSC ring control block (`QivRingHeader`), inline push/pop helpers, `host_sleeping` protocol |
| `common/include/qiv/abi/qiv_bus_abi.h` | Static GPA constants (`QIV_GPA_*`), `qiv_bus` descriptor table structs, doorbell offsets, GSI/IRQ assignments |
| `host/shell/CMakeLists.txt` | Static library `qiv_shell` (Win32 window, D3D11 swapchain, Dear ImGui overlay, telemetry) |
| `host/shell/telemetry.hpp`, `host/shell/telemetry.cpp` | Private working set, commit charge (`PrivateUsage`), hardware profile detection, rolling frame-time statistics |
| `host/shell/win32_window.hpp`, `host/shell/win32_window.cpp` | Per-Monitor V2 DPI-aware Win32 window, message pump, resize/minimize/close callbacks |
| `host/shell/d3d11_swapchain.hpp`, `host/shell/d3d11_swapchain.cpp` | `ID3D11Device`, DXGI 1.3 flip-model waitable swapchain (`MaxLatency=1`), adapter LUID query, safe resize |
| `host/shell/imgui_overlay.hpp`, `host/shell/imgui_overlay.cpp` | Dear ImGui Win32 + DX11 lifecycle and QivPlayer Phase 0 telemetry HUD |
| `host/gfx/CMakeLists.txt` | Static library `qiv_gfx_probe` linking `d3d11`, `dxgi`, `Vulkan::Vulkan` |
| `host/gfx/interop_probe.hpp`, `host/gfx/interop_probe.cpp` | DXGI↔Vulkan LUID matcher + `VK_KHR_external_memory_win32` + `IDXGIKeyedMutex` zero-copy shared texture validator |
| `host/app/CMakeLists.txt`, `host/app/main.cpp` | `qivplayer.exe` CLI parser (`--probe-interop`, `--benchmark-frames N`, `--uncapped`, `--dump-metrics`) and main loop |
| `host/tests/CMakeLists.txt` | Catch2 test runner `qiv_host_tests.exe` registered with CTest |
| `host/tests/test_spsc_ring.cpp` | ABI layout assertions, wrap-around, and multi-threaded SPSC stress tests |
| `host/tests/test_telemetry.cpp` | Memory counter sanity, hardware profile classification, and frame-time percentile tests |
| `host/tests/test_swapchain.cpp` | Hidden-window swapchain create/present/resize/zero-size-minimize tests |
| `host/tests/test_interop_probe.cpp` | Live GPU DXGI↔Vulkan interop probe verification + fallback error-handling tests |
| `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` | Stripped monolithic Linux 6.1 LTS config fragment |
| `guest/kernel/scripts/build_kernel.sh` | WSL2 Clang/LLD Linux 6.1 LTS fetch/configure/build script with config assertion check |
| `guest/tests/initramfs/init` | Minimal PID 1 `/init` mounting `proc`, `sysfs`, `devtmpfs`, printing boot sentinel, launching `/bin/sh` |
| `guest/tests/initramfs/build_initramfs.sh` | Packs static `busybox` + `/init` into gzip-compressed `initramfs.cpio.gz` |

---

### Task 1: CMake + `clang-cl` + Ninja Build System & Catch2 Test Harness

**Files:**
- Create: `CMakeLists.txt`
- Create: `CMakePresets.json`
- Create: `tools/build.ps1`
- Create: `tools/test.ps1`
- Create: `common/CMakeLists.txt`
- Create: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_smoke.cpp`

**Interfaces:**
- Consumes: VS 2022 Build Tools `vcvars64.bat`, `clang-cl 19.1.5`, `cmake 3.31.6`, `ninja 1.12.1`, LunarG Vulkan SDK at `$ENV:VULKAN_SDK` (`C:\VulkanSDK\1.4.363.0`).
- Produces:
  - CMake presets: `clang-cl-debug`, `clang-cl-relwithdebinfo`, `clang-cl-release` (build dirs `build/<preset>`).
  - CMake target `qiv_abi` (INTERFACE) and CTest target `qiv_host_tests`.
  - PowerShell entrypoints `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo` and `.\tools\test.ps1 -Preset clang-cl-relwithdebinfo`.

- [ ] **Step 1: Write the failing smoke test and initial CMake/preset files**

Create `host/tests/test_smoke.cpp`:
```cpp
#include <catch2/catch_test_macros.hpp>

TEST_CASE("QivPlayer toolchain compiles C++20 with clang-cl", "[toolchain]") {
#if !defined(__clang__) || !defined(_MSC_VER)
    FAIL("Expected clang-cl compiler");
#endif
    static_assert(__cplusplus >= 202002L);
    REQUIRE(true);
}
```
Create `CMakeLists.txt` (enforcing `CMAKE_CXX_STANDARD 20`, `CMAKE_CXX_STANDARD_REQUIRED ON`, `UNICODE`/`_UNICODE`, `WIN32_LEAN_AND_MEAN`, `NOMINMAX`, `/W4`, `/permissive-` / `-Wall -Wextra`, FetchContent for `Catch2 v3.7.1`, `enable_testing()`), `CMakePresets.json` (setting `generator: "Ninja"`, `CMAKE_C_COMPILER: "clang-cl"`, `CMAKE_CXX_COMPILER: "clang-cl"`), `common/CMakeLists.txt`, and `host/tests/CMakeLists.txt`.

- [ ] **Step 2: Implement `tools/build.ps1` and `tools/test.ps1`**

`tools/build.ps1` accepts `-Preset` (default `clang-cl-relwithdebinfo`), `-Target` (optional), and `-Clean` (switch). It imports environment variables from `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat`, prepends VS LLVM x64 (`VC\Tools\Llvm\x64\bin`), CMake, and Ninja paths to `$env:PATH`, verifies `clang-cl --version`, and runs `cmake --preset $Preset` followed by `cmake --build --preset $Preset`.
`tools/test.ps1` runs `ctest --preset $Preset --output-on-failure`.

- [ ] **Step 3: Run build and smoke test to verify toolchain works end-to-end**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: Configure + Ninja build succeed with `clang-cl 19.1.5`, and `qiv_host_tests` reports `1 test case passed`.

- [ ] **Step 4: Commit**

```powershell
git add CMakeLists.txt CMakePresets.json tools/build.ps1 tools/test.ps1 common/CMakeLists.txt host/tests/CMakeLists.txt host/tests/test_smoke.cpp
git commit -m "build: add CMake clang-cl Ninja presets, PowerShell wrappers, and Catch2 harness"
```

---

### Task 2: Shared ABI Foundation (`qiv_ring.h` & `qiv_bus_abi.h`)

**Files:**
- Create: `common/include/qiv/abi/qiv_ring.h`
- Create: `common/include/qiv/abi/qiv_bus_abi.h`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_spsc_ring.cpp`

**Interfaces:**
- Consumes: C11 `<stdint.h>` / C++20 `<cstdint>`, `<atomic>` (for host C++ wrapper).
- Produces:
  - `struct QivRingHeader` (192 bytes: 3 cache-line-aligned 64-byte blocks — immutable config `{magic, version, capacity, mask}`, producer line `{write_idx}`, consumer line `{read_idx, host_sleeping}`).
  - `QIV_RING_MAGIC = 0x51495652u` (`"QIVR"`), `QIV_RING_VERSION = 1u`.
  - C++20 host helper class `qiv::abi::SpscRingView`:
    - `static bool init(void* mem, size_t total_bytes) noexcept;`
    - `bool push(std::span<const std::byte> data, bool& should_ring_doorbell) noexcept;`
    - `size_t pop(std::span<std::byte> out) noexcept;`
    - `void set_host_sleeping(bool sleeping) noexcept;`
    - `[[nodiscard]] uint32_t readable_bytes() const noexcept;`
    - `[[nodiscard]] uint32_t writable_bytes() const noexcept;`
  - `qiv_bus_abi.h` GPA constants matching Section 5.2 of the spec:
    - `QIV_GPA_GDT = 0x00001000ULL`, `QIV_GPA_BOOT_PARAMS = 0x00007000ULL`, `QIV_GPA_CMDLINE = 0x00008000ULL`, `QIV_GPA_PAGE_TABLES = 0x00009000ULL`, `QIV_GPA_ACPI_RSDP = 0x000E0000ULL`, `QIV_GPA_KERNEL_PREF = 0x01000000ULL`, `QIV_GPA_INITRAMFS = 0x04000000ULL`, `QIV_GPA_ASG_BASE = 0xC0000000ULL`, `QIV_GPA_IOAPIC = 0xFEC00000ULL`, `QIV_GPA_LAPIC = 0xFEE00000ULL`, `QIV_GPA_BUS_MMIO = 0xFE000000ULL`, `QIV_GPA_DOORBELL_BASE = 0xFE001000ULL`, `QIV_GPA_RINGS_BASE = 0xFE010000ULL`, `QIV_SLAB_SIZE = 64ULL * 1024ULL * 1024ULL`.
    - `enum QivDeviceId { QIV_DEV_BLK = 0, QIV_DEV_ADB = 1, QIV_DEV_TOUCH = 2, QIV_DEV_AUDIO = 3, QIV_DEV_ASG = 4, QIV_DEV_BALLOON = 5, QIV_DEV_NET = 6 };`
    - `struct QivBusDeviceDesc` and `struct QivBusHeader` (`QIV_BUS_MAGIC = 0x51495642u` `"QIVB"`).

- [ ] **Step 1: Write the failing SPSC ring and ABI layout tests**

Create `host/tests/test_spsc_ring.cpp` testing:
1. `sizeof(QivRingHeader) == 192`, `offsetof(QivRingHeader, write_idx) == 64`, `offsetof(QivRingHeader, read_idx) == 128`, `offsetof(QivRingHeader, host_sleeping) == 132`.
2. Non-power-of-two capacity rejected by `SpscRingView::init`.
3. Wrap-around correctness when `write_idx` and `read_idx` start at `0xFFFFFFF0u` (crossing `UINT32_MAX -> 0` — Review Focus item #3).
4. Doorbell coalescing: `should_ring_doorbell` is `false` when `host_sleeping == 0` and `true` when `host_sleeping == 1` (with proper release/seq_cst ordering so no lost wakeup occurs).
5. Two-thread producer/consumer stress test transferring 1,000,000 sequential 32-bit counters across a 4 KiB ring with zero corruption or deadlock.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL because `qiv/abi/qiv_ring.h` and `qiv/abi/qiv_bus_abi.h` do not exist.

- [ ] **Step 3: Implement `qiv_ring.h` and `qiv_bus_abi.h`**

Keep both headers valid C11 (for Phase 2+ Linux kernel drivers) with `#ifdef __cplusplus` guards around `qiv::abi::SpscRingView`. Use `std::atomic_ref` (C++20) with acquire/release ordering for index updates and `memory_order_seq_cst` fence between writing `write_idx` and reading `host_sleeping` (and symmetrically between setting `host_sleeping = 1` and re-checking `readable_bytes()`) to guarantee zero lost wakeups.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS — all ABI layout, wrap-around, doorbell, and 1M-message concurrency tests pass.

- [ ] **Step 5: Commit**

```powershell
git add common/include/qiv/abi/qiv_ring.h common/include/qiv/abi/qiv_bus_abi.h host/tests/CMakeLists.txt host/tests/test_spsc_ring.cpp
git commit -m "feat(abi): add lock-free SPSC ring and fixed-GPA qiv_bus ABI headers"
```

---

### Task 3: Telemetry & Hardware Profile Detector (`host/shell/telemetry`)

**Files:**
- Create: `host/shell/CMakeLists.txt`
- Create: `host/shell/telemetry.hpp`
- Create: `host/shell/telemetry.cpp`
- Modify: `CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_telemetry.cpp`

**Interfaces:**
- Consumes: Win32 `psapi.h` (`GetProcessMemoryInfo`, `PROCESS_MEMORY_COUNTERS_EX2`), `sysinfoapi.h` (`GlobalMemoryStatusEx`, `GetSystemInfo`).
- Produces (`namespace qiv::shell`):
  - `struct MemorySnapshot { uint64_t private_working_set_bytes; uint64_t total_working_set_bytes; uint64_t commit_charge_bytes; };`
  - `MemorySnapshot query_process_memory() noexcept;`
  - `enum class HardwareTier { LowRamLaptop, Balanced, DesktopHighPerf };`
  - `struct HardwareProfile { uint64_t host_ram_bytes; uint32_t logical_cpus; HardwareTier tier; uint32_t recommended_vcpus; uint32_t initial_ram_mb; uint32_t max_ram_mb; bool low_ram_guest; bool pin_slabs; };`
  - `HardwareProfile classify_hardware(uint64_t host_ram_bytes, uint32_t logical_cpus) noexcept;`
  - `HardwareProfile detect_host_hardware() noexcept;`
  - `class FrameTimeTracker` with `void record_frame_ms(double ms)`, `double fps() const`, `double p50_ms() const`, `double p99_ms() const`, `size_t sample_count() const` (fixed 240-sample ring buffer, zero per-frame heap allocation).

- [ ] **Step 1: Write the failing telemetry & hardware-classification unit tests**

Create `host/tests/test_telemetry.cpp` asserting:
1. `classify_hardware(4ULL << 30, 4)` → `HardwareTier::LowRamLaptop`, `recommended_vcpus == 2`, `initial_ram_mb == 768`, `max_ram_mb == 1536`, `low_ram_guest == true`, `pin_slabs == false`.
2. `classify_hardware(8ULL << 30, 8)` → `HardwareTier::Balanced`, `recommended_vcpus == 4`, `initial_ram_mb == 1024`, `max_ram_mb == 2048`, `low_ram_guest == true`, `pin_slabs == false`.
3. `classify_hardware(64ULL << 30, 20)` → `HardwareTier::DesktopHighPerf`, `recommended_vcpus == 8`, `initial_ram_mb == 4096`, `max_ram_mb == 4096`, `low_ram_guest == false`, `pin_slabs == true`.
4. `query_process_memory()` returns non-zero `private_working_set_bytes` and `commit_charge_bytes`, and `private_working_set_bytes <= total_working_set_bytes`.
5. `FrameTimeTracker` fed 100 samples of `8.333` ms and 1 sample of `16.667` ms returns `fps()` near `119.0`, `p50_ms()` == `8.333`, `p99_ms()` >= `16.0`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `telemetry.hpp`.

- [ ] **Step 3: Implement `telemetry.hpp` and `telemetry.cpp`**

Query `PROCESS_MEMORY_COUNTERS_EX2` via `GetProcessMemoryInfo` (falling back cleanly to `PROCESS_MEMORY_COUNTERS_EX` + `QueryWorkingSetEx` private-page tally if `PrivateWorkingSetSize` is 0 on older Windows 10 builds). Keep `FrameTimeTracker` stack-allocated (`std::array<double, 240>`).

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add CMakeLists.txt host/shell/CMakeLists.txt host/shell/telemetry.hpp host/shell/telemetry.cpp host/tests/CMakeLists.txt host/tests/test_telemetry.cpp
git commit -m "feat(shell): add memory telemetry, frame-time tracker, and hardware profile classifier"
```

---

### Task 4: Native Win32 Window + D3D11 DXGI 1.3 Flip-Model SwapChain

**Files:**
- Create: `host/shell/win32_window.hpp`
- Create: `host/shell/win32_window.cpp`
- Create: `host/shell/d3d11_swapchain.hpp`
- Create: `host/shell/d3d11_swapchain.cpp`
- Modify: `host/shell/CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_swapchain.cpp`

**Interfaces:**
- Consumes: Win32 (`user32.lib`), D3D11 (`d3d11.lib`), DXGI 1.3+ (`dxgi.lib`, `dxgi1_4.h`), `wrl/client.h` (`Microsoft::WRL::ComPtr`).
- Produces (`namespace qiv::shell`):
  - `struct WindowConfig { std::wstring title; uint32_t width = 1280; uint32_t height = 720; bool visible = true; };`
  - `class Win32Window`:
    - `static std::expected<Win32Window, std::string> create(const WindowConfig& cfg);`
    - `bool pump_messages() noexcept;` (returns `false` on `WM_QUIT` / close)
    - `HWND hwnd() const noexcept;`, `uint32_t client_width() const noexcept;`, `uint32_t client_height() const noexcept;`, `bool is_minimized() const noexcept;`
    - `void set_wndproc_hook(std::function<std::optional<LRESULT>(HWND, UINT, WPARAM, LPARAM)> hook);`
  - `struct AdapterInfo { std::wstring description; uint32_t vendor_id; uint32_t device_id; LUID luid; uint64_t dedicated_vram_bytes; };`
  - `enum class PresentStatus { Ok, Occluded, DeviceLost };`
  - `class D3D11SwapChain`:
    - `static std::expected<D3D11SwapChain, std::string> create(HWND hwnd, uint32_t width, uint32_t height, bool enable_debug_layer);`
    - `bool resize(uint32_t width, uint32_t height);` (no-op returning `true` when `width == 0 || height == 0` — Review Focus #1)
    - `bool wait_for_next_frame(uint32_t timeout_ms = 1000) noexcept;` (waits on `GetFrameLatencyWaitableObject()`)
    - `void begin_frame(const float clear_rgba[4]) noexcept;`
    - `PresentStatus present(bool vsync, bool allow_tearing) noexcept;` (handles `DXGI_ERROR_DEVICE_REMOVED` / `DXGI_ERROR_DEVICE_RESET` — Review Focus #2)
    - `ID3D11Device* device() const noexcept;`, `ID3D11DeviceContext* context() const noexcept;`, `const AdapterInfo& adapter_info() const noexcept;`

- [ ] **Step 1: Write the failing swapchain lifecycle & edge-case tests**

Create `host/tests/test_swapchain.cpp` using a hidden window (`visible = false`):
1. Measure `query_process_memory().private_working_set_bytes` BEFORE creating `D3D11SwapChain` (asserting `< 20 MB` for Win32 shell alone).
2. Create `D3D11SwapChain` (1280×720), verify `device() != nullptr`, `adapter_info().luid.LowPart != 0 || HighPart != 0`, and `DXGI_SWAP_CHAIN_DESC1::SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD` + `Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`.
3. Call `wait_for_next_frame()`, `begin_frame()`, `present(false, false)` for 5 frames — all return `PresentStatus::Ok`.
4. Call `resize(0, 0)` (minimized simulation — Review Focus #1) — returns `true` without crash, followed by `resize(800, 600)` and another `present()` returning `PresentStatus::Ok`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `win32_window.hpp` / `d3d11_swapchain.hpp`.

- [ ] **Step 3: Implement `Win32Window` and `D3D11SwapChain`**

In `Win32Window`: call `SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)` before window creation; track `SIZE_MINIMIZED` / `width == 0 || height == 0`.
In `D3D11SwapChain`: query `IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)` for optional uncapped tearing mode, create swapchain with `BufferCount = 2`, `Format = DXGI_FORMAT_R8G8B8A8_UNORM`, `SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD`, `Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0)`, call `SetMaximumFrameLatency(1)`, obtain `HANDLE` via `GetFrameLatencyWaitableObject()`, and release `ID3D11RenderTargetView` + flush before `ResizeBuffers`.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS — hidden window creates flip-model swapchain, handles 0×0 minimize resize, and presents 5 frames cleanly.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/CMakeLists.txt host/shell/win32_window.hpp host/shell/win32_window.cpp host/shell/d3d11_swapchain.hpp host/shell/d3d11_swapchain.cpp host/tests/CMakeLists.txt host/tests/test_swapchain.cpp
git commit -m "feat(shell): implement Per-Monitor DPI Win32 window and DXGI 1.3 flip-model swapchain"
```

---

### Task 5: DXGI ↔ Vulkan Zero-Copy Shared-Texture Interop Probe

**Files:**
- Create: `host/gfx/CMakeLists.txt`
- Create: `host/gfx/interop_probe.hpp`
- Create: `host/gfx/interop_probe.cpp`
- Modify: `CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_interop_probe.cpp`

**Interfaces:**
- Consumes: `qiv::shell::D3D11SwapChain` (`ID3D11Device*`, `AdapterInfo`), LunarG Vulkan SDK (`vulkan/vulkan.h`, `vulkan/vulkan_win32.h`, `Vulkan::Vulkan`).
- Produces (`namespace qiv::gfx`):
  - `struct InteropProbeResult { bool vulkan_available; bool luid_matched; bool nt_handle_import_ok; bool keyed_mutex_roundtrip_ok; std::string vk_device_name; uint32_t vk_api_version; std::string diagnostic; };`
  - `InteropProbeResult probe_dxgi_vulkan_interop(ID3D11Device* d3d11_device, LUID adapter_luid, uint32_t width = 256, uint32_t height = 256) noexcept;`

- [ ] **Step 1: Write the failing interop probe tests**

Create `host/tests/test_interop_probe.cpp` testing:
1. Null/invalid LUID `{0, 0}` returns `luid_matched == false`, `nt_handle_import_ok == false`, non-empty `diagnostic`, and does not crash (Review Focus #4).
2. Live probe against `D3D11SwapChain::device()` + `adapter_info().luid` on the workstation's NVIDIA RTX 3060 asserts:
   - `vulkan_available == true`
   - `luid_matched == true`
   - `nt_handle_import_ok == true`
   - `keyed_mutex_roundtrip_ok == true`

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `interop_probe.hpp`.

- [ ] **Step 3: Implement `probe_dxgi_vulkan_interop`**

Exact sequence matching the spec's Vulkan↔D3D11 contract:
1. Create `ID3D11Texture2D` (`DXGI_FORMAT_R8G8B8A8_UNORM`, `D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE`, `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE`), obtain `HANDLE` via `IDXGIResource1::CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &ntHandle)` and `IDXGIKeyedMutex`.
2. Create Vulkan 1.1+ instance (`VK_KHR_external_memory_capabilities`, `VK_KHR_get_physical_device_properties2`), enumerate physical devices, match `VkPhysicalDeviceIDProperties::deviceLUIDValid == VK_TRUE && memcmp(deviceLUID, &adapter_luid, 8) == 0`.
3. Create Vulkan device with `VK_KHR_external_memory_win32`, query `vkGetMemoryWin32HandlePropertiesKHR` for `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT`, create `VkImage` chaining `VkExternalMemoryImageCreateInfo` (`handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT`, `initialLayout = VK_IMAGE_LAYOUT_UNDEFINED` as required by the Vulkan spec at creation time), and use `oldLayout = VK_IMAGE_LAYOUT_GENERAL` on all imported-texture `VkImageMemoryBarrier` acquisitions (never `oldLayout = VK_IMAGE_LAYOUT_UNDEFINED`, which discards compressed/tiled D3D11 contents — spec Pitfall #7).
4. Bind dedicated `VkDeviceMemory` (`VkImportMemoryWin32HandleInfoKHR` + `VkMemoryDedicatedAllocateInfo`), execute `IDXGIKeyedMutex::AcquireSync(0, 1000)` → D3D11 clear → `ReleaseSync(1)` → `AcquireSync(1, 1000)` → `ReleaseSync(0)`, and cleanly destroy all Vulkan + Win32 handles (RAII guards).

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS — RTX 3060 matches LUID, imports D3D11 NT shared texture into Vulkan, and completes `IDXGIKeyedMutex` round-trip.

- [ ] **Step 5: Commit**

```powershell
git add CMakeLists.txt host/gfx/CMakeLists.txt host/gfx/interop_probe.hpp host/gfx/interop_probe.cpp host/tests/CMakeLists.txt host/tests/test_interop_probe.cpp
git commit -m "feat(gfx): add DXGI-Vulkan LUID and external memory interop probe"
```

---

### Task 6: Dear ImGui Overlay & `qivplayer.exe` Host Shell Application

**Files:**
- Create: `host/shell/imgui_overlay.hpp`
- Create: `host/shell/imgui_overlay.cpp`
- Create: `host/app/CMakeLists.txt`
- Create: `host/app/main.cpp`
- Modify: `CMakeLists.txt`
- Modify: `host/shell/CMakeLists.txt`

**Interfaces:**
- Consumes: `Win32Window`, `D3D11SwapChain`, `FrameTimeTracker`, `query_process_memory`, `detect_host_hardware`, `probe_dxgi_vulkan_interop`, Dear ImGui (FetchContent `v1.91.8`, compiling only `imgui.cpp`, `imgui_draw.cpp`, `imgui_tables.cpp`, `imgui_widgets.cpp`, `backends/imgui_impl_win32.cpp`, `backends/imgui_impl_dx11.cpp`).
- Produces: Executable `qivplayer.exe` supporting:
  - Default interactive mode: 1280×720 window rendering live QivPlayer HUD (FPS, p50/p99 frame time, pre-D3D11 shell working set, current private working set, commit charge, detected hardware tier, DXGI↔Vulkan interop probe badge).
  - `--benchmark-frames <N>`: runs `N` frames cleanly, prints structured metrics (`pre_d3d11_ws_mb`, `total_ws_mb`, `commit_mb`, `avg_fps`, `p99_ms`, `interop_ok`) to stdout, and exits `0` if memory/interop gates pass.
  - `--uncapped`: disables VSync (uses tearing if supported) to verify 120+ FPS capability even on 60 Hz monitors.
  - `--probe-interop`: runs headless interop probe and exits `0`/`1`.

- [ ] **Step 1: Add Dear ImGui FetchContent and build `ImGuiOverlay` + `qivplayer.exe`**

Implement `ImGuiOverlay::init(HWND, ID3D11Device*, ID3D11DeviceContext*)`, `ImGuiOverlay::wndproc(...)`, `ImGuiOverlay::render(const HudState&)`, and `ImGuiOverlay::shutdown()`.
In `host/app/main.cpp`: capture `pre_d3d11_mem = query_process_memory()` *immediately* after `Win32Window::create` and *before* `D3D11SwapChain::create` so the HUD and `--benchmark-frames` output report both the pure Win32 shell footprint and total D3D11+ImGui footprint.

- [ ] **Step 2: Build Release (`clang-cl-relwithdebinfo`) and run the Phase 0 host verification gate**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 240 --uncapped
```
Expected:
- Exit code `0`
- `pre_d3d11_ws_mb < 20.0`
- `total_ws_mb <= 110.0`
- `avg_fps >= 120.0`
- `interop_ok=true`

- [ ] **Step 3: Commit**

```powershell
git add CMakeLists.txt host/shell/CMakeLists.txt host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/CMakeLists.txt host/app/main.cpp
git commit -m "feat(app): build qivplayer.exe Win32 + D3D11 + Dear ImGui host shell and telemetry HUD"
```

---

### Task 7: WSL2 Stripped Linux 6.1 LTS Kernel & BusyBox Initramfs Build Pipeline

**Files:**
- Create: `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`
- Create: `guest/kernel/scripts/build_kernel.sh`
- Create: `guest/tests/initramfs/init`
- Create: `guest/tests/initramfs/build_initramfs.sh`
- Create: `tools/wsl-kernel.ps1`

**Interfaces:**
- Consumes: WSL2 distro `Ubuntu` (`clang`, `lld`, `make`, `bison`, `flex`, `bc`, `cpio`, static `busybox`, `libssl-dev`, `libelf-dev`).
- Produces:
  - `build/guest/bzImage` (64-bit relocatable x86_64 kernel image)
  - `build/guest/vmlinux` (uncompressed ELF with symbols for debugging)
  - `build/guest/kernel.config` (resolved `.config` verified against required flags)
  - `build/guest/initramfs.cpio.gz` (minimal static BusyBox rootfs printing `QIV_PHASE1_READY` and launching `/bin/sh` on `ttyS0`)

- [ ] **Step 1: Write the kernel config fragment and initramfs `/init` script**

`guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` starts from `allnoconfig` minimal x86_64 base (`CONFIG_64BIT=y`, `CONFIG_SMP=y`, `CONFIG_X86_X2APIC=y`, `CONFIG_HYPERVISOR_GUEST=y`, `CONFIG_PARAVIRT=y`, `CONFIG_HYPERV=y`, `CONFIG_ACPI=y`, `CONFIG_HIGH_RES_TIMERS=y`, `CONFIG_NO_HZ_IDLE=y`, `CONFIG_BLK_DEV_INITRD=y`, `CONFIG_RD_GZIP=y`, `CONFIG_BINFMT_ELF=y`, `CONFIG_BINFMT_SCRIPT=y`, `CONFIG_BINFMT_MISC=y`, `CONFIG_DEVTMPFS=y`, `CONFIG_DEVTMPFS_MOUNT=y`, `CONFIG_PROC_FS=y`, `CONFIG_SYSFS=y`, `CONFIG_TMPFS=y`, `CONFIG_PRINTK=y`, `CONFIG_EARLY_PRINTK=y`, `CONFIG_SERIAL_8250=y`, `CONFIG_SERIAL_8250_CONSOLE=y`, `CONFIG_TTY=y`, `CONFIG_PSI=y`, `CONFIG_ZRAM=y`, `CONFIG_ZRAM_DEF_COMP_LZ4=y`, `CONFIG_CRYPTO_LZ4=y`, `CONFIG_ANDROID_BINDER_IPC=y`, `CONFIG_MEMFD_CREATE=y`, `CONFIG_INPUT=y`, `CONFIG_INPUT_EVDEV=y`, `CONFIG_EXT4_FS=y`, `CONFIG_EROFS_FS=y`, `CONFIG_EROFS_FS_ZIP=y`, and explicit `# CONFIG_KSM is not set`, `# CONFIG_USB_SUPPORT is not set`, `# CONFIG_BT is not set`, `# CONFIG_NFC is not set`, `# CONFIG_WIRELESS is not set`, `# CONFIG_DRM is not set`, `# CONFIG_SOUND is not set`, `# CONFIG_PCI is not set`, `# CONFIG_HYPERV_STORAGE is not set`, `# CONFIG_HYPERV_NET is not set`, `# CONFIG_HYPERV_UTILS is not set`, `# CONFIG_HYPERV_BALLOON is not set`). Enabling core `CONFIG_HYPERV=y` lets `ms_hyperv_init_platform()` read WHPX's `HV_X64_MSR_TSC_FREQUENCY` and `HV_X64_MSR_APIC_FREQUENCY` directly so boot skips slow timer calibration.

`guest/tests/initramfs/init` mounts `/proc`, `/sys`, `/dev`, creates BusyBox applet symlinks, prints `QIV_PHASE1_READY`, and `exec /bin/sh`.

- [ ] **Step 2: Implement `build_kernel.sh`, `build_initramfs.sh`, and `tools/wsl-kernel.ps1`**

`build_kernel.sh`:
1. Verifies `clang`, `ld.lld`, `make`, `bc`, `bison`, `flex`, `cpio`, `busybox` exist.
2. Fetches pinned Linux 6.1 LTS tarball (e.g., `6.1.119` or latest `6.1.x` release) into WSL2 native ext4 `~/qiv-build/linux-6.1` (caching download so re-runs are offline and fast).
3. Applies `allnoconfig` + `scripts/kconfig/merge_config.sh` with `linux-6.1-qiv-x86_64.fragment` (`LLVM=1 LLVM_IAS=1`).
4. Asserts every required `=y` and `is not set` symbol in the resulting `.config` (fails fast if a dependency dropped an option like `CONFIG_ANDROID_BINDER_IPC` or `CONFIG_ZRAM`).
5. Builds `bzImage` and `vmlinux` with `make -j$(nproc) LLVM=1 LLVM_IAS=1`.
6. Copies `arch/x86/boot/bzImage`, `vmlinux`, and `.config` into `$OUT_DIR`.

`tools/wsl-kernel.ps1` resolves the repo root dynamically via `$PSScriptRoot` (e.g., `J:\DevDrive\QivPlayer` → `/mnt/j/DevDrive/QivPlayer`), invokes `wsl.exe -d Ubuntu -- bash ...`, and stages outputs into `build/guest/`.

- [ ] **Step 3: Run the WSL2 kernel & initramfs build and verify Phase 0 Exit Gate**

Run: `.\tools\wsl-kernel.ps1`
Expected:
- `build/guest/bzImage` exists (compact stripped image, typically 3–6 MB)
- `build/guest/vmlinux` exists
- `build/guest/initramfs.cpio.gz` exists (~1–2 MB)
- Automated config verification prints `ALL REQUIRED KERNEL CONFIGS VERIFIED` and exits `0`.

- [ ] **Step 4: Commit**

```powershell
git add guest/kernel/configs/linux-6.1-qiv-x86_64.fragment guest/kernel/scripts/build_kernel.sh guest/tests/initramfs/init guest/tests/initramfs/build_initramfs.sh tools/wsl-kernel.ps1
git commit -m "feat(guest): add WSL2 stripped Linux 6.1 LTS kernel and BusyBox initramfs pipeline"
```
