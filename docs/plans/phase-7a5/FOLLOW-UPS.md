<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Follow-ups that Phase 7A.5 defers on purpose

Draft issue text. The owner files these. The agent does not create issues in bulk.

1. **GPU process and one device per app (Scheduled in Phase 7B.6).** Move the Vulkan decoder, replay, tables and the host
   driver out of the VMM process. Give each app uid its own `VkDevice`. This unlocks an honest
   Vulkan 1.3 (`bufferDeviceAddress`) and closes the device-local memory question from #23. Start
   from the design written in S2.10: `docs/design/2026-12-12-gpu-process-boundary-design.md`.
   *(Phase 7A.5 lesson: Lavapipe+VVL oracle fuzzing closed 106 validation/DoS classes across 8.41 CPU-h / 50.0M units, confirming that host validation is strong but architectural process isolation + per-UID `VkDevice` remain the right boundary for untrusted Vulkan 1.3 / indirect-draw workloads.)*
2. **Device-local memory is not cleared between apps (Scheduled in Phase 7B.6).** Images and device-local buffers can show
   stale contents from another session on the shared device. Decide between clear-on-first-use and
   one device per app (item 1).
3. **IPv6 in the NAT (Fast fallback DONE in Phase 7B.0; full dual-stack optional).** Phase 7B.0 landed RFC 4443 ICMPv6 Destination Unreachable fast fallback (`12795d4`, `0428412`, `79cbafa`, `f269ced`; live WHPX `[phase7b][hw][ipv6]` PASS at `95.1 ms`, zero host IPv6 sockets) so apps fall back immediately to IPv4 instead of timing out. Full dual-stack IPv6 NAT remains deferred pending the mandatory IPv6 SSRF policy specified in `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` Section 7.
4. **DNS over TCP to the built-in resolver address.** Large answers need it.
5. **[DONE in Phase 7B.3] Microphone capture.** Phase 7B.3 landed bidirectional `/dev/qiv_audio` WASAPI capture (`h2g` `16 KiB` SPSC ring, IRQ-driven blocking `qiv_audio_read()`, `SIGKILL` auto-stop `<= 250 ms` on `android.hardware.audio.service-aidl.example`, cross-session stale-buffer drain, on-demand `IAudioCaptureClient` with `AUTOCONVERTPCM` fallback, `0%` idle CPU, live Microphone/Speaker endpoint selection in Sound Settings), honestly removing `android.hardware.microphone` from `qiv_unavailable_features.xml` and restoring `android.hardware.audio.low_latency.xml` (verified live by `[phase7b][hw][audio_capture]` and `[phase7a5][hw][features]`; see `docs/plans/phase-7b/7B3-HAL-REALISM-AUDIO-AUDIT.md`).
6. **Real sync fences (Scheduled in Phase 7B.6).** A guest sync-file driver would let the compositor latch on a fence and
   remove the app-side wait in the release handler.
7. **Register a QivPlayer driver ID with Khronos** (decision D6).
8. **Code-signing certificate** (decision D12).
9. **Full dEQP must-pass in the nightly**, beyond the subset in S6.1 (`17` Pass / `2` NotSupported / `0` Fail on `dEQP-VK.info.*` including `device_mandatory_features`, `6/6` Pass on `dEQP-VK.api.smoke.*`; no `android.software.vulkan.deqp.level` feature declared yet).
10. **[NOT NEEDED — CLOSED in S3.3] Loader support for KASLR.** Both hardened `dev` and `shipping` Linux 6.1.193 kernels relocate `_text` cleanly on the existing direct-boot WHPX loader (verified live in `[kernel][hw]` across W3–W6).
11. **[DONE in Phase 7B.0] Two days of triage on the flagship-app backlog** before Phase 7B.1 implementation starts — completed and recorded in `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` (Play Store feature/DPI/ABI audit, `com.android.chrome` `crbug.com/1303857` dossier, `com.supercell.clashofclans` Promon SHIELD dossier, `com.edkongames.mobs` & YouTube frame-pacing/AAudio telemetry, and failure partition into `7B.1`–`7B.7` / `7C` / non-goals).
12. **Per-app network accounting.** The NAT sees packets, not uids, so S4.2 can only promise that a
    new flow always gets a slot. Fairness per app needs the guest kernel to tag flows.
