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
| Current wave | W2 (`Vulkan decoder and present path`) — in progress (`feat/phase-7a5-w2-vulkan`, from `main` `9b36703`) |
| Current story | `S2.2` **done** (this commit); next `S2.3` |
| Branch and head commit | `feat/phase-7a5-w2-vulkan` (base `main` `9b36703`; `S2.1` `a2c45c6`, `S2.2` this commit; Draft PR `#31`) |
| Open pull request | Draft PR `#31` (`feat/phase-7a5-w2-vulkan`) |
| Waiting on the owner for | None for `S2.1`–`S2.8`; remount `/mnt/wsl/aosp` + `/mnt/wsl/aosp-out` & start Docker Desktop before `S2.9` seed recording / `S2.11` image rebuild & gate |
| Next step | `S2.3` (`Last-use serials and the retire queue`, `#6`) |

## Baseline (S0.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started | `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09` | `cb568c0` |
| `git status --porcelain` empty | yes | `f6c436b` |
| Windows build | Windows 11 26H2 (`10.0.26300.9974`) | `1ee336a` |
| GPU model and driver version | `NVIDIA GeForce RTX 3060` (Driver `32.0.16.2147`) | `1ee336a` |
| `clang-cl --version` | `clang version 19.1.5` (`x86_64-pc-windows-msvc`, VS 2022 BuildTools LLVM) | `1ee336a` |
| WSL2 and Docker available | yes — WSL2 `Ubuntu` (`6.18.33.2-microsoft-standard-WSL2`) + Docker `29.8.2` active | `1ee336a` |
| `gh auth status` | pass — logged in as `redwan-cse` (`repo`, `workflow`, `gist`, `read:org`) | `1ee336a` |
| Host build with warnings as errors | pass — `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors` (0 warnings); `qivplayer.exe` SHA-256 `04df5c7c24653ee6062c548585f7909dd0ada93a920a91da504c6c5cad4a5331`; `qiv_host_tests.exe` SHA-256 `025559a8d78c9d5707aa99993060d399d75c1a3f4edbb02a85aa6443ecf0fe6a` | `f6c436b` |
| `~[hw]` tests | pass — `clang-cl-relwithdebinfo` JUnit `113` cases / `19,131` assertions / `fail=0` / `skip=0` on `f6c436b`; `clang-cl-debug` JUnit `113` cases / `19,131` assertions / `fail=0` / `skip=0` on `81c6a8e` (unchanged in `~[hw]` by `f6c436b`) | `f6c436b` / `81c6a8e` |
| Hosted CI & ASan (D15, completed runs only) | `b931781` (PR `#26` head merged as `3efa9d1`): **11/11 checks `success`** (`runs/49102999694`, incl. `Windows x64 ASan & Clang-Tidy` `job/151045202108`, `Windows x64 (clang-cl-debug)` `job/151045202164`, `CodeQL (C/C++ Windows x64)` `runs/49102999718`, `CodeQL` `runs/151051361401`). Earlier: `e4f30c5` 11/11 `success` (`runs/49072456868`); `604ccae` failed `Windows x64 (clang-cl-debug)` & `CI Gate` (`runs/49062747916`); `b837ce0` 11/11 `success` (`runs/49055573210`). Local Win11 ASan execution not run per D15 (`interception_win`). Hosted results for the doc-only S0.3 closeout PR head are recorded in that PR's description after completion | `b931781` |
| clang-tidy (`clang-cl-relwithdebinfo`, D15) | pass — `.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo` (`56` non-test host files, `0` warnings; unchanged by `f6c436b`) | `81c6a8e` |
| `tools/ci_linux_check.sh` | pass — WSL2 `clang-21` 7/7 checks (`hygiene`, `ShellCheck`, `ABI+SPSC`, `VkCodec+Pcache`, `qiv_adbd`, `guest GLES`, `libFuzzer` 20000 runs 0 crashes/leaks/UB, Mesa Lavapipe 0 validation errors / 0 leaked handles; unchanged by `f6c436b`) | `81c6a8e` |
| Staged development image: built from which commit | consistent with `main`, owner confirmed (2026-12-13: no Android image or `bzImage` rebuild/restage since `2026-12-12 10:54 +0600`; last `guest/` image change `c46a129`, last `common/` change `8d6bd85`, last `guest/kernel` change `c26810d`). Pre-W1 backup saved outside repo at `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0` (`system.erofs.img` `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521`, `vendor.erofs.img` `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae`, `android-ramdisk.cpio.gz` `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`, `bzImage` `bfa500b686ce3e5b70e25eca7814e0c33f67bc1a91963dd3aff6c9166dc033c2`). Staged `userdata.ext4.img` SHA-256 unchanged before and after run (`9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`) | `f6c436b` |
| `[phase3][hw]` RED / Neg Control / GREEN | RED (pre-fix `e4f30c5`): `20/20` pass (`0` fail). Negative control (`--angle-step 6.2831853`, reverted): **FAIL** at `test_phase3_angle_triangle.cpp:324` (`REQUIRE(best_diff_pixels > kMinChangedPixels)`: `15 > 5000`, `early_fc=1`, `best_fc=270`, `compared=8`, `fps=2425.44`, exit `42`). GREEN (`f6c436b`): **`30/30` PASS** (`min_best_diff=76,079`, `max_best_diff=78,746`, `compared=1` every run) | `f6c436b` |
| Full D16 non-soak `[hw]~[soak]` run (43 filters) | **42/43 PASS** (`87/88` tests, `5,308,638` asserts, `0` skips, `2870.6s` filter sum / `2875.8s` wall); **1/43 FAIL**: `[phase4][hw]` (`test_phase4_aosp_boot.cpp:525`, `boot_completed_sec=16.4941 < 15.0`). Re-measured on the exact same binary (`025559a8...fe6a`) on `3efa9d1`: **Series A `5/5` PASS** (`boot_completed_sec` median `11.175 s`) and **Series B quiet `10/10` PASS** (`boot_completed_sec` median **`11.123 s`**, max `11.404 s`) — classified as host contention; **S0.1 closed `done`** | `f6c436b` / `3efa9d1` |

### Phase 4 Boot-Time Measurement (`3efa9d1`, same `f6c436b` binary `025559a8...fe6a`, no rebuild)

Owner merged PR `#26` into `main` as `3efa9d1b95f88e55190a8eab88d606d1c1761193` with `[phase4][hw]` open on purpose because product sources and the staged image were unchanged since `7ce5fe1` (where `[phase4][hw]` passed, while the other 16 switched Android gates ran +27% slower during the `f6c436b` session: `1,950.5 s` vs `1,540.6 s`). All 6 binary and staged-image SHA-256 hashes verified identical to `f6c436b` and pre-W1 backup before running. Staged `userdata.ext4.img` SHA-256 unchanged (`9EA9CCE17CFC92EA252572C05EB652702363065E134C6333DE510D39D79CBD35`), `0` `qivplayer.exe` running before and after.

#### Machine State Before Series A (`2026-12-13 18:27:27 +06:00`)

- **Power:** Online (AC, `NoSystemBattery`), plan `Balanced` (`381b4222-f694-41f0-9685-ff5bb260df2e`).
- **CPU / RAM:** CPU `avg=6.25%` (`7.15%, 5.11%, 6.48%`); Free RAM `30.45 GiB` (`31,184.4 MiB`) / `63.92 GiB`.
- **Top 5 CPU (2 s delta, 20 logical CPUs):** `msedgewebview2` (`0.74%`), `Antigravity` (`0.59%`), `Antigravity` (`0.20%`), `powershell` (`0.16%`), `audiodg` (`0.08%`).
- **Top 5 Memory (WS):** `Memory Compression` (`1,603.5 MiB`), `vmmemWSL` (`942.6 MiB` WS / `2,075.5 MiB` private), `msedge` (`820.2 MiB`), `language_server` (`571.9 MiB`), `bdservicehost` (`521.3 MiB` WS / `931.3 MiB` private).
- **`vmmem`:** `vmmem` (PID `10436`, `0.0 MiB`), `vmmemCmZygote` (PID `15048`, `835.3 MiB` private), `vmmemWSL` (PID `28276`, `942.6 MiB` WS / `2,075.5 MiB` private).
- **Disk / `%TEMP%\qiv_*`:** `C:` `179.98 GiB` free (`284.67 GiB` used); `J:` `175.17 GiB` free (`756.34 GiB` used); `%TEMP%\qiv_*`: `1` entry (`1` file, `38,484 B` / `0.04 MiB`): `qiv_gh_issues.json` (not deleted).

#### Series A — Machine As-Is (`5 / 5 PASS`, `QIV_REQUIRE_PHASE4_AOSP=1`, `--success`)

| Run | Result | `first_frame_sec` | `boot_completed_sec` | `total_sec` |
|---:|---|---:|---:|---:|
| 1 | PASS | 5.066 | 11.175 | 70.769 |
| 2 | PASS | 4.968 | 11.028 | 96.200 |
| 3 | PASS | 5.058 | 11.618 | 84.091 |
| 4 | PASS | 4.850 | 11.428 | 83.350 |
| 5 | PASS | 4.969 | 11.015 | 79.283 |
| **Min / Median / Max** | **5 / 5 PASS** | **4.850 / 4.969 / 5.066** | **11.015 / 11.175 / 11.618** | **70.769 / 83.350 / 96.200** |

#### Machine State Before Series B (`2026-12-13 18:46:32 +06:00`, after `wsl --shutdown` + 60 s CPU `< 10%`, wait `721.8 s`)

