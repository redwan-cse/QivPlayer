<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Follow-ups that Phase 7A.5 defers on purpose

Draft issue text. The owner files these. The agent does not create issues in bulk.

1. **[DONE in Phase 7B.6A] GPU process and one device per app.** Moved `VulkanWireDecoder`,
   `VulkanResourceTable`, `VulkanBackend`, `AngleBackend`, and `TextureTranscoder` out of the VMM
   process into Low-IL (`0x1000`) sandboxed `qiv_gpu_worker.exe` exchanging read-only DXGI shared
   handles (`DxgiFrameReceiver`, `0` readbacks) and pagefile-backed per-slot ASG sections. Added
   per-UID `VkDevicePool` (`<= 16` app devices, `15 s` idle-LRU), unlocking honest Vulkan 1.3
   (`sku_vk13` / `bufferDeviceAddress`, `dEQP-VK.info.device_mandatory_features` PASS in `515 us`).
   Verified live by `[phase7b][hw][gpu_proc]` and `[gpu_worker][hw]`; see
   `docs/plans/phase-7b/7B6A-GPU-WORKER-VK13-AUDIT.md`.
2. **[DONE in Phase 7B.6A] Device-local memory isolation between apps.** Closed via per-UID
   `VkDevicePool` (item 1) — each untrusted Android app UID (`uid >= 10000`) gets its own host
   `VkDevice` and hardware `VkQueue`, eliminating cross-app device-local VRAM disclosure.
3. **IPv6 in the NAT (Fast fallback DONE in Phase 7B.0; full dual-stack optional).** Phase 7B.0 landed RFC 4443 ICMPv6 Destination Unreachable fast fallback (`12795d4`, `0428412`, `79cbafa`, `f269ced`; live WHPX `[phase7b][hw][ipv6]` PASS at `95.1 ms`, zero host IPv6 sockets) so apps fall back immediately to IPv4 instead of timing out. Full dual-stack IPv6 NAT remains deferred pending the mandatory IPv6 SSRF policy specified in `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` Section 7.
4. **DNS over TCP to the built-in resolver address.** Large answers need it.
5. **[DONE in Phase 7B.3] Microphone capture.** Phase 7B.3 landed bidirectional `/dev/qiv_audio` WASAPI capture (`h2g` `16 KiB` SPSC ring, IRQ-driven blocking `qiv_audio_read()`, `SIGKILL` auto-stop `<= 250 ms` on `android.hardware.audio.service-aidl.example`, cross-session stale-buffer drain, on-demand `IAudioCaptureClient` with `AUTOCONVERTPCM` fallback, `0%` idle CPU, live Microphone/Speaker endpoint selection in Sound Settings), honestly removing `android.hardware.microphone` from `qiv_unavailable_features.xml` and restoring `android.hardware.audio.low_latency.xml` (verified live by `[phase7b][hw][audio_capture]` and `[phase7a5][hw][features]`; see `docs/plans/phase-7b/7B3-HAL-REALISM-AUDIO-AUDIT.md`).
6. **[DONE in Phase 7B.6A] Real sync fences.** Implemented real kernel `dma_fence` / `sync_file`
   fences in `/dev/qiv_asg` (`QIV_ASG_IOCTL_CREATE_SYNC_FENCE`, 64-entry `sync_done_ids[]` ring,
   `64` per-fd / `512` global quotas, `-EPIPE` error-signal on close/crash), wired into
   `composer3-service.qiv` (`0` `Invalid present fence` lines) and `vulkan_qiv_icd.cpp`
   (`vkQueueSignalReleaseImageANDROID`). Verified live by `[phase7b][hw][gpu_proc]` and `[asg]`.