13. **Restart of a failed device worker (Scheduled in Phase 7B.6).** After S4.6 a worker that hits an exception takes its
    device down until the VM restarts; Phase 7B.6 adds a crash-recovery watchdog for out-of-process GPU/video/device workers.
14. **Indirect draw parameters (Scheduled in Phase 7B.6).** They are read by the GPU and cannot be checked in the decoder
    (S2.5). The GPU process is the answer (item 1).
15. **Local Windows 11 `clang-cl-asan` startup crash (LLVM 19.1.5).** On the development workstation
    (Windows 11 x64), `clang-cl-asan` builds compile and link cleanly, but executing
    `build/clang-cl-asan/host/tests/qiv_host_tests.exe` aborts before `main()` with
    `interception_win: unhandled instruction at 0x7fffaa844a40`. Per decision D15, Windows ASan is
    verified via the hosted `Windows x64 ASan & Clang-Tidy` CI job (`windows-2022`) and Linux
    ASan+UBSan runs locally in WSL2 (`tools/ci_linux_check.sh`). Re-evaluate when upgrading the
    local LLVM toolchain past 19.1.5.
16. **[CLOSED in `f6c436b`] Pre-existing `[phase3][hw]` triangle snapshot rotation-aliasing flake (`host/tests/test_phase3_angle_triangle.cpp`).**
    Observed during the W0 full `[hw]~[soak]` baseline run on `81c6a8e`: `REQUIRE(diff_pixels > 5000u)`
    failed with `3514 > 5000` (`fps=2035.24`) when two polled snapshots landed ~125 frames (`~2π`)
    apart. Fixed in `f6c436b` by comparing candidate snapshots after the early snapshot and keeping
    the largest changed-pixel count (with the final frame after `QIV_TRIANGLE_DONE` as the last
    candidate): negative control (`--angle-step 6.2831853`) failed at the rotation check (`best_diff=15 <= 5000`),
    30/30 GREEN repeats passed (`min_best_diff=76,079`), and `[phase3][hw]` passed in the full
    43-filter run (`best_diff=77,637`, `fps=2569.17`).
    Note: the Phase 3 test still fails if the host polling loop sees its first frame only after the
    guest drew its last frame (the old test had the same gap; recorded, not changed).
17. **Phase 4 warm-boot timing under host contention (`host/tests/test_phase4_aosp_boot.cpp:525`).**
    Observed during the 48-minute 43-filter `[hw]~[soak]` run on `f6c436b`: AOSP 16 booted cleanly
    to `sys.boot_completed=1` (`first_frame_sec=6.847s`, `halt_exits=0`, `cpu_readback_count=0`),
    but `REQUIRE(boot_completed_sec < 15.0)` failed at `16.494s < 15.0` (while the other 16 switched
    Android gates also ran +27% slower than on `7ce5fe1`). Measured on the exact same binary
    (`qiv_host_tests.exe` SHA-256 `025559a8...fe6a`) on `main` (`3efa9d1`) without modifying code or
    the 15 s limit:
    - **Series A (5×, machine as-is, CPU `6.25%`):** `5/5` PASS — `first_frame_sec` `4.850 / 4.969 / 5.066 s`
      (min/median/max), `boot_completed_sec` **`11.015 / 11.175 / 11.618 s`**, `total_sec` `70.769 / 83.350 / 96.200 s`.
    - **Series B (10×, quiet machine after `wsl --shutdown` + 60 s CPU `< 10%`, CPU `4.39%`):** `10/10` PASS —
      `first_frame_sec` `4.845 / 4.957 / 5.188 s`, `boot_completed_sec` **`10.908 / 11.123 / 11.404 s`**,
      `total_sec` `73.365 / 78.560 / 81.569 s`.
    Classified as host contention on `f6c436b` per D16; S0.1 closed as `done`, 15 s limit unchanged,
    and Series B median (`11.123 s`) is tracked on every wave gate.
