<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 progress

This is the only tracker for Phase 7A.5. Update it in the same commit as the story it describes.

- Status values: `todo`, `doing`, `done`, `blocked` (say on what), `owner` (what is left needs the
  owner).
- `done` needs a commit and evidence. Evidence is a CI run link, or an excerpt of at most 20 lines,
  for that commit.
- A check that did not run is written as "not run" with the reason. It is never left blank and
  never written as a pass.
- A hosted CI result in this file names the exact commit it ran on and is written only after the
  run has finished. The pull request head's own hosted results go in the pull request description.
- If the code under a `done` story changes, its evidence is stale. Set the story back to `doing`.
- Never put a token, a key, a crashing fuzz input or a full sanitizer report in this file.

## Checkpoint

A new session reads this first.

| Item | Value |
|---|---|
| Current wave | W0 (`Setup and guardrails`) |
| Current story | W0 fix (`81c6a8e`) & expanded D16 hardware run — stopped on `[phase3][hw]` failure for owner decision & merge |
| Branch and head commit | `feat/phase-7a5-w0-setup` (fix commit `81c6a8e`; tracker/D16 docs commit follows) |
| Open pull request | `#26` (draft) — `https://github.com/redwan-cse/QivPlayer/pull/26` |
| Waiting on the owner for | Review `81c6a8e` Catch2 thread-guard/CRT fix, decide on pre-existing `[phase3][hw]` failure (`FOLLOW-UPS.md` #16), and merge PR `#26`; after merge, open the first doc-only PR to close S0.3, then start W1 |
| Next step | Owner reviews PR `#26` (hosted CI on final head is in PR `#26` description) -> merge or instruct on `[phase3][hw]` -> doc-only PR closing S0.3 -> start W1 (`feat/phase-7a5-w1-ownership`) |

## Baseline (S0.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started | `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09` | `cb568c0` |
| `git status --porcelain` empty | yes | `81c6a8e` |
| Windows build | Windows 11 26H2 (`10.0.26300.9974`) | `1ee336a` |
| GPU model and driver version | `NVIDIA GeForce RTX 3060` (Driver `32.0.16.2147`) | `1ee336a` |
| `clang-cl --version` | `clang version 19.1.5` (`x86_64-pc-windows-msvc`, VS 2022 BuildTools LLVM) | `1ee336a` |
| WSL2 and Docker available | yes — WSL2 `Ubuntu` (`6.18.33.2-microsoft-standard-WSL2`) + Docker `29.8.2` active | `1ee336a` |
| `gh auth status` | pass — logged in as `redwan-cse` (`repo`, `workflow`, `gist`, `read:org`) | `1ee336a` |
| Host build with warnings as errors | pass — `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors` (0 warnings); `qivplayer.exe` SHA-256 `04df5c7c24653ee6062c548585f7909dd0ada93a920a91da504c6c5cad4a5331`; `qiv_host_tests.exe` SHA-256 `a8b2b84c83f580eff517ab93c21f706587f130dfd2109684e44b5ec05fcbcfb3` | `81c6a8e` |
| `~[hw]` tests (`clang-cl-relwithdebinfo` & `clang-cl-debug`) | pass — `clang-cl-relwithdebinfo` JUnit `113` cases / `19131` assertions / `fail=0` / `skip=0` (`4.7s`); `clang-cl-debug` JUnit `113` cases / `19131` assertions / `fail=0` / `skip=0` (`4.6s`) + 5x `[gfx][codecs]` repeat pass | `81c6a8e` |
| Hosted CI & ASan (D15, completed runs only) | `b837ce0`: 11/11 checks `success` (`runs/49055573210`, incl. `Windows x64 ASan & Clang-Tidy` `job/150894732400`). `604ccae`: `Windows x64 (clang-cl-debug)` (`job/150917966996`, Catch2 `m_redirectActive` race -> CRT dialog timeout) and `CI Gate` **FAILED** (`runs/49062747916`); `Windows x64 ASan & Clang-Tidy` (`job/150917967028`) passed. Local Win11 ASan execution not run per D15 (`interception_win`). Hosted results for PR `#26` head are recorded in PR `#26` description after completion | `b837ce0` / `604ccae` |
| clang-tidy (`clang-cl-relwithdebinfo`, D15) | pass — `.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo` (`56` files, `0` warnings) | `81c6a8e` |
| `tools/ci_linux_check.sh` | pass — WSL2 `clang-21` 7/7 checks (`hygiene`, `ShellCheck`, `ABI+SPSC`, `VkCodec+Pcache`, `qiv_adbd`, `guest GLES`, `libFuzzer` 20000 runs 0 crashes/leaks/UB, Mesa Lavapipe 0 validation errors / 0 leaked handles) | `81c6a8e` |
| Staged development image: built from which commit | consistent with `main`, owner confirmed (2026-12-13: no Android image or `bzImage` rebuild/restage since `2026-12-12 10:54 +0600`; last `guest/` image change `c46a129`, last `common/` change `8d6bd85`, last `guest/kernel` change `c26810d`). Pre-W1 backup saved outside repo at `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0` (`system.erofs.img` `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521`, `vendor.erofs.img` `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae`, `android-ramdisk.cpio.gz` `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`, `bzImage` `bfa500b686ce3e5b70e25eca7814e0c33f67bc1a91963dd3aff6c9166dc033c2`). Staged `userdata.ext4.img` SHA-256 unchanged (`9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`) | `81c6a8e` |
| `[phase7a][hw]` (W0 core 1/4) | pass — 11 cases / `19763` assertions, `skip=0`, `128.5s` | `81c6a8e` |
| `[phase5][hw]` (W0 core 2/4) | pass — 1 case / `71` assertions, `skip=0`, `127.0s` | `81c6a8e` |
| `[phase6h][gpu][hw]` (W0 core 3/4) | pass — 1 case / `211` assertions, `skip=0`, `517.8s` | `81c6a8e` |
| `[phase6g][multiwindow][hw]` (W0 core 4/4) | pass — 1 case / `21` assertions, `skip=0`, `22.7s` | `81c6a8e` |

### Baseline Hardware Gate Inventory (D16 — Complete `[hw]` Set)

**Completeness check (`81c6a8e`):**
- `qiv_host_tests.exe "[hw]" --list-tests` = **90** test cases (`88` `[hw]~[soak]` + `2` `[hw][soak]`; plus `113` `~[hw]` = `203` total test cases).
- Sum covered by the **45** disjoint D16 filters below (`43` non-soak + `2` soak) = **90** test cases (`0` overlaps, `0` missing).
- Allow-listed skips (optional local `gms_overlay.ext4.img` absent): `[phase6a][gms][hw]`, `[phase6b][gms][hw]`. Any other skip fails.

#### 1. W0 Core Gates (4 filters, 14 test cases)

| File | Filter & Tags | Count | Switch | Image / `qivplayer.exe` | Status | Commit | Evidence |
|---|---|---:|---|---|---|---|---|
| `test_phase7a_hw.cpp` (1) + `test_vulkan_backend.cpp` (10) | `[phase7a][hw]` (`[hw][phase7a]`, `[hw][phase7a][resources][vk]`, `[hw][phase7a][pipeline][vk]`) | 11 | `QIV_REQUIRE_PHASE7A_HW` | AOSP (1) / no | pass | `81c6a8e` | JUnit `cases=11 asserts=19763 fail=0 skip=0` (`128.5s`) |
| `test_phase5_gaming_stack.cpp` | `[phase5][hw]` (`[hw][phase5]`) | 1 | `QIV_REQUIRE_PHASE5_GAMING` | AOSP / no | pass | `81c6a8e` | JUnit `cases=1 asserts=71 fail=0 skip=0` (`127.0s`) |
| `test_phase6h_hw.cpp` | `[phase6h][gpu][hw]` (`[gpu][hw][phase6h]`) | 1 | `QIV_REQUIRE_PHASE6H_HW` | AOSP / no | pass | `81c6a8e` | JUnit `cases=1 asserts=211 fail=0 skip=0` (`517.8s`) |
| `test_phase6g_hw.cpp` | `[phase6g][multiwindow][hw]` (`[hw][multiwindow][phase6g]`) | 1 | `QIV_REQUIRE_PHASE6G_HW` | no / yes | pass | `81c6a8e` | JUnit `cases=1 asserts=21 fail=0 skip=0` (`22.7s`) |

#### 2. Unswitched Host GPU, VMM, Paravirt Device & Linux 6.1 `[hw]` Tests (22 filters, 55 test cases)

| File | Filter & Tags | Count | Switch | Image / `qivplayer.exe` | Status | Commit | Evidence |
|---|---|---:|---|---|---|---|---|
| `test_angle_backend.cpp` | `[angle][hw]` (`[angle][gfx][hw]` 9, `[angle][f9][gfx][hw]` 2) | 11 | none | no / no | pass | `81c6a8e` | JUnit `cases=11 asserts=4997 fail=0 skip=0` (`5.1s`) |
| `test_vulkan_backend.cpp` | `[vulkan][hw]` (`[gfx][hw][vulkan]` 1, `[f9][gfx][hw][vulkan]` 2) | 3 | none | no / no | pass | `81c6a8e` | JUnit `cases=3 asserts=135 fail=0 skip=0` (`1.8s`) |
| `test_swapchain.cpp` | `[d3d11][hw]` (`[d3d11][hw][shell]` 1, `...[swapchain]` 1) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=31 fail=0 skip=0` (`1.1s`) |
| `test_interop_probe.cpp` | `[interop][hw]` (`[gfx][hw][interop]`) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=19 fail=0 skip=0` (`1.1s`) |
| `test_shader_disk_cache.cpp` | `[cache][hw]` (`[cache][gfx][hw]`) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=34 fail=0 skip=0` (`1.6s`) |
| `test_texture_transcoder.cpp` | `[transcode][hw]` (`[gfx][hw][transcode]`, `[astc]`, `[transcoder]`) | 3 | none | no / no | pass | `81c6a8e` | JUnit `cases=3 asserts=37271 fail=0 skip=0` (`1.7s`) |
| `test_whpx_partition.cpp` | `[whpx][hw]` (`[hw][vmm][whpx]`) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=20 fail=0 skip=0` (`0.1s`) |
| `test_whpx_partition.cpp` | `[vm][hw]` (`[hw][vm][vmm]`) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=15 fail=0 skip=0` (`0.3s`) |
| `test_qiv_bus.cpp` | `[qiv_bus][hw]` (`[hw][qiv_bus][vmm]` 3, `[devices][hw][qiv_bus]` 1) | 4 | none | no / no | pass | `81c6a8e` | JUnit `cases=4 asserts=47 fail=0 skip=0` (`0.2s`) |
| `test_slab_allocator.cpp` | `[slab][hw]` (`[hw][slab][vmm]`) | 4 | none | no / no | pass | `81c6a8e` | JUnit `cases=4 asserts=117 fail=0 skip=0` (`4.9s`) |
| `test_qiv_blk.cpp` | `[blk][hw]` (`[blk][devices][hw]`) | 2 | none | no / no | pass | `81c6a8e` | JUnit `cases=2 asserts=1606 fail=0 skip=0` (`0.6s`) |
| `test_qiv_adb.cpp` | `[adb][hw]` (`[adb][devices][hw]` 1, `...[restart]` 1, `...[root]` 1) | 3 | none | no / no | pass | `81c6a8e` | JUnit `cases=3 asserts=82 fail=0 skip=0` (`0.4s`) |
| `test_qiv_asg.cpp` | `[asg][hw]` (`[asg][hw]`) | 3 | none | Linux/initramfs (1) / no | pass | `81c6a8e` | JUnit `cases=3 asserts=5243491 fail=0 skip=0` (`1.2s`) |
| `test_qiv_balloon.cpp` | `[balloon][hw]` (`[balloon][hw]`) | 2 | none | Linux/initramfs (1) / no | pass | `81c6a8e` | JUnit `cases=2 asserts=43 fail=0 skip=0` (`2.9s`) |
| `test_qiv_touch.cpp` | `[touch][hw]` (`[hw][input][touch]`) | 2 | none | Linux/initramfs (1) / no | pass | `81c6a8e` | JUnit `cases=2 asserts=49 fail=0 skip=0` (`2.3s`) |
| `test_qiv_audio_and_net.cpp` | `[audio][hw]` (`[audio][hw]` 1, `[audio][hw][net]` 1) | 2 | none | Linux/initramfs (1) / no | pass | `81c6a8e` | JUnit `cases=2 asserts=22 fail=0 skip=0` (`4.3s`) |
| `test_qiv_audio_and_net.cpp` | `[net][hw]~[audio]` (`[hw][net]` 1, `[hw][net][tcp]` 1) | 2 | none | Linux/initramfs (1) / no | pass | `81c6a8e` | JUnit `cases=2 asserts=343 fail=0 skip=0` (`4.8s`) |
| `test_qiv_audio_and_net.cpp` | `[wifi][hw]` (`[hw][wifi]`) | 1 | none | Linux/initramfs / no | pass | `81c6a8e` | JUnit `cases=1 asserts=12 fail=0 skip=0` (`4.2s`) |
| `test_aosp_kernel_readiness.cpp` | `[kernel][hw]` (`[hw][kernel]`) | 1 | none | Linux/initramfs / no | pass | `81c6a8e` | JUnit `cases=1 asserts=12 fail=0 skip=0` (`2.8s`) |
| `test_phase1_boot.cpp` | `[phase1][hw]` (`[boot][hw][phase1][vmm]`) | 1 | none | Linux/initramfs / no | pass | `81c6a8e` | JUnit `cases=1 asserts=12 fail=0 skip=0` (`5.8s`) |
| `test_phase2_io_and_adb.cpp` | `[phase2][hw]` (`[devices][hw][phase2][vmm]`) | 1 | none | Linux/initramfs / no | pass | `81c6a8e` | JUnit `cases=1 asserts=278 fail=0 skip=0` (`21.9s`) |
| `test_phase3_angle_triangle.cpp` | `[phase3][hw]` (`[hw][phase3]`) | 1 | none | Linux/initramfs / no | **FAIL** | `81c6a8e` | `test_phase3_angle_triangle.cpp:270` `REQUIRE(diff_pixels > 5000u)` -> `3514 > 5000` (`fps=2035.24`, `tri_early=62853`, `tri_late=62851`, `gl_err=0x0`); stopped immediately per owner rule, logged in `FOLLOW-UPS.md` #16 |

#### 3. Remaining Switched AOSP & Soak `[hw]` Gates (19 filters, 21 test cases)

Filters 27–43 were **not run on `81c6a8e`** because the hardware run stopped immediately upon the filter-26 `[phase3][hw]` failure per owner instruction (all 17 filters previously passed on `7ce5fe1` with `0` failures and `0` skips).

| File | Filter & Tags | Count | Switch | Image / `qivplayer.exe` | Status (`81c6a8e`) | Prior Commit | Evidence |
|---|---|---:|---|---|---|---|---|
| `test_phase4_aosp_boot.cpp` | `[phase4][hw]` (`[aosp][hw][phase4]`) | 1 | `QIV_REQUIRE_PHASE4_AOSP` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=52 skip=0`, `81.4s`) |
| `test_phase6a_consumer_android.cpp` | `[phase6a][hw]~[gms]` (`[hw][phase6a]`) | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=59 skip=0`, `74.3s`) |
| `test_phase6a_consumer_android.cpp` | `[phase6a][gms][hw]` (`[gms][hw][phase6a]`) | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | optional GMS / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=23 skip=0`, `59.2s`; allow-listed skip) |
| `test_phase6b_reliability.cpp` | `[phase6b][hw]~[gms]` (`[hw][phase6b]`) | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=70 skip=0`, `89.5s`) |
| `test_phase6b_reliability.cpp` | `[phase6b][gms][hw]` (`[gms][hw][phase6b]`) | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | optional GMS / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=39 skip=0`, `80.4s`; allow-listed skip) |
| `test_phase6b_reliability.cpp` | `[phase6d][multires][hw]` (`[hw][multires][phase6d]`) | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=6 asserts=135 skip=0`, `269.1s`) |
| `test_phase6e_consumer_polish.cpp` | `[phase6e][media][hw]` (`[hw][media][phase6e]`) | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=26 skip=0`, `67.5s`) |
| `test_phase6e_consumer_polish.cpp` | `[phase6e][storage][hw]` (`[hw][phase6e][storage]`) | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=31 skip=0`, `72.5s`) |
| `test_phase6e_consumer_polish.cpp` | `[phase6e][reboot][hw]` (`[hw][phase6e][reboot]`) | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=31 skip=0`, `73.5s`) |
| `test_phase6e_consumer_polish.cpp` | `[phase6e][identity][hw]` (`[hw][identity][phase6e]`) | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=24 skip=0`, `53.5s`) |
| `test_phase6f_hw.cpp` | `[phase6f][gpu_text][hw]` (`[gpu_text][hw][phase6f]`) | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=100 skip=0`, `246.6s`) |
| `test_phase6f_hw.cpp` | `[phase6f][identity][hw]` (`[hw][identity][phase6f]`) | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=26 skip=0`, `54.2s`) |
| `test_phase6f_hw.cpp` | `[phase6f][storage][hw]` (`[hw][phase6f][storage]`) | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=32 skip=0`, `76.0s`) |
| `test_phase6f_hw.cpp` | `[phase6f][media][hw]` (`[hw][media][phase6f]`) | 1 | `QIV_REQUIRE_PHASE6F_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=29 skip=0`, `60.6s`) |
| `test_phase6g_hw.cpp` | `[phase6g][tabs][hw]` (`[hw][phase6g][tabs]`) | 1 | `QIV_REQUIRE_PHASE6G_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=22 skip=0`, `76.0s`) |
| `test_phase6h_hw.cpp` | `[phase6h][compat][hw]` (`[compat][hw][phase6h]`) | 1 | `QIV_REQUIRE_PHASE6H_HW` | AOSP / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=1 asserts=55 skip=0`, `119.2s`) |
| `test_phase6h_hw.cpp` (1) + `test_phase6h_camera.cpp` (1) | `[phase6h][camera][hw]` (`[camera][hw][phase6h]`) | 2 | `QIV_REQUIRE_PHASE6H_HW` | AOSP (1) / no | not run (stopped at `[phase3][hw]`) | `7ce5fe1` | `7ce5fe1`: pass (`cases=2 asserts=52 skip=0`, `68.5s`, unit + live Camera2) |
| `test_phase6d_soak.cpp` | `[hw][laptop][soak]` (`[hw][laptop][soak]`) | 1 | `QIV_RUN_SOAK_GATE` | AOSP / no | not run (deferred to S6.4) | `81c6a8e` | deferred to S6.4 per D16 |
| `test_phase6d_soak.cpp` | `[hw][desktop][soak]` (`[desktop][hw][soak]`) | 1 | `QIV_RUN_SOAK_GATE` | AOSP / no | not run (deferred to S6.4) | `81c6a8e` | deferred to S6.4 per D16 |

## Stories

Proof: CI is hosted CI, LVP is lavapipe under validation, HW is a hardware gate, OWN needs the owner.

| ID | Story | Issue | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| S0.1 | Preflight and baseline |  |  | CI, HW | done | `81c6a8e` | Full `/W4 /WX` build (`0` warnings), `~[hw]` JUnit `113` cases / `19131` assertions / `skip=0` on both `clang-cl-relwithdebinfo` and `clang-cl-debug`, `clang-tidy` 56 files `0` warnings, WSL2 `ci_linux_check.sh` 7/7 pass, pre-W1 image backup saved, D16 completeness verified (`90 == 90`); on `81c6a8e`, **4/4 W0 core gates + 21/22 unswitched `[hw]` filters (68 cases, 5,308,656 assertions, 0 skips) PASS**, stopped on pre-existing `[phase3][hw]` failure (`FOLLOW-UPS.md` #16), filters 27–43 not run on `81c6a8e` (passed on `7ce5fe1`), soak deferred to S6.4; hosted CI for PR `#26` head is in PR `#26` description |
| S0.2 | Roadmap rows and tracker |  | S0.1 | review | done | `d4d2259` | Added Phase 7A.5 rows & 7B ABI dependency in `README.md` + `docs/BETA_STATUS_AND_BACKLOG.md`, corrected present wording (`zero CPU readback with one GPU-to-GPU copy per frame`), `tools/check_hygiene.py` pass |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI | doing | `026d261` | Removed `paths-ignore` from `ci.yml` `pull_request` and `paths` from `codeql.yml` `pull_request`; YAML lint + hygiene pass; hosted `CI Gate`, `CodeQL (C/C++ Windows x64)` and `CodeQL` passed on `b837ce0` (`runs/49055573210`); doc-only PR confirmation pending first docs-only PR after PR `#26` merges |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW | done | `4e5edc2` / `81c6a8e` | RED test failed as expected (`test_fluent_shell.cpp(867): 2 == 1`). GREEN: `[shell],[telemetry]` 16/16 (657 assertions), `~[hw]` 113/113 (`skip=0` relwithdebinfo & debug), `[phase7a][hw]` PASS on `81c6a8e` (`11` cases / `19763` assertions, `skip=0`, `128.5s`), isolated `--instances-dir` CLI boot checks PASS on `7ce5fe1` (default: `sku=angle`, ANGLE active, `vk_devices=0`, empty `pm list features` Vulkan; `--gfx-backend vulkan`: `sku=vk`, `vk_devices=1` `QivPlayer Virtual Vulkan 1.3 GPU`, Vulkan features present; `qivplayer.exe` binary SHA-256 unchanged between `7ce5fe1` and `81c6a8e`: `04df5c7c...`) |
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
| W0 | `feat/phase-7a5-w0-setup` | `#26` (draft) | `81c6a8e` (+ docs commit) | `81c6a8e`: **4/4 W0 core gates PASS**, 21/22 unswitched `[hw]` filters PASS (`68` cases, `0` skips); **stopped on `[phase3][hw]` FAIL** (`FOLLOW-UPS.md` #16); 17 remaining AOSP filters not run on `81c6a8e` (passed on `7ce5fe1`). Local `~[hw]` relwithdebinfo & debug, `clang-tidy`, WSL2 `ci_linux_check.sh` PASS. Hosted CI for final head recorded in PR `#26` description after completion | no |
| W1 | `feat/phase-7a5-w1-ownership` | | | | |
| W2 | `feat/phase-7a5-w2-vulkan` | | | | |
| W3 | `feat/phase-7a5-w3-guest-image` | | | | |
| W4 | `feat/phase-7a5-w4-host-platform` | | | | |
| W5 | `feat/phase-7a5-w5-supply-chain` | | | | |
| W6 | `feat/phase-7a5-w6-proof` | | | | |

## Blockers and requests to the owner

| Date | Story | What is needed | Exact command or decision | Resolved |
|---|---|---|---|---|
| 2026-12-13 | S0.1 / S0.4 / W0 gate | Confirm staged image provenance (`c46a129`/`cb568c0`) and close owner-started `qivplayer.exe` (PID `37232`) to run W0 hardware gates | Owner confirmed image provenance & closed instance; hardware run passed 21/21 switched non-soak gates + S0.4 isolated CLI boot checks on `7ce5fe1` | yes |
| 2026-12-13 | W0 gate (`81c6a8e`) | Decide whether to merge PR `#26` with pre-existing `[phase3][hw]` rotation-aliasing failure logged in `FOLLOW-UPS.md` #16 (all 4 W0 core gates passed on `81c6a8e`), or ask the agent to fix `test_phase3_angle_triangle.cpp` and run filters 26–43 | Owner decision on `[phase3][hw]` and merge of PR `#26` on GitHub | no |
| 2026-12-13 | W0 merge / S0.3 | After merging PR `#26`, run first doc-only PR to close S0.3 before starting W1 | Merge PR `#26` on GitHub | no |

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
- 2026-12-13: W0 stories S0.1–S0.4 implemented on `feat/phase-7a5-w0-setup`; all 11 hosted PR `#26` checks passed on `b837ce0` (`runs/49055573210`, incl. `Windows x64 ASan & Clang-Tidy`, `CI Gate`, `CodeQL (C/C++ Windows x64)`, and `CodeQL`); hardware gates initially recorded as not run (owner `qivplayer.exe` active).
- 2026-12-13: Applied PR `#26` review fixes (`7ce5fe1`: `[hw]` tag on 6G multi-window test, hosted Windows `~[hw]` JUnit zero-skip check, D16 initial inventory); owner closed instance and confirmed image provenance; hardware run on `7ce5fe1` passed 4/4 W0 core gates + 17/17 switched non-soak baseline gates + S0.4 isolated CLI boot checks; pre-W1 image backup saved to `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0`.
- 2026-12-13: Correction for `604ccae` — `PROGRESS.md` at `604ccae` prematurely claimed hosted CI green without naming a commit. In fact `CI Gate` and `Windows x64 (clang-cl-debug)` **failed** on `604ccae` (`runs/49062747916` / `job/150917966996`): `host/tests/test_gfx_codecs.cpp:108,119` ran `REQUIRE` on `server_thread`, triggering Catch2 v3.7.1's unlocked `m_redirectActive` assertion and a Debug CRT modal dialog (35m timeout). `Windows x64 ASan & Clang-Tidy`, `clang-cl-relwithdebinfo`, `clang-cl-release`, Linux ASan/UBSan, Hygiene, and both CodeQL jobs passed on `604ccae`.
- 2026-12-13: Landed `81c6a8e` (Catch2 off-thread assertion guard listener + no-dialog Windows/Debug CRT setup + `test_gfx_codecs.cpp` main-thread assertion fix with test-only ring unblocking + 3-minute step timeouts on both Windows Catch2 CI test steps). Verified RED guard (`test_gfx_codecs.cpp:108`, exit `2`, `640 ms`), Debug CRT fast exit (`assert(false)`, exit `3`, `152 ms`, reverted), failure-path unblock (`dec_bytes == v.packet_len + 1u`, exit `42`, `480 ms`, reverted), GREEN `~[hw]` with zero-skip JUnit on both `clang-cl-relwithdebinfo` and `clang-cl-debug`, `clang-tidy` (`56` files, `0` warnings), and WSL2 `ci_linux_check.sh` (`7/7` pass). Expanded D16 to all `90` `[hw]` tests (`90 == 90` completeness check). Single hardware run on `81c6a8e` passed 4/4 W0 core gates and 21/22 unswitched `[hw]` filters (`68` test cases, `5,308,656` assertions, `0` skips, `0` thread-guard trips), then stopped on filter 26 `[phase3][hw]` failure (`test_phase3_angle_triangle.cpp:270`, `diff_pixels=3514 <= 5000` at `2035.24 FPS`; logged in `FOLLOW-UPS.md` #16); filters 27–43 not run on `81c6a8e` (passed on `7ce5fe1`).
