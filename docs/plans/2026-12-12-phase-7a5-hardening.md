<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 Hardening Implementation Plan

> **For agentic workers:** work story by story with `.agents/skills/phase-7a5-story-loop/SKILL.md`.
> Steps use checkbox (`- [ ]`) syntax. Read one wave file at a time. Every code block is an example
> that was never compiled against this repository: the intent and the done-when lists are binding,
> the code is not.

**Goal:** Close the 19 open audit issues (#6 to #20, #22 to #25) on top of `main` at
`cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09`, and leave one guest/host ABI for Phase 7B.

**Architecture:** Give every graphics context a kernel-reported owner and every shared ColorBuffer a
128-bit capability carried in the gralloc handle. Charge resources per uid. Finish the Vulkan decoder
with last-use serials, a per-session retire queue, draw-time state and semaphore state, and prove it
with a fuzzer that uses the Khronos validation layer as its oracle. Make the compositor never wait on
an app. Report the Vulkan version that is fully backed. Split the Android image into a development
flavour and a signed shipping flavour, and harden the kernel, device nodes and feature list. Close
the NAT, ADB and ANGLE loader gaps on the host. Pin and record every build input.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 with `/W4 /WX`, Linux `clang++`), C11 kernel drivers for
Linux 6.1, CMake + Ninja + Catch2, libFuzzer + ASan/UBSan, Mesa lavapipe +
`VK_LAYER_KHRONOS_validation`, AOSP 16 Soong in WSL2 Docker, PowerShell tooling, GitHub Actions CI
and CodeQL.

**Spec:** `docs/design/2026-12-12-phase-7a5-hardening-design.md`
**Tracker:** `docs/plans/phase-7a5/PROGRESS.md`
**Decisions:** `docs/plans/phase-7a5/DECISIONS.md`
**Issue closure:** `docs/plans/phase-7a5/ISSUE-MAP.md`

## Global Constraints

- Authority, evidence, security and ABI rules are in `.agents/rules/phase-7a5-guardrails.md`. They
  apply to every story.
- Zero regressions on the project limits: `androidboot.selinux=enforcing` with 0 QivPlayer AVC
  denials, loopback ADB with `ro.adb.secure=1`, idle host CPU below 1.0 percent, 0 HLT exits,
  0 presentation CPU readbacks, 0 `/W4 /WX` warnings, 0 clang-tidy warnings, clean
  `tools/check_hygiene.py` and `tools/ci_linux_check.sh`.
- Never touch `%LOCALAPPDATA%\QivPlayer\instances\*`, the staged `userdata.ext4.img`, or a
  `qivplayer.exe` the owner started.
- Stories marked OWNER stop at the owner. Do not work around them.
- A wave that changes anything under `guest/` or `common/` ends with an image rebuild. Hardware
  results for guest-side code are not claimed before that rebuild.

## Review Focus

1. **Mismatched host and guest.** A host built at this phase with an older image, or the reverse,
   must fail closed with a clear message: ASG control ring version, renderControl entries, gralloc
   handle size, Vulkan wire version and opcode hash (W1, W2).
2. **The legitimate buffer path with tokens.** App to SurfaceFlinger to HWC, the allocator's
   pending-adopt reference, and resurrection of a buffer inside its zero-ref grace window must all
   keep working (W1).
3. **Destroy right after submit.** A conforming app that destroys after waiting, and a hostile app
   that destroys while the GPU is still reading, must both leave the host driver intact and other
   apps unaffected (W2).
4. **One shared queue.** A wait that can never be satisfied must not reach the driver, and a parked
   submission in one session must not delay another session (W2).
5. **The shipping image.** A `user` build signed with non-test keys must pass every gate that does
   not need root, and must contain no AOSP test certificate and no test APK (W3).

## Waves

| Wave | Branch | Theme | Issues | Touches guest | Wave file |
|---|---|---|---|---|---|
| W0 | `feat/phase-7a5-w0-setup` | Setup and guardrails | part of #7, #9, #14 | no | `phase-7a5/W0-setup.md` |
| W1 | `feat/phase-7a5-w1-ownership` | Ownership and quotas | #8, #13, #22, #25 | yes | `phase-7a5/W1-ownership.md` |
| W2 | `feat/phase-7a5-w2-vulkan` | Vulkan decoder and present path | #6, #9, #14, #23, #24 | yes | `phase-7a5/W2-vulkan-decoder.md` |
| W3 | `feat/phase-7a5-w3-guest-image` | Guest image | #10, #11, #12, #16, #17, part of #19 | yes | `phase-7a5/W3-guest-image.md` |
| W4 | `feat/phase-7a5-w4-host-platform` | Host platform | #15, #18, #20 | no | `phase-7a5/W4-host-platform.md` |
| W5 | `feat/phase-7a5-w5-supply-chain` | Process and supply chain | #7, #19 | no | `phase-7a5/W5-process-supply-chain.md` |
| W6 | `feat/phase-7a5-w6-proof` | Proof gate and close-out | all | no | `phase-7a5/W6-proof-gate.md` |

