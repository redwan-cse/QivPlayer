<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.0 (Entry Triage, Play Store Audit & IPv6 Fast Fallback) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Eliminate silent guest IPv6 timeout stalls in `QivNetDevice` via RFC 4443 ICMPv6 Destination Unreachable synthesis (fuzzed with Clang `libFuzzer` + ASan/UBSan and verified live on WHPX), and execute a structured post-7A.5 Play Store / flagship app & `com.android.chrome` crash triage that partitions every remaining compatibility gap into Phase 7B.1–7B.7, Phase 7C (`armeabi-v7a`), or Play Integrity non-goals.

**Architecture:** Extract pure, zero-Win32 RFC 8200 / RFC 4443 IPv6 frame validation and ICMPv6 Destination Unreachable synthesis into `host/devices/qiv_net_ipv6.hpp` (mirroring `host/devices/qiv_net_tcp.hpp`), integrate it into `QivNetDevice` with a token-bucket rate limiter and zero heap allocations on the worker thread, fuzz it in Linux CI, verify live guest fast-fallback on WHPX, and run a secret-free PowerShell 5.1 diagnostic harness against isolated post-7A.5 instances to produce the `7B.0` triage dossier and future dual-stack IPv6 SSRF specification.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 `/W4 /WX`, `clang-tidy`), Catch2 v3.7.1, WSL2 `clang` `libFuzzer` + ASan/UBSan, Windows PowerShell 5.1 (`PSScriptAnalyzer`), WHPX AOSP 16 (`android16-qpr2-release`, `SELinux Enforcing`).