18. **`DeviceSet` vs `Vm` teardown order on exception unwind (no code change in W0).**
    When a Catch2 assertion throws (or any exception unwinds) in a scope where `vm` is declared
    before `devices` without a later-declared RAII teardown guard that stops/joins `vm` first,
    `~DeviceSet()` destroys host devices while guest vCPUs are still running (observed in
    `[phase4][hw]` as `[QivVMM] MMIO emulation failed (vp=1 gpa=0xC00010C0 status=0x00000002)`).
    - **`[hw]` test files with this declaration order (9 files; remaining 8 `[hw]` files with
      `DeviceSet` already guard teardown via a destructor/scope guard declared after `devices`):**
      - `host/tests/test_phase2_io_and_adb.cpp` (`vm` L355, `devices` L366)
      - `host/tests/test_phase3_angle_triangle.cpp` (`vm` L150, `devices` L156)
      - `host/tests/test_phase4_aosp_boot.cpp` (`init_vm` L427 / `init_devices` L430; `vm` L461 / `devices` L466)
      - `host/tests/test_phase6b_reliability.cpp` (2nd test case, 2nd boot only: `vm2` L942, `devices2` L947 — `guard` was declared earlier at L830, so on unwind `devices2` destroys while `vm2` still runs and `~VmGuard()` later dereferences freed `vm2`/`devices2`)
      - `host/tests/test_qiv_asg.cpp` (`vm` L308, `devices` L318)
      - `host/tests/test_qiv_audio_and_net.cpp` (`vm` L379 / `devices` L387; L470 / L476; L677 / L689)
      - `host/tests/test_qiv_balloon.cpp` (`vm` L144, `devices` L151)
      - `host/tests/test_qiv_bus.cpp` (`vm` L193, `devices` L202)
      - `host/tests/test_qiv_touch.cpp` (`vm` L165, `devices` L171)
    - **Product paths audit:**
      - `host/app/main.cpp`: safe during boot (`VmBootResult::~VmBootResult()` L1503–1528 calls `vm->request_stop(); vm->join();` at L1508–1511 before `devices->stop(); devices.reset();` at L1515–1518) and safe on normal exit (L3450–3460 stops/joins `vm` before `devices->stop(); devices.reset();`, with zero early `return`s between `adopt_boot_result` at L2097–2098 and L3450). **Exception-unwind gap:** locals `vm` (L1482) and `devices` (L1483) have no RAII guard after L2098, so an uncaught C++ exception between L2098 and L3450 can destroy `devices` before `vm` has stopped.
      - `host/app/gms_installer.cpp`: safe on normal exit (L858–862 stops/joins `vm` before `devices->stop(); devices.reset();`, no early `return` between `vm->start()` at L835 and L858). **Exception-unwind gap:** `vm` (L821) is declared before `devices` (L832), so an exception in the poll loop (L840–856) can destroy `devices` before `vm` stops.
      - `host/app/headless_runner.cpp`: safe on normal exit (L166–173 stops/joins `vm` before `devices->stop(); devices.reset();`, no early `return` between `vm->start()` at L150 and L166). **Exception-unwind gap:** `vm` (L70) is declared before `devices` (L85), so an exception in L150–166 can destroy `devices` before `vm` stops (and `g_active_vm` at L91 also keeps `vm` alive).
19. **External internet dependency in `[phase6b][hw]~[gms]` (`host/tests/test_phase6b_reliability.cpp:544`).**
    Observed during W1 gate Run 1 on `708f059`: `(echo ...; sleep 3) | nc speed.cloudflare.com 80`
    returned `BYTES=0` when external `http://speed.cloudflare.com/__down?bytes=4194304` was
    temporarily throttling/timing out directly on the Windows host (`6.9 s`, `5.2 s`, then `44.5 s`
    timeout on 3 consecutive host checks). Once `speed.cloudflare.com:80` recovered (`0.85–0.99 s`,
    `34–39 Mbps`, 5/5 host checks), Run 2 passed 44/44 (`[phase6b][hw]~[gms]` `70` asserts in `76.8 s`).
    Consider replacing or supplementing the external port-80 download in Wave 4 with a deterministic
    local test server (or retry) so external ISP/CDN throttling cannot flake hardware gates.
20. **`AppTabBridge::event_loop` first-boot `adb disconnect` + retry budget (`host/app/app_tab_bridge.cpp:741-755`).**
    During `S3.5a` testing on a virgin `userdata.ext4.img`, `adb connect` before `adbd` finished starting
    cached an `offline` transport in host `adb` server until `adb disconnect` cleared it, and virgin
    `.capex` decompression on slow profiles can exceed the current 30 s retry budget. Add `adb disconnect`
    before retry and widen the virgin-boot connect window (deferred out of W3 to keep scope closed).