Order is W0, W1, W2, W3, W4, W5, W6. W4 does not depend on W1 to W3. Pull it forward whenever the
current wave is waiting for the owner. W2 is the long wave; do not cut scope—if S2.5, S2.6 or S2.9
gets too big for one review, split the story and log the split in `PROGRESS.md`. One pull request
per wave, opened as a draft, merged by the owner with a merge commit. A later wave may be cut from
the head of an unmerged earlier wave. Before its pull request is opened, merge `origin/main` into
it. Never rebase a pushed branch.

## Story index

Proof column: CI is hosted CI. LVP is the lavapipe test under validation. HW is a hardware gate on
the workstation. OWN needs the owner.

| ID | Story | Issue | Depends on | Proof |
|---|---|---|---|---|
| S0.1 | Preflight and baseline | | | CI, HW |
| S0.2 | Roadmap rows and tracker | | S0.1 | review |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW |
| S1.1 | ASG ABI v2: uid on create, abort of a failed create | #13 | W0 | CI |
| S1.2 | Host principal and context quotas | #13 | S1.1 | CI |
| S1.3 | Per-uid quotas for GL objects and Vulkan memory | #13 | S1.2 | CI |
| S1.4 | ColorBuffer capability token on the host | #8 | S1.3 | CI |
| S1.5 | Token in the gralloc handle and every guest open site | #8 | S1.4 | CI, HW |
| S1.6 | Vulkan bind requires the token | #22 | S1.5 | CI |
| S1.7 | Vulkan bind is deduplicated and budgeted | #25 | S1.6 | CI |
| S1.8 | W1 gate: image rebuild, two-uid hardware tests | #8, #13, #22 | S1.1 to S1.7 | HW |
| S2.1 | Status codes that must not poison a session | #24 | W1 | CI, LVP |
| S2.2 | Zero host-visible memory | #23 | W1 | CI, LVP |
| S2.3 | Last-use serials and the retire queue | #6 | W1 | CI, LVP |
| S2.4 | Pool-owned objects in flight | #6 | S2.3 | CI |
| S2.5 | Draw-time state and layout compatibility | #6 | W1 | CI, LVP |
| S2.6 | Semaphore state and the shared-queue stall guard | #6 | S2.3 | CI, LVP |
| S2.7 | The compositor never waits | #14 | W1 | CI, HW |
| S2.8 | Honest Vulkan version, SKUs and driver identity | #9 | W1 | CI, HW |
| S2.9 | Wire recorder, seed corpus and the validation oracle | #6, #7 | S2.3 to S2.6 | CI, LVP |
| S2.10 | GPU process boundary design | #6 | | review |
| S2.11 | W2 gate | #6, #9, #14 | S2.1 to S2.10 | HW |
| S3.1 | Audio node for the audio stack only | #12 | W1 | CI, HW |
| S3.2 | Feature flags with evidence | #17 | W1 | CI, HW |
| S3.3 | Kernel hardening and a verified tarball | #16 | W1 | CI, HW |
| S3.4 | Hot-PC profile cache in the app's private directory | #19 | W1 | CI, HW |
| S3.5a | Add user lunch target, boot, and audit ADB / root gates | #10 | S3.1 to S3.4 | HW |
| S3.5b | Signing pipeline with throwaway keys and certificate scan | #10 | S3.5a | HW, OWN |
| S3.6 | Identity policy | #11 | D9 decided | CI, OWN |
| S3.7 | W3 gate: both image flavours | #10, #12, #16, #17 | S3.1 to S3.6 | HW |
| S4.1 | NAT: host addresses and a table-driven egress policy | #18 | W0 | CI |
| S4.2 | NAT: flow eviction and a connection budget | #18 | S4.1 | CI |
| S4.3 | NAT: connected UDP and DNS reply matching | #18 | S4.1 | CI |
| S4.4 | NAT: host resolver, test knob out of production | #18 | S4.3 | CI |
| S4.5 | ADB: only authenticated sessions are protected | #20 | W0 | CI |
| S4.6 | Workers that cannot terminate the VMM | #20 | W0 | CI |
| S4.7 | ANGLE: bundled, pinned, loaded from the exe folder | #15 | W0 | CI |
| S4.8 | W4 gate | #15, #18, #20 | S4.1 to S4.7 | HW |
| S5.1 | Nightly fuzzing with a kept corpus and coverage | #7 | S2.9 | CI, OWN |
| S5.2 | Nightly hardware gates as a commit status | #7 | W0 | OWN |
| S5.3 | Pin Actions, tools and fetched sources by hash | #19 | W0 | CI |
| S5.4 | Image manifest, package manifest, signing hook | #19, #10 | S3.5b, S4.7 | CI, OWN |
| S5.5 | W5 gate | #7, #19 | S5.1 to S5.4 | CI |
| S6.1 | dEQP-VK subset | #9 | W2, W3 | HW |
| S6.2 | Three real Vulkan apps | #9 | W2, W3 | HW, OWN |
| S6.3 | Fuzz budget met | #6 | S5.1 | CI |
| S6.4 | Full gates on the final head, both flavours | all | W1 to W5 | HW, OWN |
| S6.5 | Close-out | all | S6.1 to S6.4 | OWN |