**Spec:** [docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md](../2026-12-15-phase-7b-app-game-compat-polish.md) (Section 3, Workstream `7B.0`; `FOLLOW-UPS.md` #3 and #11).

## Global Constraints

- **Frozen Phase 7A.5 ABI:** Do NOT change `QIV_ASG_VERSION` (`2`), `QIV_VK_WIRE_PROTOCOL_VERSION` (`4`), `QIV_VK_OPCODE_TABLE_HASH` (`0x4794dda3ad649715`), `QIV_GRALLOC_HANDLE_NUM_INTS` (`12`), or `QIV_NET_VERSION`.
- **C++23 & Secure Coding:** Zero raw owning `new`/`delete`, strict `std::span` bounds and overflow-checked offsets before every read/write, `[[nodiscard]]`, `noexcept` packet synthesis (zero heap allocation inside `QivNetDevice::handle_ipv6`, preserving `host/devices/.clang-tidy` `bugprone-exception-escape`), zero IPv6 host sockets opened (IPv4-only egress security invariant preserved), zero secret logging, `/W4 /WX` + `clang-tidy` 0 warnings.
- **License & Clean-Room Hygiene:** `SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on all new host/test/script files, LF line endings on `.sh` files, zero proprietary binaries/APKs in Git, zero third-party commercial emulator names anywhere in code, tests, scripts, or docs.
- **Owner Policy (`S3.6` / `D9` / `D2`):** Experimental Play Store overlay testing runs strictly on non-Release developer builds behind explicit user consent on isolated `--instances-dir` userdata; never bypass Play Integrity hardware attestation; keep ANGLE D3D11 default (`D2`) until Phase 7B.6.
- **Host Safety & D16 Gates:** Never mutate live `..\qiv-deps\stage\aosp16\userdata.ext4.img`, `gms_overlay.ext4.img`, or `%LOCALAPPDATA%\QivPlayer\instances\*`; never run hardware tests while a user `qivplayer.exe` instance is running; keep `qiv_host_tests.exe "[hw]" --list-tests` count synced with `tools/run_hw_nightly.ps1` and D16 inventory; verify `SELinux Enforcing` (`0` AVCs), `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks.

## Review Focus

1. **ICMPv6 error-loop prevention (RFC 4443 §2.4(e.1)):** If the guest sends an ICMPv6 Error message (`Next Header == 58`, `Type < 128`) or NDP/MLD control message (`Type` in `130..137`, `143`), the host must suppress silently (zero RX frames emitted) so error ping-pong or NDP breakage cannot occur -> pinned in Task 1 & Task 2.
2. **L2/L3 multicast and DAD (`::`) suppression (RFC 4443 §2.4(e.3)–(e.4)):** When Linux brings up `wlan0`/`eth0`, it sends IPv6 DAD/RS/NS frames (`src == ::`, `dst == ff02::...`, Ethernet dst `33:33:...`); the host must suppress silently rather than sending ICMPv6 errors -> pinned in Task 1 & Task 2.
3. **Oversized invoking packets (>1280 B) and forged `payload_len`:** A 1500-byte valid IPv6 packet must have its quoted invoking payload truncated to `1232` bytes (`1280 - 40 - 8`, RFC 4443 §2.4(c)) so the reply never exceeds the IPv6 minimum MTU; a frame declaring `payload_len` larger than actual Ethernet frame bytes must be classified `Malformed` with zero out-of-bounds reads -> pinned in Task 1 & Task 3.
4. **IPv6 extension-header chain DoS and non-first fragments (RFC 4443 §2.4(e.5)):** Malformed `hdr_ext_len`, chains exceeding `8` extension headers, or Fragment headers (`Next Header == 44`) with non-zero fragment offset must never cause infinite loops, OOB reads, or ICMPv6 replies -> pinned in Task 1 & Task 3.
5. **Unicast IPv6 flood DoS on host RX ring (RFC 4443 §2.4(f)):** A hostile guest flooding unicast IPv6 packets must be capped by `NatTokenBucket` (`64/s`, burst `128`) with zero heap allocations and zero host sockets opened, recovering cleanly once the token bucket refills -> pinned in Task 2.

---

## File Structure

- **Create:** `host/devices/qiv_net_ipv6.hpp` — Pure header-only C++23 RFC 8200 / RFC 4443 IPv6 frame validator, gateway EUI-64 link-local generator, ICMPv6 pseudo-header checksum, and stack-buffer ICMPv6 Destination Unreachable (Type 1, Code 0) builder (zero Win32 includes).
- **Modify:** `host/devices/qiv_net.hpp` — Add `EthFrameClass::Ipv6`, `QivNetConfig::ipv6_rejects_per_sec` / `ipv6_reject_burst`, `QivNetDevice::rejected_ipv6_packets()`, `handle_ipv6()`, and `ipv6_reject_bucket_`.
- **Modify:** `host/devices/qiv_net.cpp` — Route `kEtherTypeIpv6` (`0x86DD`) through `classify_guest_ipv6_frame()` in `classify_guest_eth_frame()` and synthesize rate-limited ICMPv6 Destination Unreachable frames in `QivNetDevice::handle_ipv6()`.
- **Modify:** `host/tests/test_qiv_net.cpp` — Deterministic unit tests for `qiv_net_ipv6.hpp` and `QivNetDevice::create_for_test` IPv6 TX→RX synthesis, RFC 4443 suppressions, and token-bucket rate limiting.
- **Create:** `guest/tests/fuzz_qiv_net_ipv6.cpp` — Linux Clang `libFuzzer` + ASan/UBSan harness for `host/devices/qiv_net_ipv6.hpp` with structural & checksum postcondition assertions.
- **Modify:** `tools/ci_linux_check.sh` — Build and run `fuzz_qiv_net_ipv6` (20,000 runs, respecting `CI=true` `D14` `run_fuzzer_step`) plus standalone Linux ASan/UBSan unit assertions on `qiv_net_ipv6.hpp`.
- **Create:** `host/tests/test_phase7b_hw.cpp` — Live WHPX AOSP 16 hardware regression gate `[phase7b][hw][ipv6]` gated by `QIV_REQUIRE_PHASE7B_HW` (fast-skips on `user` images where adding a temporary test IPv6 route requires root).
- **Modify:** `host/tests/CMakeLists.txt` & `tools/run_hw_nightly.ps1` — Register `test_phase7b_hw.cpp` and add `[phase7b][hw][ipv6]` + `QIV_REQUIRE_PHASE7B_HW=1` to the nightly hardware gate list.
- **Create:** `tools/collect_phase7b0_triage.ps1` — PowerShell 5.1 secret-free diagnostic collector for isolated post-7A.5 instances (guest properties, features, WebView config, `com.android.chrome` crash/tombstone/AVC/seccomp capture, per-app APK ABI & Play Store compatibility dump).
- **Create:** `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` — Recorded Play Store / flagship app matrix, `com.android.chrome` root-cause dossier, explicit 7B.1–7B.7 / 7C / Play Integrity failure partition, and future dual-stack IPv6 SSRF policy specification.

---

### Task 1: Pure RFC 4443 / RFC 8200 IPv6 Classifier & ICMPv6 Destination Unreachable Builder

**Files:**
- Create: `host/devices/qiv_net_ipv6.hpp`
- Test: `host/tests/test_qiv_net.cpp`

**Interfaces:**
- Consumes: `<qiv/abi/qiv_net_abi.h>` (`QIV_NET_MAX_FRAME`)
- Produces (in `namespace qiv::devices`):
  - `inline constexpr uint16_t kEtherTypeIpv6 = 0x86DDu;`
  - `inline constexpr uint8_t kIpProtoIcmpv6 = 58u;`
  - `inline constexpr size_t kIpv6MinMtu = 1280u;`
  - `inline constexpr size_t kIpv6MaxInvokedBytes = kIpv6MinMtu - 40u - 8u; // 1232`
  - `inline constexpr uint8_t kIcmpv6TypeDestUnreachable = 1u;`
  - `inline constexpr uint8_t kIcmpv6CodeNoRoute = 0u;`
  - `inline constexpr uint32_t kIpv6MaxExtHeaderHops = 8u;`
  - `enum class Ipv6ProbeDisposition : uint8_t { Malformed = 0, SuppressSilent, RejectDestUnreachable };`
  - `[[nodiscard]] inline std::array<uint8_t, 16> make_link_local_ipv6_from_mac(std::span<const uint8_t, 6> mac) noexcept`
  - `[[nodiscard]] inline uint16_t icmpv6_checksum(std::span<const uint8_t, 16> src_ip, std::span<const uint8_t, 16> dst_ip, std::span<const uint8_t> icmpv6_msg) noexcept`
  - `[[nodiscard]] inline Ipv6ProbeDisposition classify_guest_ipv6_frame(std::span<const uint8_t> eth_frame) noexcept`
  - `[[nodiscard]] inline size_t build_icmpv6_dest_unreachable(std::span<const uint8_t> invoking_eth_frame, std::span<const uint8_t, 6> gateway_mac, std::span<uint8_t> out_eth_frame) noexcept`

- [ ] **Step 1: Write failing Catch2 unit tests in `host/tests/test_qiv_net.cpp`**

Add a new `TEST_CASE("IPv6 fast-fallback enforces RFC 4443 suppressions, MTU truncation, and valid ICMPv6 checksums", "[devices][net][ipv6]")` including `devices/qiv_net_ipv6.hpp` that asserts:
- `make_link_local_ipv6_from_mac({0x52,0x54,0x00,0x12,0x34,0x02})` equals `fe80:0000:0000:0000:5054:00ff:fe12:3402`.
- Valid unicast IPv6 TCP SYN (`fe80::1` -> `2a03:2880:f12f:83:face:b00c:0:25de`), UDP datagram, and ICMPv6 Echo Request (`Type 128`) classify as `Ipv6ProbeDisposition::RejectDestUnreachable`.
- Synthesized reply from `build_icmpv6_dest_unreachable` has:
  - Ethernet dst == guest src MAC, src == gateway MAC, EtherType == `0x86DD`.
  - IPv6 version `6`, `payload_len == 8 + orig_ip_len`, `next_header == 58`, `hop_limit == 64`, `src == fe80::5054:ff:fe12:3402`, `dst == invoking src IPv6`.
  - ICMPv6 `type == 1`, `code == 0`, unused `0`, invoking bytes match original IPv6 header + transport prefix byte-for-byte, and `icmpv6_checksum(src, dst, icmpv6_span) == 0u` (verifying valid checksum over message including checksum field).
- **Review Focus #1:** ICMPv6 Error (`Type 1`, `Type 3`) and NDP/MLD (`Type 133` RS, `135` NS, `143` MLDv2) classify as `SuppressSilent` and `build_icmpv6_dest_unreachable` returns `0`.
- **Review Focus #2:** Ethernet multicast dst (`33:33:...`), IPv6 multicast dst (`ff02::2`), unspecified src (`::`), and loopback (`::1`) src/dst classify as `SuppressSilent`.
- **Review Focus #3:** Valid 1500-byte invoking IPv6 frame (`payload_len = 1446`) clamps invoking slice to `1232` bytes (`total_eth_len == 14 + 1280 == 1294`); forged `payload_len = 65535` or frame `< 54` bytes or version `!= 6` classifies as `Malformed`.
- **Review Focus #4:** Chained Hop-by-Hop (`0`) + DestOpt (`60`) leading to ICMPv6 Error (`58`, `Type 1`) classifies as `SuppressSilent`; non-first Fragment (`44`, offset `8`) classifies as `SuppressSilent`; first Fragment (`44`, offset `0`) leading to TCP classifies as `RejectDestUnreachable`; >8 chained extension headers classifies as `SuppressSilent`; truncated extension header classifies as `Malformed`; output buffer smaller than required returns `0`.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`'devices/qiv_net_ipv6.hpp' file not found`).

- [ ] **Step 3: Implement `host/devices/qiv_net_ipv6.hpp`**

Implement all functions declared in **Interfaces** above with strict `std::span` bounds checks, overflow-safe arithmetic (`payload_len` compared against `eth_frame.size() - 54u`), Modified EUI-64 gateway link-local derivation, bounded extension-header walk (`0`, `43`, `44`, `60`, max `8` hops), RFC 4443 §2.3 pseudo-header checksum, and RFC 4443 §2.4(c) 1280-byte MTU clamping. Include `SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0`.

- [ ] **Step 4: Build and run `[devices][net][ipv6]` to verify GREEN**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[devices][net][ipv6]"
```
Expected: `All tests passed`, `0` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/devices/qiv_net_ipv6.hpp host/tests/test_qiv_net.cpp
git commit -m "feat(net): add RFC 4443 IPv6 validator and ICMPv6 unreachable builder"
```

---

### Task 2: Integrate IPv6 Fast Fallback & Rate Limiting into `QivNetDevice`

**Files:**
- Modify: `host/devices/qiv_net.hpp:31-48,141-168,218-255,353-360,422-436`
- Modify: `host/devices/qiv_net.cpp:18-24,394-458,505-510,570-574,1595-1625`
- Test: `host/tests/test_qiv_net.cpp`

**Interfaces:**
- Consumes: `host/devices/qiv_net_ipv6.hpp` (`kEtherTypeIpv6`, `Ipv6ProbeDisposition`, `classify_guest_ipv6_frame`, `build_icmpv6_dest_unreachable`)
- Produces:
  - `EthFrameClass::Ipv6`
  - `QivNetConfig::ipv6_rejects_per_sec` (default `64u`), `QivNetConfig::ipv6_reject_burst` (default `128u`)
  - `[[nodiscard]] uint64_t QivNetDevice::rejected_ipv6_packets() const noexcept`
  - `void QivNetDevice::handle_ipv6(std::span<const uint8_t> frame) noexcept`

- [ ] **Step 1: Write failing tests in `host/tests/test_qiv_net.cpp`**

Add `TEST_CASE("QivNetDevice answers unicast IPv6 probes with rate-limited ICMPv6 unreachable and zero host sockets", "[devices][net][ipv6]")` exercising `classify_guest_eth_frame` and `QivNetDevice::create_for_test` with an injected clock:
- `classify_guest_eth_frame` returns `EthFrameClass::Ipv6` for unicast IPv6 TCP SYN, `EthFrameClass::Unsupported` for multicast RS/NS (`ff02::2`), and `EthFrameClass::Malformed` for truncated EtherType `0x86DD`.
- Sending a unicast IPv6 TCP SYN via `process_tx_frame_for_test` produces exactly 1 RX frame via `pop_rx_frame_for_test` with EtherType `0x86DD`, ICMPv6 Type `1` Code `0`, valid checksum (`0`), `dev->rejected_ipv6_packets() == 1u`, and `dev->active_sockets() == 0u`.
- Sending multicast IPv6 Router Solicitation (`ff02::2`) or ICMPv6 Error produces `std::nullopt` on RX ring and leaves `rejected_ipv6_packets()` unchanged.
- **Review Focus #5:** With `ipv6_rejects_per_sec = 4u`, `ipv6_reject_burst = 6u`, sending 10 unicast IPv6 probes at fixed `now` yields exactly `6` RX frames (`rejected_ipv6_packets() == 6u`, `dropped_packets == 4u`); advancing `now += 1s` admits `4` more (`rejected_ipv6_packets() == 10u`).

- [ ] **Step 2: Build and run test to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`no member named 'Ipv6' in 'qiv::devices::EthFrameClass'` / `rejected_ipv6_packets`).

