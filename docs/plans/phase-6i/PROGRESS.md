<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I progress

This is the only tracker for Phase 6I. Update it in the same commit as the story it describes.

- Status values: `todo`, `doing`, `done`, `blocked` (say on what), `owner` (what is left needs the
  owner).
- `done` needs a commit and evidence. Evidence is a CI run link, or an excerpt of at most 20 lines,
  for that commit.
- A check that did not run is written as "not run" with the reason. It is never left blank and
  never written as a pass.
- A hosted CI result names the exact commit and is written only after the run has finished.
- If product or test code under a `done` story changes, its evidence is stale. Set the story back to
  `doing`. A later commit that touches only `docs/`, `README.md` and `.agents/` does not make
  hardware evidence stale: prove it with `git diff --stat <gate commit>..HEAD`.
- Never put a token, a key or a credential in this file.

## Checkpoint

A new session reads this first.

| Item | Value |
|---|---|
| Current story | 6I.5 -> 6I.6 (Documents and decision notes) |
| Branch and head commit | `feat/phase-6i-gpu-catalog-v2` (6I.1 `9f66621`, 6I.2 `7668165`, 6I.3 `3edd776`, 6I.4 `1976f3a`, 6I.5 committing now) |
| Open pull request | Draft PR #28 (`Phase 6I: GPU tiers v2 and device catalog`) |
| Waiting on the owner for | Nothing (next owner stop is Gate G2 after 6I.6 with hosted CI green) |
| Next step | Push 6I.5, execute Story 6I.6 (docs only), wait for full hosted CI on head, then send Gate G2 request |

## Baseline (6I.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started (after pull request #27) | `550fb43f87e560d3c3a09259632c4f689fb3bfdd` (PR #27 `MERGED` at `2026-12-13T16:17:04Z`) | `550fb43` |
| `git status --porcelain` empty | Yes (clean worktree before branching) | `550fb43` |
| Earlier uncommitted work found (Play changes or other) and where it went | None (`git stash list` empty; `git log --branches --not --remotes --oneline` empty; no unpushed Play/GMS changes on any local branch) | `550fb43` |
| Blob hashes of the eleven anchored files equal the plan's | Yes, 11 of 11 exact matches (`BLOB_MISMATCH_COUNT=0`); **no blocking mismatch** (`15609u`/`15610u` unused; `15598u` first free port in `15595..15599`) | `550fb43` |
| Reference inventory saved (6 `git grep` commands in `STORIES.md`, counts) | Saved to scratch: tier/enum=16, retired IDs=45, preset API=152, test props=38, `QivPlayer (Default)`=23, `Default (Native QivPlayer)`=16 | `ba71efb` |
| Host build with warnings as errors | PASS (`.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors`, 0 warnings) | `ba71efb` |
| `~[hw]` tests: cases, assertions, skipped | PASS: 113 test cases, 19,131 assertions, 0 failed, 0 errors, 0 skipped (JUnit verified) | `ba71efb` |
| clang-tidy | PASS (`.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo`, 56 files, 0 warnings) | `ba71efb` |
| `tools/ci_linux_check.sh` | PASS (all 7/7 checks in WSL2 Ubuntu: hygiene/SPDX, ShellCheck, ABI+SPSC ASan/UBSan, `qiv_adbd` ASan/UBSan, guest GL libs, VkWire libFuzzer 20k runs, Lavapipe validation 0 errors/0 leaks) | `ba71efb` |
| `[hw]` test count from `--list-tests` (expected 90) | 90 matching test cases | `ba71efb` |
| Backup `..\qiv-deps\stage\pre-w1-cb568c0`: four hashes equal the recorded ones | Yes, 4 of 4 exact matches (`system.erofs.img` `7e8da7bb...a521`, `vendor.erofs.img` `0a5e3c8b...11ae`, `android-ramdisk.cpio.gz` `fdae1690...aa53`, `bzImage` `bfa500b6...33c2`) | `ba71efb` |
| Live stage `..\qiv-deps\stage\aosp16`: hashes of all files | Matches backup for all 3 image files: `system.erofs.img` `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521`, `vendor.erofs.img` `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae`, `android-ramdisk.cpio.gz` `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`, `userdata.ext4.img` `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`, `gms_overlay.ext4.img` `88d38d3f0a77497e1d70557bec4b33f488b01033e9bcbc422551148580e583f3`, `gms_packer_initramfs.cpio.gz` `910ad873284567e719ea5f32328951daaa075c883a293d68fb39b00bc8b95d24`, `manifest-pinned.xml` `b9bddab071ea9f2845e88899b1ac795fa5ae8b470942e987da719c32339c3025`, `qiv_arm64_game_apk.apk` `13c2be41b358ff3c96916731a827110df66a60a91a7f11ea1fcffe827f60bf6f`, `qiv_test_apk.apk` `1e587bb5bc51f710b4806d6945053bb6b1b1317e50877bd1de7e8c61fa923edd`, `qiv_vk_test_apk.apk` `79dc7eae874a1f8cc36f6ef6eb48cbd99dce91938b32c7a46368a7113b2a7db2`, `qiv_vk3d_arm64.apk` `624e962a554b17443caef2d3d2ea1cc6f709b47141dc3005b9a4735f6099649b`, `qiv_vk3d_x86_64.apk` `2d3ea74197b98cdca9e3c574417796089b545c639b024693ad1d8a511319590c` | `ba71efb` |
| `build\guest\bzImage` hash | `bfa500b686ce3e5b70e25eca7814e0c33f67bc1a91963dd3aff6c9166dc033c2` (equals backup) | `ba71efb` |