7. **Register a QivPlayer driver ID with Khronos** (decision D6).
8. **Code-signing certificate** (decision D12).
9. **Full dEQP must-pass in the nightly**, beyond the subset in S6.1 (`17` Pass / `2` NotSupported / `0` Fail on `dEQP-VK.info.*` including `device_mandatory_features`, `6/6` Pass on `dEQP-VK.api.smoke.*`; no `android.software.vulkan.deqp.level` feature declared yet).
10. **[NOT NEEDED — CLOSED in S3.3] Loader support for KASLR.** Both hardened `dev` and `shipping` Linux 6.1.193 kernels relocate `_text` cleanly on the existing direct-boot WHPX loader (verified live in `[kernel][hw]` across W3–W6).
11. **[DONE in Phase 7B.0] Two days of triage on the flagship-app backlog** before Phase 7B.1 implementation starts — completed and recorded in `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` (Play Store feature/DPI/ABI audit, `com.android.chrome` `crbug.com/1303857` dossier, `com.supercell.clashofclans` Promon SHIELD dossier, `com.edkongames.mobs` & YouTube frame-pacing/AAudio telemetry, and failure partition into `7B.1`–`7B.7` / `7C` / non-goals).
12. **Per-app network accounting.** The NAT sees packets, not uids, so S4.2 can only promise that a
    new flow always gets a slot. Fairness per app needs the guest kernel to tag flows.
13. **[DONE in Phase 7B.6A] Restart of a failed device worker.** Added `GpuWorkerSupervisor`
    crash-recovery watchdog (with 3-in-60 s circuit breaker -> ANGLE-only fallback -> halted banner),
    `QivGuestRingIOStream` abort unwind, and zero-CPU `QIV_ASG_IOCTL_WAIT_RESET` in
    `composer3-service.qiv` so a crashed `qiv_gpu_worker.exe` recovers cleanly with fresh frames
    (`+178` post-restart frames, identical kernel `boot_id`, `0` AVCs) without rebooting the VM.
14. **[DONE in Phase 7B.6A] Indirect draw parameters.** Contained inside the Low-IL sandboxed
    `qiv_gpu_worker.exe` process boundary + per-UID `VkDevicePool` (item 1) with automatic crash
    recovery (item 13).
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
18. **[DONE in Phase 7B.6A — product paths hardened] `DeviceSet` vs `Vm` teardown order on exception unwind.**
    Added `VmBeforeDeviceSetGuard` (`host/devices/device_set.hpp`) and wired it across all three
    product entrypoints (`host/app/main.cpp`, `host/app/gms_installer.cpp`,
    `host/app/headless_runner.cpp`) plus `GpuWorkerSupervisor` teardown guards in `[gpu_proc]` so
    `Vm::request_stop()` + `Vm::join()` always complete before `DeviceSet::stop()` even on exception
    unwind. Legacy `[hw]` tests can adopt `VmBeforeDeviceSetGuard` opportunistically.
19. **External internet dependency in `[phase6b][hw]~[gms]` (`host/tests/test_phase6b_reliability.cpp:544`).**
    Observed during W1 gate Run 1 on `708f059`: `(echo ...; sleep 3) | nc speed.cloudflare.com 80`
    returned `BYTES=0` when external `http://speed.cloudflare.com/__down?bytes=4194304` was
    temporarily throttling/timing out directly on the Windows host (`6.9 s`, `5.2 s`, then `44.5 s`
    timeout on 3 consecutive host checks). Once `speed.cloudflare.com:80` recovered (`0.85–0.99 s`,
    `34–39 Mbps`, 5/5 host checks), Run 2 passed 44/44 (`[phase6b][hw]~[gms]` `70` asserts in `76.8 s`).
    Consider replacing or supplementing the external port-80 download in Wave 4 with a deterministic
    local test server (or retry) so external ISP/CDN throttling cannot flake hardware gates.
20. **[DONE in Phase 7B.8A (`a3aa11f`..`3d4402c`)] `AppTabBridge::event_loop` first-boot `adb disconnect` + retry budget (`host/app/app_tab_bridge.cpp`).**
    Closed by Milestone 7B.8A (`PrivateAdbSupervisor`, commits `a3aa11f`..`3d4402c`, PR `#51`):
    `AppTabBridge`, GUI tools, and hardware gates now route through an owner-bound private loopback
    ADB server (`-H 127.0.0.1 -P <S>`, never `5037`, isolated `ANDROID_USER_HOME` + `USERPROFILE`,
    pinned `ADB_VENDOR_KEYS`, Job Object ownership) with `adb disconnect` retry cleanup and
    unauthorized fallback-key rejection verified live by `[phase7b][hw][qivroot_stock]`.