- [ ] **Step 3: Wire `handle_ipv6()` and `ipv6_reject_bucket_` in `host/devices/qiv_net.{hpp,cpp}`**

- Include `"devices/qiv_net_ipv6.hpp"` in `qiv_net.cpp`.
- Add `EthFrameClass::Ipv6`, `ipv6_rejects_per_sec` / `ipv6_reject_burst`, `ipv6_reject_bucket_`, `rejected_ipv6_packets_`, and `rejected_ipv6_packets()` in `qiv_net.hpp`.
- Initialize `ipv6_reject_bucket_` in both `QivNetDevice::create` and `QivNetDevice::create_for_test`.
- In `classify_guest_eth_frame()`: when `eth_type == kEtherTypeIpv6`, map `classify_guest_ipv6_frame(eth_frame)` (`RejectDestUnreachable` -> `Ipv6`, `Malformed` -> `Malformed`, `SuppressSilent` -> `Unsupported`).
- In `handle_tx_frame()`: dispatch `cls == EthFrameClass::Ipv6` to `handle_ipv6(frame)`.
- Implement `void QivNetDevice::handle_ipv6(std::span<const uint8_t> frame) noexcept`: take from `ipv6_reject_bucket_.take(clock_now())` (increment `ctrl_->dropped_packets` if empty), synthesize into stack `std::array<uint8_t, QIV_NET_MAX_FRAME>`, call `push_rx_frame`, increment `rejected_ipv6_packets_`.

