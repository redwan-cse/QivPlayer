# Phase 6B (Part 1): Core Reliability, Full TCP NAT, Working Play Store, Dynamic Display & Real Consumer Apps Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Eliminate startup freezes with a non-blocking Fluent loading splash, fix large-transfer HTTPS/TCP deadlocks in `qiv_net` so Google Play Store updates and Sign-In complete cleanly, wire dynamic HWC3 resolution/DPI/refresh (`1920x1080 @ 280 dpi` desktop default), replace placeholder `Browser2`/`Gallery2` with out-of-tree open-source Chromium (Cromite) and Fossify Gallery, and decouple `QivAppCloner` into a clean-room standalone repository at `J:\DevDrive\QivAppCloner`.

**Architecture:** `QivNetDevice` upgrades to a per-flow RFC-compliant sliding-window TCP state machine (`RCV.WND` + window scaling, MSS `1400`, `256 KiB` unacked retransmit ring, dup-ACK fast-retransmit, RTO backoff, and `FD_WRITE` TX queueing) with zero new dependencies. `main.cpp` enters the Win32 + D3D11 + ImGui render loop immediately (`<100 ms`) while a cancellable `BootWorker` initializes `userdata`, ANGLE/Vulkan (`ID3D11Multithread`), and WHPX VM off the UI thread. Guest HWC3 V3 reads `ro.boot.qiv_{width,height,dpi,refresh_hz}` dynamically, `tools/sync_consumer_apps.sh` + `tools/build_aosp16.sh` stage pinned open-source user/priv APKs from `qiv-deps/apps/`, and `gms_packer_init.sh` packs complete Play Store permissions/helpers cleanly into read-only `gms_overlay.ext4.img`.