## Hardware Gate Inventory (D16)

Every `[hw]` test case in `qiv_host_tests.exe`, put in one canonical 49-filter table whose counts
and subtotals are derived directly from `qiv_host_tests.exe <filter> --list-tests --verbosity quiet`.

**Completeness check (derived programmatically on W3 `S3.7`):**
- `qiv_host_tests.exe --list-tests` = **247** test cases (`150` in `"~[hw]"` + `97` in `"[hw]"`).
- `qiv_host_tests.exe "[hw]" --list-tests` = **97** test cases (`95` in `"[hw]~[soak]"` + `2` in `"[hw][soak]"`).
- Sum of the **49** filter counts below = **97** (`95` non-soak across 47 filters + `2` soak across 2 filters).
- Number of unique test names across the 49 filters = **97** (**0 overlaps, 0 missing**, across **31** unique files).

### Subtotals by Group (derived from the 49-filter table)

| Group | Filter range | Filters | Unique files | Tests |
|---|---|---:|---:|---:|
| Primary / Core Gates | 01–04 | 4 | 5 | 14 |
| Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | 05–10 | 6 | 6 | 24 |
| Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | 11–23 | 13 | 10 | 30 |
| Unswitched Linux 6.1 Phase 1–3 Gates | 24–26 | 3 | 3 | 3 |
| Switched AOSP Phase 4 & 6A–6H Gates | 27–43 | 17 | 8 | 18 |
| Phase 7A.5 Wave Gates | 44–49 | 6 | 1 | 8 |
| Soak Gates (S6.4) | 50–51 | 2 | 1 | 2 |
| **Non-soak subtotal (`[hw]~[soak]`)** | **01–49** | **49** | **30** | **97** |
| **Grand total (`[hw]`)** | **01–51** | **51** | **31** | **99** |

### Complete 51-Filter `[hw]` Inventory

