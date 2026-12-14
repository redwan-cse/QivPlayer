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
| Current story | Phase 6I complete (PR `#28` merged as `f24d2d8`, candidate promoted to live stage, `pre-w1-6i-f24d2d8` backup saved) |
| Branch and head commit | `docs/phase-6i-post-merge` (from `main` `f24d2d8`) |
| Open pull request | Doc-only post-merge completion PR updating `README.md` Phase 6I row (PR `#28` merged as `f24d2d8`) |
| Waiting on the owner for | Merge the post-merge README doc PR; Phase 7A.5 W1 (`feat/phase-7a5-w1-ownership`) starting from `f24d2d8` |
| Next step | Phase 7A.5 W1 (`docs/plans/phase-7a5/W1-ownership.md`) |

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
| 6I.2 | Catalog v2, migration and identity rules | 6I.1 | CI | done | `7668165` | RED (6/6 failed on assertions): `catalog` L24 `5 == 3`, `migration` L119 `"default" == "adreno_710"`, `identity` L151 `default_device_identity() == s23`, `instance` L276 `"qivplayer" == "samsung_s23_ultra"`, `draft` L469 `"qivplayer" == "samsung_s23_ultra"`, `ui_text` L508 `gone=Default (Native QivPlayer)`. GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[phase6i]` 6/6 / 498; touched 18/18 / 903; `~[hw]` 119/119 / 19,541 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `ci_linux_check.sh` 7/7 PASS. Hosted CI verified on `8d431f7` (`runs/49140030953` incl. `Windows x64 ASan & Clang-Tidy` `job/151162684983`, `CodeQL` `runs/49140030980`) |
| 6I.3 | Custom GPU | 6I.2 | CI | done | `3edd776` | RED (`[phase6i][custom_gpu]` 0/1 passed, 10/41 failed): L534 `!(apply_custom_gpu_to_draft(draft, "Qualcomm", ""))` for `!true`, L543 `draft.gpu_preset_id == "custom"` for `"adreno_740" == "custom"`, L590/591 popup/menu strings missing. GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[phase6i]` 7/7 / 539; touched 18/18 / 903; `~[hw]` 120/120 / 19,582 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; hygiene PASS. Hosted CI verified on `8d431f7` (`runs/49140030953` incl. `Windows x64 ASan & Clang-Tidy` `job/151162684983`, `CodeQL` `runs/49140030980`) |
| 6I.4 | Guest table rows for Adreno 710 and 530 | 6I.3 | CI | done | `1976f3a` | RED (`[phase6i][guest_table]`): L224 `meta.has_value()` failed for `renderer=Adreno (TM) 530`. GREEN: `/W4 /WX` (`qiv_host_tests`) PASS; `[phase6i]` 8/8 / 644; touched 18/18 / 919; `~[hw]` 121/121 / 19,703 / 0 skipped; `[hw]`=90; stale-tier grep empty; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `ci_linux_check.sh` 7/7 PASS + `selfcheck.cpp.fragment` `433 checks, 0 failed`; guest source changed, the staged image is stale until 6I.7. Hosted CI verified on `8d431f7` (`runs/49140030953` incl. `Windows x64 ASan & Clang-Tidy` `job/151162684983`, `CodeQL` `runs/49140030980`) |
| 6I.5 | Hardware matrices and changed expectations | 6I.4 | CI | done | `8d431f7` | Tests only (0 HW tests run in 6I.5). `/W4 /WX` (`qiv_host_tests`) PASS; `~[hw]` 121/121 / 19,703 / 0 skipped; `[hw]`=90; ports `15598u`, `15609u`, `15610u` each appear once; `clang-cl-asan` compile PASS; hygiene PASS; clang-tidy 56 files 0 warnings. Hosted CI on `8d431f7`: 10/10 triggered checks `success` (`runs/49140030953`, incl. `CI Gate` `job/151167341162`, `Windows x64 ASan & Clang-Tidy` `job/151162684983`, `Windows x64 (clang-cl-debug/release/relwithdebinfo)`, `Linux C11/C++23 ABI & ASan/UBSan`; `CodeQL (C/C++ Windows x64)` `runs/49140030980`; `CodeQL` `runs/151169217685`; `Linux 6.1 Guest Kernel` skipped by `ci.yml` path filter — no kernel/initramfs changes) |
| 6I.6 | Documents and decision notes | 6I.5 | review | done | `5ad3a38` | Docs only (`README.md`, `docs/GPU_TIERS_AND_DEVICES.md`, `docs/BETA_STATUS_AND_BACKLOG.md`, 7A.5 `DECISIONS.md`/`W2-vulkan-decoder.md`/`W3-guest-image.md`/`PROGRESS.md`, `docs/plans/phase-6i/PROGRESS.md`). `tools/check_hygiene.py` PASS; `Default (Native QivPlayer)` grep: 0 matches in `README.md` & `docs/BETA_STATUS_AND_BACKLOG.md` (1 intentional migration-table row at `docs/GPU_TIERS_AND_DEVICES.md:80` copied verbatim from fragment). Hosted CI on `5ad3a38`: 10/10 triggered checks `success` (`runs/49142507871`, incl. `Windows x64 ASan & Clang-Tidy` `job/151170490246`, `CodeQL (C/C++ Windows x64)` `runs/49142507865`, `CodeQL` `runs/151176788503`; `Linux 6.1 Guest Kernel` skipped by path filter, accepted by owner at G2) |
| G2 | Owner: evidence check, then go for image and hardware | 6I.6, hosted CI green | OWN | done | `5ad3a38` | 2026-12-14, owner: `"Go 6I image and hardware on 5ad3a38. My QivPlayer is closed."` (with 5 owner additions; `Linux 6.1 Guest Kernel` skipped by path filter accepted at G2) |
| 6I.7 | Candidate image | G2 | HW | done | `5ad3a38` | Step 0 read-only WSL2 ext4 + Docker check PASS (`/mnt/wsl/aosp` `/dev/sdg`, `/mnt/wsl/aosp-out` `/dev/sdh`, `src/build/make`, `qivplayer-aosp16:ubuntu24.04`). `build_aosp16.sh -j 12 --stage-dir '/mnt/j/DevDrive/qiv-deps/stage/aosp16-6i'` PASS in `00:06:29.55` (incremental 265/265 Ninja actions, build log verified `out=/mnt/wsl/aosp-out`). `vendor.erofs.img` & `system.erofs.img` rebuilt; live stage `..\qiv-deps\stage\aosp16` 12/12 unchanged; frozen in `..\qiv-deps\evidence\phase6i-5ad3a38` |
| 6I.8 | Hardware gate and UI acceptance | 6I.7 | HW, OWN | done | `5ad3a38` | Step 1 RED failed inside `custom_adreno_530` (`test_phase6h_hw.cpp:722`, `ANGLE` in GLES line, exit `42`, `142.95 s`, `baseline` passed). Step 2 on `aosp16-6i`: **42 of 43** PASS (`88` Catch2 cases / `93` JUnit `<testcase>` nodes, `5,316,763` asserts, `0` skips, `3,050.0 s`); `[phase4][hw]` FAIL at `test_phase4_aosp_boot.cpp:449` (`REQUIRE(init_bc)`, 90 s wait, `92.2 s`). UI acceptance ran before Series A/B on owner instruction -> exact reply `"UI accepted"`. Series A as-is `5/5` PASS (`first_boot_sec` med `49.679 s`, `boot_completed_sec` med `11.138 s`, `total_sec` med `77.764 s`). Series B D16 quiet `10/10` PASS (`first_boot_sec` med `47.615 s`, `boot_completed_sec` med `11.170 s` <= `12.5 s`, `total_sec` med `76.972 s` <= `95 s`) -> accepted under D27. Post-series live (12/12), candidate (12/12), and binary hashes byte-identical |
| 6I.9 | Close-out | 6I.8 | review | done | *(this commit)* | Docs-only close-out (`DECISIONS.md` D27, `FOLLOW-UPS.md` items 12–13, `PROGRESS.md` full 6I.7/6I.8 tables, 7A.5 `PROGRESS.md` Checkpoint updated for merged PR `#27` `550fb43`). Hosted CI for close-out head recorded in Draft PR `#28` description after completion. PR `#28` kept draft; `README.md` untouched until post-merge promotion |
| G3 | Owner: review and merge | 6I.9 | OWN | done | `f24d2d8` | PR `#28` (`18e43c5`) merged into `main` as `f24d2d83f7c95066abc4a6ca84fca322be78aff8` (`2026-12-14T03:15:12Z`) |
| Post-merge | Owner: promote the candidate image, take the new backup | G3 | OWN | done | *(this commit)* | `pre-w1-cb568c0` 4/4 verified; promoted `aosp16-6i` -> `aosp16` via `robocopy /XF userdata.ext4.img` (`12/12` match candidate, `userdata.ext4.img` unchanged `9ea9cce1...bd35`); saved `..\qiv-deps\stage\pre-w1-6i-f24d2d8` (`system.erofs.img` `9377431d...2faa`, `vendor.erofs.img` `8b1ce1a4...fd58`, `android-ramdisk.cpio.gz` `fdae1690...aa53`, `bzImage` `bfa500b6...33c2`); `aosp16-6i` kept until W1 HW gate passes; `README.md` Phase 6I row marked completed |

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
| `host/tests/test_phase6h_hw.cpp:626-791` | Phase 6H GPU Matrix Gate (`[phase6h][gpu][hw]`) | 5 catalog rows (`default` + `adreno_540`/`640`/`740`/`840`) | 7 rows per plan: `baseline` (`apply_baseline_identity`), Custom `adreno_530` Pixel XL recipe (`15610u` + `ro.product.*`), Custom `adreno_540`/`640`, catalog `adreno_710` (`15609u`)/`740`/`840` | A | `8d431f7` |
| `host/tests/test_phase6f_hw.cpp:511-594` | Phase 6F GPU & Skia Text Gate (`[phase6f][gpu_text][hw]`) | 4 catalog rows (`adreno_540`/`640`/`740`/`840`) | 5 rows per plan: Custom `adreno_540`/`640`, catalog `adreno_710` (`15598u`)/`740`/`840` | A | `8d431f7` |
| `host/tests/test_phase6a_consumer_android.cpp:239-240,377` | Phase 6A Consumer Gate (`[phase6a][consumer][hw]`) | `create_instance` booted neutral and asserted `ro.product.model == "QivPlayer"` | Assertion kept unchanged; added `apply_baseline_identity(boot_cfg)` after `create_instance` to test the base image's own model string | B | `8d431f7` |

