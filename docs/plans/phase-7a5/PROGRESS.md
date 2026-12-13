<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 progress

This is the only tracker for Phase 7A.5. Update it in the same commit as the story it describes.

- Status values: `todo`, `doing`, `done`, `blocked` (say on what), `owner` (what is left needs the
  owner).
- `done` needs a commit and evidence. Evidence is a CI run link, or an excerpt of at most 20 lines,
  for that commit.
- A check that did not run is written as "not run" with the reason. It is never left blank and
  never written as a pass.
- If the code under a `done` story changes, its evidence is stale. Set the story back to `doing`.
- Never put a token, a key, a crashing fuzz input or a full sanitizer report in this file.

## Checkpoint

A new session reads this first.

| Item | Value |
|---|---|
| Current wave | W0 (`Setup and guardrails`) |
| Current story | W0 gate (stopped for owner review) |
| Branch and head commit | `feat/phase-7a5-w0-setup` (code head `4e5edc2`; tracker commit follows) |
| Open pull request | `#26` (draft) — `https://github.com/redwan-cse/QivPlayer/pull/26` |
| Waiting on the owner for | Review and merge draft PR `#26`; optionally close `qivplayer.exe` (PID `37232`), confirm staged image provenance, and run the W0 hardware gates |
| Next step | Start W1 (`feat/phase-7a5-w1-ownership`) once owner reviews/approves W0 |