| # | Group | Filter | Files | Tags | Tests | Switch | Image / `qivplayer.exe` | Notes |
|---:|---|---|---|---|---:|---|---|---|
| 01 | Primary / Core Gates | `[phase7a][hw]` | `test_phase7a_hw.cpp`, `test_vulkan_backend.cpp` | `[hw][phase7a]` (1), `[hw][phase7a][pipeline][vk]` (6), `[hw][phase7a][resources][vk]` (4) | 11 | `QIV_REQUIRE_PHASE7A_HW` | AOSP (1) / no |  |
| 02 | Primary / Core Gates | `[phase5][hw]` | `test_phase5_gaming_stack.cpp` | `[hw][phase5]` | 1 | `QIV_REQUIRE_PHASE5_GAMING` | AOSP / no |  |
| 03 | Primary / Core Gates | `[phase6h][gpu][hw]` | `test_phase6h_hw.cpp` | `[gpu][hw][phase6h]` | 1 | `QIV_REQUIRE_PHASE6H_HW` | AOSP / no |  |
| 04 | Primary / Core Gates | `[phase6g][multiwindow][hw]` | `test_phase6g_hw.cpp` | `[hw][multiwindow][phase6g]` | 1 | `QIV_REQUIRE_PHASE6G_HW` | no / yes |  |
| 05 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[angle][hw]` | `test_angle_backend.cpp` | `[angle][f9][gfx][hw]` (3), `[angle][gfx][hw]` (9) | 12 | none | no / no | +1 in S2.7 (`#14` non-blocking consumer) |
| 06 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[vulkan][hw]~[phase7a]~[phase7a5]` | `test_vulkan_backend.cpp` | `[f9][gfx][hw][vulkan]` (2), `[gfx][hw][vulkan]` (1) | 3 | none | no / no | excludes `[phase7a]` & `[phase7a5]` overlap |
| 07 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[d3d11][hw]` | `test_swapchain.cpp` | `[d3d11][hw][shell]` (1), `[d3d11][hw][shell][swapchain]` (1) | 2 | none | no / no |  |
| 08 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[interop][hw]` | `test_interop_probe.cpp` | `[gfx][hw][interop]` | 2 | none | no / no |  |
| 09 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[cache][hw]` | `test_shader_disk_cache.cpp` | `[cache][gfx][hw]` | 2 | none | no / no |  |
| 10 | Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | `[transcode][hw]` | `test_texture_transcoder.cpp` | `[astc][gfx][hw][transcode]` (1), `[gfx][hw][transcode]` (1), `[gfx][hw][transcode][transcoder]` (1) | 3 | none | no / no |  |
| 11 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[whpx][hw]` | `test_whpx_partition.cpp` | `[hw][vmm][whpx]` | 2 | none | no / no |  |
| 12 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[vm][hw]` | `test_whpx_partition.cpp` | `[hw][vm][vmm]` | 2 | none | no / no |  |
| 13 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[qiv_bus][hw]` | `test_qiv_bus.cpp` | `[devices][hw][qiv_bus]` (1), `[hw][qiv_bus][vmm]` (3) | 4 | none | no / no |  |
| 14 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[slab][hw]` | `test_slab_allocator.cpp` | `[hw][slab][vmm]` | 4 | none | no / no |  |
| 15 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[blk][hw]` | `test_qiv_blk.cpp` | `[blk][devices][hw]` | 2 | none | no / no |  |
| 16 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[adb][hw]~[phase7a5]` | `test_qiv_adb.cpp` | `[adb][devices][hw]` (1), `[adb][devices][hw][restart]` (1), `[adb][devices][hw][root]` (1) | 3 | none | no / no | excludes `[phase7a5][hw][adb]` overlap |
| 17 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[asg][hw]` | `test_qiv_asg.cpp` | `[asg][hw]` | 3 | none | Linux/initramfs (1) / no |  |
| 18 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[balloon][hw]` | `test_qiv_balloon.cpp` | `[balloon][hw]` | 2 | none | Linux/initramfs (1) / no |  |
| 19 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[touch][hw]` | `test_qiv_touch.cpp` | `[hw][input][touch]` | 2 | none | Linux/initramfs (1) / no |  |
| 20 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[audio][hw]~[phase7a5]` | `test_qiv_audio_and_net.cpp` | `[audio][hw]` (1), `[audio][hw][net]` (1) | 2 | none | Linux/initramfs (1) / no | excludes `[phase7a5][hw][audio]` overlap |
| 21 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[net][hw]~[audio]~[phase7a5]` | `test_qiv_audio_and_net.cpp` | `[hw][net]` (1), `[hw][net][tcp]` (1) | 2 | none | Linux/initramfs (1) / no | excludes `[phase7a5][hw][net]` overlap |
| 22 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[wifi][hw]` | `test_qiv_audio_and_net.cpp` | `[hw][wifi]` | 1 | none | Linux/initramfs / no |  |
| 23 | Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | `[kernel][hw]` | `test_aosp_kernel_readiness.cpp` | `[hw][kernel]` | 1 | none | Linux/initramfs / no |  |
| 24 | Unswitched Linux 6.1 Phase 1–3 Gates | `[phase1][hw]` | `test_phase1_boot.cpp` | `[boot][hw][phase1][vmm]` | 1 | none | Linux/initramfs / no |  |
| 25 | Unswitched Linux 6.1 Phase 1–3 Gates | `[phase2][hw]` | `test_phase2_io_and_adb.cpp` | `[devices][hw][phase2][vmm]` | 1 | none | Linux/initramfs / no |  |
| 26 | Unswitched Linux 6.1 Phase 1–3 Gates | `[phase3][hw]` | `test_phase3_angle_triangle.cpp` | `[hw][phase3]` | 1 | none | Linux/initramfs / no |  |
| 27 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase4][hw]` | `test_phase4_aosp_boot.cpp` | `[aosp][hw][phase4]` | 1 | `QIV_REQUIRE_PHASE4_AOSP` | AOSP / no |  |
| 28 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6a][hw]~[gms]` | `test_phase6a_consumer_android.cpp` | `[hw][phase6a]` | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | AOSP / no |  |
| 29 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6a][gms][hw]` | `test_phase6a_consumer_android.cpp` | `[gms][hw][phase6a]` | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | optional GMS / no | allow-listed skip |
| 30 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6b][hw]~[gms]` | `test_phase6b_reliability.cpp` | `[hw][phase6b]` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | AOSP / no |  |
| 31 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6b][gms][hw]` | `test_phase6b_reliability.cpp` | `[gms][hw][phase6b]` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | optional GMS / no | allow-listed skip |
| 32 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6d][multires][hw]` | `test_phase6b_reliability.cpp` | `[hw][multires][phase6d]` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | AOSP / no |  |
| 33 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6e][media][hw]` | `test_phase6e_consumer_polish.cpp` | `[hw][media][phase6e]` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no |  |
| 34 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6e][storage][hw]` | `test_phase6e_consumer_polish.cpp` | `[hw][phase6e][storage]` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no |  |
| 35 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6e][reboot][hw]` | `test_phase6e_consumer_polish.cpp` | `[hw][phase6e][reboot]` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no |  |
| 36 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6e][identity][hw]` | `test_phase6e_consumer_polish.cpp` | `[hw][identity][phase6e]` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no |  |
| 37 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6f][gpu_text][hw]` | `test_phase6f_hw.cpp` | `[gpu_text][hw][phase6f]` | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no |  |
| 38 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6f][identity][hw]` | `test_phase6f_hw.cpp` | `[hw][identity][phase6f]` | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no |  |
| 39 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6f][storage][hw]` | `test_phase6f_hw.cpp` | `[hw][phase6f][storage]` | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no |  |
| 40 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6f][media][hw]` | `test_phase6f_hw.cpp` | `[hw][media][phase6f]` | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no |  |
| 41 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6g][tabs][hw]` | `test_phase6g_hw.cpp` | `[hw][phase6g][tabs]` | 1 | `QIV_REQUIRE_PHASE6G_HW` | AOSP / no |  |
| 42 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6h][compat][hw]` | `test_phase6h_hw.cpp` | `[compat][hw][phase6h]` | 1 | `QIV_REQUIRE_PHASE6H_HW` | AOSP / no |  |
| 43 | Switched AOSP Phase 4 & 6A–6H Gates | `[phase6h][camera][hw]` | `test_phase6h_camera.cpp`, `test_phase6h_hw.cpp` | `[camera][hw][phase6h]` | 2 | `QIV_REQUIRE_PHASE6H_HW` | AOSP (1) / no |  |
| 44 | Phase 7A.5 Wave Gates | `[phase7a5][hw][ownership]` | `test_phase7a5_hw.cpp` | `[hw][ownership][phase7a5]` | 2 | `QIV_REQUIRE_PHASE7A_HW` | AOSP + prev ASG v1 / no | W1 S1.8 Tests 1–3 |
| 45 | Phase 7A.5 Wave Gates | `[phase7a5][hw][vulkan]` | `test_phase7a5_hw.cpp` | `[hw][phase7a5][vulkan]` | 2 | `QIV_REQUIRE_PHASE7A_HW` | AOSP / no | W2 S2.11 Tests 1–4 (Vulkan on + ANGLE off) |
| 46 | Phase 7A.5 Wave Gates | `[phase7a5][hw][audio]` | `test_phase7a5_hw.cpp` | `[audio][hw][phase7a5]` | 1 | `QIV_REQUIRE_PHASE7A_HW` | AOSP / no | W3 S3.1 `/dev/qiv_audio` 0660 EACCES + AAudio host path (`#12`) |
| 47 | Phase 7A.5 Wave Gates | `[phase7a5][hw][features]` | `test_phase7a5_hw.cpp` | `[features][hw][phase7a5]` | 1 | `QIV_REQUIRE_PHASE7A_HW` | AOSP / no | W3 S3.2/S3.4 golden `pm list features` per SKU + `/data/misc/berberis` absent (`#17`, `#19`) |
| 48 | Phase 7A.5 Wave Gates | `[phase7a5][hw][net]` | `test_phase7a5_hw.cpp` | `[hw][net][phase7a5]` | 1 | `QIV_REQUIRE_PHASE7A_HW` | AOSP / no | W4 S4.8 host LAN listener blocked, public IP & DNS reachable, idle CPU `<1.0%` (`#18`) |
| 49 | Phase 7A.5 Wave Gates | `[phase7a5][hw][adb]` | `test_phase7a5_hw.cpp` | `[adb][hw][phase7a5]` | 1 | `QIV_REQUIRE_PHASE7A_HW` | AOSP / no | W4 S4.8 unauthenticated `OPEN` dropped, 5 s squatter displaced, private `adb` connects (`#20`) |
| 50 | Soak Gates (S6.4) | `[hw][laptop][soak]` | `test_phase6d_soak.cpp` | `[hw][laptop][soak]` | 1 | `QIV_RUN_SOAK_GATE` | AOSP / no | S6.4 soak |
| 51 | Soak Gates (S6.4) | `[hw][desktop][soak]` | `test_phase6d_soak.cpp` | `[desktop][hw][soak]` | 1 | `QIV_RUN_SOAK_GATE` | AOSP / no | S6.4 soak |