## Stories

Proof: CI is hosted CI, HW is the hardware gate, OWN needs the owner.

| ID | Story | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|
| 6I.1 | Preflight and baseline | G1 | CI | done | `9f66621` (baseline `ba71efb`) | 11/11 anchored blobs matched; live stage & `bzImage` equal backup; `clang-cl` `/W4 /WX` PASS; `~[hw]` 113 cases / 19,131 assertions / 0 skipped; `[hw]`=90; clang-tidy 56 files 0 warnings; WSL2 `ci_linux_check.sh` 7/7 PASS; `9f66621` hosted `CI Gate` pass (run `49135785494`, doc-only) |
| 6I.2 | Catalog v2, migration and identity rules | 6I.1 | CI | doing | `7668165` | RED (6/6 failed on assertions): `catalog` L24 `5 == 3`, `migration` L119 `"default" == "adreno_710"`, `identity` L151 `default_device_identity() == s23`, `instance` L276 `"qivplayer" == "samsung_s23_ultra"`, `draft` L469 `"qivplayer" == "samsung_s23_ultra"`, `ui_text` L508 `gone=Default (Native QivPlayer)`. GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[phase6i]` 6/6 cases / 498 assertions; touched 18/18 / 903; `~[hw]` 119/119 / 19,541 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `ci_linux_check.sh` 7/7 PASS. Hosted CI (`49137571682`): Hygiene & Linux ABI+ASan passed; Windows jobs superseded by 6I.3 push (full hosted CI verified at 6I.5/6I.6 head) |
| 6I.3 | Custom GPU | 6I.2 | CI | doing | `3edd776` | RED (`[phase6i][custom_gpu]` 0/1 passed, 10/41 failed): L534 `!(apply_custom_gpu_to_draft(draft, "Qualcomm", ""))` for `!true`, L543 `draft.gpu_preset_id == "custom"` for `"adreno_740" == "custom"`, L590/591 popup/menu strings missing. GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[phase6i]` 7/7 / 539 assertions; touched 18/18 / 903; `~[hw]` 120/120 / 19,582 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; hygiene PASS. Hosted CI (`49138436348`): Hygiene, Linux ABI+ASan, `clang-cl-debug`, `clang-cl-release` passed; remaining jobs superseded by 6I.4 push (full hosted CI verified at 6I.5/6I.6 head) |
| 6I.4 | Guest table rows for Adreno 710 and 530 | 6I.3 | CI | doing | `1976f3a` | RED (`[phase6i][guest_table]`): L224 `meta.has_value()` failed for `renderer=Adreno (TM) 530`. GREEN: `/W4 /WX` (`qiv_host_tests`) PASS; `[phase6i]` 8/8 / 644 assertions; touched 18/18 / 919; `~[hw]` 121/121 / 19,703 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `ci_linux_check.sh` 7/7 PASS + `selfcheck.cpp.fragment` `433 checks, 0 failed`; guest source changed, the staged image is stale until 6I.7. Hosted CI: superseded by 6I.5 push (full hosted CI verified at 6I.5/6I.6 head) |
| 6I.5 | Hardware matrices and changed expectations | 6I.4 | CI | doing | *(this commit; hosted CI pending)* | Tests only (0 HW tests run in 6I.5). `/W4 /WX` (`qiv_host_tests`) PASS; `~[hw]` 121/121 / 19,703 / 0 skipped; `[hw]`=90; ports `15598u`, `15609u`, `15610u` each appear once; `clang-cl-asan` compile PASS; hygiene PASS; clang-tidy 56 files 0 warnings. Hosted CI: pending |
| 6I.6 | Documents and decision notes | 6I.5 | review | todo | | |
| G2 | Owner: evidence check, then go for image and hardware | 6I.6, hosted CI green | OWN | owner | | |
| 6I.7 | Candidate image | G2 | HW | todo | | |
| 6I.8 | Hardware gate and UI acceptance | 6I.7 | HW, OWN | todo | | |
| 6I.9 | Close-out | 6I.8 | review | todo | | |
| G3 | Owner: review and merge | 6I.9 | OWN | owner | | |
| Post-merge | Owner: promote the candidate image, take the new backup | G3 | OWN | owner | | |