21. **[DONE in Phase 7B.6A] Runtime `QivHostRingIOStream::writeFully` holding `backend_.angle_mutex_`.**
    Bounded `QivHostRingIOStream::writeFully()` with a `2000 ms` backpressure timeout and moved the
    entire ANGLE/Vulkan stack into out-of-process `qiv_gpu_worker.exe` (item 1). Verified live by
    `Hung ANGLE context stalling reply ring does not starve sibling context (#21)` in
    `[gpu_worker][hw]`.
22. **Remaining `#19` supply-chain controls (Owner-deferred past Wave 5/6).**
    Keep GitHub Issue `#19` open until the owner either implements or explicitly defers: (a) a
    project-controlled Digitalis mirror (`tools/sync_digitalis.sh` currently fetches pinned upstream),
    (b) signed attestation for release Android images, and (c) Authenticode code signing (`D12`, item 8).
23. **Owner-gated `#7` operations (`#10` DONE in Phase 7B.9).**
    (a) Commit `D14` `age` public recipient `.github/fuzz-artifact-recipient.txt` and trigger
    `fuzz-nightly.yml`, plus register the `D7` Task Scheduler nightly hardware gate (`docs/OPERATIONS-NIGHTLY.md`)
    for 7 green nights (or waive) to close `#7`. (b) **[DONE in Phase 7B.9]** Generated real `D8`
    owner Android release keys strictly outside Git/CI (`%USERPROFILE%\.qivplayer-keys\android-release-keys\`)
    and qualified `aosp16-7b9-user` (`QIV_IMAGE_FLAVOUR=shipping`, `user`/`release-keys`, `0` test-key
    violations across `107` APKs & `65` APEXes, `apksigner` owner `platform` cert verified, `adb root`
    refused, `0` test/root APKs, `21/21` shipping + `66/66` dev + `2/2` 15m soak gates green, WhatsApp
    custom-ROM alert resolved) — closes `#10`; see `docs/plans/phase-7b/7B9-EXIT-GATE-AUDIT.md`.
24. **Lazy `qiv_pcache` registration for guest-`dlopen`'d secondary ARM64 libraries (Discovered in Phase 7B.1).**
    `QIV_OPENBOOK_PCACHE_V2_HOOK` registers libraries loaded via ART `System.loadLibrary()` ->
    `NdktNativeBridge::LoadGuestLibrary()`, whereas secondary `.so` libraries loaded via guest-to-guest
    `dlopen()` (e.g., Unity `libil2cpp.so` loaded by `libunity.so`) pass directly through guest `linker64`
    without calling `LoadGuestLibrary()`. Consider adding throttled, negative-cached `/proc/self/maps`
    lazy registration on first Gear-2 threshold hit so secondary guest-`dlopen`'d game engines also
    persist hot-PC profiles cleanly.
25. **[DONE in Phase 7B.8A (`a3aa11f`..`3d4402c`)] Migrate `[phase5][hw]` away from default ADB port `5555` / server `5037`.**
    Closed by Milestone 7B.8A (`PrivateAdbSupervisor`, commits `a3aa11f`..`3d4402c`, PR `#51`):
    `[phase5][hw]`, `[phase7b][hw][qivroot_stock]`, `[phase7b][hw][qivroot]`, `AppTabBridge`, and
    managed `qivplayer.exe` sessions now use owner-bound private loopback ADB servers (`server_port != 5037`)
    and isolated high ports with zero leaked `adb.exe` processes.
26. **[DONE in Phase 7B.7] Interactive Virtual Location Map Picker, Top-Bar Quick-Menu Entry & Optional IP Geolocation (Owner UX Request, Phase 7B.2 -> 7B.7).**
    Phase 7B.7 delivered the standalone native C++23 D3D11 + ImGui Virtual Location map picker
    (`--location-picker --instance <id>`, `host/shell/map_picker.*`, `host/app/map_geo_client.*`,
    `host/app/map_tile_math.hpp`), top-bar `...` → `"Virtual Location..."` shortcut, Settings →
    Location launcher button, HTTPS-only allowlisted OSM tiles & Nominatim address search with
    offline vector fallback, opt-in/one-click Approximate IP Geolocation (`gnss_use_ip_center=false`
    default, zero Windows OS location API calls, `0` background traffic when closed), live
    hot-switch into `QivGnssDevice`, and WSL2 ASan/UBSan fuzzer `fuzz_map_geo_json` (20k runs clean);
    see `docs/plans/phase-7b/7B7-FLAGSHIP-COMPAT-AUDIT.md`.