## Baseline (S0.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started | `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09` | `cb568c0` |
| `git status --porcelain` empty | yes (checked before S0.1) | `1ee336a` |
| Windows build | Windows 11 26H2 (`10.0.26300.9974`) | `1ee336a` |
| GPU model and driver version | `NVIDIA GeForce RTX 3060` (Driver `32.0.16.2147`) | `1ee336a` |
| `clang-cl --version` | `clang version 19.1.5` (`x86_64-pc-windows-msvc`, VS 2022 BuildTools LLVM) | `1ee336a` |
| WSL2 and Docker available | yes — WSL2 `Ubuntu` (`6.18.33.2-microsoft-standard-WSL2`) + Docker `29.8.2` active | `1ee336a` |
| `gh auth status` | pass — logged in as `redwan-cse` (`repo`, `workflow`, `gist`, `read:org`) | `1ee336a` |
| Host build with warnings as errors | pass — `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors` (0 warnings) | `1ee336a` |
| `~[hw]` tests | pass — `qiv_host_tests.exe "~[hw]"` (112 passed, 1 skipped [untagged Phase 6G HW gate], 20173 assertions) | `1ee336a` |
| ASan (D15: local compile + hosted `Windows x64 ASan & Clang-Tidy`) | local compile pass (`clang-cl-asan`, 0 warnings on `1ee336a`); hosted `Windows x64 ASan & Clang-Tidy` = `success` on `cb568c0` (`actions/runs/48989211517`); local Win11 execution not run per D15 (`interception_win`) | `1ee336a` / `cb568c0` |
| clang-tidy (`clang-cl-relwithdebinfo`, D15) | pass — `.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo` (56 files, 0 warnings) | `1ee336a` |
| `tools/ci_linux_check.sh` | pass — WSL2 `clang-21` 7/7 checks (`hygiene`, `ShellCheck`, `ABI+SPSC`, `VkCodec+Pcache`, `qiv_adbd`, `guest GLES`, `libFuzzer` 20000 runs 0 crashes/leaks/UB, Mesa Lavapipe 0 validation errors / 0 leaked handles) | `1ee336a` |
| Staged development image: built from which commit | consistent with `main`, owner confirmation pending — last image-relevant `guest/` change is `c46a129` (`2026-12-12 10:23 +0600`), last `common/` change is `8d6bd85`, `fd40e32`/`7055126`/`cb568c0`/W0 touch neither; staged `2026-12-12 10:54 +0600` (PR #21 gates passed on `7055126`); `bzImage` (`2026-12-10 03:26:49 +0600`) is 26 s newer than `c26810d` (last `guest/kernel` change) | `1ee336a` |
| `[phase7a][hw]` | not run | `b837ce0` |
| `[phase5][hw]` | not run | `b837ce0` |
| `[phase6h][gpu][hw]` | not run | `b837ce0` |
| `[phase6g][multiwindow][hw]` | not run | `b837ce0` |

### Baseline Hardware Gate Inventory (D16)

Allow-listed skips (optional local `gms_overlay.ext4.img`): `[phase6a][gms][hw]`, `[phase6b][gms][hw]`. Any other skip fails the gate.

| Test case | Tags | Switch | Needs image | Starts `qivplayer.exe` | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| Phase 4 Gate: Stripped AOSP 16 boot, ANGLE, ADB & balloon | `[phase4][aosp][hw]` | `QIV_REQUIRE_PHASE4_AOSP` | yes | no | not run | | |
| Phase 5 Gate: Full Gaming Stack | `[phase5][hw]` | `QIV_REQUIRE_PHASE5_GAMING` | yes | no | not run | | W0 core |
| Phase 6A Consumer Android Gate | `[phase6a][hw]` | `QIV_REQUIRE_PHASE6A_CONSUMER` | yes | no | not run | | |
| Phase 6A Local Optional Play Store Overlay Gate | `[phase6a][gms][hw]` | none (optional GMS) | yes (optional GMS) | no | not run | | allow-listed skip |
| Phase 6B Reliability Gate | `[phase6b][hw]` | `QIV_REQUIRE_PHASE6B_RELIABILITY` | yes | no | not run | | |
| Phase 6B Local Play Store & Sign-In Gate | `[phase6b][gms][hw]` | none (optional GMS) | yes (optional GMS) | no | not run | | allow-listed skip |
| Phase 6D Multi-Resolution Matrix | `[phase6d][multires][hw]` | none (AOSP 16 + `adb.exe`) | yes | no | not run | | |
| Phase 6D Laptop 4 GB Cap Soak Gate | `[soak][laptop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | not run | | soak (S6.4) |
| Phase 6D Desktop 1440p/4K 120 FPS Soak Gate | `[soak][desktop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | not run | | soak (S6.4) |
| Phase 6E Media Gate | `[phase6e][media][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | not run | | |
| Phase 6E Storage Gate (2 GiB -> 16 GiB) | `[phase6e][storage][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | not run | | |
| Phase 6E Reboot & Rotate Gate | `[phase6e][reboot][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | not run | | |
| Phase 6E Identity Gate (Option A S24 Ultra) | `[phase6e][identity][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | not run | | |
| Phase 6F GPU & Skia Text Gate (4 Adreno tiers) | `[phase6f][gpu_text][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | not run | | |
| Phase 6F Identity & ADB Security Gate | `[phase6f][identity][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | not run | | |
| Phase 6F Storage Gate (64 GB decimal + `nodelalloc`) | `[phase6f][storage][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | not run | | |
| Phase 6F Media Gate (AIDL Codec2 + Clearkey) | `[phase6f][media][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | not run | | |
| Phase 6G Multi-Window Gate | `[phase6g][multiwindow][hw]` | `QIV_REQUIRE_PHASE6G_HW` | no | yes | not run | | W0 core |
| Phase 6G Live App Tabs Gate | `[phase6g][tabs][hw]` | `QIV_REQUIRE_PHASE6G_HW` | yes | no | not run | | |
| Phase 6H GPU Matrix Gate (5 GPU modes) | `[phase6h][gpu][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | not run | | W0 core |
| Phase 6H Handheld Compatibility Gate | `[phase6h][compat][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | not run | | |
| Phase 6H Paravirtual Camera Gate | `[phase6h][camera][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | not run | | |
| Phase 7A Gate: Vulkan + Digitalis + ANGLE Fallback | `[phase7a][hw]` | `QIV_REQUIRE_PHASE7A_HW` | yes | no | not run | | W0 core |

## Stories

Proof: CI is hosted CI, LVP is lavapipe under validation, HW is a hardware gate, OWN needs the owner.

| ID | Story | Issue | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| S0.1 | Preflight and baseline |  |  | CI, HW | done | `1ee336a` | Local `/W4 /WX` build, `~[hw]` (112 passed, 1 untagged HW skipped, 20173 assertions), `clang-tidy` (56 files, 0 warnings), `clang-cl-asan` compile (0 warnings), WSL2 `ci_linux_check.sh` 7/7 pass, hosted `Windows x64 ASan & Clang-Tidy` `success` on `cb568c0` (`runs/48989211517`); HW gates not run (unproven staged image + owner `qivplayer.exe` running) |
| S0.2 | Roadmap rows and tracker |  | S0.1 | review | done | `d4d2259` | Added Phase 7A.5 rows & 7B ABI dependency in `README.md` + `docs/BETA_STATUS_AND_BACKLOG.md`, corrected present wording (`zero CPU readback with one GPU-to-GPU copy per frame`), `tools/check_hygiene.py` pass |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI | doing | `026d261` | Removed `paths-ignore` from `ci.yml` `pull_request` and `paths` from `codeql.yml` `pull_request`; YAML lint + hygiene pass; hosted `CI Gate` (`runs/49053977460/job/150893866328`), `CodeQL (C/C++ Windows x64)` (`runs/49053977487/job/150889431540`) and `CodeQL` (`runs/150894275146`) all `pass` on PR #26 (`4e5edc2`) and `b837ce0`; doc-only PR confirmation pending first docs-only PR after PR #26 merges (per `W0-setup.md`) |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW | owner | `4e5edc2` | RED test failed as expected: `host/tests/test_fluent_shell.cpp(867): FAILED: REQUIRE( resolved_default == GfxBackendChoice::Angle ) with expansion: 2 == 1`. GREEN: `[shell],[telemetry]` 16/16 (657 assertions), `~[hw]` 113 passed / 1 untagged HW skipped (20186 assertions), `clang-tidy` 56 files 0 warnings, `clang-cl-asan` full build 0 warnings, WSL2 `ci_linux_check.sh` 7/7 pass, hosted `Windows x64 ASan & Clang-Tidy` `success` (`runs/49053977460/job/150889489127`), hosted `CI Gate` + `CodeQL` `success`. `[phase7a][hw]` & S0.4 isolated CLI boot check awaiting owner hardware run |
| S1.1 | ASG ABI v2: uid on create, abort of a failed create | #13 | W0 | CI | todo | | |
| S1.2 | Host principal and context quotas | #13 | S1.1 | CI | todo | | |
| S1.3 | Per-uid quotas for GL objects and Vulkan memory | #13 | S1.2 | CI | todo | | |
| S1.4 | ColorBuffer capability token on the host | #8 | S1.3 | CI | todo | | |
| S1.5 | Token in the gralloc handle and every guest open site | #8 | S1.4 | CI, HW | todo | | |
| S1.6 | Vulkan bind requires the token | #22 | S1.5 | CI | todo | | |
| S1.7 | Vulkan bind is deduplicated and budgeted | #25 | S1.6 | CI | todo | | |
| S1.8 | W1 gate: image rebuild, two-uid hardware tests | #8, #13, #22 | S1.1 to S1.7 | HW | todo | | |
| S2.1 | Status codes that must not poison a session | #24 | W1 | CI, LVP | todo | | |
| S2.2 | Zero host-visible memory | #23 | W1 | CI, LVP | todo | | |
| S2.3 | Last-use serials and the retire queue | #6 | W1 | CI, LVP | todo | | |
| S2.4 | Pool-owned objects in flight | #6 | S2.3 | CI | todo | | |
| S2.5 | Draw-time state and layout compatibility | #6 | W1 | CI, LVP | todo | | |
| S2.6 | Semaphore state and the shared-queue stall guard | #6 | S2.3 | CI, LVP | todo | | |
| S2.7 | The compositor never waits | #14 | W1 | CI, HW | todo | | |
| S2.8 | Honest Vulkan version, SKUs and driver identity | #9 | W1 | CI, HW | todo | | |
| S2.9 | Wire recorder, seed corpus and the validation oracle | #6, #7 | S2.3 to S2.6 | CI, LVP | todo | | |
| S2.10 | GPU process boundary design | #6 |  | review | todo | | |
| S2.11 | W2 gate | #6, #9, #14 | S2.1 to S2.10 | HW | todo | | |
| S3.1 | Audio node for the audio stack only | #12 | W1 | CI, HW | todo | | |
| S3.2 | Feature flags with evidence | #17 | W1 | CI, HW | todo | | |
| S3.3 | Kernel hardening and a verified tarball | #16 | W1 | CI, HW | todo | | |
| S3.4 | Hot-PC profile cache in the app's private directory | #19 | W1 | CI, HW | todo | | |
| S3.5a | Add user lunch target, boot, and audit ADB / root gates | #10 | S3.1 to S3.4 | HW | todo | | |
| S3.5b | Signing pipeline with throwaway keys and certificate scan | #10 | S3.5a | HW, OWN | todo | | |
| S3.6 | Identity policy | #11 | D9 decided | CI, OWN | todo | | |
| S3.7 | W3 gate: both image flavours | #10, #12, #16, #17 | S3.1 to S3.6 | HW | todo | | |
| S4.1 | NAT: host addresses and a table-driven egress policy | #18 | W0 | CI | todo | | |
| S4.2 | NAT: flow eviction and a connection budget | #18 | S4.1 | CI | todo | | |
| S4.3 | NAT: connected UDP and DNS reply matching | #18 | S4.1 | CI | todo | | |
| S4.4 | NAT: host resolver, test knob out of production | #18 | S4.3 | CI | todo | | |
| S4.5 | ADB: only authenticated sessions are protected | #20 | W0 | CI | todo | | |
| S4.6 | Workers that cannot terminate the VMM | #20 | W0 | CI | todo | | |
| S4.7 | ANGLE: bundled, pinned, loaded from the exe folder | #15 | W0 | CI | todo | | |
| S4.8 | W4 gate | #15, #18, #20 | S4.1 to S4.7 | HW | todo | | |
| S5.1 | Nightly fuzzing with a kept corpus and coverage | #7 | S2.9 | CI, OWN | todo | | |
| S5.2 | Nightly hardware gates as a commit status | #7 | W0 | OWN | todo | | |
| S5.3 | Pin Actions, tools and fetched sources by hash | #19 | W0 | CI | todo | | |
| S5.4 | Image manifest, package manifest, signing hook | #19, #10 | S3.5b, S4.7 | CI, OWN | todo | | |
| S5.5 | W5 gate | #7, #19 | S5.1 to S5.4 | CI | todo | | |
| S6.1 | dEQP-VK subset | #9 | W2, W3 | HW | todo | | |
| S6.2 | Three real Vulkan apps | #9 | W2, W3 | HW, OWN | todo | | |
| S6.3 | Fuzz budget met | #6 | S5.1 | CI | todo | | |
| S6.4 | Full gates on the final head, both flavours | all | W1 to W5 | HW, OWN | todo | | |
| S6.5 | Close-out | all | S6.1 to S6.4 | OWN | todo | | |

## Wave pull requests

| Wave | Branch | Pull request | Head commit | Gate result | Merged by the owner |
|---|---|---|---|---|---|
| W0 | `feat/phase-7a5-w0-setup` | `#26` (draft) | `4e5edc2` (+ tracker commit) | Non-HW + hosted CI/CodeQL/Windows ASan PASS; HW gates not run (owner `qivplayer.exe` running + unproven staged image) | no |
| W1 | `feat/phase-7a5-w1-ownership` | | | | |
| W2 | `feat/phase-7a5-w2-vulkan` | | | | |
| W3 | `feat/phase-7a5-w3-guest-image` | | | | |
| W4 | `feat/phase-7a5-w4-host-platform` | | | | |
| W5 | `feat/phase-7a5-w5-supply-chain` | | | | |
| W6 | `feat/phase-7a5-w6-proof` | | | | |

## Blockers and requests to the owner

| Date | Story | What is needed | Exact command or decision | Resolved |
|---|---|---|---|---|
| 2026-12-13 | S0.1 / S0.4 / W0 gate | Confirm staged image provenance (`c46a129`/`cb568c0`) and close owner-started `qivplayer.exe` (PID `37232`) to run W0 hardware gates, then review/merge draft PR `#26` | Close running `qivplayer.exe`, then run master-plan HW gate command block (`QIV_REQUIRE_PHASE7A_HW=1`, `QIV_REQUIRE_PHASE5_GAMING=1`, `QIV_REQUIRE_PHASE6H_HW=1`, per-filter JUnit checks) | no |

## Oracle findings (from S2.9)

No inputs and no reports here: the repository is public. One line per class of finding.

| Date | VUID or crash class | State: open, fixed, waiver proposed, waived | Regression file |
|---|---|---|---|
| | | | |

## Deviations from the plan

Where the source forced a different approach than the story describes. Decisions that change go in
`DECISIONS.md` as well.

| Date | Story | What the plan said | What was done and why |
|---|---|---|---|
| | | | |

## Log

- 2026-12-12: packet prepared against `cb568c0`. Nothing was built or run.
- 2026-12-13: pre-flight corrections and owner decisions (D2, D5, D6, D8, D9, D12, D14, D15) applied; S3.5 split into S3.5a and S3.5b; W2 splitting rule recorded (if S2.5, S2.6 or S2.9 gets too big for one review, split and log here without cutting scope).
- 2026-12-13: W0 stories S0.1–S0.4 implemented on `feat/phase-7a5-w0-setup`; all 11 hosted PR #26 checks (including `Windows x64 ASan & Clang-Tidy`, `CI Gate`, `CodeQL (C/C++ Windows x64)`, and `CodeQL`) passed on `4e5edc2`; hardware gates recorded as not run (owner `qivplayer.exe` PID `37232` active and no `IMAGE_MANIFEST.json` yet); stopped at W0 gate.