## Image record (6I.7)

| File | Live stage before | Candidate after build | Live stage after gate |
|---|---|---|---|
| `system.erofs.img` | `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521` | `9377431d352a159317a1986c35b76095d46d741da881d74e3e755b74ad522faa` | `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521` |
| `vendor.erofs.img` | `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae` | `8b1ce1a4811cfda99ecf2fd765e7273c2cf9808f65ca271f2bf58e3f72aafd58` | `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `userdata.ext4.img` | `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35` | `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35` | `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35` |

All 12 files in `..\qiv-deps\stage\aosp16` were verified byte-identical before 6I.7, after 6I.7, after 6I.8 Step 2, and again after Series B (`12/12` unchanged). All 12 files in `..\qiv-deps\stage\aosp16-6i` were verified byte-identical between 6I.7, Step 1c, and post-Series B (`12/12` unchanged; in addition to `vendor.erofs.img` and `system.erofs.img`, the candidate rebuilt `qiv_arm64_game_apk.apk` `8b07520a...4cf9`, `qiv_vk3d_arm64.apk` `779259c5...7b83`, and `qiv_vk3d_x86_64.apk` `0c96b122...6f54`; all other 7 files match live stage).

Build command, wall time, incremental or clean:
- Command: `wsl.exe -d Ubuntu -- bash -lc "cd '/mnt/j/DevDrive/QivPlayer' && bash tools/build_aosp16.sh -j 12 --stage-dir '/mnt/j/DevDrive/qiv-deps/stage/aosp16-6i'"`
- Wall time: `00:06:29.55` (`05:51` Soong/Ninja)
- Mode: incremental (`265/265` Ninja actions); build log verified `out=/mnt/wsl/aosp-out` (`/mnt/wsl/aosp` = `/dev/sdg` ext4, `/mnt/wsl/aosp-out` = `/dev/sdh` ext4, Docker image `qivplayer-aosp16:ubuntu24.04`)

## Hardware gate (6I.8)

Commit under test: `5ad3a387d049688ea8b2d9232641ae3007a89e57` (`5ad3a38`)
- `QIV_AOSP_STAGE_DIR` at start of Step 2: `J:\DevDrive\qiv-deps\stage\aosp16-6i`
- `qiv_host_tests.exe` SHA-256: `308965738e595d4d517d179a29609ca957fbd97538715093ad0d52c070388aad` (LastWriteTime `2026-12-13 23:18:34.136 +06:00`; verified byte-identical before Step 2, after Step 2, and after Series B)
- `qivplayer.exe` SHA-256: `f651b1e86c949ba3fc50802c47d79149d94a163d2c47118fe04a302e20452841` (LastWriteTime `2026-12-13 23:02:43.924 +06:00`; verified byte-identical before Step 2, after Step 2, and after Series B)
- Frozen evidence archive: `..\qiv-deps\evidence\phase6i-5ad3a38` (`94` files / `146,335` B from 6I.7 + 6I.8 Step 1–2, plus `series\` with `36` files / `957,930` B from Series A & B)

### Step 1 RED on live image (`QIV_AOSP_STAGE_DIR` unset, `QIV_REQUIRE_PHASE6H_HW=1`)

- Result: `baseline` row passed (`ink=6132 idle_cpu=0.937% hlt_delta=0 readbacks=0 avcs=0`), then failed inside `custom_adreno_530` (exit `42`, `60` passed / `1` failed assertions, `142.95 s`):
  ```text
  J:\DevDrive\QivPlayer\host\tests\test_phase6h_hw.cpp(722): FAILED:
    REQUIRE( gles_line.find("ANGLE") == std::string::npos )
  with message:
    gpu_id=custom_adreno_530 gles_line=GLES: Qualcomm, Adreno (TM) 530, OpenGL ES 3.0 (ANGLE 2.1.1 git hash: 63ca6dbc76b6)
  ```

### Step 2 D16 non-soak gate session on candidate image (`42 of 43 PASS`, `1 FAIL`, `0` skips)

Note: Catch2 runs `88` test cases across the 43 non-soak filters (`93` JUnit `<testcase>` nodes because `[phase6d][multires][hw]` emits 6 `<testcase>` sections). `[phase4][hw]` failed at `host/tests/test_phase4_aosp_boot.cpp:449` (`REQUIRE(init_bc)`, the 90 s wait for the first boot, `92.2 s`) and was accepted by the owner under **D27** after Series B passed `10 of 10` in the D16 quiet state on the same commit, binary, and candidate image.

| Filter | Result | Cases | Assertions | Skipped | Seconds |
|---|---|---:|---:|---:|---:|
| `[phase7a][hw]` | PASS | 11 | 19,763 | 0 | 124.3 |
| `[phase5][hw]` | PASS | 1 | 71 | 0 | 130.8 |
| `[phase6h][gpu][hw]` | PASS | 1 | 322 | 0 | 780.9 |
| `[phase6g][multiwindow][hw]` | PASS | 1 | 21 | 0 | 22.3 |
| `[angle][hw]` | PASS | 11 | 12,116 | 0 | 3.5 |
| `[vulkan][hw]` | PASS | 3 | 135 | 0 | 1.2 |
| `[d3d11][hw]` | PASS | 2 | 31 | 0 | 0.6 |
| `[interop][hw]` | PASS | 2 | 19 | 0 | 0.6 |
| `[cache][hw]` | PASS | 2 | 34 | 0 | 1.0 |
| `[transcode][hw]` | PASS | 3 | 37,271 | 0 | 0.7 |
| `[whpx][hw]` | PASS | 2 | 20 | 0 | 0.1 |
| `[vm][hw]` | PASS | 2 | 15 | 0 | 0.2 |
| `[qiv_bus][hw]` | PASS | 4 | 47 | 0 | 0.2 |
| `[slab][hw]` | PASS | 4 | 119 | 0 | 14.2 |
| `[blk][hw]` | PASS | 2 | 1,606 | 0 | 0.5 |
| `[adb][hw]` | PASS | 3 | 82 | 0 | 0.3 |
| `[asg][hw]` | PASS | 3 | 5,243,491 | 0 | 0.9 |
| `[balloon][hw]` | PASS | 2 | 43 | 0 | 2.3 |
| `[touch][hw]` | PASS | 2 | 49 | 0 | 2.2 |
| `[audio][hw]` | PASS | 2 | 22 | 0 | 4.2 |
| `[net][hw]~[audio]` | PASS | 2 | 343 | 0 | 3.8 |
| `[wifi][hw]` | PASS | 1 | 12 | 0 | 4.4 |
| `[kernel][hw]` | PASS | 1 | 12 | 0 | 2.6 |
| `[phase1][hw]` | PASS | 1 | 12 | 0 | 5.7 |
| `[phase2][hw]` | PASS | 1 | 278 | 0 | 15.7 |
| `[phase3][hw]` | PASS | 1 | 35 | 0 | 1.1 |
| `[phase4][hw]` | FAIL (`test_phase4_aosp_boot.cpp:449` `REQUIRE(init_bc)`, 90 s first-boot wait) | 1 | 9 | 0 | 92.2 |
| `[phase6a][hw]~[gms]` | PASS | 1 | 59 | 0 | 115.2 |
| `[phase6a][gms][hw]` | PASS | 1 | 23 | 0 | 92.2 |
| `[phase6b][hw]~[gms]` | PASS | 1 | 70 | 0 | 129.6 |
| `[phase6b][gms][hw]` | PASS | 1 | 39 | 0 | 80.2 |
| `[phase6d][multires][hw]` | PASS | 1 (6 JUnit sections) | 135 | 0 | 342.6 |
| `[phase6e][media][hw]` | PASS | 1 | 26 | 0 | 89.6 |
| `[phase6e][storage][hw]` | PASS | 1 | 31 | 0 | 68.6 |
| `[phase6e][reboot][hw]` | PASS | 1 | 31 | 0 | 70.3 |
| `[phase6e][identity][hw]` | PASS | 1 | 24 | 0 | 52.6 |
| `[phase6f][gpu_text][hw]` | PASS | 1 | 131 | 0 | 337.9 |
| `[phase6f][identity][hw]` | PASS | 1 | 26 | 0 | 51.7 |
| `[phase6f][storage][hw]` | PASS | 1 | 32 | 0 | 71.7 |
| `[phase6f][media][hw]` | PASS | 1 | 29 | 0 | 84.0 |
| `[phase6g][tabs][hw]` | PASS | 1 | 22 | 0 | 70.2 |
| `[phase6h][compat][hw]` | PASS | 1 | 55 | 0 | 110.1 |
| `[phase6h][camera][hw]` | PASS | 2 | 52 | 0 | 67.0 |
| **Session total** | **42 of 43 PASS (1 FAIL; `[phase4][hw]` accepted under D27)** | **88** (93 JUnit) | **5,316,763** | **0** | **3,050.0** (wall 3,050.8) |

All 7 `[phase6h][gpu][hw]` rows passed on `aosp16-6i`: `baseline` (`idle_cpu=0.976%`), `custom_adreno_530` (`0.781%`), `custom_adreno_540` (`0.976%`), `custom_adreno_640` (`0.898%`), `adreno_710` (`0.898%`), `adreno_740` (`0.898%`), `adreno_840` (`0.781%`) — all `ink=6132`, `hlt_delta=0`, `readbacks=0`, `avcs=0`.

### Step 3 UI acceptance (ran before Series A and Series B, on owner instruction)

- Isolated `--instances-dir`: `%TEMP%\qiv-6i-ui-accept-5ad3a38` with `QIV_AOSP_STAGE_DIR=J:\DevDrive\qiv-deps\stage\aosp16-6i` (owner's `%LOCALAPPDATA%\QivPlayer\instances\*` and live stage untouched).
- Exact owner reply (`2026-12-14 07:55:38 +06:00`): `"UI accepted"`.
- After owner confirmed `qivplayer.exe` closed, verified `0` `qivplayer.exe` / `0` `qiv_host_tests.exe` and deleted `%TEMP%\qiv-6i-ui-accept-5ad3a38` before starting Series A.

### Windows Event Logs around filter 27 (`2026-12-14 02:31:38` to `02:39:10 +06:00`)

Filter 27 (`[phase4][hw]`) ran `2026-12-14 02:36:38` to `02:38:10.861 +06:00` (`92.2 s`). All four requested logs were readable:
- `Microsoft-Windows-Windows Defender/Operational`: readable (`2,739` records), `0` events in window.
- `Microsoft-Windows-TaskScheduler/Maintenance`: readable (`2,355` records), **`3` events** (`02:36:09.210` ID `800` state `3`, `02:37:18.828` ID `800` state `1`, `02:37:19.843` ID `800` state `3` — Automatic Maintenance running across filter 27).
- `Microsoft-Windows-WindowsUpdateClient/Operational`: readable (`2,229` records), **`1` event** (`02:31:47.921` ID `41`: update downloaded).
- `System`: readable (`35,871` records), **`22` events**: `Microsoft.VP9VideoExtensions` install (`02:31:47.921`–`02:31:49.475`, IDs `43`/`7040`/`16`/`19`), `IsolationSession` auto->demand (`02:32:18.134`), `Volsnap` ID `33` deleting oldest shadow copy on `C:` (`02:34:52.501`), `Service Control Manager` ID `7040` toggling `Windows Modules Installer` demand->auto->demand twice (`02:34:58.451`–`02:35:02.550`, then `02:35:27.120`–`02:37:57.985`, overlapping the first 79 s of filter 27), `VMICTimeProvider` ID `158` (`02:35:10.029`), and `11` `Kernel-General` ID `16` container layer hive access-history clears (`02:39:07.918`–`02:39:09.765`).

### Machine states recorded across 6I.8

1. **Before 6I.8 Step 1 / Step 2 (`2026-12-14 02:14:16 +06:00`, owner waived quiet wait after 35 min without `wsl --shutdown`):**
   - Power: `Online (NoSystemBattery)`, `Balanced` (`381b4222-f694-41f0-9685-ff5bb260df2e`); CPU `avg=8.76%` (`10.38%, 6.19%, 9.71%`, 20 cores); Free RAM `36.67 GiB` (`37,549.3 MiB`) / `63.92 GiB`.
   - Top 5 CPU (2 s delta): `language_server(30376) 0.82%`, `Antigravity(26048) 0.74%`, `Taskmgr(14960) 0.47%`, `Antigravity(32196) 0.12%`, `powershell(18496) 0.08%`.
   - Top 5 Memory (WS): `Memory Compression(5772) 1,324.6 MiB`, `vmmemWSL(27216) 1,208.0 MiB` (`2,416.1 MiB` priv), `language_server(30376) 583.2 MiB`, `bdservicehost(3812) 391.0 MiB`, `Antigravity(32196) 300.0 MiB`.
   - `vmmem`: `vmmem(10436) 0 MiB`, `vmmemCmZygote(15048) 0 MiB` (`835.3 MiB` priv), `vmmemWSL(27216) 1,208.0 MiB` WS / `2,416.1 MiB` priv. Docker Desktop not explicitly queried in this snapshot (`vmmemWSL` was still up from 6I.7).
   - Disk / `%TEMP%\qiv_*`: `C:` `183.84 GiB` free; `J:` `178.87 GiB` free; `6` `%TEMP%\qiv_*` files (`160,922` B / `0.15 MiB`: `qiv_6i1..6i5_not_hw.xml`, `qiv_gh_issues.json`); `0` `%TEMP%\qiv_phase4_*` items.
2. **Before Series A — machine as-is (`2026-12-14 07:58:18 +06:00`, WSL and Docker untouched, no quiet wait):**
   - Power: `Online (NoSystemBattery)`, `Balanced`; CPU `avg=6.28%` (`6.60%, 8.83%, 3.40%`, 20 cores); Free RAM `33.07 GiB` (`33,862.9 MiB`) / `63.92 GiB`.
   - Top 5 CPU (2 s delta): `Antigravity(22260) 0.62%`, `Antigravity(22636) 0.39%`, `powershell(28568) 0.16%`, `NVIDIA Broadcast(30620) 0.04%`.
   - Top 5 Memory (WS): `vmmemWSL(35280) 2,723.7 MiB` (`2,819.2 MiB` priv), `Memory Compression(5472) 974.2 MiB`, `bdservicehost(3476) 661.0 MiB`, `language_server(22524) 612.4 MiB`, `explorer(484) 417.2 MiB`.
   - `vmmem`: `vmmem(15152) 0 MiB`, `vmmemCmZygote(2832) 0 MiB` (`835.1 MiB` priv), `vmmemWSL(35280) 2,723.7 MiB` WS / `2,819.2 MiB` priv.
   - Docker Desktop: running (`7` processes: `com.docker.backend` ×2, `com.docker.build`, `Docker Desktop` ×4).
   - Open GUI apps: `Antigravity`, Windows `Settings`, `WindowsTerminal`.
   - Disk / `%TEMP%\qiv_*`: `C:` `172.35 GiB` free; `J:` `187.11 GiB` free; `6` `%TEMP%\qiv_*` files (`160,922` B / `0.15 MiB`, unchanged).
3. **Before Series B — D16 quiet state (`2026-12-14 08:29:02 +06:00`, after `docker desktop stop` + `wsl --shutdown` + CPU `< 10%` for 60 consecutive seconds via 30 consecutive 2-second samples matching W0 Series B, wait `94.3 s`):**
   - Power: `Online (NoSystemBattery)`, `Balanced`; CPU `avg=6.06%` (`7.35%, 3.11%, 7.73%`, 20 cores); Free RAM `37.22 GiB` (`38,112.6 MiB`) / `63.92 GiB`.
   - Top 5 CPU (2 s delta): `Antigravity(22260) 0.59%`, `language_server(22524) 0.47%`, `Antigravity(22636) 0.31%`, `powershell(33388) 0.08%`.
   - Top 5 Memory (WS): `Memory Compression(5472) 848.7 MiB`, `bdservicehost(3476) 675.4 MiB`, `language_server(22524) 593.5 MiB`, `explorer(484) 439.2 MiB`, `Antigravity(22636) 406.3 MiB`.
   - `vmmem`: `vmmem(15152) 0 MiB`, `vmmemCmZygote(2832) 0 MiB` (`835.1 MiB` priv); `vmmemWSL` not running.
   - Docker Desktop: not running (`0` processes).
   - Open GUI apps: `Antigravity`, Windows `Settings`, `WindowsTerminal`.
   - Disk / `%TEMP%\qiv_*`: `C:` `172.36 GiB` free; `J:` `187.04 GiB` free; `6` `%TEMP%\qiv_*` files (`160,922` B / `0.15 MiB`, unchanged).

### `[phase4][hw]` Series A — Machine as-is (`5 / 5 PASS`, `QIV_AOSP_STAGE_DIR=aosp16-6i`)

| Run | Result | Exit | Skipped | `first_boot_sec` | `first_frame_sec` | `boot_completed_sec` | `total_sec` | Failure |
|---:|---|---:|---:|---:|---:|---:|---:|---|
| 1 | PASS | 0 | 0 | 53.569 | 5.004 | 10.580 | 81.407 | — |
| 2 | PASS | 0 | 0 | 49.679 | 4.885 | 10.979 | 77.764 | — |
| 3 | PASS | 0 | 0 | 50.710 | 5.058 | 11.138 | 73.136 | — |
| 4 | PASS | 0 | 0 | 48.063 | 5.144 | 11.205 | 78.717 | — |
| 5 | PASS | 0 | 0 | 48.143 | 5.218 | 11.288 | 76.755 | — |
| **Min / Median / Max** | **5 / 5 PASS** | — | — | **48.063 / 49.679 / 53.569** | **4.885 / 5.058 / 5.218** | **10.580 / 11.138 / 11.288** | **73.136 / 77.764 / 81.407** | — |

### `[phase4][hw]` Series B — D16 quiet state (`10 / 10 PASS`, `QIV_AOSP_STAGE_DIR=aosp16-6i`, accepted under D27)

Comparison vs. W0 Series B quiet live-image baseline (`boot_completed_sec` median `11.123 s`, `total_sec` median `78.560 s`, recorded in item 17 of `docs/plans/phase-7a5/FOLLOW-UPS.md`) and owner D27 limits (`10/10` pass, `boot_completed_sec` median `<= 12.5 s`, `total_sec` median `<= 95 s`): **ACCEPTED** (`11.170 s <= 12.5 s`, `76.972 s <= 95 s`).

| Run | Result | Exit | Skipped | `first_boot_sec` | `first_frame_sec` | `boot_completed_sec` | `total_sec` | Failure |
|---:|---|---:|---:|---:|---:|---:|---:|---|
| 1 | PASS | 0 | 0 | 47.611 | 5.120 | 11.183 | 77.995 | — |
| 2 | PASS | 0 | 0 | 49.539 | 5.120 | 11.184 | 81.896 | — |
| 3 | PASS | 0 | 0 | 47.618 | 5.112 | 11.189 | 76.008 | — |
| 4 | PASS | 0 | 0 | 47.712 | 4.928 | 11.035 | 76.195 | — |
| 5 | PASS | 0 | 0 | 47.846 | 5.041 | 11.157 | 76.300 | — |
| 6 | PASS | 0 | 0 | 46.836 | 5.141 | 11.235 | 75.302 | — |
| 7 | PASS | 0 | 0 | 46.771 | 4.946 | 11.107 | 75.617 | — |
| 8 | PASS | 0 | 0 | 48.287 | 5.059 | 11.185 | 78.659 | — |
| 9 | PASS | 0 | 0 | 47.322 | 4.918 | 11.024 | 77.643 | — |
| 10 | PASS | 0 | 0 | 46.772 | 4.935 | 11.064 | 79.122 | — |
| **Min / Median / Max** | **10 / 10 PASS** | — | — | **46.771 / 47.615 / 49.539** | **4.918 / 5.050 / 5.141** | **11.024 / 11.170 / 11.235** | **75.302 / 76.972 / 81.896** | — |

## Blockers

None. Waiting on the owner for Gate G3 (review and merge of Draft PR #28) and post-merge candidate image promotion.