21. **Runtime `QivHostRingIOStream::writeFully` holding `backend_.angle_mutex_` (Scheduled in Phase 7B.6).**
    Commit `ca81631` fixed the 4-thread shutdown deadlock in `QivAsgDevice::stop()` by signaling all live
    contexts before joining `dispatcher_thread_`. During normal runtime (not shutdown), a hung or hostile
    guest app that stops draining its `from_host` reply ring while its host `RenderThread` holds
    `backend_.angle_mutex_` inside `writeFully()` could still stall sibling ANGLE sessions. Moving the
    graphics backend into out-of-process `qiv_gpu_worker.exe` (item 1) or bounding/unlocking reply flushes
    closes the runtime variant.
22. **Remaining `#19` supply-chain controls (Owner-deferred past Wave 5/6).**
    Keep GitHub Issue `#19` open until the owner either implements or explicitly defers: (a) a
    project-controlled Digitalis mirror (`tools/sync_digitalis.sh` currently fetches pinned upstream),
    (b) signed attestation for release Android images, and (c) Authenticode code signing (`D12`, item 8).
23. **Owner-gated `#7` & `#10` operations.**
    (a) Commit `D14` `age` public recipient `.github/fuzz-artifact-recipient.txt` and trigger
    `fuzz-nightly.yml`, plus register the `D7` Task Scheduler nightly hardware gate (`docs/OPERATIONS-NIGHTLY.md`)
    for 7 green nights (or waive) to close `#7`. (b) Generate real `D8` Android release keys outside the
    repository/CI and run `QIV_IMAGE_FLAVOUR=shipping` to close `#10`.
24. **Lazy `qiv_pcache` registration for guest-`dlopen`'d secondary ARM64 libraries (Discovered in Phase 7B.1).**
    `QIV_OPENBOOK_PCACHE_V2_HOOK` registers libraries loaded via ART `System.loadLibrary()` ->
    `NdktNativeBridge::LoadGuestLibrary()`, whereas secondary `.so` libraries loaded via guest-to-guest
    `dlopen()` (e.g., Unity `libil2cpp.so` loaded by `libunity.so`) pass directly through guest `linker64`
    without calling `LoadGuestLibrary()`. Consider adding throttled, negative-cached `/proc/self/maps`
    lazy registration on first Gear-2 threshold hit so secondary guest-`dlopen`'d game engines also
    persist hot-PC profiles cleanly.
25. **Migrate `[phase5][hw]` away from default ADB port `5555` / server `5037` (Observed in Phase 7B.1).**
    Unlike Phase 6H/7A/7B hardware gates (which use isolated high ports `157xx` and private ADB server
    port `5049`), `host/tests/test_phase5_gaming_stack.cpp` binds `127.0.0.1:5555` on the default ADB
    server (`5037`), where Platform-Tools' `emulator-5554` port-`5555` auto-scanner can claim the
    single `/dev/qiv_adb` socket and leave `127.0.0.1:5555` `device offline` unless
    `ADB_LOCAL_TRANSPORT_MAX_PORT=5554` is set. Migrate `[phase5][hw]` to a private loopback ADB server
    and non-`5555` port in a future hardware-test cleanup (also prerequisite for unified private
    loopback ADB server supervision across `AppTabBridge`, GUI tools, and `QivRoot` in Phase 7B.8;
    see `docs/plans/phase-7b/7B8-QIVROOT-WORKSTREAM.md`).
26. **Interactive Virtual Location Map Picker, Top-Bar Quick-Menu Entry & Optional IP Geolocation (Owner UX Request, Phase 7B.2 -> 7B.7).**
    Phase 7B.2 delivers the paravirtual GNSS HAL (`/dev/qiv_gnss` -> `android.hardware.gnss-service.qiv`),
    Device Settings `"Location"` tab (8 city presets, manual lat/lon/alt, GPX route playback), and live
    hot-switching. Extend the host UX in Phase 7B.7 with: (a) a `"Virtual Location"` shortcut in the
    emulator top-bar `...` menu opening a standalone interactive map picker window (OpenStreetMap /
    Leaflet tiles, address search bar, click-to-drop pin, zoom `+`/`-`, live apply to `QivGnssDevice`),
    and (b) an explicitly disclosed **Approximate IP Geolocation** option (one-click `"Center on
    approximate IP location"` or opt-in initial map center with offline fallback to the neutral
    landmark preset, never querying Windows OS geolocation APIs).