**Tech Stack:** C++23 (`clang-cl 19.1.5`, Ninja, CMake 3.31, `/W4 /WX`, `clang-tidy`), Win32 / Winsock2 / D3D11 / DXGI 1.3 / Dear ImGui, WHPX, Linux 6.1 LTS, Android 16 (`android16-qpr2-release`) Soong + AIDL HWC3 V3, Catch2 v3, PowerShell 5.1, WSL2 Ubuntu 24.04 + Docker (NVMe `J:\qiv-aosp\`).

**Spec:** [docs/design/2026-12-07-phase-6b-6c-6d-master-design.md](../design/2026-12-07-phase-6b-6c-6d-master-design.md)

## Global Constraints

- Compiler & Hygiene: `clang-cl` `/W4 /WX` (`0` warnings in `clang-cl-relwithdebinfo` and `clang-cl-asan`), `clang-tidy` (`0` warnings across all host C++ files), Linux hygiene/SPDX/LF/ShellCheck (`tools/ci_linux_check.sh`) passing.
- Clean-Room & Legal Boundary: Zero dumping, extracting, decompiling, or copying of MuMuPlayer or any proprietary APK/code (`J:\Program Files\Netease\MuMuPlayer\` is strictly off-limits); zero proprietary Google binaries or third-party APKs committed to Git or base `system.erofs.img`.
- Performance & Security Invariants: Pre-D3D11 private working set `<20 MiB`; settled idle host CPU `<1.0%`; `0` WHPX HLT exits; `0` presentation CPU pixel readbacks (`cpu_readback_count == 0`); ADB strictly `127.0.0.1:<port>` with `ro.adb.secure=1`; `qiv_net` SSRF blocklist (`127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`, multicast/reserved) enforced.
- Build Storage & Shell: All AOSP 16 builds stay strictly on NVMe (`J:\qiv-aosp\`); Windows commands use PowerShell 5.1 syntax (`;` + `$LASTEXITCODE`, never `&&`/`||`).

## Review Focus

1. **TCP 32-bit Sequence Wrap-Around & Zero-Window Deadlock:** Guest `seq`/`ack` crossing `0xFFFFFFFF -> 0` or advertising `rcv_wnd == 0` during heavy Play Store APK writes must never stall or drop the connection (pinned in Task 1 unit tests).
2. **User Clicking Window Close (`WM_CLOSE`) Mid-Boot Splash:** Closing the window while `BootWorker` is inside `AngleBackend::create` / `VulkanBackend::create` / `Vm::create_and_load` must cancel cleanly without leaking `instance.lock`, dangling threads, or crashing D3D11 teardown (pinned in Task 2 unit tests).
3. **Oversized or Malformed Display Cmdline / High-DPI Host Monitors:** Requesting `3840x2160` on a `1920x1080` host desktop must scale the initial Win32 window cleanly inside `SPI_GETWORKAREA` without clipping off-screen, and invalid/non-numeric HWC3 boot props must clamp safely to valid bounds (pinned in Task 3 unit tests).
4. **Out-of-Tree App Staging Resilience & Checksum Integrity:** Missing `qiv-deps/apps/` or a tampered APK SHA-256 must fail clearly in `tools/sync_consumer_apps.sh`, while missing optional `qiv-deps/apps/priv/` companion APKs must never break base AOSP builds (pinned in Task 4 & Task 6 checks).
5. **Play Store Overlay Isolation on Clean Base Image:** Updating `gms_packer_init.sh` must never copy base `/system` libraries over QivPlayer's `/system/product` or break base AOSP WebView / Chromium / SystemUI / Launcher3 when `gms_overlay.ext4.img` is attached or omitted (pinned in Task 6 & Task 7 gates).

---

## File Structure

| Responsibility | Files |
|---|---|
| RFC-compliant TCP flow-control & retransmit NAT engine | Create `host/devices/qiv_net_tcp.hpp`; Modify `host/devices/qiv_net.{hpp,cpp}`, `host/tests/test_qiv_audio_and_net.cpp` |
| Non-blocking startup worker & Fluent boot splash | Create `host/app/boot_worker.{hpp,cpp}`; Modify `host/app/CMakeLists.txt`, `host/shell/imgui_overlay.{hpp,cpp}`, `host/app/main.cpp`, `host/tests/CMakeLists.txt`, `host/tests/test_fluent_shell.cpp` |
| Dynamic HWC3 resolution, DPI, refresh & host window sizing | Modify `host/app/instance_manager.{hpp,cpp}`, `host/shell/fluent_theme.{hpp,cpp}`, `host/app/main.cpp`, `guest/android/hardware/qiv/hwc3/{composer.hpp,service.cpp}`, `guest/android/device/qiv/qivplayer/{init.qivplayer.rc,qivplayer_x86_64.mk}`, `host/tests/{test_instance_manager.cpp,test_android_hal_logic.cpp,test_fluent_shell.cpp}` |
| Out-of-tree Chromium (Cromite), Fossify Gallery & `apps/{user,priv}` staging | Create `tools/sync_consumer_apps.sh`; Modify `tools/build_aosp16.sh`, `tools/check_hygiene.py`, `tools/ci_linux_check.sh`, `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`; Delete `guest/android/packages/apps/QivAppCloner/` |
| Standalone clean-room `QivAppCloner` repo & plan | Create `J:\DevDrive\QivAppCloner/` (independent Git repo: `README.md`, `settings.gradle.kts`, `build.gradle.kts`, `app/build.gradle.kts`, `app/src/main/...`, `privapp-permissions-qivappcloner.xml`, `docs/plans/2026-12-07-qiv-app-cloner-plan.md`) |
| Complete GMS overlay packer audit & AOSP/overlay rebuild | Modify `guest/initramfs/gms_packer_init.sh`; Rebuild `build/guest/gms_packer_initramfs.cpio.gz`, NVMe `system.erofs.img` + `vendor.erofs.img`, local `gms_overlay.ext4.img` |
| Phase 6B hardware gates, review & docs | Create `host/tests/test_phase6b_reliability.cpp`; Modify `host/tests/{CMakeLists.txt,test_phase6a_consumer_android.cpp}`, `README.md`, `docs/plans/2026-12-05-roadmap-phases-0-to-6.md` |

---

### Task 1: RFC-Compliant Sliding-Window TCP Engine in `QivNetDevice`

**Files:**
- Create: `host/devices/qiv_net_tcp.hpp`
- Modify: `host/devices/qiv_net.hpp:26-155`
- Modify: `host/devices/qiv_net.cpp:490-914`
- Test: `host/tests/test_qiv_audio_and_net.cpp`

**Interfaces:**
- Consumes: `qiv::devices::QivNetDevice` existing `QivNetConfig`, `push_rx_frame()`, `is_blocked_egress_ipv4()`.
- Produces:
  - `qiv::devices::TcpParsedOptions { uint16_t mss = 1400u; uint8_t wscale = 0u; bool has_wscale = false; }`
  - `qiv::devices::parse_tcp_options(std::span<const uint8_t> opts) noexcept -> TcpParsedOptions`
  - `qiv::devices::tcp_seq_lt(uint32_t a, uint32_t b) noexcept -> bool` and `tcp_seq_le(uint32_t a, uint32_t b) noexcept -> bool`
  - `qiv::devices::TcpSendWindow` (pure header-only sliding retransmit window with `kMaxWindowBytes = 256u * 1024u`, `kBaseRtoMs = 250u`, `kMaxRtoMs = 4000u`, `kMaxRetries = 8u`): `can_send_bytes(uint32_t peer_wnd) const noexcept`, `record_sent(uint32_t seq, std::vector<uint8_t> payload, uint64_t now_ms)`, `on_ack(uint32_t ack_num, uint32_t peer_wnd, uint64_t now_ms) -> TcpAckAction`, `poll_retransmit(uint64_t now_ms) -> TcpRetransmitAction`
  - `QivNetConfig::max_nat_sockets = 512u` default
  - `QivNetDevice::tcp_retransmits() const noexcept -> uint64_t`

- [ ] **Step 1: Write failing unit tests for TCP options, wrap-around sequence arithmetic, receive-window pacing, dup-ACK fast-retransmit, RTO backoff, and zero-window probing**

Add a `TEST_CASE("TcpSendWindow enforces guest RCV.WND, handles 32-bit wrap, fast-retransmits on 3 dup-ACKs, and backs off RTO", "[net][tcp]")` in `host/tests/test_qiv_audio_and_net.cpp` asserting:
- `parse_tcp_options` parses MSS (`1460` clamped to `1400`), WSCALE (`7` clamped to `14`), NOP/EOL padding, and rejects truncated option lengths safely.
- `tcp_seq_lt(0xFFFFFFF0u, 0x00000010u) == true` and `tcp_seq_le(0x00000010u, 0x00000010u) == true`.
- `TcpSendWindow` initialized at `snd_una = 0xFFFFFF00u`: `record_sent` across the 32-bit wrap (`0xFFFFFF00u` + 512 bytes) reduces `can_send_bytes(1024u)` to `512u`; `on_ack` at `0x00000100u` empties the unacked queue cleanly.
- `peer_wnd == 0u` causes `can_send_bytes(0u) == 0u`, and `poll_retransmit` emits a `ZeroWindowProbe` after `500 ms` instead of stalling forever.
- 3 consecutive duplicate ACKs at `snd_una` trigger `TcpAckAction::FastRetransmit` returning the head unacked segment.
- Unacked segment triggers `poll_retransmit` at `t + 250 ms`, doubles RTO (`500 ms`, `1000 ms`, ... capped at `4000 ms`), and signals `AbortReset` after `8` retries.

- [ ] **Step 2: Run test to verify it fails to compile**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`  
Expected: FAIL with missing `devices/qiv_net_tcp.hpp`.

- [ ] **Step 3: Implement `host/devices/qiv_net_tcp.hpp`**

Create `host/devices/qiv_net_tcp.hpp` (`// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0`) implementing `TcpParsedOptions`, `parse_tcp_options`, modular signed-difference `tcp_seq_lt`/`tcp_seq_le`, and `TcpSendWindow` (using `std::deque<TcpUnackedSegment>`, tracking `snd_una_`, `snd_nxt_`, `peer_wnd_`, `dup_ack_count_`, `rto_ms_`, `retry_count_`, and `last_zero_wnd_probe_ms_`).

- [ ] **Step 4: Wire `TcpSendWindow`, TCP SYN options (`MSS=1400`, `WSCALE=4`), `FD_WRITE` TX queueing, and 0%-idle-CPU timer wakeup into `host/devices/qiv_net.{hpp,cpp}`**

Update `host/devices/qiv_net.{hpp,cpp}`:
- Raise `QivNetConfig::max_nat_sockets` default to `512u`.
- Extend `send_tcp_packet` to take `uint16_t window_field` and optional TCP option bytes (`SYN|ACK` advertises `MSS=1400` + `NOP` + `WSCALE=4`, 8 bytes -> header data offset `0x70`).
- In `handle_tcp`: parse `SYN` options (`peer_mss`, `peer_wscale`); on every incoming packet parse `ack_num` and scaled `peer_wnd = rd_be16(tcp + 14) << peer_wscale`, feed `flow.send_win.on_ack(...)` (retransmitting head segment on `FastRetransmit`), and queue unsent payload bytes into `flow.tx_pending` (capped at `256 KiB`) on partial `send()` / `WSAEWOULDBLOCK`, registering `FD_WRITE` on `flow.sock` and advertising host window `((256 KiB - flow.tx_pending.size()) >> 4)` so Linux paces TX smoothly.
- In `poll_nat_sockets`:
  - Drain `flow.tx_pending` on `FD_WRITE` (updating `guest_next_seq` and sending window-update `ACK` once space frees).
  - Pace `recv(flow.sock, ...)` strictly by `std::min(flow.send_win.can_send_bytes(flow.peer_wnd), static_cast<uint32_t>(flow.peer_mss))`; only call `recv()` when >0 bytes allowed AND `rx_ring_->writable_bytes() >= kMinRxHeadroom`. Record every sent segment in `flow.send_win.record_sent(...)`.
  - Poll `flow.send_win.poll_retransmit(now_ms)`: retransmit unacked segments on RTO (incrementing `tcp_retransmits_`), send 1-byte zero-window probe on `ZeroWindowProbe`, or send `RST|ACK` and close flow on `AbortReset`.
  - Compute `status.next_timer_ms` (`INFINITE` when no active flow has unacked segments or zero-window probe pending; otherwise shortest pending RTO/probe delta clamped `10..250 ms`) so `worker_loop` sleeps at `0.0%` host CPU when idle.

- [ ] **Step 5: Add live WHPX 20 MiB sustained TCP download integrity test (`[net][tcp][hw]`)**

In `host/tests/test_qiv_audio_and_net.cpp`, add `TEST_CASE("Live Linux 6.1 qiv_net sustains 20 MiB TCP download with SHA-256 match and <1% idle CPU", "[net][tcp][hw]")`:
- Start an ephemeral local Winsock TCP server on `127.0.0.1:<port>` serving a deterministic 20 MiB payload (`20 * 1024 * 1024` bytes) and compute its host SHA-256.
- Boot Linux 6.1 test initramfs with `dcfg.enable_net = true`, `dcfg.net_cfg.block_host_loopback = false` (scoped strictly to this loopback test fixture; default stays `true`), connect from guest BusyBox `nc 127.0.0.1 <port> | sha256sum` (using a guest-accessible host IP or local non-loopback test endpoint — specifically bind the test server to the host's LAN/non-127 IPv4 or `127.0.0.2` with `block_host_loopback=false` and route via `10.0.2.2`), verify exact 20 MiB byte count and matching SHA-256 digest within `<15 s`, then verify `<1.0%` idle host CPU and `0` HLT exits.

- [ ] **Step 6: Build and run `[net]` + `[wifi][hw]` tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[net],[wifi][hw]" }`  
Expected: PASS (0 warnings, 20 MiB SHA-256 exact match, `<1.0%` idle CPU).

- [ ] **Step 7: Commit**

```powershell
git add host/devices/qiv_net_tcp.hpp host/devices/qiv_net.hpp host/devices/qiv_net.cpp host/tests/test_qiv_audio_and_net.cpp
git commit -m "feat(phase6b): add RFC sliding-window TCP flow control, retransmit, and FD_WRITE queueing to qiv_net"
```

---

### Task 2: Non-Blocking Startup Worker & Animated Fluent Boot Splash

**Files:**
- Create: `host/app/boot_worker.hpp`
- Create: `host/app/boot_worker.cpp`
- Modify: `host/app/CMakeLists.txt`
- Modify: `host/shell/imgui_overlay.hpp:130-216`
- Modify: `host/shell/imgui_overlay.cpp:1165-1240`
- Modify: `host/app/main.cpp:1020-1935`
- Test: `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: `qiv::shell::D3D11SwapChain` (`ID3D11Multithread` already enabled), `qiv::app::InstanceManager`, `qiv::gfx::AngleBackend`, `qiv::gfx::VulkanBackend`, `qiv::vmm::Vm`, `qiv::devices::DeviceSet`.
- Produces:
  - `qiv::app::BootStage` enum (`Idle`, `PreparingInstance`, `InitializingGraphics`, `StartingHypervisor`, `BootingAndroid`, `Ready`, `Failed`, `Cancelled`)
  - `qiv::app::BootSnapshot { BootStage stage; float progress; std::string stage_label; std::string detail_text; std::string error_text; }`
  - `qiv::app::BootResult` (holds moved `InstanceLock`, `InstanceConfig`, `D3D11Compositor`, `AngleBackend`, `VulkanBackend`, `InteropProbeResult`, `Vm`, `DeviceSet`, `pending_mark_gms_booted`)
  - `qiv::app::BootWorker`: `start(BootWorkerConfig, std::function<std::expected<BootResult, std::string>(BootProgressSink&, const std::atomic<bool>&)>)`, `snapshot() const`, `cancel() noexcept`, `take_result() -> std::optional<BootResult>`, `join()`
  - `qiv::shell::HudBootSplashState { bool active = false; bool failed = false; float progress = 0.0f; std::string title; std::string stage_text; std::string error_text; }` inside `HudState::boot`

- [ ] **Step 1: Write failing unit tests for `BootWorker` stage transitions, failure capture, and mid-boot cancellation**

Add a `TEST_CASE("BootWorker advances stages thread-safely, delivers results once, and aborts cleanly on cancel", "[shell][boot]")` in `host/tests/test_fluent_shell.cpp` asserting:
- `start()` runs the worker off-thread, updates `snapshot().stage` / `progress` / `stage_label` cleanly, and `take_result()` returns the payload once (`std::nullopt` on second call).
- Returning `std::unexpected("WHPX disabled")` transitions `snapshot().stage == BootStage::Failed` with `error_text == "WHPX disabled"`.
- Calling `cancel()` while a worker is blocked on a stage immediately sets `cancel_flag`, stops cleanly within `<500 ms` on `join()`, and transitions to `BootStage::Cancelled` with zero resource leak (verified via RAII sentinel counter).

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`  
Expected: FAIL with missing `app/boot_worker.hpp`.

- [ ] **Step 3: Implement `host/app/boot_worker.{hpp,cpp}` and add to `host/app/CMakeLists.txt`**

Implement `BootStage`, `BootSnapshot`, `BootProgressSink`, and `BootWorker` in `host/app/boot_worker.{hpp,cpp}` (`// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0`), linking `boot_worker.cpp` into `qiv_app_core`.

- [ ] **Step 4: Add `HudBootSplashState` and animated Fluent loading splash to `host/shell/imgui_overlay.{hpp,cpp}`**

In `host/shell/imgui_overlay.{hpp,cpp}`:
- Add `HudBootSplashState boot{};` to `HudState`.
- Add `ImGuiOverlay::render_boot_splash(HudState& state)`: renders a centered Fluent card below the 36 px top bar showing QivPlayer title, instance name, smooth animated progress bar (shimmer/indeterminate pulse while `progress < 0.99`), current stage label (`Preparing Android 16 instance...`, `Initializing Vulkan / ANGLE graphics...`, `Starting WHPX hypervisor...`, `Booting Android 16...`), and when `boot.failed == true`, displays the error message with `Open Device Manager` and `Close` buttons.

- [ ] **Step 5: Refactor `host/app/main.cpp` to enter render loop in `<100 ms` and run VM/GPU init on `BootWorker`**

In `host/app/main.cpp`:
- Keep `--manager`, `--dump-metrics`, `--probe-interop`, and `--benchmark-frames` (no VM) synchronous and unchanged.
- In windowed VM mode (`vm_window_mode`), immediately create `Win32Window`, `D3D11SwapChain`, and `ImGuiOverlay`, set `hud.boot.active = true`, and launch `BootWorker` BEFORE entering `while (window.pump_messages())`.
- Inside `BootWorker`, check `cancel_flag` between every stage (`PreparingInstance` -> `InitializingGraphics` -> `StartingHypervisor`), ensuring `active_lock` and partially constructed `Vm`/`DeviceSet`/`AngleBackend`/`VulkanBackend` are destroyed in strict reverse order if cancelled mid-boot.
- In the main render loop, poll `boot_worker.snapshot()`, drive `hud.boot` smoothly, adopt `BootResult` on the UI thread when ready (initializing `RawInputBridge`, `BalloonHudWorker`, and persisting `gms_ever_booted = true` after `vm->start()`), keep the splash visible during `BootStage::BootingAndroid` until `presenter.presented_frame_count() > 0u`, and cancel+join `boot_worker` first during `WM_CLOSE` teardown.

- [ ] **Step 6: Build and verify unit tests + `<20 MiB` pre-D3D11 benchmark**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell],[boot]"; .\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped }`  
Expected: PASS (`pre_d3d11_ws_mb < 20.0`, `interop_ok=true`).

- [ ] **Step 7: Commit**

```powershell
git add host/app/boot_worker.hpp host/app/boot_worker.cpp host/app/CMakeLists.txt host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6b): add non-blocking BootWorker and animated Fluent loading splash to prevent startup Not Responding"
```

---

### Task 3: Dynamic HWC3 Resolution, DPI, Refresh Rate & Work-Area Window Scaling

**Files:**
- Modify: `host/app/instance_manager.hpp:24-46`
- Modify: `host/app/instance_manager.cpp:150-300, 440-506, 610-690`
- Modify: `host/shell/fluent_theme.hpp:10-30`
- Modify: `host/shell/fluent_theme.cpp:10-50`
- Modify: `host/app/main.cpp:1015-1035, 1325-1340, 1515-1540, 1690-1725`
- Modify: `guest/android/hardware/qiv/hwc3/composer.hpp:10-46`
- Modify: `guest/android/hardware/qiv/hwc3/service.cpp:35-50, 194-216`
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.rc:15-30`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:98-117`
- Test: `host/tests/test_instance_manager.cpp`, `host/tests/test_android_hal_logic.cpp`, `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Produces:
  - `InstanceConfig::refresh_hz` (`uint32_t`, default `60u`, allowed `60u` or `120u`), Desktop default `width = 1920u`, `height = 1080u`, `dpi = 280u`; Low default `width = 1280u`, `height = 720u`, `dpi = 240u`.
  - Kernel cmdline parameters emitted by `build_android_launch_plan`: `androidboot.qiv_width=<W> androidboot.qiv_height=<H> androidboot.qiv_dpi=<DPI> androidboot.qiv_refresh_hz=<HZ>`.
  - `qiv::shell::compute_fitted_window_client_size(uint32_t guest_w, uint32_t guest_h, uint32_t top_bar_h, uint32_t work_w, uint32_t work_h) noexcept -> std::pair<uint32_t, uint32_t>` (scales `3840x2160` or `1920x1080` or portrait `1080x1920` cleanly into 88% of `SPI_GETWORKAREA` while preserving exact guest aspect ratio!).
  - `qiv::hwc3::DisplayConfig { uint32_t width; uint32_t height; uint32_t dpi; uint32_t refresh_hz; }` and `qiv::hwc3::parse_display_config(std::string_view w_str, std::string_view h_str, std::string_view dpi_str, std::string_view hz_str) noexcept -> DisplayConfig` (clamps `width`/`height` to `[540, 3840]`, `dpi` to `[120, 640]`, `refresh_hz` to `{60, 120}`, defaults `1280x720 @ 240 dpi @ 60 Hz` on empty/malformed inputs).

- [ ] **Step 1: Write failing unit tests for display cmdline propagation, HWC3 config parser, and host work-area window fitting**

- In `host/tests/test_instance_manager.cpp`: verify Desktop `create_instance` defaults to `1920x1080 @ 280 dpi @ 60 Hz`, Low defaults to `1280x720 @ 240 dpi @ 60 Hz`, `instance.json` round-trips `width`/`height`/`dpi`/`refresh_hz`, and `build_android_launch_plan` emits `androidboot.qiv_width=1920 androidboot.qiv_height=1080 androidboot.qiv_dpi=280 androidboot.qiv_refresh_hz=60` (and clamps invalid values safely).
- In `host/tests/test_android_hal_logic.cpp`: verify `qiv::hwc3::parse_display_config` handles `"1920","1080","280","120"`, `"3840","2160","480","60"`, portrait `"720","1280","240","60"`, and malformed `"abc","-1","9999","999"` safely.
- In `host/tests/test_fluent_shell.cpp`: verify `compute_fitted_window_client_size(3840, 2160, 36, 1920, 1040)` fits inside `1920x1040` with 16:9 guest area below the 36 px top bar, and portrait `compute_fitted_window_client_size(1080, 1920, 36, 1920, 1040)` fits vertically with exact 9:16 guest aspect ratio.

- [ ] **Step 2: Run tests to verify they fail**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`  
Expected: FAIL with missing `parse_display_config`, `compute_fitted_window_client_size`, and `refresh_hz`.

- [ ] **Step 3: Implement host display config & work-area fitting (`instance_manager.{hpp,cpp}`, `fluent_theme.{hpp,cpp}`, `main.cpp`)**

- Add `refresh_hz` to `InstanceConfig` + JSON serializer/deserializer; default Desktop instances to `1920x1080 @ 280 dpi` and Low to `1280x720 @ 240 dpi`; emit `androidboot.qiv_{width,height,dpi,refresh_hz}` in `build_android_launch_plan`.
- Implement `compute_fitted_window_client_size` in `host/shell/fluent_theme.{hpp,cpp}`.
- In `host/app/main.cpp`: persist `width`/`height`/`dpi` edits in `SaveSettings` (clamped `540..3840` / `120..640`), size the initial player window via `SystemParametersInfoW(SPI_GETWORKAREA, ...)` + `compute_fitted_window_client_size`, and initialize `input_bridge->set_viewport` with the instance's `width`/`height` instead of hardcoded `1280x720`.

- [ ] **Step 4: Implement guest HWC3 dynamic display config (`hwc3/composer.hpp`, `hwc3/service.cpp`, `init.qivplayer.rc`, `qivplayer_x86_64.mk`)**

- Add `DisplayConfig` and `parse_display_config` to `guest/android/hardware/qiv/hwc3/composer.hpp` and store `dpi_` on `QivHwc3Composer` (`dpi()` getter).
- In `guest/android/hardware/qiv/hwc3/service.cpp`: include `<cutils/properties.h>`, read `ro.boot.qiv_width`, `ro.boot.qiv_height`, `ro.boot.qiv_dpi`, `ro.boot.qiv_refresh_hz` in `QivComposerClient()`, pass them to `composer_`, and return `static_cast<int32_t>(composer_.dpi() * 1000u)` for `DisplayAttribute::DPI_X`/`DPI_Y`.
- In `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`: remove hardcoded `ro.sf.lcd_density=240` from `PRODUCT_VENDOR_PROPERTIES` so `init.qivplayer.rc` sets it cleanly before SurfaceFlinger starts.
- In `guest/android/device/qiv/qivplayer/init.qivplayer.rc` (`on early-init`): set `setprop ro.sf.lcd_density ${ro.boot.qiv_dpi:-240}` (using valid `init.rc` property syntax verified by `host_init_verifier`; or explicit fallback `on early-init && property:ro.boot.qiv_dpi=*`).

- [ ] **Step 5: Build and run host unit tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance],[hal],[fluent]" }`  
Expected: PASS (0 warnings).