- [ ] **Step 4: Verify GREEN, full `~[hw]` JUnit, and `clang-tidy`**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[devices][net][ipv6]"
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
```
Expected: `[devices][net][ipv6]` PASS, `clang-tidy` 0 warnings (including `host/devices/.clang-tidy` `bugprone-exception-escape`).

- [ ] **Step 5: Commit**

```powershell
git add host/devices/qiv_net.hpp host/devices/qiv_net.cpp host/tests/test_qiv_net.cpp
git commit -m "feat(net): synthesize rate-limited ICMPv6 unreachable on guest IPv6 probes"
```

---

### Task 3: Linux Clang `libFuzzer` + ASan/UBSan Target for `qiv_net_ipv6.hpp`

**Files:**
- Create: `guest/tests/fuzz_qiv_net_ipv6.cpp`
- Modify: `tools/ci_linux_check.sh` (preserve LF endings!)

**Interfaces:**
- Consumes: `host/devices/qiv_net_ipv6.hpp`
- Produces: Linux CI fuzzer binary `fuzz_qiv_net_ipv6` executed inside Step 6/8 of `tools/ci_linux_check.sh` (20,000 runs under `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1` + `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`).

- [ ] **Step 1: Create `guest/tests/fuzz_qiv_net_ipv6.cpp`**

Implement `LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)` that:
- Calls `classify_guest_ipv6_frame(in)` and `build_icmpv6_dest_unreachable(in, kGwMac, out)` (and also tests short `out` buffers).
- Asserts invariants via `__builtin_trap()` on violation:
  - `out_len > 0` iff `disp == Ipv6ProbeDisposition::RejectDestUnreachable`.
  - When `out_len > 0`: `62 <= out_len <= 14 + kIpv6MinMtu`, EtherType `0x86DD`, `out[14] >> 4 == 6`, IPv6 `payload_len == out_len - 54`, `next_header == 58`, ICMPv6 `type == 1`, `code == 0`, `icmpv6_checksum(src, dst, icmpv6_msg) == 0`, and invoking frame dst MAC was unicast and IPv6 dst was non-multicast.
- Include `SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0`.

- [ ] **Step 2: Wire `fuzz_qiv_net_ipv6` into `tools/ci_linux_check.sh`**

In Step 6/8 of `tools/ci_linux_check.sh`, compile `guest/tests/fuzz_qiv_net_ipv6.cpp` with `-std=c++23 -O1 -g -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -Wall -Wextra -Werror -Ihost -Icommon/include`, seed 3 small binary seeds in `${TMP_DIR}/ipv6_fuzz_corpus` (unicast TCP SYN, multicast RS, chained extension header), and run 20,000 runs through `run_fuzzer_step "fuzz_qiv_net_ipv6" ...` (keeping `CI=true` quiet logs per `D14`).

- [ ] **Step 3: Run WSL2 `tools/ci_linux_check.sh` and `check_hygiene.py`**

Run:
```powershell
python .\tools\check_hygiene.py
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && QIV_ORACLE_FUZZ_SECONDS=10 bash tools/ci_linux_check.sh"
```
Expected: `check_hygiene.py` PASS (LF verified), `ShellCheck` PASS, `fuzz_qiv_net_ipv6` PASS (`20000 runs, 0 crashes/leaks/UB`), `ALL CHECKS PASSED`.

- [ ] **Step 4: Commit**

```powershell
git add guest/tests/fuzz_qiv_net_ipv6.cpp tools/ci_linux_check.sh
git commit -m "test(net): add libFuzzer ASan/UBSan harness for IPv6 fast-fallback"
```

---

### Task 4: Live WHPX AOSP 16 Hardware Gate `[phase7b][hw][ipv6]`

**Files:**
- Create: `host/tests/test_phase7b_hw.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `tools/run_hw_nightly.ps1` (add `QIV_REQUIRE_PHASE7B_HW=1` + `[phase7b][hw][ipv6]` filter)