## Changed expectations

One row for every existing assertion whose expected value changed in this phase. Rule A, B or C is
defined in the plan under "Changed expectations".

| File and line | Test | Old expectation | New expectation | Rule | Commit |
|---|---|---|---|---|---|
| `host/tests/test_phase6f_unit.cpp:50-87` | Phase 6I Catalog (`[phase6g][catalog][phase6f]`) | 5 GPUs (`default` first, `GpuPresetTier::Default`/`Ultra`, `is_primary_tier`), 4 tiers (`adreno_540`/`640`/`740`/`840`), 10 removed GPU IDs | 3 GPUs (`adreno_710` Low, `adreno_740` Medium, `adreno_840` High), no `default` entry, 13 removed GPU IDs | A | `7668165` |
| `host/tests/test_phase6f_unit.cpp:90-115` | Phase 6I Catalog (`[phase6g][catalog][phase6f]`) | Legacy GPU migration (`adreno_650`/`618`->`adreno_640`, `adreno_530`->`adreno_540`, non-Adreno/`custom`->`default`) and model migration (`pixel_9_pro_xl`/`8a`->`pixel_4`, `huawei_mate_x5`/unknown->`qivplayer`) | D21 migration map (`adreno_540`/`530`->`adreno_710`, `adreno_640`/`650`/`618`/`default`/non-Adreno->`adreno_740`, `custom`->`custom`; retired/unknown devices->`samsung_s23_ultra`) | A | `7668165` |
| `host/tests/test_phase6f_unit.cpp:120,162-171` | Phase 6I Catalog (`[phase6g][catalog][phase6f]`) | 14 device presets and 12-row phone table (with S8/Pixel 2/OP5T/S10/Pixel 4/OP7T) | 8 device presets and 8-row phone table (`samsung_s26_ultra`, `oneplus_15`, `xiaomi_17`, `samsung_s23_ultra`, `oneplus_11`, `xiaomi_13`, `samsung_tab_s9_ultra`, `samsung_a36_5g`) | A | `7668165` |
| `host/tests/test_phase6f_unit.cpp:188-198` | Phase 6I Catalog (`[phase6g][catalog][phase6f]`) | Draft GPU preset `adreno_640` / `Adreno (TM) 640` | Draft GPU preset `adreno_710` / `Adreno (TM) 710` | A | `7668165` |
| `host/tests/test_instance_manager.cpp:503-517` | Verified device/GPU preset catalog (`[instance][presets]`) | `models.size() >= 14u`, `models[0]` is `qivplayer`/`QivPlayer`, 13-row OEM table | `models.size() == 8u`, `models[0]` is `samsung_s26_ultra`/`SM-S948B`, 8-row OEM table | A | `7668165` |
| `host/tests/test_instance_manager.cpp:570-571` | Verified device/GPU preset catalog (`[instance][presets]`) | Fresh `create_instance` has `model_preset_id == "qivplayer"`, `gpu_preset_id == "default"` | Fresh `create_instance` has `model_preset_id == "samsung_s23_ultra"`, `gpu_preset_id == "adreno_740"` | A | `7668165` |
| `host/tests/test_instance_manager.cpp:650-651` | Verified device/GPU preset catalog (`[instance][presets]`) | Legacy 6D JSON without identity keys loads `qivplayer` / `default` | Legacy 6D JSON without identity keys normalizes on load to `samsung_s23_ultra` / `adreno_740` | A | `7668165` |
| `host/tests/test_fluent_shell.cpp:659-675` | Phase 6E Fluent display/performance presets (`[shell][fluent][settings]`) | Draft GPU `adreno_640` / `Adreno (TM) 640` untouched on device preset apply | Draft GPU `adreno_710` / `Adreno (TM) 710` untouched on device preset apply | A | `7668165` |
| `host/tests/test_phase6f_unit.cpp:547-566` | Phase 6H GPU (`[phase6h][gpu]`) | 4-tier renderer table (`540`/`640`/`740`/`840`) | 6-row Adreno metadata table adding `Adreno (TM) 530` and `Adreno (TM) 710` | A | `1976f3a` |
| `host/tests/test_phase6h_hw.cpp:626-791` | Phase 6H GPU Matrix Gate (`[phase6h][gpu][hw]`) | 5 catalog rows (`default` + `adreno_540`/`640`/`740`/`840`) | 7 rows per plan: `baseline` (`apply_baseline_identity`), Custom `adreno_530` Pixel XL recipe (`15610u` + `ro.product.*`), Custom `adreno_540`/`640`, catalog `adreno_710` (`15609u`)/`740`/`840` | A | 6I.5 |
| `host/tests/test_phase6f_hw.cpp:511-594` | Phase 6F GPU & Skia Text Gate (`[phase6f][gpu_text][hw]`) | 4 catalog rows (`adreno_540`/`640`/`740`/`840`) | 5 rows per plan: Custom `adreno_540`/`640`, catalog `adreno_710` (`15598u`)/`740`/`840` | A | 6I.5 |
| `host/tests/test_phase6a_consumer_android.cpp:239-240,377` | Phase 6A Consumer Gate (`[phase6a][consumer][hw]`) | `create_instance` booted neutral and asserted `ro.product.model == "QivPlayer"` | Assertion kept unchanged; added `apply_baseline_identity(boot_cfg)` after `create_instance` to test the base image's own model string | B | 6I.5 |

## Image record (6I.7)

| File | Live stage before | Candidate after build | Live stage after gate |
|---|---|---|---|
| `system.erofs.img` | `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521` | | |
| `vendor.erofs.img` | `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae` | | |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | | |
| `userdata.ext4.img` | `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35` | | |

Build command, wall time, incremental or clean:

## Hardware gate (6I.8)

Commit under test:

| Filter | Result | Cases | Assertions | Skipped | Seconds |
|---|---|---|---|---|---|

## Blockers