- [ ] **Step 6: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/shell/fluent_theme.hpp host/shell/fluent_theme.cpp host/app/main.cpp guest/android/hardware/qiv/hwc3/composer.hpp guest/android/hardware/qiv/hwc3/service.cpp guest/android/device/qiv/qivplayer/init.qivplayer.rc guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk host/tests/test_instance_manager.cpp host/tests/test_android_hal_logic.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6b): wire dynamic HWC3 resolution, DPI, refresh rate, and host work-area window scaling"
```

---

### Task 4: Out-of-Tree Chromium (Cromite), Fossify Gallery & Modular `qiv-deps/apps/{user,priv}` Staging

**Files:**
- Create: `tools/sync_consumer_apps.sh`
- Modify: `tools/build_aosp16.sh:75-120`
- Modify: `tools/check_hygiene.py:17-30`
- Modify: `tools/ci_linux_check.sh:17-35`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:80-100`
- Delete: `guest/android/packages/apps/QivAppCloner/` (all files — moved to standalone clean-room repo in Task 5)
- Test: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Produces:
  - `tools/sync_consumer_apps.sh`: idempotently downloads & SHA-256-verifies pinned GitHub release APKs for **Cromite (`x64_ChromePublic.apk` -> `qiv-deps/apps/user/Chromium.apk`)** and **Fossify Gallery (`gallery-*.apk` -> `qiv-deps/apps/user/FossifyGallery.apk`)** into `J:\DevDrive\qiv-deps\apps\user\` (creating empty `qiv-deps/apps/priv/` for standalone companion repos).
  - `tools/build_aosp16.sh`: dynamically scans `qiv-deps/apps/user/*.apk` (`/system/product/app/`, `presigned: true`, `dex_preopt: { enabled: false }`) and `qiv-deps/apps/priv/*.apk` (+ optional matching `privapp-permissions-<stem>.xml`, `/system/priv-app/`, `privileged: true`, `certificate: "platform"`), generating `device/qiv/qivplayer/prebuilt_apps/Android.bp` and `prebuilt_apps.mk` included via `-include device/qiv/qivplayer/prebuilt_apps/prebuilt_apps.mk` in `qivplayer_x86_64.mk`.

- [ ] **Step 1: Write failing config unit test in `host/tests/test_android_hal_logic.cpp`**

Update the `[hal][config]` test in `host/tests/test_android_hal_logic.cpp` to assert that:
- `qivplayer_x86_64.mk` no longer hardcodes `Browser2`, `Gallery2`, or in-repo `QivAppCloner`,
- `qivplayer_x86_64.mk` includes `-include device/qiv/qivplayer/prebuilt_apps/prebuilt_apps.mk`,
- `tools/sync_consumer_apps.sh` exists and verifies SHA-256 checksums.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]"`  
Expected: FAIL because `Browser2`/`Gallery2`/`QivAppCloner` are still in `qivplayer_x86_64.mk` and `sync_consumer_apps.sh` does not exist.

- [ ] **Step 3: Create `tools/sync_consumer_apps.sh` (LF line endings, ShellCheck-clean)**

Query the latest stable release tags from GitHub API (`uazo/cromite` for `x64_ChromePublic.apk` and `FossifyOrg/Gallery` for the universal/foss release APK), pin their exact tag/URL/SHA-256 inside `tools/sync_consumer_apps.sh`, download into `J:\DevDrive\qiv-deps\apps\user\{Chromium.apk,FossifyGallery.apk}` with atomic `.tmp` + `sha256sum -c` verification (failing immediately on mismatch!), and ensure `J:\DevDrive\qiv-deps\apps\priv\` exists.

- [ ] **Step 4: Update `tools/build_aosp16.sh` & `qivplayer_x86_64.mk`, and remove in-repo `QivAppCloner`**

- Remove `guest/android/packages/apps/QivAppCloner/` from QivPlayer's repository.
- In `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`: remove `Browser2`, `Gallery2`, `QivAppCloner`, `privapp-permissions-qivappcloner.xml`; add `-include device/qiv/qivplayer/prebuilt_apps/prebuilt_apps.mk` (keeps `webview`, `Contacts`, `Settings`, `Files`, `Launcher3QuickStepGo`).
- In `tools/build_aosp16.sh`: remove the `packages/apps/QivAppCloner` rsync block; add automatic discovery & Soong `android_app_import` generation for `qiv-deps/apps/user/*.apk` and `qiv-deps/apps/priv/*.apk` (+ optional `privapp-permissions-*.xml`), handling empty `priv/` cleanly without failing the build.
- Run `wsl.exe -d Ubuntu -- bash /mnt/j/DevDrive/QivPlayer/tools/sync_consumer_apps.sh` to fetch & verify Chromium + Fossify Gallery into `J:\DevDrive\qiv-deps\apps\user\`.

- [ ] **Step 5: Verify Linux hygiene, ShellCheck, and `[hal][config]` tests**

Run: `wsl.exe -d Ubuntu -- bash /mnt/j/DevDrive/QivPlayer/tools/ci_linux_check.sh; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][config]" }`  
Expected: PASS (0 ShellCheck warnings, SHA-256 APKs staged in `qiv-deps/apps/user/`, zero APKs in `git status`).

- [ ] **Step 6: Commit**

```powershell
git add -A
git commit -m "feat(phase6b): add out-of-tree Chromium and Fossify Gallery staging and decouple QivAppCloner"
```

---

### Task 5: Scaffold Standalone Clean-Room `QivAppCloner` Repository & Plan

**Files (External Repo — NOT inside `J:\DevDrive\QivPlayer`):**
- Create: `J:\DevDrive\QivAppCloner\README.md`
- Create: `J:\DevDrive\QivAppCloner\LICENSE`
- Create: `J:\DevDrive\QivAppCloner\.gitignore`
- Create: `J:\DevDrive\QivAppCloner\settings.gradle.kts`, `build.gradle.kts`, `app\build.gradle.kts`
- Create: `J:\DevDrive\QivAppCloner\app\src\main\AndroidManifest.xml`
- Create: `J:\DevDrive\QivAppCloner\app\src\main\res\drawable\ic_launcher_foreground.xml` (clean vector icon)
- Create: `J:\DevDrive\QivAppCloner\app\src\main\java\com\qivplayer\appcloner\MainActivity.kt` (clean-room Material 3 skeleton)
- Create: `J:\DevDrive\QivAppCloner\aosp\privapp-permissions-qivappcloner.xml`
- Create: `J:\DevDrive\QivAppCloner\docs\plans\2026-12-07-qiv-app-cloner-plan.md`

- [ ] **Step 1: Initialize standalone Git repository at `J:\DevDrive\QivAppCloner`**

Create `J:\DevDrive\QivAppCloner` and initialize `git init -b main`.

- [ ] **Step 2: Author clean-room Android 16 Gradle skeleton, adaptive vector icon, `privapp-permissions-qivappcloner.xml`, and `README.md`**

Document exact staging workflow for QivPlayer (`Copy app-release.apk + aosp/privapp-permissions-qivappcloner.xml into J:\DevDrive\qiv-deps\apps\priv\` and run `tools/build_aosp16.sh`).

- [ ] **Step 3: Author comprehensive standalone implementation plan (`J:\DevDrive\QivAppCloner\docs\plans\2026-12-07-qiv-app-cloner-plan.md`)**

Cover clean-room Android 16 multi-clone architecture:
- Multi-clone backend supporting both `USER_TYPE_PROFILE_CLONE` and `USER_TYPE_FULL_SECONDARY` (`fw.max_users=8`) for multiple isolated accounts with 100% intact APK signatures,
- Real app icon loading (`PackageManager.getApplicationIcon`), search/filter (User vs System apps),
- Custom clone label/badge + pinned Home Screen shortcuts (`ShortcutManager.requestPinShortcut`),
- Per-clone storage size query (`StorageStatsManager`), 1-tap Launch (`LauncherApps.startMainActivity`), Force Stop, Clear Cache/Data, App Info, and Uninstall.

- [ ] **Step 4: Commit initial clean-room scaffold inside `J:\DevDrive\QivAppCloner`**

```powershell
Push-Location J:\DevDrive\QivAppCloner; git add -A; git commit -m "chore: scaffold standalone clean-room QivAppCloner Android 16 project and plan"; git status --short; Pop-Location
```
Expected: Clean initial commit in `J:\DevDrive\QivAppCloner`; `J:\DevDrive\QivPlayer` remains untouched.

---

### Task 6: Complete GMS Overlay Packer Audit & Rebuild AOSP 16 + Play Store Overlay

**Files:**
- Modify: `guest/initramfs/gms_packer_init.sh:105-195`
- Rebuild (untracked staged artifacts): `build/guest/gms_packer_initramfs.cpio.gz`, `J:\DevDrive\qiv-deps\stage\aosp16\{system.erofs.img,vendor.erofs.img,gms_overlay.ext4.img}`

- [ ] **Step 1: Audit official Android 36 `google_apis_playstore;x86_64` `system.img` package/permission/overlay layout and update `guest/initramfs/gms_packer_init.sh`**

Inspect what packages/permissions/overlays Google Play Store & `MinuteMaidActivity` require on API 36:
- Add `PlayAutoInstallConfig*`, `GooglePlayServicesUpdater*`, `GoogleExtServices*` (only if not conflicting with AOSP), and safe GMS `overlay/*Gms*` / `*Play*` / `*Google*` RROs (strictly excluding SystemUI/Launcher3 overlays and base `/system` binaries) to `copy_tree_allowlist` in `guest/initramfs/gms_packer_init.sh`.
- Ensure LF line endings and run `shellcheck` via `tools/ci_linux_check.sh`.

- [ ] **Step 2: Rebuild `build/guest/gms_packer_initramfs.cpio.gz`**

Run: `.\tools\wsl-kernel.ps1 -InitramfsOnly`  
Expected: `build/guest/gms_packer_initramfs.cpio.gz` built cleanly (`~3.0 MB`).

- [ ] **Step 3: Rebuild NVMe AOSP 16 `systemimage vendorimage` (with dynamic HWC3, Chromium, and Fossify Gallery)**

Ensure NVMe AOSP VHDX volumes are mounted at `/mnt/wsl/aosp` and `/mnt/wsl/aosp-out` (note: mounting via `wsl --mount --vhd` requires an elevated PowerShell prompt if WSL restarted since last mount), then run:
`wsl.exe -d Ubuntu -- bash /mnt/j/DevDrive/QivPlayer/tools/build_aosp16.sh -j 12 --targets "systemimage vendorimage"`  
Expected: Staged `J:\DevDrive\qiv-deps\stage\aosp16\{system.erofs.img,vendor.erofs.img}` updated with dynamic HWC3, Chromium (`Cromite`), Fossify Gallery, and zero `Browser2`/`Gallery2`/`QivAppCloner`.

- [ ] **Step 4: Re-pack local `J:\DevDrive\qiv-deps\stage\aosp16\gms_overlay.ext4.img` using updated `qivplayer.exe --install-gms`**

Run: `.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --install-gms --accept-gms-disclaimer --gms-overlay "..\qiv-deps\stage\aosp16\gms_overlay.ext4.img"`  
Expected: `[GMS] Ready: ...\gms_overlay.ext4.img` with exit code `0`.

- [ ] **Step 5: Commit `guest/initramfs/gms_packer_init.sh`**

```powershell
git add guest/initramfs/gms_packer_init.sh
git commit -m "feat(phase6b): expand GMS overlay packer allowlist for Play Store self-update and Sign-In reliability"
```

---

### Task 7: Phase 6B End-to-End Hardware Gates, Fresh Pro Review, Full CI & Documentation

**Files:**
- Create: `host/tests/test_phase6b_reliability.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `host/tests/test_phase6a_consumer_android.cpp:475-565`
- Modify: `README.md`
- Modify: `docs/plans/2026-12-05-roadmap-phases-0-to-6.md`

- [ ] **Step 1: Update `host/tests/test_phase6a_consumer_android.cpp` for Chromium, Fossify Gallery, and conditional `QivAppCloner`**

- Replace `org.chromium.webview_shell` / `com.android.gallery3d` checks with Chromium (`org.chromium.chrome` / Cromite package) and Fossify Gallery (`org.fossify.gallery`) package presence + clean cold launch (assert zero `FATAL EXCEPTION` in logcat after launching both!).
- Guard `com.qivplayer.appcloner` assertions with `if (pm_list.find("package:com.qivplayer.appcloner") != std::string::npos)` so they run whenever the standalone app is staged via `qiv-deps/apps/priv/` and skip cleanly when omitted.

- [ ] **Step 2: Create `host/tests/test_phase6b_reliability.cpp` and register in `host/tests/CMakeLists.txt`**

Add two Catch2 hardware gates (`[phase6b][hw]` guarded by `QIV_REQUIRE_PHASE6B_RELIABILITY`, and `[phase6b][gms][hw]` optional when local `gms_overlay.ext4.img` exists):
1. **`[phase6b][hw]`:** Boots Desktop instance at `1920x1080 @ 280 dpi`:
   - Verifies `wm size` reports `Physical size: 1920x1080` and `wm density` reports `Physical density: 280`.
   - Verifies Chromium and Fossify Gallery launch cleanly and stay alive (`pidof` non-empty, `0` crashes in `AndroidRuntime:E` / `DEBUG:F`).
   - Verifies a multi-megabyte HTTPS fetch from inside Android (`curl`/Download or Chromium/Python test over `qiv_net` Wi-Fi) completes cleanly without stalling, while SSRF still drops `169.254.169.254`.
   - Verifies settled idle host CPU `<1.0%`, `0` HLT exits, `0` CPU readbacks, clean stop `<1000 ms`.
2. **`[phase6b][gms][hw]`:** Boots with local read-only `gms_overlay.ext4.img` at `1920x1080 @ 280 dpi`:
   - Launches `com.android.vending` and Google Sign-In (`MinuteMaidActivity` / `AddAccount`), verifies zero fatal crashes, verifies non-blank rendered content (`count_diff` on guest framebuffer after opening Play Store / Sign-In), and verifies base Chromium & Fossify Gallery remain intact through `overlayfs`.

- [ ] **Step 3: Run strict Phase 6B hardware gates and full `.\tools\ci-check.ps1`**

Run:
```powershell
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6A_CONSUMER = '1'
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
.\tools\ci-check.ps1
```
Expected: 100% CTests PASS, `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings, Linux hygiene/ShellCheck/ASan+UBSan PASS.

- [ ] **Step 4: Run fresh Pro whole-branch code review (`82ae6b3..HEAD`) and resolve any Critical/Important findings via TDD**

Dispatch a fresh Pro reviewer subagent covering all Phase 6B commits, fix every verified Critical/Important issue, and re-run `.\tools\ci-check.ps1` + `--benchmark-frames 60 --uncapped` (`pre_d3d11_ws_mb < 20.0`).

- [ ] **Step 5: Update `README.md` & `docs/plans/2026-12-05-roadmap-phases-0-to-6.md` and commit**

Record exact verified Phase 6B numbers, confirm `git ls-files | Select-String -Pattern '\.(img|apk|zip)$'` is empty, and commit cleanly without pushing unless approved.

---

## Self-Review Check (Completed)

1. **Spec coverage:** Every Part 1 item in [2026-12-07-phase-6b-6c-6d-master-design.md](../design/2026-12-07-phase-6b-6c-6d-master-design.md) (`6B.1` Boot Splash -> Task 2; `6B.2` Full TCP NAT -> Task 1; `6B.3` Working Play Store & Sign-In -> Tasks 1, 6, 7; `6B.4` Dynamic HWC3 Resolution/DPI/Refresh -> Task 3; `6B.5` Chromium, Fossify Gallery, `qiv-deps/apps/{user,priv}` & standalone `J:\DevDrive\QivAppCloner` -> Tasks 4, 5, 7) is explicitly mapped.
2. **Type & interface consistency:** `TcpSendWindow` / `parse_tcp_options` (Task 1), `BootWorker` / `BootStage` / `HudBootSplashState` (Task 2), `InstanceConfig::refresh_hz` / `compute_fitted_window_client_size` / `qiv::hwc3::parse_display_config` (Task 3), and `qiv-deps/apps/{user,priv}` (Tasks 4 & 5) match cleanly across all tasks.
3. **Review Focus coverage:** All 5 failure modes are explicitly pinned in Task 1, 2, 3, 4, 6, and 7 tests.
4. **Proportion:** Concise task steps with signatures, assertions, and verification commands rather than code transcripts.