**Interfaces:**
- Consumes: `QivNetDevice::rejected_ipv6_packets()`, `read_stage_image_flavour()`, `build_android_launch_plan()`
- Produces: Catch2 hardware test case tagged `[phase7b][hw][ipv6]`, gated by `QIV_REQUIRE_PHASE7B_HW`.

- [ ] **Step 1: Write `host/tests/test_phase7b_hw.cpp` and register in `host/tests/CMakeLists.txt`**

Implement `TEST_CASE("Phase 7B.0: Guest IPv6 probe receives immediate ICMPv6 Destination Unreachable with zero host sockets", "[phase7b][hw][ipv6]")` using disposable `%TEMP%` userdata, private loopback ADB server, and `VmTeardownGuard`:
- Fast-skip via `read_stage_image_flavour(stage_dir) == "shipping"` (`SKIP("not run: needs root on user image")`) because adding a temporary test IPv6 default route requires `adb root` on `dev`.
- Wait for `wlan0` IPv4 `10.0.2.15` and default IPv4 route `10.0.2.2`.
- Add temporary IPv6 route inside guest: `ip -6 route replace default via fe80::5054:ff:fe12:3402 dev wlan0` (and remove it cleanly before teardown).
- Measure wall time for `ping6 -c 1 -W 3 2001:4860:4860::8888` from guest and assert:
  - Elapsed time `< 1500 ms` (proving immediate ICMPv6 rejection rather than a 3 s silent drop timeout).
  - Guest output reports unreachable (`Destination unreachable` / `No route` / non-zero exit without full timeout).
  - `devices->net_device()->rejected_ipv6_packets() >= 1u`.
  - IPv4 gateway ping (`ping -c 1 -W 2 10.0.2.2`) still succeeds (`rc == 0`).
  - Core invariants hold: `SELinux Enforcing`, `0` new QivPlayer SELinux AVCs, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks.