**D16 rules:**
- **Completeness check:** `qiv_host_tests.exe "[hw]" --list-tests` count MUST equal both the sum of the 51 filter counts and the count of unique test names across the filters (currently **99 == 99 == 99**: 97 non-soak + 2 soak; any newly added `[hw]` test must be added to this inventory and command block in the same commit).
- **Every wave gate (W0 through W5 — no W0 special case) and S5.2 nightly:** **every `[hw]` test except `[soak]`** (all 43 non-soak filters below plus that wave's `[phase7a5][hw]` filter when present, all 9 non-soak switches set, per-filter JUnit validation) must pass on one commit. The command block records each failed filter and continues through the entire list, then throws at the end with the full list of failed filters.
- **Machine state & Phase 4 baseline:** every hardware session records the machine state first (power source and power plan, CPU load, free RAM, top 5 processes by CPU and by memory, `vmmem` presence and memory, free space on `%TEMP%` drive and `J:`, and the count, total size, and list of `qiv_*` items in `%TEMP%` without deleting them). Every wave's evidence table lists Phase 4's `boot_completed_sec` next to the Series B quiet median (**`11.123 s`**).
- **Timing-assertion rerun rule:** when a filter fails **only** at an assertion that compares a measured time or rate with a fixed limit, record the machine state, bring the machine to the quiet state (`wsl --shutdown`, no build, no `clang-tidy`, nothing else running, CPU load `< 10%` for 60 consecutive seconds), and rerun that filter **5 times**. **5 of 5** passes count as a pass, and the evidence table shows the first failure, the five values, and the machine state. Anything else is a failure. A wait that times out is **not** covered by this rule. A limit is **never** changed to make a gate pass.
- **S6.4:** runs in the quiet state from the start, allows **no** rerun, and adds `[hw][laptop][soak]` and `[hw][desktop][soak]` with `QIV_RUN_SOAK_GATE=1` (all 90+ `[hw]` tests).
- **Skip allow-list:** only optional GMS overlay tests (`[phase6a][gms][hw]` and `[phase6b][gms][hw]`, when optional local `gms_overlay.ext4.img` is absent) may skip. Any other skipped test or zero-test filter fails the gate.

## Commands

Windows PowerShell 5.1 (`powershell.exe`), from the repository root:

```powershell
# Host build with warnings as errors, then the hardware-independent tests (zero skips enforced)
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]" -r console -r "junit::out=$env:TEMP\qiv-unit.xml"

# One story's tests, by tag
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][angle][f3]"

# Local clang-tidy and ASan compile check (decision D15: local LLVM 19.1.5 ASan execution crashes
# before main() on Win11; hosted `Windows x64 ASan & Clang-Tidy` must be `success` on the exact
# commit, never skipped)
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
.\tools\build.ps1 -Preset clang-cl-asan -Target qiv_host_tests

# Single authoritative D16 hardware gate command block (every wave gate W0-W5 and S5.2 point here).
# Runs EVERY [hw] test except [soak] (49 disjoint filters = 97 tests: 14 + 24 + 30 + 3 + 18 + 8),
# plus any additional wave [phase7a5][hw] filter; set $IncludeSoak = $true in S6.4 to add the 2 soak
# filters (51 filters = 99 tests total). Records failed filters and continues, then throws at the end
# with the complete failure list. Isolated userdata only; never run while qivplayer.exe is running.
if (Get-Process -Name 'qivplayer' -ErrorAction SilentlyContinue) {
    throw 'Refusing to run hardware gates while qivplayer.exe is running.'
}
$IncludeSoak = $false          # Set $true for S6.4
$WaveFilters = @()             # e.g. @('[phase7a5][hw][vulkan]') in W2, or @('[phase7a5][hw]') in S6.4

$env:QIV_REQUIRE_PHASE4_AOSP = '1'
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6A_CONSUMER = '1'
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
$env:QIV_REQUIRE_PHASE6E_POLISH = '1'
$env:QIV_REQUIRE_PHASE6F_HW = '1'
$env:QIV_REQUIRE_PHASE6G_HW = '1'
$env:QIV_REQUIRE_PHASE6H_HW = '1'
$env:QIV_REQUIRE_PHASE7A_HW = '1'
if ($IncludeSoak) { $env:QIV_RUN_SOAK_GATE = '1' }

$AllowSkip = @('[phase6a][gms][hw]', '[phase6b][gms][hw]')
$HwFilters = @(
    # Primary / Core gates (4 filters -> 14 tests)
    '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase6g][multiwindow][hw]',
    # Unswitched host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop (6 filters -> 24 tests)
    '[angle][hw]', '[vulkan][hw]~[phase7a]~[phase7a5]', '[d3d11][hw]', '[interop][hw]', '[cache][hw]', '[transcode][hw]',
    # Unswitched VMM / WHPX / Slab / QivBus / Paravirt devices & Linux 6.1 (13 filters -> 30 tests)
    '[whpx][hw]', '[vm][hw]', '[qiv_bus][hw]', '[slab][hw]', '[blk][hw]', '[adb][hw]~[phase7a5]',
    '[asg][hw]', '[balloon][hw]', '[touch][hw]', '[audio][hw]~[phase7a5]', '[net][hw]~[audio]~[phase7a5]',
    '[wifi][hw]', '[kernel][hw]',
    # Unswitched Linux 6.1 Phase 1-3 gates (3 filters -> 3 tests)
    '[phase1][hw]', '[phase2][hw]', '[phase3][hw]',
    # Switched AOSP Phase 4 & 6A-6H gates (17 filters -> 18 tests)
    '[phase4][hw]', '[phase6a][hw]~[gms]', '[phase6a][gms][hw]',
    '[phase6b][hw]~[gms]', '[phase6b][gms][hw]', '[phase6d][multires][hw]',
    '[phase6e][media][hw]', '[phase6e][storage][hw]', '[phase6e][reboot][hw]', '[phase6e][identity][hw]',
    '[phase6f][gpu_text][hw]', '[phase6f][identity][hw]', '[phase6f][storage][hw]', '[phase6f][media][hw]',
    '[phase6g][tabs][hw]', '[phase6h][compat][hw]', '[phase6h][camera][hw]',
    # Phase 7A.5 Wave gates (6 filters -> 8 tests)
    '[phase7a5][hw][ownership]', '[phase7a5][hw][vulkan]', '[phase7a5][hw][audio]', '[phase7a5][hw][features]',
    '[phase7a5][hw][net]', '[phase7a5][hw][adb]'
)
$HwFilters = @($HwFilters + $WaveFilters | Select-Object -Unique)
if ($IncludeSoak) {
    $HwFilters += @('[hw][laptop][soak]', '[hw][desktop][soak]')
}

$exe = '.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe'
$failed = @()
foreach ($filter in $HwFilters) {
    $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $xmlPath = Join-Path $env:TEMP "qiv-hw-$slug.xml"
    if (Test-Path -LiteralPath $xmlPath) { Remove-Item -LiteralPath $xmlPath -Force }
    & $exe $filter -r console -r "junit::out=$xmlPath"
    $rc = $LASTEXITCODE
    $ok = $false
    if (Test-Path -LiteralPath $xmlPath) {
        [xml]$doc = Get-Content -Raw -LiteralPath $xmlPath
        $suites = @($doc.SelectNodes('//testsuite'))
        $tests = 0; $failures = 0; $errors = 0; $skipped = 0
        foreach ($s in $suites) {
            if ($null -ne $s.Attributes['tests']) { $tests += [int]$s.Attributes['tests'].Value }
            if ($null -ne $s.Attributes['failures']) { $failures += [int]$s.Attributes['failures'].Value }
            if ($null -ne $s.Attributes['errors']) { $errors += [int]$s.Attributes['errors'].Value }
            if ($null -ne $s.Attributes['skipped']) { $skipped += [int]$s.Attributes['skipped'].Value }
        }
        $testCases = @($doc.SelectNodes('//testcase')).Count
        $skippedNodes = @($doc.SelectNodes('//skipped')).Count
        $skipAllowed = ($AllowSkip -contains $filter)
        $skipOk = $skipAllowed -or ($skipped -eq 0 -and $skippedNodes -eq 0)
        if ($rc -eq 0 -and $tests -gt 0 -and $testCases -gt 0 -and $failures -eq 0 -and $errors -eq 0 -and $skipOk) {
            $ok = $true
        }
    }
    if (-not $ok) {
        $failed += $filter
    }
}
if ($failed.Count -gt 0) {
    throw ("Hardware gates failed ($($failed.Count) filter(s)): " + ($failed -join ', '))
}
```

WSL2 Ubuntu, from the repository root:

```bash
# Hygiene, ABI, sanitizers, fast fuzzer, lavapipe with validation
bash tools/ci_linux_check.sh

# Guest kernel into a staging directory
bash guest/kernel/scripts/build_kernel.sh "$PWD/build/guest"

# Android image. Read the script header for the environment it expects. This takes hours.
LUNCH_TARGET=qivplayer_x86_64-bp4a-userdebug bash tools/build_aosp16.sh
```

If a command here does not match the script's real parameters, the script wins. Fix this section in
the same commit.

## Wave gate

Run on the wave head, in this order.

1. `git status` is clean. Record the head commit.
2. Host build with warnings as errors (`clang-cl-relwithdebinfo`), `~[hw]` tests pass (`skipped == 0`),
   and `clang-tidy` on `clang-cl-relwithdebinfo` is clean. Per decision D15, verify the hosted
   `Windows x64 ASan & Clang-Tidy` job itself is `success` on the exact head commit (do not rely on
   `CI Gate` alone; if `Windows x64 ASan & Clang-Tidy` was skipped, record "not run", not pass).
3. `tools/ci_linux_check.sh` passes in WSL2.
4. If the wave touched `guest/` or `common/`: build the kernel, rebuild the development image, record
   the image hashes.
5. Record the machine state first (per D16), then run the single D16 hardware gate command block
   above (every `[hw]` test except `[soak]`, all 43 non-soak filters with all 9 non-soak switches
   set, plus that wave's `[phase7a5][hw]` filter) with per-filter JUnit reports confirming
   `tests > 0`, `failures == 0`, `errors == 0`, and `skipped == 0` (apart from D16's optional-GMS
   skip allow-list), inside the project limits. The command block records failed filters and
   continues, then throws at the end with the failure list. Record Phase 4's `boot_completed_sec`
   next to the Series B quiet median (`11.123 s`) in the wave's evidence table. If a filter fails
   only a measured time/rate limit assertion, apply the D16 quiet-machine 5-of-5 rerun rule (not
   for timeouts; never change limits). S6.4 runs in the quiet state from the start, allows no
   reruns, and sets `$IncludeSoak = $true`.
6. CI and CodeQL are green on the pull request head.
7. The evidence table is in the pull request description and `PROGRESS.md` is current. Hosted CI
   results in `PROGRESS.md` always name the exact commit and are written only after the run finishes;
   the PR head's own hosted results go in the PR description.
8. Stop and report to the owner.

## Evidence format

One row per check, in the pull request description and in `PROGRESS.md`:

| Check | Commit | Command | Result | Log |
|---|---|---|---|---|
| Host unit tests | `abc1234` | `qiv_host_tests.exe "~[hw]"` | pass, 0 failed | CI run link |
| W1 hardware | `abc1234` | `qiv_host_tests.exe "[phase7a5][hw][ownership]"` | pass | pasted excerpt |
| Image rebuild | `abc1234` | `build_aosp16.sh` | not run: needs owner | commands handed over |

## Phase exit

The exit gate is section 13 of the design and `phase-7a5/W6-proof-gate.md`. Merging the last wave is
the owner's decision. A green gate is a recommendation, not a release.