- **Power:** Online (AC, `NoSystemBattery`), plan `Balanced` (`381b4222-f694-41f0-9685-ff5bb260df2e`).
- **CPU / RAM:** CPU `avg=4.39%` (`3.26%, 5.51%, 4.41%`); Free RAM `29.19 GiB` (`29,892.5 MiB`) / `63.92 GiB`.
- **Top 5 CPU (2 s delta, 20 logical CPUs):** `Antigravity` (`0.39%`), `msedgewebview2` (`0.16%`), `Antigravity` (`0.12%`), `powershell` (`0.12%`), `msedgewebview2` (`0.08%`).
- **Top 5 Memory (WS):** `vmmemWSL` (`3,086.6 MiB` WS / `3,140.6 MiB` private), `Memory Compression` (`1,676.3 MiB`), `msedge` (`784.9 MiB`), `language_server` (`580.1 MiB`), `bdservicehost` (`488.1 MiB`).
- **`vmmem`:** `wsl --shutdown` terminated PID `28276`, and Docker Desktop automatically restarted `vmmemWSL` as PID `27216` (`3,086.6 MiB` WS / `3,140.6 MiB` private) during the quiet wait (`vmmem` PID `10436` `0.0 MiB`, `vmmemCmZygote` PID `15048` `835.3 MiB` private); CPU remained `< 10%` for 60 consecutive seconds before starting Series B.
- **Disk / `%TEMP%\qiv_*`:** `C:` `179.98 GiB` free (`284.67 GiB` used); `J:` `175.17 GiB` free (`756.34 GiB` used); `%TEMP%\qiv_*`: `1` entry (`1` file, `38,484 B` / `0.04 MiB`): `qiv_gh_issues.json` (unchanged).

#### Series B — Quiet Machine (`10 / 10 PASS`, `QIV_REQUIRE_PHASE4_AOSP=1`, `--success`)

| Run | Result | `first_frame_sec` | `boot_completed_sec` | `total_sec` |
|---:|---|---:|---:|---:|
| 1 | PASS | 4.848 | 10.908 | 73.768 |
| 2 | PASS | 4.953 | 11.048 | 79.022 |
| 3 | PASS | 5.188 | 11.296 | 80.227 |
| 4 | PASS | 5.077 | 11.172 | 81.569 |
| 5 | PASS | 4.961 | 11.075 | 80.412 |
| 6 | PASS | 5.183 | 11.280 | 79.545 |
| 7 | PASS | 4.845 | 11.404 | 77.899 |
| 8 | PASS | 4.954 | 11.026 | 73.365 |
| 9 | PASS | 5.175 | 11.287 | 78.097 |
| 10 | PASS | 4.951 | 11.036 | 77.868 |
| **Min / Median / Max** | **10 / 10 PASS** | **4.845 / 4.957 / 5.188** | **10.908 / 11.123 / 11.404** | **73.365 / 78.560 / 81.569** |

**Classification:** Series B passed **10 of 10** (`boot_completed_sec` median **`11.123 s`**, max `11.404 s` — `3.6 s+` below the `15.0 s` limit). Per the classification rule, the `f6c436b` failure (`16.494 s`) was host contention; **S0.1** is closed as **`done`**.

### Baseline Hardware Gate Inventory (D16 — Complete 45-Filter `[hw]` Set)

**Completeness check (derived programmatically on `f6c436b`):**
- `qiv_host_tests.exe --list-tests` = **203** test cases (`113` in `"~[hw]"` + `90` in `"[hw]"`).
- `qiv_host_tests.exe "[hw]" --list-tests` = **90** test cases (`88` in `"[hw]~[soak]"` + `2` in `"[hw][soak]"`).
- Sum of the **45** filter counts below = **90**; unique test names across the 45 filters = **90** (**0 overlaps, 0 missing**, **30** unique files).
- Allow-listed skips (optional local `gms_overlay.ext4.img` absent): `[phase6a][gms][hw]`, `[phase6b][gms][hw]`. Any other skip fails (both ran with `0` skips here).

#### Group Subtotals (`f6c436b`, derived directly from the 45 rows below)

| Group | Filter range | Filters | Pass | Fail | Tests | Asserts | Skips | Time |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Primary / Core Gates | 01–04 | 4 | 4 | 0 | 14 | 20,066 | 0 | 762.6s |
| Unswitched Host GPU / D3D11 / ANGLE / Vulkan / Cache / Transcoder / Interop | 05–10 | 6 | 6 | 0 | 23 | 41,621 | 0 | 11.1s |
| Unswitched VMM / WHPX / Slab / QivBus / Paravirt Devices & Linux 6.1 | 11–23 | 13 | 13 | 0 | 30 | 5,245,856 | 0 | 27.9s |
| Unswitched Linux 6.1 Phase 1–3 Gates | 24–26 | 3 | 3 | 0 | 3 | 325 | 0 | 29.9s |
| Switched AOSP Phase 4 & 6A–6H Gates | 27–43 | 17 | 16 | 1 | 18 | 770 | 0 | 2039.1s |
| Soak Gates (S6.4) | 44–45 | 2 | — | — | 2 | — | — | — |
| **Non-soak total (`[hw]~[soak]`)** | **01–43** | **43** | **42** | **1** | **88** | **5,308,638** | **0** | **2870.6s** |
| **Grand total (`[hw]`)** | **01–45** | **45** | **42** | **1** | **90** | **5,308,638** | **0** | **2870.6s** |

#### All 45 Filters (`f6c436b`)

