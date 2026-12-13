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
| Current story | W0 gate complete — stopped for owner review & merge |
| Branch and head commit | `feat/phase-7a5-w0-setup` (hardware verified on `7ce5fe1`; tracker commit follows) |
| Open pull request | `#26` (draft) — `https://github.com/redwan-cse/QivPlayer/pull/26` |
| Waiting on the owner for | Review and merge draft PR `#26`; after merge, open the first doc-only PR to close S0.3, then start W1 |
| Next step | Owner merges PR `#26` -> doc-only PR closing S0.3 -> start W1 (`feat/phase-7a5-w1-ownership`) |

## Baseline (S0.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started | `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09` | `cb568c0` |
| `git status --porcelain` empty | yes | `7ce5fe1` |
| Windows build | Windows 11 26H2 (`10.0.26300.9974`) | `1ee336a` |
| GPU model and driver version | `NVIDIA GeForce RTX 3060` (Driver `32.0.16.2147`) | `1ee336a` |
| `clang-cl --version` | `clang version 19.1.5` (`x86_64-pc-windows-msvc`, VS 2022 BuildTools LLVM) | `1ee336a` |
| WSL2 and Docker available | yes — WSL2 `Ubuntu` (`6.18.33.2-microsoft-standard-WSL2`) + Docker `29.8.2` active | `1ee336a` |
| `gh auth status` | pass — logged in as `redwan-cse` (`repo`, `workflow`, `gist`, `read:org`) | `1ee336a` |
| Host build with warnings as errors | pass — `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors` (0 warnings); `qivplayer.exe` SHA-256 `04df5c7c24653ee6062c548585f7909dd0ada93a920a91da504c6c5cad4a5331`; `qiv_host_tests.exe` SHA-256 `8dcfbfc083e8737a744853ed59a53c64141efa5d3117ae64c128ee7b3a7df284` | `7ce5fe1` |
| `~[hw]` tests | pass — `qiv_host_tests.exe "~[hw]"` JUnit `tests=20186 failures=0 errors=0 skipped=0` (113 test cases, 0 skipped) | `7ce5fe1` |
| ASan (D15: local compile + hosted `Windows x64 ASan & Clang-Tidy`) | local compile pass (`clang-cl-asan`, 0 warnings on `4e5edc2`); hosted `Windows x64 ASan & Clang-Tidy` = `success` on `b837ce0` (`runs/49055573210/job/150894732400`) and verified on final head; local Win11 execution not run per D15 (`interception_win`) | `4e5edc2` / `b837ce0` |
| clang-tidy (`clang-cl-relwithdebinfo`, D15) | pass — `.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo` (56 files, 0 warnings) | `4e5edc2` |
| `tools/ci_linux_check.sh` | pass — WSL2 `clang-21` 7/7 checks (`hygiene`, `ShellCheck`, `ABI+SPSC`, `VkCodec+Pcache`, `qiv_adbd`, `guest GLES`, `libFuzzer` 20000 runs 0 crashes/leaks/UB, Mesa Lavapipe 0 validation errors / 0 leaked handles) | `4e5edc2` |
| Staged development image: built from which commit | consistent with `main`, owner confirmed (2026-12-13: no Android image or `bzImage` rebuild/restage since `2026-12-12 10:54 +0600`; last `guest/` image change `c46a129`, last `common/` change `8d6bd85`, last `guest/kernel` change `c26810d`). Pre-W1 backup saved outside repo at `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0` (`system.erofs.img` `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521`, `vendor.erofs.img` `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae`, `android-ramdisk.cpio.gz` `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`, `bzImage` `bfa500b686ce3e5b70e25eca7814e0c33f67bc1a91963dd3aff6c9166dc033c2`) | `7ce5fe1` |
| `[phase7a][hw]` | pass — 11 cases / 19763 assertions, `skip=0`, `91.8s` (`submissions=279`, `transcoded=4`, `idle_cpu=0.898%`, `hlt=0`, `readbacks=0/0`, `leaked_vk=0`, `avcs=0`, `zero_gpu_degrade=1`) | `7ce5fe1` |
| `[phase5][hw]` | pass — 1 case / 71 assertions, `skip=0`, `96.5s` | `7ce5fe1` |
| `[phase6h][gpu][hw]` | pass — 1 case / 211 assertions, `skip=0`, `427.4s` (all 5 GPU modes `default`/`adreno_540..840`, `ink=6132`, `idle_cpu=0.039–0.703%`, `hlt=0`, `readbacks=0`, `avcs=0`) | `7ce5fe1` |
| `[phase6g][multiwindow][hw]` | pass — 1 case / 21 assertions, `skip=0`, `22.5s` (rebuilt `qivplayer.exe`) | `7ce5fe1` |

### Baseline Hardware Gate Inventory (D16)

Allow-listed skips (optional local `gms_overlay.ext4.img`): `[phase6a][gms][hw]`, `[phase6b][gms][hw]`. Any other skip fails the gate.