- [ ] **Step 2: Register `[phase7b][hw][ipv6]` in `tools/run_hw_nightly.ps1` and check `--list-tests` count**

Add `$env:QIV_REQUIRE_PHASE7B_HW = '1'` and `'[phase7b][hw][ipv6]'` to the authoritative filter list in `tools/run_hw_nightly.ps1` (preserving PS 5.1 syntax and PSScriptAnalyzer cleanliness). Verify `qiv_host_tests.exe "[hw]" --list-tests` count equals `102` (101 prior + 1 new) and `~[hw]` JUnit still has `0` skipped tests.

- [ ] **Step 3: Run `[phase7b][hw][ipv6]` live on WHPX (only after confirming 0 user `qivplayer.exe` running)**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
$env:QIV_REQUIRE_PHASE7B_HW = '1'
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7b][hw][ipv6]" -r console
```
Expected: PASS (`rejected_ipv6_packets >= 1`, `< 1500 ms`, `idle_cpu < 1.0%`, `hlt=0`, `readbacks=0`, `avcs=0`).

- [ ] **Step 4: Commit**

```powershell
git add host/tests/test_phase7b_hw.cpp host/tests/CMakeLists.txt tools/run_hw_nightly.ps1
git commit -m "test(phase7b): add live WHPX IPv6 fast-fallback hardware gate"
```

---

### Task 5: Secret-Free Diagnostic Script, Flagship App / `com.android.chrome` Triage Pass & Triage Report + IPv6 SSRF Scope Doc

**Files:**
- Create: `tools/collect_phase7b0_triage.ps1`
- Create: `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md`
- Modify: `docs/plans/phase-7a5/FOLLOW-UPS.md` (update item #3 and item #11 status notes)

**Interfaces:**
- Consumes: Isolated loopback ADB serial (`-Serial 127.0.0.1:<port>`), optional `-Package <pkg>` (e.g., `com.android.chrome`, `com.facebook.katana`, `com.google.android.youtube`, `com.whatsapp`, `com.instagram.android`, or a game package), `-OutDir <dir outside repo>`.
- Produces: Structured, secret-free diagnostic bundle under `-OutDir` and the committed summary report `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md`.

- [ ] **Step 1: Author `tools/collect_phase7b0_triage.ps1` (PS 5.1, PSScriptAnalyzer-clean)**

Script verifies the target `-Serial` is loopback-only (`^127\.0\.0\.1:\d+$`, refusing any non-loopback serial!), captures:
- Platform baseline (`ro.build.type`, `ro.build.tags`, `ro.build.fingerprint`, `ro.product.cpu.abilist`, `getconf PAGE_SIZE`, `ro.opengles.version`, `ro.boot.product.vendor.sku`, `getenforce`, `pm list features`, `dumpsys webviewupdate`).
- When `-Package` is supplied: `dumpsys package <pkg>` (version, ABI, native libs, permissions — no user data), APK path + `unzip -l` native `.so` ABI list (`lib/arm64-v8a`, `lib/armeabi-v7a`, `lib/x86_64`), clears logcat (`logcat -b all -c`), launches the package (`monkey -p <pkg> -c android.intent.category.LAUNCHER 1`), waits 8 s, captures `pidof <pkg>`, `logcat -d -b crash`, filtered `logcat -d *:E` (for `<pkg>`, `AndroidRuntime`, `DEBUG`, `WebView`, `Chromium`, `berberis`, `seccomp`, `avc:`), `/data/tombstones/` recent backtrace headers (on `dev`), `dmesg` `avc:`/`seccomp` lines (on `dev`), and frame-pacing telemetry (`dumpsys gfxinfo <pkg> framestats` + `dumpsys SurfaceFlinger --latency`) to separate Digitalis CPU/JIT stalls from HWC3 VSync drift and ANGLE `angle_mutex_` contention.
- Never prints or writes account emails, OAuth tokens, cookies, or `/data/data/*` contents.

- [ ] **Step 2: Validate `tools/collect_phase7b0_triage.ps1` syntax and lint**

Run:
```powershell
python .\tools\check_hygiene.py
powershell.exe -NoProfile -Command "[void][System.Management.Automation.Language.Parser]::ParseFile('J:\DevDrive\QivPlayer\tools\collect_phase7b0_triage.ps1',[ref]\$null,[ref]\$err); if (\$err.Count -gt 0) { throw \$err }"
```
Expected: `0` parse errors, `check_hygiene.py` PASS (plus hosted `PSScriptAnalyzer` 0 warnings).

- [ ] **Step 3: Execute isolated post-7A.5 triage pass (Owner-assisted Play Store sign-in on isolated `--instances-dir`)**

- Boot an isolated developer instance (`--instances-dir %TEMP%\qiv_7b0_triage`, opt-in Play Store overlay, live `aosp16` & owner instances untouched) on the rebuilt `dev` image (and `user-dryrun` where applicable per `S3.6` Q3 policy).
- Record exact Play Store listing / compatibility filter outcome and launch/runtime trace via `tools/collect_phase7b0_triage.ps1` for:
  1. **Google Chrome (`com.android.chrome`)** — full crash dossier (`logcat -b all`, `/data/tombstones/`, `dmesg` AVCs/seccomp, `TrichromeLibrary` / `isolated_app` check).
  2. **Clash of Clans (`com.supercell.clashofclans`)** — full launch-crash dossier (`logcat -b all`, `/data/tombstones/`, `dmesg` AVCs/seccomp, Digitalis `berberis` / anti-tamper / GLES check).
  3. **Facebook (`com.facebook.katana`)** — Play Store compatibility filter audit + install/launch/Reels trace (with IPv6 fast fallback active).
  4. **PUBG Mobile (`com.tencent.ig`)** — Play Store compatibility filter audit (`glEsVersion`, `vulkan`, `microphone`, `location.gps`, DPI/ABI) + runtime trace if sideloaded/available.
  5. **YouTube (`com.google.android.youtube`)**, **WhatsApp (`com.whatsapp`)**, **Instagram (`com.instagram.android`)**, and **4 additional modern ARM64 3D games** (chosen with owner during triage) + baseline `gfxinfo` / `SurfaceFlinger` frame-pacing profile on S26 Ultra preset.

- [ ] **Step 4: Write `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` and update `FOLLOW-UPS.md`**

Document in `docs/plans/phase-7b/7B0-TRIAGE-REPORT.md`:
1. Exact test environment (commit, image manifest SHA-256, kernel, host GPU, ANGLE vs Vulkan backend).
2. Full 10-app matrix with observed Play Store status, APK ABI slices, runtime result, and exact error/crash signatures.
3. Dedicated **`com.android.chrome` Launch-Crash Dossier** (exact root cause + target fix plan for `7B.7`).
4. **Failure Partition Table** mapping every finding cleanly into exactly one bucket: `Phase 7B.1–7B.7` (with sub-workstream ID), `Phase 7C (armeabi-v7a handoff)`, or `Play Integrity hardware attestation non-goal`.
5. **Dual-Stack IPv6 SSRF Scope Specification** (exact IPv6 CIDR denylist `::/128`, `::1/128`, `fe80::/10`, `fc00::/7`, `ff00::/8`, `::ffff:0:0/96`, `64:ff9b::/96`, `2002::/16`, `2001::/32` + dynamic `HostAddressSet` IPv6 interface enumeration required if full dual-stack IPv6 NAT is added later).
Update `docs/plans/phase-7a5/FOLLOW-UPS.md` items #3 and #11 with references to the IPv6 fast-fallback commit and `7B0-TRIAGE-REPORT.md`.

- [ ] **Step 5: Run full local verification, open PR `feat/phase-7b0-triage-and-ipv6`, and verify hosted CI & CodeQL**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\tools\build.ps1 -Preset clang-cl-release -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]" -r console -r junit::out=$env:TEMP\7b0_junit.xml
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
python .\tools\check_hygiene.py
python .\tools\check_actions_pinned.py
python .\tools\check_feature_evidence.py guest\android\device\qiv\qivplayer\qivplayer_x86_64.mk guest\android\device\qiv\qivplayer\feature_evidence.tsv
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && CI=true bash tools/ci_linux_check.sh"
```
Expected: All builds `/W4 /WX` 0 warnings, `~[hw]` JUnit `0` fail / `0` skip, `clang-tidy` 0 warnings, `ci_linux_check.sh` ALL CHECKS PASSED, `[phase7b][hw][ipv6]` PASS, and hosted CI & CodeQL green on the PR head (`Windows x64 ASan & Clang-Tidy` `pass`). Stop for owner review & merge before starting **Phase 7B.1**.