| # | Filter | File(s) | Tests | Switch | Status (`f6c436b`) | Asserts | Skip | Time | Notes |
|---:|---|---|---:|---|---|---:|---:|---:|---|
| 01 | `[phase7a][hw]` | `test_phase7a_hw.cpp`, `test_vulkan_backend.cpp` | 11 | `QIV_REQUIRE_PHASE7A_HW` | **PASS** | 19,763 | 0 | 115.6s |  |
| 02 | `[phase5][hw]` | `test_phase5_gaming_stack.cpp` | 1 | `QIV_REQUIRE_PHASE5_GAMING` | **PASS** | 71 | 0 | 117.5s |  |
| 03 | `[phase6h][gpu][hw]` | `test_phase6h_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6H_HW` | **PASS** | 211 | 0 | 506.9s |  |
| 04 | `[phase6g][multiwindow][hw]` | `test_phase6g_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6G_HW` | **PASS** | 21 | 0 | 22.6s |  |
| 05 | `[angle][hw]` | `test_angle_backend.cpp` | 11 | none | **PASS** | 4,131 | 0 | 4.7s |  |
| 06 | `[vulkan][hw]` | `test_vulkan_backend.cpp` | 3 | none | **PASS** | 135 | 0 | 1.8s |  |
| 07 | `[d3d11][hw]` | `test_swapchain.cpp` | 2 | none | **PASS** | 31 | 0 | 1s |  |
| 08 | `[interop][hw]` | `test_interop_probe.cpp` | 2 | none | **PASS** | 19 | 0 | 0.9s |  |
| 09 | `[cache][hw]` | `test_shader_disk_cache.cpp` | 2 | none | **PASS** | 34 | 0 | 1.5s |  |
| 10 | `[transcode][hw]` | `test_texture_transcoder.cpp` | 3 | none | **PASS** | 37,271 | 0 | 1.2s |  |
| 11 | `[whpx][hw]` | `test_whpx_partition.cpp` | 2 | none | **PASS** | 20 | 0 | 0.1s |  |
| 12 | `[vm][hw]` | `test_whpx_partition.cpp` | 2 | none | **PASS** | 15 | 0 | 0.4s |  |
| 13 | `[qiv_bus][hw]` | `test_qiv_bus.cpp` | 4 | none | **PASS** | 47 | 0 | 0.2s |  |
| 14 | `[slab][hw]` | `test_slab_allocator.cpp` | 4 | none | **PASS** | 114 | 0 | 3.8s |  |
| 15 | `[blk][hw]` | `test_qiv_blk.cpp` | 2 | none | **PASS** | 1,606 | 0 | 0.6s |  |
| 16 | `[adb][hw]` | `test_qiv_adb.cpp` | 3 | none | **PASS** | 82 | 0 | 0.4s |  |
| 17 | `[asg][hw]` | `test_qiv_asg.cpp` | 3 | none | **PASS** | 5,243,491 | 0 | 1.2s |  |
| 18 | `[balloon][hw]` | `test_qiv_balloon.cpp` | 2 | none | **PASS** | 43 | 0 | 3s |  |
| 19 | `[touch][hw]` | `test_qiv_touch.cpp` | 2 | none | **PASS** | 49 | 0 | 2.4s |  |
| 20 | `[audio][hw]` | `test_qiv_audio_and_net.cpp` | 2 | none | **PASS** | 22 | 0 | 4.3s |  |
| 21 | `[net][hw]~[audio]` | `test_qiv_audio_and_net.cpp` | 2 | none | **PASS** | 343 | 0 | 4.6s |  |
| 22 | `[wifi][hw]` | `test_qiv_audio_and_net.cpp` | 1 | none | **PASS** | 12 | 0 | 4.2s |  |
| 23 | `[kernel][hw]` | `test_aosp_kernel_readiness.cpp` | 1 | none | **PASS** | 12 | 0 | 2.7s |  |
| 24 | `[phase1][hw]` | `test_phase1_boot.cpp` | 1 | none | **PASS** | 12 | 0 | 5.8s |  |
| 25 | `[phase2][hw]` | `test_phase2_io_and_adb.cpp` | 1 | none | **PASS** | 278 | 0 | 22.6s |  |
| 26 | `[phase3][hw]` | `test_phase3_angle_triangle.cpp` | 1 | none | **PASS** | 35 | 0 | 1.5s | fixed (`early_fc=37`, `best_fc=75`, `best_diff=77637`, `compared=1`, `fps=2569.17`) |
| 27 | `[phase4][hw]` | `test_phase4_aosp_boot.cpp` | 1 | `QIV_REQUIRE_PHASE4_AOSP` | **FAIL** | 16 | 0 | 88.6s | `test_phase4_aosp_boot.cpp:525` `boot_completed_sec=16.4941 < 15.0` (`first_frame=6.85s`, `hlt=0`; `FOLLOW-UPS.md` #17) |
| 28 | `[phase6a][hw]~[gms]` | `test_phase6a_consumer_android.cpp` | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | **PASS** | 59 | 0 | 91.1s |  |
| 29 | `[phase6a][gms][hw]` | `test_phase6a_consumer_android.cpp` | 1 | `QIV_REQUIRE_PHASE6A_CONSUMER` | **PASS** | 23 | 0 | 75.7s | allow-listed skip |
| 30 | `[phase6b][hw]~[gms]` | `test_phase6b_reliability.cpp` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | **PASS** | 70 | 0 | 109.7s |  |
| 31 | `[phase6b][gms][hw]` | `test_phase6b_reliability.cpp` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | **PASS** | 39 | 0 | 103.6s | allow-listed skip |
| 32 | `[phase6d][multires][hw]` | `test_phase6b_reliability.cpp` | 1 | `QIV_REQUIRE_PHASE6B_RELIABILITY` | **PASS** | 135 | 0 | 339.3s |  |
| 33 | `[phase6e][media][hw]` | `test_phase6e_consumer_polish.cpp` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | **PASS** | 26 | 0 | 76.2s |  |
| 34 | `[phase6e][storage][hw]` | `test_phase6e_consumer_polish.cpp` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | **PASS** | 31 | 0 | 85.5s |  |
| 35 | `[phase6e][reboot][hw]` | `test_phase6e_consumer_polish.cpp` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | **PASS** | 31 | 0 | 93.5s |  |
| 36 | `[phase6e][identity][hw]` | `test_phase6e_consumer_polish.cpp` | 1 | `QIV_REQUIRE_PHASE6E_POLISH` | **PASS** | 24 | 0 | 71.9s |  |
| 37 | `[phase6f][gpu_text][hw]` | `test_phase6f_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6F_HW` | **PASS** | 100 | 0 | 307s |  |
| 38 | `[phase6f][identity][hw]` | `test_phase6f_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6F_HW` | **PASS** | 26 | 0 | 74.7s |  |
| 39 | `[phase6f][storage][hw]` | `test_phase6f_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6F_HW` | **PASS** | 32 | 0 | 103s |  |
| 40 | `[phase6f][media][hw]` | `test_phase6f_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6F_HW` | **PASS** | 29 | 0 | 83.1s |  |
| 41 | `[phase6g][tabs][hw]` | `test_phase6g_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6G_HW` | **PASS** | 22 | 0 | 90.5s |  |
| 42 | `[phase6h][compat][hw]` | `test_phase6h_hw.cpp` | 1 | `QIV_REQUIRE_PHASE6H_HW` | **PASS** | 55 | 0 | 153s |  |
| 43 | `[phase6h][camera][hw]` | `test_phase6h_camera.cpp`, `test_phase6h_hw.cpp` | 2 | `QIV_REQUIRE_PHASE6H_HW` | **PASS** | 52 | 0 | 92.7s |  |
| 44 | `[hw][laptop][soak]` | `test_phase6d_soak.cpp` | 1 | `QIV_RUN_SOAK_GATE` | not run | — | — | — | deferred to S6.4 per D16 |
| 45 | `[hw][desktop][soak]` | `test_phase6d_soak.cpp` | 1 | `QIV_RUN_SOAK_GATE` | not run | — | — | — | deferred to S6.4 per D16 |

## Stories

Proof: CI is hosted CI, LVP is lavapipe under validation, HW is a hardware gate, OWN needs the owner.

| ID | Story | Issue | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| S0.1 | Preflight and baseline |  |  | CI, HW | done | `f6c436b` / `3efa9d1` | Full `/W4 /WX` build (`0` warnings), `~[hw]` `113` cases / `19,131` assertions / `skip=0`, D16 completeness `90 == 90`, `[phase3][hw]` fixed (`30/30` GREEN `min_best_diff=76,079`, neg control failed at `15 > 5000`); `42 of 43` non-soak filters passed on `f6c436b` (`87/88` tests, `5,308,638` asserts, `0` skips) + `[phase4][hw]` quiet Series B **`10/10` PASS** (`boot_completed_sec` min/med/max `10.908 / 11.123 / 11.404 s`) on the exact same binary (`025559a8...fe6a`); 11/11 hosted checks passed on `b931781` (`runs/49102999694`) |
| S0.2 | Roadmap rows and tracker |  | S0.1 | review | done | `d4d2259` | Added Phase 7A.5 rows & 7B ABI dependency in `README.md` + `docs/BETA_STATUS_AND_BACKLOG.md`, corrected present wording (`zero CPU readback with one GPU-to-GPU copy per frame`), `tools/check_hygiene.py` pass |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI | done | `026d261` / `docs/phase-7a5-w0-closeout` | Removed `paths-ignore` from `ci.yml` `pull_request` and `paths` from `codeql.yml` `pull_request`; YAML lint + hygiene pass; closed by this documentation-only PR proving `CI Gate`, `CodeQL (C/C++ Windows x64)` and `CodeQL` report on a docs-only PR (live run links recorded in this PR's description after completion) |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW | done | `4e5edc2` / `f6c436b` | RED test failed as expected (`test_fluent_shell.cpp(867): 2 == 1`). GREEN: `[shell],[telemetry]` 16/16 (657 assertions), `~[hw]` 113/113 (`skip=0`), `[phase7a][hw]` PASS on `f6c436b` (`11` cases / `19,763` asserts, `skip=0`, `115.6s`), isolated `--instances-dir` CLI boot checks PASS on `7ce5fe1` (default: `sku=angle`, ANGLE active, `vk_devices=0`, empty `pm list features` Vulkan; `--gfx-backend vulkan`: `sku=vk`, `vk_devices=1` `QivPlayer Virtual Vulkan 1.3 GPU`, Vulkan features present; `qivplayer.exe` binary SHA-256 unchanged from `7ce5fe1` to `f6c436b`: `04df5c7c...`) |
| S1.1 | ASG ABI v2: uid on create, abort of a failed create | #13 | W0 | CI | done | `f4224f9` | W1 preflight backup `..\qiv-deps\stage\pre-w1-6i-f24d2d8` (`system.erofs.img` `9377431d...2faa`, `vendor.erofs.img` `8b1ce1a4...fd58`, `android-ramdisk.cpio.gz` `fdae1690...aa53`, `bzImage` `bfa500b6...33c2`). RED: `test_qiv_asg.cpp(357): REQUIRE(1u == 2u)` (`exit 42`). GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[devices][asg]` 1/1 (14 asserts); `~[hw]` 122/122 / 19,717 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `build_kernel.sh "$PWD/build/guest"` PASS (`LLVM=-21`) + `tools/ci_linux_check.sh` 7/7 PASS. Hosted CI runs on W1 Draft PR `#30` |
| S1.2 | Host principal and context quotas | #13 | S1.1 | CI | done | `a82c390` | RED: `test_qiv_asg.cpp(301): REQUIRE(abort_rsp.status == 0u)` (`38 == 0` / `ENOSYS`, `exit 42`). GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[devices][asg]` 3/3 (5,243,238 asserts); `[asg][hw]` 3/3 (5,243,617 asserts, incl. live ASG v2 `bzImage` `/dev/qiv_asg` boot); `~[hw]` 123/123 / 19,736 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; hygiene PASS; hosted CI on `a82c390` **11/11 PASS** (`runs/49208662137`, incl. `Windows x64 ASan & Clang-Tidy` `job/151383038738`, `Linux 6.1 Guest Kernel` `job/151383038750`, `CodeQL (C/C++ Windows x64)` `runs/49208662105`) |
| S1.3 | Per-uid quotas for GL objects and Vulkan memory | #13 | S1.2 | CI | done | `f27f55f` | RED: `test_vulkan_backend.cpp(7065): REQUIRE(r_a2_over == VK_ERROR_OUT_OF_DEVICE_MEMORY)` (`0 == -2`, `exit 42`). GREEN: `/W4 /WX` (`qivplayer`+`qiv_host_tests`) PASS; `[gfx][angle][f8],[gfx][vulkan][f8]` 2/2 (9,943 asserts); `[gfx][angle][hw]` 11/11 (9,155 asserts, incl. real `AngleBackend` per-uid caps, `on_behalf_uid`, dormant release semantics); `~[hw]` 125/125 / 29,679 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS; hosted CI on `f27f55f` **9/9 `CI Gate` PASS** (`runs/49211337131`, incl. `Windows x64 ASan & Clang-Tidy` `job/151391571526`) |
| S1.4 | ColorBuffer capability token on the host | #8 | S1.3 | CI | done | `67945b1` | RED: `test_angle_backend.cpp(694): REQUIRE(sf_rc.rcOpenColorBuffer(&sf_rc, cb_app) < 0)` (`0 < 0`, `exit 42`). GREEN: created `host/gfx/color_buffer_token.hpp` (`BCryptGenRandom`/`getrandom`, constant-time `token_equal`), regenerated `common/generated/gfx/*` via `tools/gen_gfx_codecs.ps1` + `tools/gen_packet_validator.py` (`rcCreateColorBufferQiv`, `rcOpenColorBufferQiv`, exact `tokenBytes==16`), retired `rt_rcOpenColorBuffer` (`-13` + 3-strike kill; missing CB `-2` non-strike), added `authorize_color_buffer`, audited host logging (0 token/handle prints). `/W4 /WX` PASS; `[gfx][angle][f3],[gfx][codec]` 3/3 (2,777 asserts); `[gfx][angle][hw]` 11/11 (9,081 asserts); `~[hw]` 127/127 / 32,368 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS |
| S1.5 | Token in the gralloc handle and every guest open site | #8 | S1.4 | CI, HW | done | `92205a2` | RED: `test_android_hal_logic.cpp(53): REQUIRE(8 == 12)` (`exit 42`). GREEN: extended `QivGrallocHandle` to `QIV_GRALLOC_HANDLE_NUM_INTS=12` (`uint32_t cb_token[4]`, rejects 8-int & zero-token handles), updated `allocator.cpp` (`rcCreateColorBufferQiv` with `AIBinder_getCallingUid()`), `mapper.cpp` (`rcOpenColorBufferQiv`, audited metadata/dump/ALOGs: 0 token exposure), `egl_android.cpp` (2 open sites), and `hwc3/{composer.hpp,composer.cpp,service.cpp}` (`ColorBufferRef` slot cache + `rcOpenColorBufferQiv`); verified `0` legacy `rcOpenColorBuffer(` calls remain under `guest/`. `/W4 /WX` PASS; `[hal][gralloc],[hal][hwc3]` 3/3 (2,192 asserts); `~[hw]` 127/127 / 32,389 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS; hosted CI on `92205a2` **9/9 `CI Gate` PASS** (`runs/49215123057`, incl. `Windows x64 ASan & Clang-Tidy` `job/151403774709`). On-device HW proof deferred to `S1.8` per plan |
| S1.6 | Vulkan bind requires the token | #22 | S1.5 | CI | done | `701e059` | RED: `test_vulkan_backend.cpp(705): REQUIRE(rhdr.vk_result != VK_SUCCESS)` (`0 != 0`, `exit 42`). GREEN: bumped `QIV_VK_WIRE_PROTOCOL_VERSION` to `3` in `tools/gen_vk_codecs.py`, regenerated `common/generated/vk/*`, updated v3 fuzz seeds in `tools/ci_linux_check.sh`, updated `handle_bind_android_color_buffer` (`authorize_color_buffer`: wrong/zero token -> `VK_ERROR_INVALID_EXTERNAL_HANDLE` + session poisoned; missing CB -> `VK_ERROR_OUT_OF_DATE_KHR` benign in `is_benign_vk_result`), updated `vulkan_qiv_icd.cpp` + `resource_tracker_qiv.hpp` to transmit 16-byte token. `/W4 /WX` PASS; `[gfx][vulkan][n1]` 2/2 (350 asserts); `[phase7a][vk][pipeline][hw],[gfx][vulkan][f9][hw]` 8/8 (1,954 asserts); `~[hw]` 128/128 / 32,405 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (`libFuzzer` 20000 runs from v3 seed, Lavapipe 0 validation errors / 0 leaked handles) |
| S1.7 | Vulkan bind is deduplicated and budgeted | #25 | S1.6 | CI | done | `0fbc11b` | RED: `test_vulkan_backend.cpp(806): REQUIRE(second_img_id == sc_img_id)` (`8 == 7`, `exit 42`). GREEN: extracted pure cross-platform `admit_color_buffer_bind`, deduplicated `(session, angle_cb_id)` bindings, capped 64 swapchain bindings/session, charged `width * height * 4` RGBA8 bytes to session + per-uid + global budgets before creation with RAII failure rollback & refund in `retire_swapchain_image` / `destroy_native_handles`, added zero-byte-leak assertions to `fuzz_vulkan_wire.cpp`. `/W4 /WX` PASS; `[gfx][vulkan][n2]` 2/2 (17,562 asserts, incl. 1000 live + 1000 unit repeat binds); `~[hw]` 129/129 / 35,628 asserts / 0 skipped (JUnit); `[hw]`=90; clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS; hosted CI on `0fbc11b` **11/11 PASS** (`runs/49218576344`, incl. `Windows x64 ASan & Clang-Tidy` `job/151414788308`, `Linux 6.1 Guest Kernel` `job/151414788264`, `CodeQL (C/C++ Windows x64)` `runs/49218576331`, `CodeQL` `runs/151423687248`) |
| S1.8 | W1 gate: image rebuild, two-uid hardware tests | #8, #13, #22 | S1.1 to S1.7 | HW | done | `708f059` | Rebuilt guest kernel (`build/guest/bzImage` `79844E6D...7338`) and AOSP 16 development image (`out=/mnt/wsl/aosp-out`, `06:37`) into candidate dir `..\qiv-deps\stage\aosp16-w1` (`system.erofs.img` `A3945D70...7FB0`, `vendor.erofs.img` `F4F64F7E...CA9E`, `userdata.ext4.img` `D04DC43C...71B2`, `android-ramdisk.cpio.gz` `FDAE1690...AA53`; live `aosp16` untouched). Added read-only host denial counters, zeroed unauthorized `rt_rcReadColorBuffer`, `QivTestApk`/`QivVkTestApk` probes (`qiv_asg_probe.hpp`), `host/tests/test_phase7a5_hw.cpp` (`[phase7a5][hw][ownership]`, Tests 1–3), D16 46-filter disjoint inventory (`92 == 92 == 92`). Hosted CI on `708f059`: **11/11 PASS** (`runs/49226390792`, incl. `Windows x64 ASan & Clang-Tidy` `job/151439771491`, `Linux 6.1 Guest Kernel` `job/151439771518`, `CodeQL (C/C++ Windows x64)` `runs/49226390789`, `CodeQL` `runs/151447511911`). Local `/W4 /WX` PASS, `~[hw]` 130/130 / 35,649 asserts / 0 skipped, `clang-tidy` 56 files 0 warnings, `clang-cl-asan` compile PASS, WSL2 `tools/ci_linux_check.sh` 7/7 PASS. Full D16 non-soak HW gate on `708f059` (`aosp16-w1`): Run 1 `43/44` (only `[phase6b][hw]~[gms]` failed on external `speed.cloudflare.com:80` throttling verified on host; see `FOLLOW-UPS.md` #19); Run 2 (clean quiet machine, `5/5` host network check `34–39 Mbps`): **44/44 PASS** (`90` unique `[hw]~[soak]` test cases / `95` JUnit nodes, `5,331,646` asserts, `0` skips, `2,456.9 s` wall; Phase 4 `boot_completed_sec=11.184 s` vs `11.123 s` Series B median; `[phase7a5][hw][ownership]` `2/2` PASS `uid_a=10035`/`uid_b=10036` `t1_denials=4/3/1/1` `interior_diff=0` `t2_quota_denials=46` `frames_delta=11` `idle_cpu=0.351%` `avcs=0` + Test 3 `pre-w1-6i-f24d2d8` ABI mismatch fail-closed). Evidence archived at `..\qiv-deps\evidence\phase7a5-w1-708f059` |
| S2.1 | Status codes that must not poison a session | #24 | W1 | CI, LVP | done | `a2c45c6` | RED: `test_vulkan_backend.cpp(7701): REQUIRE_FALSE(dec->session_poisoned())` (`!true`, `exit 42`). GREEN: added `VK_PIPELINE_COMPILE_REQUIRED`, `VK_ERROR_TOO_MANY_OBJECTS`, `VK_ERROR_FRAGMENTATION`, `VK_ERROR_MEMORY_MAP_FAILED` to `is_benign_vk_result` (confirmed `VK_ERROR_OUT_OF_DATE_KHR` present; `VK_ERROR_DEVICE_LOST`/`UNKNOWN`/`INITIALIZATION_FAILED` still poison; explicit `mark_protocol_violation()` added to `handle_memory_upload`/`download` invalid/OOB checks); supported partial `VK_PIPELINE_COMPILE_REQUIRED` (`id=0` for null elements, unused handle reservation refunded) in both pipeline handlers (`vulkan_wire_decoder.cpp`) and ICD (`vulkan_qiv_icd.cpp`); confirmed pipeline create flags reach host verbatim and host enables `pipelineCreationCacheControl`. `/W4 /WX` PASS; `[gfx][vulkan][n4]` 1/1 (306 asserts); `~[hw]` 131/131 (35,955 asserts, 0 skipped, JUnit); clang-tidy 56 files 0 warnings; `clang-cl-asan` compile PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (incl. real Lavapipe `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT` batch, 0 validation errors / 0 leaked handles) |
| S2.2 | Zero host-visible memory | #23 | W1 | CI, LVP | done | `3201015` | RED: `test_vulkan_backend.cpp(7897): REQUIRE(all_zero)` (`false`, mock `vkMapMemory` prefilled `0xAA`, `exit 42`). GREEN: computed `host_coherent` before mapping in `handle_allocate_memory`, zeroed full `ai.allocationSize` with `std::memset`, and flushed via `vkFlushMappedMemoryRanges(0, VK_WHOLE_SIZE)` when `!host_coherent`; added dynamic backing sizing in `F1MockDriverState` + cross-session zeroing test in `linux_vk_lavapipe_test.cpp`; verified `FOLLOW-UPS.md` item 2 records device-local residual for `S2.10`. Live RTX 3060 256 MiB host-visible allocation timing: **0.728 ms before -> 22.866 ms after** (bounded by 512 MiB/session cap). `/W4 /WX` PASS; `[gfx][vulkan][n3]` 1/1 (43 asserts); `~[hw]` 132/132 (35,998 asserts, 0 skipped, JUnit); clang-tidy 56 files 0 warnings; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (Lavapipe 0 validation errors / 0 leaked handles); hosted CI on `3201015` **11/11 PASS** (`runs/49276951643`, incl. `Windows x64 ASan & Clang-Tidy` `job/151609758620`, `CodeQL` `runs/49276951581`) |
| S2.3 | Last-use serials and the retire queue | #6 | W1 | CI, LVP | done | `55adbc1` | RED: `test_vulkan_hardening.cpp(586): REQUIRE(state.destroy_buf_calls == 0u)` (`1 == 0`, `exit 42`). Lock-contract audit: all 3 production `submit_fence` sites (`vulkan_backend.cpp:2140`, `vulkan_cmd_replay.cpp:3443`/`4270`) hold `*svc.queue_mutex` and assign `completion.serial` inside `submit(fence)`; `VulkanSyncThread` drains FIFO and runs `on_complete()` before advancing `completed_serial_` (neither GPU work nor host callbacks can be exposed); added checkable `ordering_violation_count()` + 2-thread real-path concurrent-submit reverse-signal test (`ordering_violation_count() == 0`). GREEN: added `VulkanRetireQueue` (`host/gfx/vulkan_retire_queue.hpp`, `kMaxItems=4096`), `last_use_serial` on all resource entries, exhaustive `stamp_recorded_resources` (no `default`) + `stamp_last_use_for_submit` covering primary/secondary CBs, pools, descriptor sets/pools/immutable samplers/slots, framebuffers/views/backing memory, fences, and semaphores; routed all standalone destroys & parent-child cascades through `table.retire_or_destroy` + table-owned `finalize_*` (guest id gone immediately; parent refs & memory quota released on native destroy; drained at top of `dispatch_packet` and in `destroy_native_handles`); added Lavapipe section 3c in-flight buffer+memory destroy test. `/W4 /WX` PASS; `[gfx][vulkan][lifetime]` 2/2 (4,500 asserts); `~[hw]` 134/134 (40,498 asserts, 0 skipped, JUnit); clang-tidy 56 files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (libFuzzer 20k runs 0 crashes/leaks; Lavapipe `validation_errors=0, leaked_handles=0`) |
| S2.4 | Pool-owned objects in flight | #6 | S2.3 | CI | done | `bc5b14c` | RED: `test_vulkan_hardening.cpp(1174): REQUIRE_FALSE(finished_early)` (`!true`, `exit 42`). GREEN: moved `ScopedTableUnlockForWait` into `host/gfx/vulkan_resource_table.hpp`, added `kPoolIdleWaitMs=2000`, `wait_for_serial_unlocked` (abortable 20 ms slices, poisons & returns `VK_ERROR_DEVICE_LOST` on timeout), `max_command_pool_last_use_serial`, `max_descriptor_pool_last_use_serial`, and `binding_flags` in `DescriptorBindingSpec`; guarded `QIV_CMD_BUFFER_BLOB` (`vkBeginCommandBuffer`), `vkResetCommandBuffer` (added handler), `vkFreeCommandBuffers`, `vkResetCommandPool`, `vkDestroyCommandPool`, non-`SIMULTANEOUS_USE_BIT` CB re-submit (`vkQueueSubmit`/`vkQueueSubmit2`), `vkUpdateDescriptorSets`, `vkUpdateDescriptorSetWithTemplate`, `vkFreeDescriptorSets`, `vkResetDescriptorPool`, `vkDestroyDescriptorPool`, `vkResetQueryPool`, and `vkResetFences` (plus refused submitting an in-flight guest fence in `execute_queue_submits_with_sync`), re-looking up entries after unlock. `/W4 /WX` PASS; `[gfx][vulkan][lifetime]` 3/3 (4,998 asserts, incl. all 13 in-flight waits, timeout poison, and `<50 ms` conforming fast path); `~[hw]` 135/135 (40,996 asserts, 0 skipped, JUnit); clang-tidy 56 files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS |
| S2.5 | Draw-time state and layout compatibility | #6 | W1 | CI, LVP | done | `15ec919` / `9ea85e1` / `089a196` | Commit 1/3 (`15ec919`, record state): RED `test_vulkan_hardening.cpp(1920): 0 == -3`; added `VertexBindingMask` + `CmdRecordState`, confirmed `robustBufferAccess` enabled (`vulkan_backend.cpp:281`), indirect-draw residual in `FOLLOW-UPS.md` #14. Commit 2/3 (`9ea85e1`, push constants + `w2_dispatch` reply-ring fix): RED `test_vulkan_hardening.cpp(2154): 0 == -3`; stored canonical push ranges on `PipelineLayoutEntry`, rejected invalid/duplicate-stage/over-limit ranges at layout creation, enforced word-by-word exact `stageFlags` coverage on `vkCmdPushConstants`. Commit 3/3 (`089a196`, descriptor sets & SPIR-V static reachability): RED `test_vulkan_hardening.cpp(2619): 0 == -3`; added `spvBinaryParse` call-graph reachability (`SpirvStaticUse`) in `vulkan_spirv_validator.cpp`, `DescriptorSetLayoutDef` (flags + stage_flags + binding_flags + bindings, value equality never by ID) and `PipelineLayoutDef::compatible_for_set`, bind-time layout check + Vulkan disturbance rule + draw/dispatch static-use compatibility + `vkCmdExecuteCommands` reset + Lavapipe section 4c. `/W4 /WX` PASS; `[gfx][vulkan][drawstate]` 3/3 (5,475 asserts); `~[hw]` 138/138 (46,471 asserts, 0 skipped, JUnit); `clang-cl-debug` `[drawstate],[lifetime]` 6/6 (10,473 asserts); clang-tidy 4 modified Vulkan files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (Lavapipe section 4c `validation_errors=0, leaked_handles=0`); hosted CI on `089a196` **11/11 PASS** (`runs/49292585845`, incl. `Windows x64 ASan & Clang-Tidy` `job/151663666481`, `clang-cl-debug` `job/151663666607`, `CodeQL` `runs/49292585857`) |
| S2.6 | Semaphore state and the shared-queue stall guard | #6 | S2.3 | CI, LVP | done | `9596c30` | RED: `test_vulkan_hardening.cpp(2930): 0 == -3` (`exit 42`). GREEN: added `WaitVerdict`, `SemaphoreSignalState`, `judge_wait`, per-semaphore `binary_signal_pending`/`timeline_promised`, and per-session FIFO `parked_submits_` (cap `kMaxParkedSubmits=32`, 33rd returns benign `VK_ERROR_OUT_OF_HOST_MEMORY`, dropped on teardown) in `vulkan_resource_table.{hpp,cpp}`; wired `evaluate_submit_semaphores` + atomic commit/rollback + `drain_parked_submits` into `handle_queue_submit`, `handle_queue_submit2`, `handle_signal_semaphore`, `handle_acquire_android_image` (sets binary signal state), and `handle_signal_release_android_image` (consumes binary signal state); added Lavapipe section 4d timeline wait-before-signal test. `/W4 /WX` PASS; `[gfx][vulkan][semaphore]` 1/1 (830 asserts, incl. `judge_wait`, binary refuse/dup, FIFO park/release across v1+v2, second-session unblocked, 33rd OOM cap, host submit rollback); `~[hw]` 139/139 (47,301 asserts, 0 skipped, JUnit); `clang-cl-debug` `[semaphore],[drawstate],[lifetime]` 7/7 (11,303 asserts); clang-tidy 3 modified Vulkan files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (libFuzzer 20k runs 0 crashes/leaks; Lavapipe section 4d `validation_errors=0, leaked_handles=0`) |
| S2.7 | The compositor never waits | #14 | W1 | CI, HW | done | `0a6fcff` | RED: `test_angle_backend.cpp(2228)` (`angle_backend.cpp:1731` consumer wait) & `(2290): 2008 < 200` (`exit 42`). GREEN: added `VkCopyState`, `AngleBackend::color_buffer_vk_copy_state()`, `count_dropped_vk_frame_once()`, and config-injected `AngleVkCopyTestHooks` (no env var); removed all 5 consumer waits (`angle_backend.cpp`: `update_color_buffer` supersedes pending ticket, `read_color_buffer` returns last complete contents, `post_color_buffer` drops pending/failed once keeping prior frame, `resolve_egl_image` drops pending once; `render_thread.cpp`: `resolve_egl_image_releasing_lock` drops pending once; kept `SurfaceFlinger try_resolve_egl_image drops failed Vulkan frames` untouched); settled timed-out tickets via `table.settle_swapchain_copy` at both Vulkan session wait sites (`vulkan_cmd_replay.cpp`); added pending-ticket re-check in `copy_vulkan_shared_to_color_buffer` so late/superseded copies do nothing; verified `VkCopyAcquireStatus::DeviceRemoved` settles ticket & post returns `< 200 ms` without double counting; added source-scan test restricting `wait_color_buffer_vk_copy` to Vulkan session threads only. Old-contract test update (rule A): updated `test_angle_backend.cpp:1719-1736` (pre-S2.7 sub-test expected RenderThread consumer to sleep 40 ms waiting for copy; now checks non-blocking drop while pending and producer-side `wait_color_buffer_vk_copy` before RenderThread bind/post). `/W4 /WX` PASS; `[gfx][angle][f9]` 4/4 (6,075 asserts); `[angle][hw]` 12/12 (6,522 asserts); `~[hw]` 140/140 (47,332 asserts, 0 skipped, JUnit); `clang-cl-debug` `[gfx][angle][f9]` 4/4 (5,423 asserts); clang-tidy 3 modified files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS; hosted CI on `0a6fcff` **11/11 PASS** (`runs/49304371376`, incl. `Windows x64 ASan & Clang-Tidy`, `Windows x64 (clang-cl-debug)`, `CodeQL` `runs/49304371375`). Hardware 2 s stall gate runs in `S2.11` |
| S2.8 | Honest Vulkan version, SKUs and driver identity | #9 | W1 | CI, HW | done | `a096b04` | RED: `test_vulkan_backend.cpp(7960): REQUIRE(std::string_view(driver_name) == "QivPlayer")` (`"QivPlayer Virtual Vulkan Driver" == "QivPlayer"`). GREEN: added `kVk12FeatSubgroupBroadcastDynamicId` (`1ULL<<19`), `GuestVkBacking`, `kMandatoryVk11` (`multiview`), `kMandatoryVk12` (all 7 Vulkan 1.2 mandatory features verified against Vulkan Spec Feature Requirements & `dEQP-VK.info.device_mandatory_features`), `highest_fully_backed_api()` (capped at Vulkan 1.2 per D5), and `gfx_sku_for()` (`vk12`/`vk11`/`angle`) in `common/include/qiv/gfx/vk_wire_codec.hpp`; bumped `QIV_VK_WIRE_PROTOCOL_VERSION` `3->4` in `tools/gen_vk_codecs.py`, regenerated `common/generated/vk/*`, and synced v4 seeds/probes (`ci_linux_check.sh`, `qiv_asg_probe.hpp`, `linux_vk_pcache_test.cpp`, `test_vulkan_wire_codec.cpp`, `test_vulkan_backend.cpp`); backed `separateDepthStencilLayouts` end-to-end (`WireAttachmentDescription2` + 5-field `WireAttachmentRef2`, `VkAttachmentDescriptionStencilLayout` & `VkAttachmentReferenceStencilLayout` in `vulkan_qiv_icd.cpp` and `vulkan_wire_decoder.cpp` with feature-off rejection and stencil-only layout validation, plus `VK_KHR_separate_depth_stencil_layouts`); drove `caps.api_version`, `VulkanBackend::api_version_`, and `append_gfx_sku_cmdline` from `highest_fully_backed_api`/`gfx_sku_for`; removed default API fallback in `qiv_vkGetPhysicalDeviceProperties`, set neutral `deviceName="QivPlayer Virtual Vulkan GPU"` and `driverName="QivPlayer"`, `conformanceVersion={0,0,0,0}`, kept non-preset `driverID` (D6); replaced `sku_vk/` with `sku_vk11/` (`version-1_1.xml`, `level-0.xml`, `compute-0.xml`) and `sku_vk12/` (`device/qiv/qivplayer/android.hardware.vulkan.version-1_2.xml` `4202496` since AOSP `frameworks/native/data/etc/` ships `1_0_3`/`1_1`/`1_3`/`1_4` without `1_2`, plus `level-0.xml` & `compute-0.xml`); added Lavapipe section 4e `vkCreateRenderPass2` separate depth/stencil layout validation test. Old-contract test updates (rule A): `test_android_hal_logic.cpp` (lines 474, 1553–1573, 1808–1820, 1950–2000 for 1.2 cap, `separateDepthStencilLayouts` backed, `sku_vk11`/`sku_vk12`, `"QivPlayer"`), `test_fluent_shell.cpp` (lines 886–896 `vk12`), `test_vulkan_backend.cpp` (lines 326–328, 503–506, 1398–1422, 7378 for v4, `WireAttachmentDescription2`, 1.2 cap & mandatory 1.2 bits), `test_vulkan_wire_codec.cpp` (line 265 v4), `linux_vk_pcache_test.cpp` (line 113 v4), and HW SKU callers (`test_phase5_gaming_stack.cpp:313`, `test_phase6h_hw.cpp:320`, `test_phase7a_hw.cpp:556,630,965`, `test_phase7a5_hw.cpp:605,682,1166`). `/W4 /WX` PASS; `[gfx][vulkan][caps]` 1/1 (61 asserts); `~[hw]` 141/141 (47,403 asserts, 0 skipped, JUnit); `clang-cl-debug` `[gfx][vulkan][caps]` 1/1 (61 asserts); clang-tidy 3 modified files 0 warnings; hygiene PASS; WSL2 `tools/ci_linux_check.sh` 7/7 PASS (libFuzzer 20k runs 0 crashes/leaks; Lavapipe section 4e `validation_errors=0, leaked_handles=0`). On-device `pm list features` & `apiVersion` match verified in `S2.11` |
| S2.9a | Wire recorder, Lavapipe seeds, validation oracle, and triage | #6, #7 | S2.3 to S2.6 | CI, LVP | done | *(this commit)* | Added `QIV_ENABLE_VK_WIRE_RECORDER` CMake option (`OFF` default, `FATAL_ERROR` if enabled in `Release`, verified exit `1` on Release configure), `host/gfx/vulkan_wire_recorder.hpp` (`64 MiB` cap, zeroing 16-byte ColorBuffer token at offset 32 of `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER`), wired recording into `VulkanAsgSession::run`, extracted shared `guest/tests/lavapipe_fixture.hpp`, created `guest/tests/fuzz_vulkan_wire_oracle.cpp` (Lavapipe + `VK_LAYER_KHRONOS_validation`, real `VulkanSyncThread`, 0-leak counter assertions, empty `WAIVED_VUIDS.txt`), committed 3 Lavapipe seeds (`4,463 B` total) + 15 triage regressions (`reg_001`–`reg_015`, 0 waivers), fixed 16 real bug classes (incl. 2 Mesa Lavapipe SEGVs, 1 12 GiB host OOM DoS, 1 `VulkanSyncThread::worker_loop()` premature `completed_serial_` race, and 12 VVL/GPU-safety gaps), added `check_fuzz_corpus()` in `tools/check_hygiene.py`, `.gitattributes`, and Step 8/8 in `tools/ci_linux_check.sh`. `/W4 /WX` PASS (`clang-cl-relwithdebinfo` + `clang-cl-debug`); `[gfx][vulkan][recorder]` 1/1 (54 asserts); `~[hw]` 142/142 (47,458 asserts, 0 skipped, JUnit); `clang-tidy` 7 modified files 0 warnings; hygiene PASS (`fuzz_corpus_files=18`); WSL2 `tools/ci_linux_check.sh` **8/8 PASS** (replay 18/18 clean, 60s oracle fuzz `141,980` execs at **`2,327 exec/s`**, `0` validation aborts, `0` leaks, `0` waived VUIDs) |
| S2.9b | Live test-APK seed recording & `-merge=1` minimization | #6, #7 | S2.9a, W2 image | CI, HW | todo | | Deferred until W2 AOSP image rebuild with owner assistance (needs `/mnt/wsl/aosp` remount + Docker Desktop + temporary recorder-enabled build recording `QivVkTestApk`/`QivVk3DTestApk` only) |
| S2.10 | GPU process boundary design | #6 |  | review | done | `294fbc1` | Created `docs/design/2026-12-12-gpu-process-boundary-design.md` covering process split (Vulkan + ANGLE together), per-slot anonymous pagefile section ASG transport (zero guest RAM exposure), read-only triple-buffered DXGI NT handle frame hand-off, Windows sandbox (restricted token, Low IL, job limits, mitigations, WDDM/IHV driver requirements with concrete sources), crash/restart semantics with circuit breaker, per-uid `VkDevice` pool unlocking `bufferDeviceAddress` & honest Vulkan 1.3 (D5), all Phase 7A.5 residuals (indirect draws S2.5, device-local memory S2.2/`#23`, `WAIVED_VUIDS.txt` S2.9), 7-story cost estimate, and pre-implementation guardrails; linked from `FOLLOW-UPS.md` #1; ticked `#23` box 2 in `ISSUE-MAP.md`; `python tools/check_hygiene.py` PASS; hosted CI on `294fbc1` **11/11 PASS** |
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

## Wave 1 (`S1.8`) Image & Full D16 Hardware Gate Record (`708f059`)

- **Wave head verified:** `708f0598b27e1353e83f8a0761514f04a48c62f6` (`bf37814` guest/common/product sources unchanged; `708f059` fixed two test-only assertions in `host/tests/test_phase7a5_hw.cpp`).
- **Hosted CI & CodeQL on `708f059`:** **11 / 11 `success`** (`runs/49226390792`, incl. `Windows x64 ASan & Clang-Tidy` `job/151439771491`, `Linux 6.1 Guest Kernel` `job/151439771518`, `CodeQL (C/C++ Windows x64)` `runs/49226390789`, `CodeQL` `runs/151447511911`).
- **Kernel & AOSP 16 Candidate Image (`out=/mnt/wsl/aosp-out`, `06:37`, staged at `J:\DevDrive\qiv-deps\stage\aosp16-w1`):**
  - `qivplayer.exe`: `79519685FE2011E702262D8D921F610F78C8D40D9766487CD10C3E38711BC8D8` (`5,578,752 B`)
  - `qiv_host_tests.exe`: `18B6659E79196953F91610F1412C4ABD16F4292BC69FD05F5F063132696A56A4` (`15,548,416 B`)
  - `build\guest\bzImage`: `79844E6D1337410D3FBC037301981D6433AD5A1D3633CCC9BC64481FC41C7338` (`5,813,248 B`)
  - `system.erofs.img`: `A3945D70A328387E93F4095BF633E2C4CF0F5DEBCF4DFD51277D1DECCEDA7FB0` (`1,107,144,704 B`)
  - `vendor.erofs.img`: `F4F64F7E869CEEA77D80E58795386E7EBE69239F4E6C970F4879A7EA30BACA9E` (`73,113,600 B`)
  - `userdata.ext4.img`: `D04DC43C0E63866D8E78A9FB92CE7ABF836B321ACB04A3CE0BF99945E66371B2` (`2,147,483,648 B`)
  - `android-ramdisk.cpio.gz`: `FDAE1690469F319ED719A05B6D28E39635D90CA21024BED048985233F93DAA53` (`1,658,130 B`)
  - `qiv_test_apk.apk`: `3A8C614E33CD752738C9A7C5F5E2656F10DD6428C23B805EBCC9D3FBAAADDFCB`; `qiv_vk_test_apk.apk`: `F212FFA9C40784E3132C288AD60F8B292B131344DA2868B230BF10C32DA86A7E`
  - **Safety verified before and after both runs:** live `..\qiv-deps\stage\aosp16` (`system.erofs.img` `9377431D...2FAA`, `vendor.erofs.img` `8B1CE1A4...FD58`, `userdata.ext4.img` `9EA9CCE1...BD35`, `android-ramdisk.cpio.gz` `FDAE1690...AA53`) and `aosp16-w1` hashes were byte-identical; `RUNNING_QIVPLAYER=0`.
- **Run 1 note (`2026-12-14 12:27:14 +06:00`):** `43/44 PASS` (`5,327,924` asserts, `0` skips; `[phase4][hw]` `boot_completed_sec=12.959 s`; `[phase7a5][hw][ownership]` `2/2 PASS`). Single failure: `[phase6b][hw]~[gms]` (`test_phase6b_reliability.cpp:555`, `nc speed.cloudflare.com 80` `BYTES=0`), reproduced directly on Windows host (`6.9 s`, `5.2 s`, then `44.5 s` timeout; recorded in `FOLLOW-UPS.md` #19). Owner approved Option 2 full 44-filter rerun after verifying host network recovery (`5/5` `HTTP 200` in `852–987 ms`, `34.0–39.4 Mbps`).
- **Machine state before Run 2 (`2026-12-14 14:41:04 +06:00`, after stopping Docker Desktop + `wsl --shutdown`):**
  - Power: Online (AC, `NoSystemBattery`), plan `Balanced` (`381b4222-f694-41f0-9685-ff5bb260df2e`).
  - CPU / RAM: CPU `avg=7.31%` (`8.32%, 7.7%, 5.91%`); Free RAM `38.29 GiB` (`39,205.5 MiB`) / `63.92 GiB`.
  - Top 5 CPU: `Antigravity` (`0.9%`), `Antigravity` (`0.08%`), `powershell` (`0.08%`), `language_server` (`0.04%`), `svchost` (`0%`).
  - Top 5 Memory (WS): `language_server` (`678.4 MiB`), `Memory Compression` (`425.4 MiB`), `bdservicehost` (`404.5 MiB`), `Antigravity` (`283.9 MiB`), `explorer` (`283.7 MiB`).
  - `vmmem`: `vmmem` (`0 MiB`), `vmmemCmZygote` (`0 MiB` WS / `835.1 MiB` priv); `vmmemWSL` stopped.
  - Disk / `%TEMP%\qiv_*`: `C:` `172.94 GiB` free; `J:` `162.65 GiB` free; `%TEMP%\qiv_*`: `17` items (`372,277 B`, untouched).
- **Run 2 Result (`708f059`, `aosp16-w1`):** **`44 / 44 PASS`**, `90` unique `[hw]~[soak]` test cases (`95` JUnit `<testcase>` nodes), **`5,331,646` assertions**, **`0` failures**, **`0` errors**, **`0` skips**, `2,456.6 s` filter sum (`2,456.9 s` wall).
  - **Phase 4 (`[phase4][hw]`):** `first_frame_sec = 5.043 s`, **`boot_completed_sec = 11.184 s`** vs Series B quiet median **`11.123 s`** (`+0.061 s`, `halt_exits = 0`, `avcs = 0`).
  - **W1 Ownership & Quota (`[phase7a5][hw][ownership]`):** **PASS** (`2/2` cases, `120` asserts, `0` skips, `80.8 s`):
    - Tests 1 & 2: `uid_a=10035`, `uid_b=10036`, `target_cb=115`, `t1_denials=4/3/1/1`, `interior_diff=0`, `t2_quota_denials=46` (exact guest `EMFILE` == host denial count), `frames_delta=11` while `uid_b=16`, `idle_cpu=0.351%`, `hlt=0`, `readbacks=0/0`, `stop_ms=31.9`, `leaked_vk=0`, `avcs=0`.
    - Test 3 (previous ASG v1 image `pre-w1-6i-f24d2d8`): `peer_ready=1`, `asg_ready=0`, exact `Guest image ABI mismatch ... QIV_ASG_VERSION=2` fail-closed diagnostic, `stop_ms=16.8`.
  - **Evidence archive (outside repo):** `J:\DevDrive\qiv-deps\evidence\phase7a5-w1-708f059` (`191` files, `256,475 B`).

## Wave pull requests

| Wave | Branch | Pull request | Head commit | Gate result | Merged by the owner |
|---|---|---|---|---|---|
| W0 | `feat/phase-7a5-w0-setup` | `#26` (merged) | `b931781` -> merged as `3efa9d1` | Merged by owner as `3efa9d1` with `[phase4][hw]` open on purpose (product sources & image unchanged since `7ce5fe1` where `[phase4][hw]` passed); `42/43` non-soak filters passed on `f6c436b` + `[phase4][hw]` Series A `5/5` (`11.175 s` med) & Series B quiet `10/10` (`11.123 s` med) on the same binary (`025559a8...fe6a`); 11/11 hosted CI & CodeQL `success` on `b931781` (`runs/49102999694`) | yes (`3efa9d1`) |
| W1 | `feat/phase-7a5-w1-ownership` | `#30` (merged) | `f96ddbe` -> merged as `9b36703` | **44/44 PASS** (`90` unique `[hw]~[soak]` cases, `5,331,646` asserts, `0` skips, `aosp16-w1`; Phase 4 `boot_completed_sec=11.184 s` vs `11.123 s` median; `[phase7a5][hw][ownership]` `2/2` PASS); `f96ddbe` **11/11** hosted CI & CodeQL `success` (`runs/49254502516`, `runs/49254502485`); `aosp16-w1` promoted to `aosp16`, `pre-w2-w1-9b36703` saved, `#8`/`#13`/`#22`/`#25` closed with evidence | yes (`9b36703`) |
| W2 | `feat/phase-7a5-w2-vulkan` | `#31` (draft) | `S2.9a` | in progress | no |
| W3 | `feat/phase-7a5-w3-guest-image` | | | | |
| W4 | `feat/phase-7a5-w4-host-platform` | | | | |
| W5 | `feat/phase-7a5-w5-supply-chain` | | | | |
| W6 | `feat/phase-7a5-w6-proof` | | | | |

## Blockers and requests to the owner

| Date | Story | What is needed | Exact command or decision | Resolved |
|---|---|---|---|---|
| 2026-12-13 | S0.1 / S0.4 / W0 gate | Confirm staged image provenance (`c46a129`/`cb568c0`) and close owner-started `qivplayer.exe` (PID `37232`) to run W0 hardware gates | Owner confirmed image provenance & closed instance | yes |
| 2026-12-13 | W0 gate (`81c6a8e`) | Decide on pre-existing `[phase3][hw]` failure (`FOLLOW-UPS.md` #16) | Owner approved test-only fix (`f6c436b`), 30/30 GREEN + negative control proven | yes |
| 2026-12-13 | S0.1 / W0 gate (`f6c436b`) | Decide on `[phase4][hw]` failure (`test_phase4_aosp_boot.cpp:525`: `boot_completed_sec=16.4941 < 15.0`) | Owner merged PR `#26` as `3efa9d1`; Series A `5/5` + Series B quiet `10/10` (`11.123 s` median) passed on same binary (`025559a8...fe6a`); S0.1 closed `done` | yes |
| 2026-12-13 | W0 merge / S0.3 | Review and merge doc-only closeout PR (`docs/phase-7a5-w0-closeout`) closing S0.3 before starting W1 | Owner merged PR `#27` as `550fb43` (`2026-12-13T16:17:04Z`) | yes |
| 2026-12-14 | S1.8 / W1 gate | Remount `/mnt/wsl/aosp` + `/mnt/wsl/aosp-out`, start Docker Desktop, confirm W1 stage dir (`..\qiv-deps\stage\aosp16-w1` vs `aosp16`), confirm `qivplayer.exe` closed, and give go for W1 kernel/image rebuild + full D16 44-filter non-soak hardware gate | Owner remounted, started Docker, and approved Option 2 clean rerun; 44/44 PASS on `708f059` | yes |
| 2026-12-14 | W1 owner gate | Review & merge Draft PR `#30` (`feat/phase-7a5-w1-ownership`, closes `#8`, `#13`, `#22`, `#25`) and promote `..\qiv-deps\stage\aosp16-w1` to `..\qiv-deps\stage\aosp16` | Owner authorized merge (`9b36703`, PR `#29` `192b2d3`), closed `#8`/`#13`/`#22`/`#25`, deleted merged branches, promoted `aosp16-w1` -> `aosp16`, saved `pre-w2-w1-9b36703` | yes |

## Oracle findings (from S2.9)

No inputs and no reports here: the repository is public. One line per class of finding.
Summary (`S2.9a`): **16 fixed**, **0 open**, **0 waiver proposed**, **0 waived** (`WAIVED_VUIDS.txt` empty).

| Date | VUID or crash class | State: open, fixed, waiver proposed, waived | Regression file |
|---|---|---|---|
| 2026-12-14 | Host driver SEGV (`libvulkan_lvp.so`, NULL+`0x20`) in `vkCreateRenderPass2` from OOB attachment index | fixed | `reg_001_rp2_oob_attachment.bin` |
| 2026-12-14 | `VUID-vkCmdBeginRendering-pRenderingInfo-09592` (barrier `newLayout=UNDEFINED` and missing record/submit image layout continuity tracking) | fixed | `reg_002_begin_rendering_layout.bin` |
| 2026-12-14 | `VUID-VkPipelineLayoutCreateInfo-descriptorType-03018` (unbounded descriptor counts exceeding per-stage/per-set `VkPhysicalDeviceLimits`) | fixed | `reg_003_dsl_desc_count.bin` |
| 2026-12-14 | `VUID-vkCmdDispatch-groupCountY-00387` (`vkCmdDispatch`/`DispatchBase` workgroup counts exceeding `maxComputeWorkGroupCount`, indirect limits, buffer usages) | fixed | `reg_004_dispatch_group_limit.bin` |
| 2026-12-14 | `VUID-VkComputePipelineCreateInfo-layout-07988` (SPIR-V statically reachable `(set, binding)` / stage flags / push constants vs `PipelineLayoutDef`) | fixed | `reg_005_spirv_layout_binding.bin` |
| 2026-12-14 | Host driver OOM DoS (`malloc(12 GiB)` in `libvulkan_lvp.so`) from sparse `binding` index in `vkCreateDescriptorSetLayout` | fixed | `reg_006_dsl_binding_oom.bin` |
| 2026-12-14 | `VulkanSyncThread::worker_loop()` premature `completed_serial_` publication racing `destroy_all()` against completion-fence budget release & deferred handle cleanups | fixed | *(exercised across corpus replay)* |
| 2026-12-14 | Incomplete barrier QF ownership transfer (`srcQueueFamilyIndex != dstQueueFamilyIndex`) skipping layout transition before `vkCmdBeginRendering` | fixed | `reg_007_barrier_qf_mismatch.bin` |
| 2026-12-14 | `VUID-VkCommandBufferSubmitInfo-deviceMask-03891` (unvalidated `deviceMask` in `vkQueueSubmit2`, plus signaled-fence reuse tracking and secondary CB inheritance checks) | fixed | `reg_008_submit2_device_mask.bin` |
| 2026-12-14 | Host driver SEGV (`libvulkan_lvp.so`, NULL+`0x58`) in `vkCreateComputePipelines` from non-zero SPIR-V header word 4 (`schema`) accepted by SPIRV-Tools | fixed | `reg_009_spirv_nonzero_schema.bin` |
| 2026-12-14 | `VUID-RuntimeSpirv-x-06432` (SPIR-V `BuiltIn WorkgroupSize` composite / `LocalSizeId` / specialization overrides exceeding `maxComputeWorkGroupInvocations`) | fixed | `reg_010_spirv_workgroup_size_builtin.bin` |
| 2026-12-14 | `VUID-VkImageMemoryBarrier2-oldLayout-01211` (barrier and dynamic-rendering image layouts incompatible with `VkImageUsageFlags`) | fixed | `reg_011_barrier_layout_usage.bin` |
| 2026-12-14 | `VUID-VkAttachmentDescription2-format-06906` (separate depth/stencil layout used invalidly on combined depth-stencil render pass attachments/references) | fixed | `reg_012_rp2_combined_ds_stencil_layout.bin` |
| 2026-12-14 | `VUID-vkCmdDispatch-None-08114` (draw/dispatch using un-updated descriptor set binding/array elements + buffer descriptor usage/alignment) | fixed | `reg_013_dispatch_unupdated_descriptor.bin` |
| 2026-12-14 | `VUID-vkBeginCommandBuffer-commandBuffer-02840` (primary CB setting both `ONE_TIME_SUBMIT_BIT` and `SIMULTANEOUS_USE_BIT`, plus unreset-pool re-begin) | fixed | `reg_014_cb_begin_flag_conflict.bin` |
| 2026-12-14 | `VUID-VkSemaphoreSignalInfo-value-03259` (host `vkSignalSemaphore` overtaking an in-flight GPU timeline signal on the same semaphore) | fixed | `reg_015_timeline_signal_overtakes_pending.bin` |

## Deviations from the plan

Where the source forced a different approach than the story describes. Decisions that change go in
`DECISIONS.md` as well.

| Date | Story | What the plan said | What was done and why |
|---|---|---|---|
| 2026-12-14 | S2.8 | Copy `sku_vk12` version XML from `frameworks/native/data/etc/` | AOSP `frameworks/native/data/etc/` ships `1_0_3`, `1_1`, `1_3`, and `1_4`, with no `version-1_2.xml`; added `guest/android/device/qiv/qivplayer/android.hardware.vulkan.version-1_2.xml` (`version="4202496"` = `0x00402000`) for `sku_vk12` and kept `version-1_1.xml`, `level-0.xml`, and `compute-0.xml` from `frameworks/native/data/etc/` |

## Log

- 2026-12-12: packet prepared against `cb568c0`. Nothing was built or run.
- 2026-12-13: pre-flight corrections and owner decisions (D2, D5, D6, D8, D9, D12, D14, D15) applied; S3.5 split into S3.5a and S3.5b; W2 splitting rule recorded (if S2.5, S2.6 or S2.9 gets too big for one review, split and log here without cutting scope).
- 2026-12-13: W0 stories S0.1–S0.4 implemented on `feat/phase-7a5-w0-setup`; all 11 hosted PR `#26` checks passed on `b837ce0` (`runs/49055573210`).
- 2026-12-13: Applied PR `#26` review fixes (`7ce5fe1`); owner closed instance and confirmed image provenance; pre-W1 image backup saved to `J:\DevDrive\qiv-deps\stage\pre-w1-cb568c0`; 21/21 switched non-soak gates + S0.4 isolated CLI boot checks passed on `7ce5fe1`.
- 2026-12-13: Correction for `604ccae` — `CI Gate` and `Windows x64 (clang-cl-debug)` failed on `604ccae` (`runs/49062747916`); fixed in `81c6a8e` (Catch2 thread guard, no-dialog CRT, `test_gfx_codecs.cpp` fix, CI step timeouts). All 11/11 hosted checks passed on `e4f30c5` (`runs/49072456868` & `runs/49072456856`).
- 2026-12-13: Fixed `[phase3][hw]` snapshot rotation aliasing in `f6c436b` (`host/tests/test_phase3_angle_triangle.cpp` only): 20/20 pre-fix RED, negative control (`--angle-step 6.2831853`) failed at line 324 (`15 > 5000`), 30/30 GREEN (`min_best_diff=76,079`), closed `FOLLOW-UPS.md` #16. Derived canonical 45-filter table programmatically (`sum=90`, `unique=90`), removed W0 special case from D16, updated master-plan command block to record-and-continue then throw at end. Ran all 43 non-soak filters on `f6c436b`: **42/43 PASS** (`87/88` tests, `5,308,638` asserts, `0` skips), **1 FAIL**: `[phase4][hw]` (`test_phase4_aosp_boot.cpp:525`, `boot_completed_sec=16.4941 < 15.0`, logged in `FOLLOW-UPS.md` #17 without modifying).
- 2026-12-13: Owner merged PR `#26` into `main` as `3efa9d1` (`b931781` passed 11/11 hosted checks, `runs/49102999694`) with `[phase4][hw]` open on purpose (unchanged product sources and image since `7ce5fe1`). Verified all 6 binary and staged-image hashes on `3efa9d1` without rebuilding, then ran Phase 4 Series A (5×, as-is: `5/5` PASS, `boot_completed_sec` `11.015 / 11.175 / 11.618 s`) and Series B (10×, quiet after `wsl --shutdown` + 60 s CPU `<10%`: `10/10` PASS, `boot_completed_sec` `10.908 / 11.123 / 11.404 s`), closing S0.1 as `done`. Split `FOLLOW-UPS.md` #17 (Phase 4 boot time) and #18 (`DeviceSet` vs `Vm` teardown audit across tests and product paths), noted Phase 3 late-first-frame gap on #16, added D16 machine-state, Phase 4 median tracking, and 5-of-5 quiet timing rerun rules, and opened the documentation-only PR (`docs/phase-7a5-w0-closeout`) closing S0.3.
- 2026-12-14: Completed W1 stories `S1.1` (`f4224f9`) through `S1.7` (`0fbc11b`, 11/11 hosted CI & CodeQL PASS `runs/49218576344`) on `feat/phase-7a5-w1-ownership` (Draft PR `#30`). Implemented `S1.8` guest probe modes (`QivTestApk`, `QivVkTestApk`), read-only host denial telemetry, `host/tests/test_phase7a5_hw.cpp` (`[phase7a5][hw][ownership]`, Tests 1–3), and updated D16 to 46 disjoint filters (`92 == 92 == 92`). Stopped before AOSP image rebuild and W1 hardware gate because `/mnt/wsl/aosp`, `/mnt/wsl/aosp-out`, and Docker Desktop are currently detached/stopped (since Phase 6I Series B `wsl --shutdown`).
- 2026-12-14: Owner remounted AOSP VHDXs and started Docker Desktop. Rebuilt guest kernel (`build/guest/bzImage`) and AOSP 16 development image (`out=/mnt/wsl/aosp-out`, `06:37`) into `..\qiv-deps\stage\aosp16-w1` (live `aosp16` untouched). Fixed two test-only assertions in `host/tests/test_phase7a5_hw.cpp` (`708f059`, 11/11 hosted CI & CodeQL PASS `runs/49226390792`). D16 Run 1 passed `43/44` with only `[phase6b][hw]~[gms]` failing on external `speed.cloudflare.com:80` throttling (confirmed directly on Windows host; logged as `FOLLOW-UPS.md` #19). After network recovery (`5/5` host 4 MiB downloads in `0.85–0.99 s`), stopped Docker Desktop + `wsl --shutdown` and ran Option 2 fresh D16 Run 2 on `708f059`: **44/44 PASS** (`90` unique `[hw]~[soak]` cases, `5,331,646` asserts, `0` skips, `2,456.9 s` wall; Phase 4 `boot_completed_sec=11.184 s` vs `11.123 s` median; `[phase7a5][hw][ownership]` `2/2` PASS). Closed `S1.8` as `done`, ticked `#8`, `#13`, `#22`, `#25` in `ISSUE-MAP.md`, archived evidence to `..\qiv-deps\evidence\phase7a5-w1-708f059`, updated PR `#30`, and stopped at the W1 owner review gate.
- 2026-12-14: Owner authorized merging PR `#29` (`192b2d3`) and PR `#30` (`9b36703`), closing `#8`/`#13`/`#22`/`#25` with evidence, deleting merged local/remote branches, promoting `aosp16-w1` -> `aosp16` (`userdata.ext4.img` untouched `9EA9CCE1...BD35`), saving `pre-w2-w1-9b36703`, and starting Wave 2 (`feat/phase-7a5-w2-vulkan`). Completed `S2.1` (`a2c45c6`), `S2.2` (`3201015`, 11/11 hosted CI `runs/49276951643`), `S2.3` (`55adbc1`), `S2.4` (`bc5b14c`; test-only `w2_dispatch` reply-span UAF fixed in `9ea85e1`), `S2.5` across 3 commits (`15ec919`, `9ea85e1`, `089a196`, 11/11 hosted CI `runs/49292585845`), `S2.6` (`9596c30`, semaphore state & stall guard + Lavapipe section 4d), `S2.7` (`0a6fcff`, 11/11 hosted CI & CodeQL `runs/49304371376` / `runs/49304371375`), `S2.8` (`a096b04`, honest Vulkan 1.2 cap, mandatory 1.1/1.2 feature backing incl. `separateDepthStencilLayouts` & `subgroupBroadcastDynamicId`, protocol v4, `vk12`/`vk11`/`angle` SKUs, neutral `"QivPlayer"` driver identity, Lavapipe section 4e), `S2.10` (`294fbc1`, GPU process boundary design, 11/11 hosted CI PASS), and split `S2.9` per W2 splitting rule into `S2.9a` (wire recorder, Lavapipe fixture & initial seeds, validation oracle harness, PR CI Step 8/8, and triage of 16 real bug classes incl. 2 host driver SEGVs, 1 12 GiB OOM DoS, and 1 SyncThread publication race, 0 waivers; `141,980` execs in 60s at `2,327 exec/s`) and `S2.9b` (live test-APK seed recording & `-merge=1` minimization after W2 image rebuild on owner go).