| Test case | Tags | Switch | Needs image | Starts `qivplayer.exe` | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| Phase 4 Gate: Stripped AOSP 16 boot, ANGLE, ADB & balloon | `[phase4][aosp][hw]` | `QIV_REQUIRE_PHASE4_AOSP` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=52 fail=0 skip=0` (`81.4s`) |
| Phase 5 Gate: Full Gaming Stack | `[phase5][hw]` | `QIV_REQUIRE_PHASE5_GAMING` | yes | no | pass | `7ce5fe1` | W0 core — JUnit `cases=1 tests=71 fail=0 skip=0` (`96.5s`) |
| Phase 6A Consumer Android Gate | `[phase6a][hw]` | `QIV_REQUIRE_PHASE6A_CONSUMER` | yes | no | pass | `7ce5fe1` | JUnit (`[phase6a][hw]~[gms]`) `cases=1 tests=59 fail=0 skip=0` (`74.3s`) |
| Phase 6A Local Optional Play Store Overlay Gate | `[phase6a][gms][hw]` | none (optional GMS) | yes (optional GMS) | no | pass | `7ce5fe1` | JUnit `cases=1 tests=23 fail=0 skip=0` (`59.2s`; allow-listed skip not needed, ran cleanly) |
| Phase 6B Reliability Gate | `[phase6b][hw]` | `QIV_REQUIRE_PHASE6B_RELIABILITY` | yes | no | pass | `7ce5fe1` | JUnit (`[phase6b][hw]~[gms]`) `cases=1 tests=70 fail=0 skip=0` (`89.5s`) |
| Phase 6B Local Play Store & Sign-In Gate | `[phase6b][gms][hw]` | none (optional GMS) | yes (optional GMS) | no | pass | `7ce5fe1` | JUnit `cases=1 tests=39 fail=0 skip=0` (`80.4s`; allow-listed skip not needed, ran cleanly) |
| Phase 6D Multi-Resolution Matrix | `[phase6d][multires][hw]` | none (AOSP 16 + `adb.exe`) | yes | no | pass | `7ce5fe1` | JUnit `cases=6 tests=135 fail=0 skip=0` (`269.1s`) |
| Phase 6D Laptop 4 GB Cap Soak Gate | `[soak][laptop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | not run | `7ce5fe1` | deferred to S6.4 per D16 |
| Phase 6D Desktop 1440p/4K 120 FPS Soak Gate | `[soak][desktop][hw]` | `QIV_RUN_SOAK_GATE` | yes | no | not run | `7ce5fe1` | deferred to S6.4 per D16 |
| Phase 6E Media Gate | `[phase6e][media][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=26 fail=0 skip=0` (`67.5s`) |
| Phase 6E Storage Gate (2 GiB -> 16 GiB) | `[phase6e][storage][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=31 fail=0 skip=0` (`72.5s`) |
| Phase 6E Reboot & Rotate Gate | `[phase6e][reboot][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=31 fail=0 skip=0` (`73.5s`) |
| Phase 6E Identity Gate (Option A S24 Ultra) | `[phase6e][identity][hw]` | `QIV_REQUIRE_PHASE6E_POLISH` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=24 fail=0 skip=0` (`53.5s`) |
| Phase 6F GPU & Skia Text Gate (4 Adreno tiers) | `[phase6f][gpu_text][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=100 fail=0 skip=0` (`246.6s`) |
| Phase 6F Identity & ADB Security Gate | `[phase6f][identity][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=26 fail=0 skip=0` (`54.2s`) |
| Phase 6F Storage Gate (64 GB decimal + `nodelalloc`) | `[phase6f][storage][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=32 fail=0 skip=0` (`76.0s`) |
| Phase 6F Media Gate (AIDL Codec2 + Clearkey) | `[phase6f][media][hw]` | `QIV_REQUIRE_PHASE6F_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=29 fail=0 skip=0` (`60.6s`) |
| Phase 6G Multi-Window Gate | `[phase6g][multiwindow][hw]` | `QIV_REQUIRE_PHASE6G_HW` | no | yes | pass | `7ce5fe1` | W0 core — JUnit `cases=1 tests=21 fail=0 skip=0` (`22.5s`) |
| Phase 6G Live App Tabs Gate | `[phase6g][tabs][hw]` | `QIV_REQUIRE_PHASE6G_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=22 fail=0 skip=0` (`76.0s`) |
| Phase 6H GPU Matrix Gate (5 GPU modes) | `[phase6h][gpu][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | pass | `7ce5fe1` | W0 core — JUnit `cases=1 tests=211 fail=0 skip=0` (`427.4s`) |
| Phase 6H Handheld Compatibility Gate | `[phase6h][compat][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=1 tests=55 fail=0 skip=0` (`119.2s`) |
| Phase 6H Paravirtual Camera Gate | `[phase6h][camera][hw]` | `QIV_REQUIRE_PHASE6H_HW` | yes | no | pass | `7ce5fe1` | JUnit `cases=2 tests=52 fail=0 skip=0` (`68.5s`, unit + live Camera2) |
| Phase 7A Gate: Vulkan + Digitalis + ANGLE Fallback | `[phase7a][hw]` | `QIV_REQUIRE_PHASE7A_HW` | yes | no | pass | `7ce5fe1` | W0 core — JUnit `cases=11 tests=19763 fail=0 skip=0` (`91.8s`) |

## Stories

Proof: CI is hosted CI, LVP is lavapipe under validation, HW is a hardware gate, OWN needs the owner.

| ID | Story | Issue | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| S0.1 | Preflight and baseline |  |  | CI, HW | done | `7ce5fe1` | Full `/W4 /WX` build (`0` warnings), `~[hw]` JUnit 113 cases / 20186 assertions / `skipped=0`, `clang-tidy` 56 files `0` warnings, WSL2 `ci_linux_check.sh` 7/7 pass, hosted CI+CodeQL+Windows ASan pass, pre-W1 image backup saved with SHA-256s, and **21/21 non-soak D16 hardware gates PASS (`0` failed, `0` skipped)**; 2 soak gates deferred to S6.4 per D16 |
| S0.2 | Roadmap rows and tracker |  | S0.1 | review | done | `d4d2259` | Added Phase 7A.5 rows & 7B ABI dependency in `README.md` + `docs/BETA_STATUS_AND_BACKLOG.md`, corrected present wording (`zero CPU readback with one GPU-to-GPU copy per frame`), `tools/check_hygiene.py` pass |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI | doing | `026d261` | Removed `paths-ignore` from `ci.yml` `pull_request` and `paths` from `codeql.yml` `pull_request`; YAML lint + hygiene pass; hosted `CI Gate`, `CodeQL (C/C++ Windows x64)` and `CodeQL` all `pass` on PR #26; doc-only PR confirmation pending first docs-only PR after PR #26 merges |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW | done | `4e5edc2` / `7ce5fe1` | RED test failed as expected (`test_fluent_shell.cpp(867): 2 == 1`). GREEN: `[shell],[telemetry]` 16/16 (657 assertions), `~[hw]` 113/113 (`skipped=0`), `[phase7a][hw]` PASS (`19763` assertions, `submissions=279`, `skip=0`), isolated `--instances-dir` CLI boot checks PASS (default: `sku=angle`, ANGLE active, `vk_devices=0`, empty `pm list features` Vulkan; `--gfx-backend vulkan`: `sku=vk`, `vk_devices=1` `QivPlayer Virtual Vulkan 1.3 GPU`, Vulkan features present; staged `userdata.ext4.img` untouched) |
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
| W0 | `feat/phase-7a5-w0-setup` | `#26` (draft) | `7ce5fe1` (+ tracker commit) | PASS — 4/4 W0 core gates, 17/17 non-soak baseline gates (0 failures, 0 skips), S0.4 isolated CLI boot checks, `~[hw]` 0 skipped, and hosted CI/CodeQL/Windows ASan green | no |
| W1 | `feat/phase-7a5-w1-ownership` | | | | |
| W2 | `feat/phase-7a5-w2-vulkan` | | | | |
| W3 | `feat/phase-7a5-w3-guest-image` | | | | |
| W4 | `feat/phase-7a5-w4-host-platform` | | | | |
| W5 | `feat/phase-7a5-w5-supply-chain` | | | | |
| W6 | `feat/phase-7a5-w6-proof` | | | | |

## Blockers and requests to the owner

| Date | Story | What is needed | Exact command or decision | Resolved |
|---|---|---|---|---|
| 2026-12-13 | S0.1 / S0.4 / W0 gate | Confirm staged image provenance (`c46a129`/`cb568c0`) and close owner-started `qivplayer.exe` (PID `37232`) to run W0 hardware gates, then review/merge draft PR `#26` | Owner confirmed image provenance & closed instance; hardware run passed 21/21 non-soak gates + S0.4 isolated CLI boot checks on `7ce5fe1` | yes |
| 2026-12-13 | W0 merge / S0.3 | Review and merge draft PR `#26`, then run first doc-only PR to close S0.3 before starting W1 | Merge PR `#26` on GitHub | no |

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
- 2026-12-13: Applied PR #26 review fixes (`7ce5fe1`: `[hw]` tag on 6G multi-window test, hosted Windows `~[hw]` JUnit zero-skip check, D16 10-switch/23-test inventory); owner closed instance and confirmed image provenance; completed full W0 hardware run on `7ce5fe1` (pre-W1 image backup saved to `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0`, `~[hw]` 0 skipped, 4/4 W0 core gates + 17/17 non-soak baseline gates passed with 0 failures and 0 skips, S0.4 isolated CLI boot checks passed for default ANGLE and `--gfx-backend vulkan`). S0.4 marked `done`; S0.3 remains `doing` until post-merge doc-only PR.
