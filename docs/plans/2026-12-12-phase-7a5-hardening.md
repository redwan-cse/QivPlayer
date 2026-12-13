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

All 10 hardware gate environment switches across `host/tests/` (23 gated or skippable test cases):

| Test case | Tags | Switch | Needs image | Starts `qivplayer.exe` | D16 tier / allow-list |
|---|---|---|---|---|---|
| Phase 4 Gate: Stripped AOSP 16 boots to Launcher UI via ANGLE, loopback ADB & balloon reclaim | `[phase4][aosp][hw]` | `QIV_REQUIRE_PHASE4_AOSP` | yes | no | Baseline |
| Phase 5 Gate: Full Gaming Stack (Digitalis ARM64 + pcache, Vulkan + ASTC->BC7, Touch, Audio, NAT SSRF, Balloon) | `[phase5][hw]` | `QIV_REQUIRE_PHASE5_GAMING` | yes | no | **W0 core** |
| Phase 6A Consumer Android Gate: branding, virt_wifi, virtual SIM, WebView, consumer apps, App Cloner, Quickstep & `<1%` idle CPU | `[phase6a][hw]` | `QIV_REQUIRE_PHASE6A_CONSUMER` | yes | no | Baseline |
| Phase 6A Local Optional Play Store Overlay Gate (`qiv_blk3` read-only overlayfs) | `[phase6a][gms][hw]` | none (local `gms_overlay.ext4.img`) | yes (optional GMS) | no | Baseline (**allow-listed skip** when absent) |
| Phase 6B Reliability Gate: 1920x1080@280dpi HWC3, Chromium, Gallery2, 4 MiB Wi-Fi TCP, SSRF, `<1%` idle CPU | `[phase6b][hw]` | `QIV_REQUIRE_PHASE6B_RELIABILITY` | yes | no | Baseline |
| Phase 6B Local Play Store & Sign-In Gate | `[phase6b][gms][hw]` | none (local `gms_overlay.ext4.img`) | yes (optional GMS) | no | Baseline (**allow-listed skip** when absent) |
| Phase 6D Multi-Resolution Matrix (540p, 720p, 1080p@120Hz, 1080x1920 Portrait, 1440p@120Hz) | `[phase6d][multires][hw]` | none (staged AOSP 16 + `adb.exe`) | yes | no | Baseline |
| Phase 6D Laptop 4 GB Cap Soak Gate | `[soak][laptop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | Soak (S6.4) |
| Phase 6D Desktop 1440p/4K 120 FPS Soak Gate | `[soak][desktop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | Soak (S6.4) |
| Phase 6E Media Gate: Codec2 mediaswcodec, Gralloc5 YUV420, 4 GB non-low-RAM & Chromium video | `[phase6e][media][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | Baseline |
| Phase 6E Storage Gate: Grow-only NTFS sparse userdata 2 GiB -> 16 GiB | `[phase6e][storage][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | Baseline |
| Phase 6E Reboot & Rotate Gate: WHPX reboot trap & Landscape->Portrait | `[phase6e][reboot][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | Baseline |
| Phase 6E Identity Gate: Option A Samsung S24 Ultra, Adreno 750 & MSISDN | `[phase6e][identity][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | Baseline |
| Phase 6F GPU & Skia Text Gate (4 Adreno tiers 540/640/740/840) | `[phase6f][gpu_text][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | Baseline |
| Phase 6F Identity & ADB Security Gate (`release-keys`, no `su`, CPIO ADB) | `[phase6f][identity][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | Baseline |
| Phase 6F Storage Gate (64 GB decimal sparse grow + `nodelalloc`) | `[phase6f][storage][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | Baseline |
| Phase 6F Media Gate (AIDL Codec2, Clearkey DRM, H.264/AAC) | `[phase6f][media][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | Baseline |
| Phase 6G Multi-Window Gate: Manager hub, standalone Settings windows, singletons & idle budgets | `[phase6g][multiwindow][hw]` | `QIV_REQUIRE_PHASE6G_HW` | no | yes | **W0 core** |
| Phase 6G Live App Tabs Gate: full-app tabs discover, switch & close apps at `<1%` idle CPU | `[phase6g][tabs][hw]` | `QIV_REQUIRE_PHASE6G_HW` | yes | no | Baseline |
| Phase 6H GPU Matrix Gate (all 5 GPU modes) | `[phase6h][gpu][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | **W0 core** |
| Phase 6H Handheld Compatibility Gate (4 GB non-Go + Sensors + 2 GB dynamic `low_ram` + `gpuservice`) | `[phase6h][compat][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | Baseline |
| Phase 6H Paravirtual Camera Gate (live cyan NV12 frame -> Camera2 JPEG) | `[phase6h][camera][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | Baseline |
| Phase 7A Gate: Full Vulkan Paravirt (x86_64 + ARM64 Digitalis), ASTC Transcode, Hot-PC Gear-2 pcache & ANGLE Fallback | `[phase7a][hw]` | `QIV_REQUIRE_PHASE7A_HW` | yes | no | **W0 core** |

**D16 rules:**
- **W0 gate:** `[phase7a][hw]`, `[phase5][hw]`, `[phase6h][gpu][hw]`, and `[phase6g][multiwindow][hw]` must pass.
- **Before the W1 image rebuild:** run every other gate except soak (`QIV_RUN_SOAK_GATE`) once as a baseline; any failure there is logged as pre-existing in `FOLLOW-UPS.md` and does not block W0.
- **Every later wave gate:** run the three core gates (`[phase7a][hw]`, `[phase5][hw]`, `[phase6h][gpu][hw]`) plus the wave-touched gates named in that wave file.
- **S6.4:** run all gates in this table, soak included.
- **Skip allow-list:** only optional GMS overlay tests (`[phase6a][gms][hw]` and `[phase6b][gms][hw]`, when optional local `gms_overlay.ext4.img` is absent) may skip. Any other skipped test fails the gate.

## Commands

Windows PowerShell, from the repository root:

```powershell
# Host build with warnings as errors, then the hardware-independent tests
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]"

# One story's tests, by tag
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][angle][f3]"

# Local clang-tidy and ASan compile check (decision D15: local LLVM 19.1.5 ASan execution crashes
# before main() on Win11; hosted `Windows x64 ASan & Clang-Tidy` must be `success` on the exact
# commit, never skipped)
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
.\tools\build.ps1 -Preset clang-cl-asan -Target qiv_host_tests

# Hardware gates: isolated userdata, private loopback ADB server.
# Always set all three QIV_REQUIRE_* env vars, write a JUnit report per filter, and fail when any
# test is skipped or zero tests ran (Catch2 v3.7.1 exits 0 if one test passes next to a skipped gate).
$env:QIV_REQUIRE_PHASE7A_HW = '1'
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6H_HW = '1'
foreach ($filter in '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase7a5][hw]') {
    $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
    $xmlPath = Join-Path $env:TEMP "qiv-hw-$slug.xml"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe $filter -r console -r "junit::out=$xmlPath"
    $rc = $LASTEXITCODE
    [xml]$doc = Get-Content -Raw -LiteralPath $xmlPath
    $tests = [int](($doc.testsuites.testsuite | Measure-Object -Property tests -Sum).Sum)
    $skipped = [int](($doc.testsuites.testsuite | Measure-Object -Property skipped -Sum).Sum) + $doc.SelectNodes('//skipped').Count
    if ($rc -ne 0 -or $tests -le 0 -or $skipped -gt 0) {
        throw "Hardware gate $filter failed (exit=$rc tests=$tests skipped=$skipped)"
    }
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

Run on the wave head, in this order. Stop at the first failure.

1. `git status` is clean. Record the head commit.
2. Host build with warnings as errors (`clang-cl-relwithdebinfo`), `~[hw]` tests pass, and
   `clang-tidy` on `clang-cl-relwithdebinfo` is clean. Per decision D15, verify the hosted
   `Windows x64 ASan & Clang-Tidy` job itself is `success` on the exact head commit (do not rely on
   `CI Gate` alone; if `Windows x64 ASan & Clang-Tidy` was skipped, record "not run", not pass).
3. `tools/ci_linux_check.sh` passes in WSL2.
4. If the wave touched `guest/` or `common/`: build the kernel, rebuild the development image, record
   the image hashes.
5. The three core hardware gates (`QIV_REQUIRE_PHASE7A_HW=1`, `QIV_REQUIRE_PHASE5_GAMING=1`,
   `QIV_REQUIRE_PHASE6H_HW=1`), the wave-touched gates named in that wave file (per D16), and the
   wave's `[phase7a5][hw]` tests pass with per-filter JUnit reports confirming `tests > 0` and
   `skipped == 0` (apart from D16's optional-GMS skip allow-list), inside the project limits.
6. CI and CodeQL are green on the pull request head.
7. The evidence table is in the pull request description and `PROGRESS.md` is current.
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
