<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 Proof Gate Evidence (`S6.1`–`S6.5`)

This document binds the final Phase 7A.5 proof evidence (`S6.1` dEQP-VK subset, `S6.2` three real Vulkan apps, `S6.3` Lavapipe+VVL oracle fuzz budget and coverage, `S6.4` full gates across both image flavours and clean Windows packaging, and `S6.5` `D2` recommendation) to exact commits, image manifests, host binaries, and archived logs outside the repository (`J:\DevDrive\qiv-deps\evidence\phase7a5-w6-*`).

Per decision **D14**, no raw crashing fuzz inputs, sanitizer dumps, third-party app wire recordings, or third-party screenshots are committed to this public repository.

---

## Provenance & Commit Chain

| Commit | Scope | Role in Wave 6 Proof |
|---|---|---|
| `f4dfd5498a68a06c72c0f234f26f3872ed3591fc` (`f4dfd54`) | Final `guest/`, `common/`, `host/gfx/vulkan_*`, and `guest/tests/fuzz_corpus/` head (`repo_dirty=false`) | Built both hardened kernels (`dev` + `shipping`) and both AOSP 16 images (`aosp16-w6-dev` + throwaway-signed `aosp16-w6-user-dryrun`); ran **`S6.1`**, **`S6.2`**, and **`S6.3`** (`8.41` CPU-h oracle + `0.54` CPU-h fast + line coverage). Zero files under `guest/`, `common/`, or `host/gfx/vulkan_*` changed after `f4dfd54`. |
| `1a02df9b4fedd3893d3cd2c110872bcc28625dbe` (`1a02df9`) | Test-only (`host/tests/test_phase7a5_hw.cpp`) | Probed non-WinNAT-excluded private ADB loopback ports (`25419`/`25420`) and added `QIV_TEST_APKS_DIR` fallback for `[phase7a5][hw][audio]` on `user` shipping stages. Passed 11/11 hosted CI & CodeQL. |
| `ca816311126994ee6d8eac5f3e52f8e486bea355` (`ca81631`) | Host ASG shutdown fix (`host/devices/qiv_asg.cpp`, `host/tests/test_qiv_asg.cpp`) | Fixed a 4-thread shutdown deadlock in `QivAsgDevice::stop()` exposed during laptop soak teardown (signaling live contexts before joining `dispatcher_thread_`). Passed 11/11 hosted CI & CodeQL, **19/19** `user-dryrun` + `shipping` kernel gate, and **49/51** quiet 51-filter D16 `dev` gate (exposing a deferred D3D11 handle leak in headless laptop soak and `+0.015%` idle jitter on `[phase5][hw]`). |
| `5906407783db606a5096ce905f8199203b28b373` (`5906407`) | **Final Wave 6 code head** (`host/gfx/angle_backend.{hpp,cpp}`, `host/tests/test_angle_backend.cpp`) | Fixed deferred D3D11 UI & ANGLE handle destruction in `AngleBackend::release_slot()` (`RED +120 -> GREEN -1` handles across 40 surface cycles without `Present()`). Passed **11/11** hosted CI & CodeQL, pre-W1 manifest refusal, clean Windows Release package (`#15`), and owner-approved quiet-state targeted re-verification (`5/5` PASS: `[angle][hw]`, `[phase3][hw]`, `[phase5][hw]`, `[hw][laptop][soak]` `handles 825->806 (-19)`, `[hw][desktop][soak]` `p99=3.60 ms`, `handles 1075->1070 (-5)`). |

**Owner-approved gate scope notes:**
1. **`QIV_SOAK_MINUTES=15`** per soak filter (15 min Laptop + 15 min Desktop = 30 min total soak) approved by the owner instead of 120 min each.
2. **Carry-forward of `f4dfd54` (`S6.1`/`S6.2`/`S6.3`/both images) and `ca81631` (49/51 `dev` filters + 19/19 `user-dryrun` filters)** across the 19-line `AngleBackend` handle-flush fix in `5906407`, paired with full 11/11 hosted CI, fresh Release package (`#15`), pre-W1 refusal, and 5-filter quiet targeted re-verification on `5906407`, approved explicitly by the owner.

### Frozen Phase 7A.5 ABI & Image Manifests

| Artifact | Path (outside repo) | SHA-256 |
|---|---|---|
| `dev` `IMAGE_MANIFEST.json` (`f4dfd54`, `repo_dirty=false`) | `..\qiv-deps\stage\aosp16-w6-dev\IMAGE_MANIFEST.json` | `4831e5fc5fe4b75e5fc4f285761df2352fa0311758f0477c0d3fb46a1126143b` |
| `dev` `system.erofs.img` | `..\qiv-deps\stage\aosp16-w6-dev\system.erofs.img` | `7694274e6afc4e249b36cf7458a31427224a82f95cf62aef34a244e8bdde9944` |
| `dev` `vendor.erofs.img` | `..\qiv-deps\stage\aosp16-w6-dev\vendor.erofs.img` | `a147e24ee5ff54574856c1a21fa670d31350d21a35356ad13bdc7dad31ad7e01` |
| `dev` `android-ramdisk.cpio.gz` | `..\qiv-deps\stage\aosp16-w6-dev\android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `dev` `bzImage` (`6.1.193`, config `d8a6808a...`) | `build\guest\bzImage` | `498ee6401b7792853e34ce551ba81b7804199899a04879a767746949e052ebf6` |
| `shipping` `IMAGE_MANIFEST.json` (`f4dfd54`, `throwaway-dryrun`) | `..\qiv-deps\stage\aosp16-w6-user-dryrun\IMAGE_MANIFEST.json` | `9f41368eb6f25114a6f770f8ec983a21f59f729c3f864996d98e926fbebe0838` |
| `shipping` `system.erofs.img` | `..\qiv-deps\stage\aosp16-w6-user-dryrun\system.erofs.img` | `0dbd75392c47ac7b4910ca565b632caf09320c587920a06367b54b87c87b2e16` |
| `shipping` `vendor.erofs.img` | `..\qiv-deps\stage\aosp16-w6-user-dryrun\vendor.erofs.img` | `03dfb4efb67c8c94a21e46ec79ea4e4eae5843a950a75485539f4e87836ea0f4` |
| `shipping` `android-ramdisk.cpio.gz` | `..\qiv-deps\stage\aosp16-w6-user-dryrun\android-ramdisk.cpio.gz` | `95326bdf4ea38473f07bf3e086571e207dbf99887b5f9331a3a1847cdba069d4` |
| `shipping` `bzImage` (`6.1.193`, config `1ca7662a...`) | `..\qiv-deps\stage\kernel-w6-shipping\bzImage` | `3fd2b38cf0124051f5647923a44c762171f264a5512487d06288aa91a832fbb8` |
| `5906407` RelWithDebInfo `qivplayer.exe` | `build\clang-cl-relwithdebinfo\host\app\qivplayer.exe` | `fc9e87a009e67ce35111201ffe811f338d1d9910d63789079ebea46c2ccf7373` |
| `5906407` RelWithDebInfo `qiv_host_tests.exe` | `build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe` | `ac78920122686d97f1f45464fc2c8de1c4fc753e12cc33a652a8a1c8a86f1377` |
| `5906407` Release `qivplayer.exe` | `build\clang-cl-release\host\app\qivplayer.exe` | `d505fca0dbb6546d5be971b7f44207895d7d38328251a908d186c407b0376523` |
| `5906407` Release `qiv_host_tests.exe` | `build\clang-cl-release\host\tests\qiv_host_tests.exe` | `7e2d266b1a83ae13532ae50e09b74bafd57294c06d025452972d11586df349c0` |
| **Frozen ABI (`IMAGE_MANIFEST.json`)** | `asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12`, `render_control_sha256=b88860b288254e44c32025a48db300898b0a33c531bda9016d3928014b20418a` | — |

---

## S6.1: dEQP-VK Subset (`#9`)

- **Commit:** `f4dfd5498a68a06c72c0f234f26f3872ed3591fc` (`f4dfd54`)
- **Image manifest (`dev`):** `4831e5fc5fe4b75e5fc4f285761df2352fa0311758f0477c0d3fb46a1126143b` (`aosp16-w6-dev`)
- **dEQP source:** Built directly from `/mnt/wsl/aosp/src/external/deqp` at the same AOSP 16 tree revision (`aosp_manifest_sha256=b9bddab0...3025`) — no prebuilt dEQP downloaded.
- **Host GPU & Driver:** `NVIDIA GeForce RTX 3060` (Driver `621.47` / WDDM `32.0.16.2147`)
- **Guest Vulkan state:** `ro.boot.product.vendor.sku=vk12`, `apiVersion=1.2.0` (`4202496`), `deviceName="QivPlayer Virtual Vulkan GPU"`, `driverName="QivPlayer"`, `conformanceVersion=0.0.0.0`.
- **Host health during run:** `0` stderr lines (`qivplayer.stderr.log` = `0 B`), `0` poisoned sessions, SurfaceFlinger alive post-run (`surfaceflinger-post.txt` verified).
- **dEQP level feature note:** No `android.software.vulkan.deqp.level` feature XML is declared on the strength of this subset (`FOLLOW-UPS.md` #9).
- **Archived logs:** `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-f4dfd54\s61\` (`deqp-info.qpa`, `deqp-smoke.qpa`, `deqp-subset-summary.json`, `guest-logcat.txt`).

### Group Summary

| Group | Pattern | Total | Pass | NotSupported | Fail | Notes |
|---|---|---:|---:|---:|---:|---|
| `info` | `dEQP-VK.info.*` | 19 | **17** | 2 | **0** | **`dEQP-VK.info.device_mandatory_features`: Pass** |
| `smoke` | `dEQP-VK.api.smoke.*` | 6 | **6** | 0 | **0** | All 6 Vulkan smoke cases pass on host driver |

### Per-Case Results

| Test Case | Status | Explanation (for non-Pass) |
|---|---|---|
| `dEQP-VK.info.build` | **Pass** | — |
| `dEQP-VK.info.device` | **Pass** | — |
| `dEQP-VK.info.platform` | **Pass** | — |
| `dEQP-VK.info.memory_limits` | **Pass** | — |
| `dEQP-VK.info.physical_devices` | **Pass** | — |
| `dEQP-VK.info.physical_device_groups` | **Pass** | — |
| `dEQP-VK.info.instance_layers` | **Pass** | — |
| `dEQP-VK.info.instance_extensions` | **Pass** | — |
| `dEQP-VK.info.instance_extension_device_functions` | **Pass** | — |
| `dEQP-VK.info.device_features` | **Pass** | — |
| `dEQP-VK.info.device_properties` | **Pass** | — |
| `dEQP-VK.info.device_queue_family_properties` | **Pass** | — |
| `dEQP-VK.info.device_memory_properties` | **Pass** | — |
| `dEQP-VK.info.device_layers` | **Pass** | — |
| `dEQP-VK.info.device_extensions` | **Pass** | — |
| `dEQP-VK.info.device_no_khx_extensions` | **Pass** | — |
| `dEQP-VK.info.device_memory_budget` | `NotSupported` | Expected: `VK_EXT_memory_budget` is not advertised by `vulkan.qiv.so`. |
| **`dEQP-VK.info.device_mandatory_features`** | **Pass** | **Mandatory Vulkan 1.2 feature gate passed without waiver.** |
| `dEQP-VK.info.device_group_peer_memory_features` | `NotSupported` | Expected: requires a multi-GPU device group (`physicalDeviceCount >= 2`). |
| `dEQP-VK.api.smoke.create_sampler` | **Pass** | — |
| `dEQP-VK.api.smoke.create_shader` | **Pass** | — |
| `dEQP-VK.api.smoke.triangle` | **Pass** | — |
| `dEQP-VK.api.smoke.asm_triangle` | **Pass** | — |
| `dEQP-VK.api.smoke.asm_triangle_no_opname` | **Pass** | — |
| `dEQP-VK.api.smoke.unused_resolve_attachment` | **Pass** | — |

---

## S6.2: Three Real Third-Party Vulkan Apps (`#9`)

- **Commit:** `f4dfd5498a68a06c72c0f234f26f3872ed3591fc` (`f4dfd54`)
- **Image manifest (`dev`):** `4831e5fc5fe4b75e5fc4f285761df2352fa0311758f0477c0d3fb46a1126143b` (`aosp16-w6-dev`, `--gfx-backend vulkan`, `sku=vk12`)
- **Host GPU & Driver:** `NVIDIA GeForce RTX 3060` (Driver `621.47` / WDDM `32.0.16.2147`)
- **Host health across all 3 runs:** `0` stderr lines (`qivplayer.stderr.log` = `0 B`), `0` poisoned sessions, all 6 mid+end screenshots verified visually and kept outside Git at `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-f4dfd54\s62\screenshots\` (for owner visual inspection on PR `#38`, not committed per D14).
- **Root-cause bugs fixed while bringing up S6.2 (no replacements needed):**
  - `10a6fa9`: Vulkan barrier generic access masks (`VK_ACCESS_MEMORY_READ/WRITE_BIT`), `E5B9G9R9` shared-exponent sampling, and shadow-buffer upload coalescing.
  - `c0f620b`: host depth-stencil resolve modes (`VkPhysicalDeviceDepthStencilResolveProperties`) and `VkImageViewUsageCreateInfo` `pNext` forwarding.

| App | Source, Version & Licence | ABI | Requested `apiVersion` & Enabled Extensions | Commit & Image | Result (60 s live + co-app) | Notes |
|---|---|---|---|---|---|---|
| **Sascha Willems Vulkan Examples (`gears`)** (`de.saschawillems.vulkanGears`) | GitHub `SaschaWillems/Vulkan` (`sascha-gears-arm64.apk`, `1,787,617 B`, **MIT**) | `arm64-v8a` (Digitalis ARM64 + Vulkan proxy) | `apiVersion 1.0` (`VK_KHR_surface`, `VK_KHR_android_surface`, `VK_KHR_swapchain`) | `f4dfd54` / `aosp16-w6-dev` | **PASS** (`12/12` 5 s alive checks; `0` host stderr; co-app `2,465` frames, `avg_ms=26`) | Crisp rotating 3D gears at `1.13 ms/frame (888 fps)` on `QivPlayer Virtual Vulkan GPU`; mid/end screenshots verified (`sascha_gears_{mid,end}.png`). |
| **Godot Engine Material Testers 3D** (`org.godotengine.materialtesters`) | Godot Engine `v4.8.stable.official.6b1d9928d` demo (`godot-material-testers-vulkan.apk`, `232,035,343 B`, **MIT**) | `arm64-v8a` (Digitalis ARM64 + Vulkan proxy) | `Vulkan 1.2.0 - Forward Mobile` (`VK_KHR_surface`, `VK_KHR_android_surface`, `VK_KHR_swapchain`, Vulkan 1.2 core features) | `f4dfd54` / `aosp16-w6-dev` | **PASS** (`12/12` 5 s alive checks; `0` host stderr; co-app `2,495` frames, `avg_ms=26`) | Crisp PBR material orbs (chrome/plastic/wood/reflection probes) rendered on `QivPlayer Virtual Vulkan GPU`; mid/end screenshots verified (`godot_material_testers_{mid,end}.png`). |
| **Khronos `Vulkan-Samples` (`swapchain_images` / Sponza)** (`com.khronos.vulkan_samples`) | GitHub `KhronosGroup/Vulkan-Samples` (`khronos-vulkan-samples.apk`, `118,828,361 B`, **Apache-2.0**) | `arm64-v8a` (Digitalis ARM64 + Vulkan proxy) | `apiVersion 1.1`; instance: `VK_KHR_get_physical_device_properties2`, `VK_KHR_surface`, `VK_KHR_android_surface`; device: `VK_KHR_get_memory_requirements2`, `VK_KHR_dedicated_allocation`, `VK_KHR_swapchain` | `f4dfd54` / `aosp16-w6-dev` | **PASS** (`12/12` 5 s alive checks; `0` host stderr; co-app `2,480` frames, `avg_ms=26`) | Full Sponza Palace scene at `2.2 ms` Triple Buffering on `QivPlayer Virtual Vulkan GPU`; mid/end screenshots verified (`khronos_vulkan_samples_{mid,end}.png`). |

---

## S6.3: Fuzz Budget & Coverage (`#6`)

- **Budget method used:** **Local WSL2 8+ CPU-hours on workstation** on the final Vulkan/decoder commit **`f4dfd5498a68a06c72c0f234f26f3872ed3591fc`** (`f4dfd54`; zero changes to `common/generated/vk/`, `host/gfx/vulkan_*`, or `guest/tests/fuzz_corpus/` after `f4dfd54`).
- **Compiler & Validation Stack:** Ubuntu Clang `21.1.8`, Mesa Lavapipe (`lvp_icd.json`), `VK_LAYER_KHRONOS_validation`, ASan+UBSan, `QIV_VK_WAIVED_VUIDS_FILE=guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt` (**empty — 0 waivers**).
- **Archived evidence:** `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-f4dfd54\s63\` (`s63_summary.json`, `oracle_replay.log`, `oracle_worker_stats.txt`, `fast_worker_stats.txt`, `coverage_summary.md`).

### Fuzz Budget Statistics (`f4dfd54`)

| Target | Start UTC | End UTC | Wall (s) | Workers | CPU-hours | Total Units Executed | New Units Added | Max Worker RSS | Findings |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| `fuzz_vulkan_wire_oracle` (Lavapipe + VVL + real `VulkanSyncThread` + 0-leak asserts) | `2026-12-17T16:25:11Z` | `2026-12-17T17:01:13Z` | 2,162 | 14 | **8.41** | **50,022,070** | 156,865 | 760 MiB | **0** |
| `fuzz_vulkan_wire` (Fast ASan + UBSan) | `2026-12-17T17:01:13Z` | `2026-12-17T17:05:14Z` | 241 | 8 | **0.54** | **33,849,279** | 32,128 | 471 MiB | **0** |

Sample `libFuzzer` worker statistics lines (`fuzz-0.log`):
- Oracle: `Done 3519495 runs in 2101 second(s)` / `stat::number_of_executed_units: 3519495` / `stat::average_exec_per_sec: 1675` / `stat::new_units_added: 11149`
- Fast: `Done 4264704 runs in 241 second(s)` / `stat::number_of_executed_units: 4264704` / `stat::average_exec_per_sec: 17695` / `stat::new_units_added: 3966`

### Findings & Line Coverage (`f4dfd54`)

- **Cumulative Oracle Findings (`S2.9`–`S6.3`, full 106-row ledger in `docs/plans/phase-7a5/PROGRESS.md`):** **`106` fixed**, **`0` open**, **`0` waiver proposed**, **`0` waived** (`WAIVED_VUIDS.txt` empty).
- **Checked-in corpus:** **`117` files** (`12` seeds + `105` fixed regressions; `tools/check_hygiene.py` verified every file `<= 256 KiB` and total seeds `<= 8 MiB`).
- **LLVM Source-Based Line Coverage (`tools/fuzz_coverage.sh`, zero code excluded):**

| Source File | Line Coverage | Target | Status |
|---|---:|---:|---|
| `host/gfx/vulkan_wire_decoder.cpp` | **73.75%** | >= 70.0% | **PASS** |
| `host/gfx/vulkan_cmd_replay.cpp` | **71.11%** | >= 70.0% | **PASS** |
| `host/gfx/vulkan_resource_table.cpp` | **69.79%** | *(informational)* | Reported |

---

## S6.4: Full Gates on Final Head, Both Flavours (all)

### 1. Hosted CI, ASan (D15), CodeQL & Local Build (`5906407`)

| Check | Result | Commit | Evidence / Job Link |
|---|---|---|---|
| `CI Gate` | **pass** (`2s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155316666456` |
| **`Windows x64 ASan & Clang-Tidy` (D15)** | **pass** (`18m42s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270594` |
| `Windows x64 (clang-cl-debug)` | **pass** (`8m18s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270662` |
| `Windows x64 (clang-cl-relwithdebinfo)` | **pass** (`7m16s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270540` |
| `Windows x64 (clang-cl-release)` | **pass** (`5m7s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270700` |
| `Linux C11/C++23 ABI & ASan/UBSan` | **pass** (`7m14s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270612` |
| `Linux 6.1 Guest Kernel, QIV Drivers & Initramfs` | **pass** (`6m4s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304270607` |
| `Hygiene, ShellCheck, PSScriptAnalyzer & Gitleaks` | **pass** (`23s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304157727` |
| `Detect Changed Paths` | **pass** (`5s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125247/job/155304157041` |
| `CodeQL (C/C++ Windows x64)` | **pass** (`14m26s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/actions/runs/50344125393/job/155304156661` |
| `CodeQL` | **pass** (`3s`) | `5906407` | `https://github.com/redwan-cse/QivPlayer/runs/155313562052` (`0` open alerts) |
| Local `clang-cl-relwithdebinfo -WarningsAsErrors` + `~[hw]` | **pass** | `5906407` | `174` cases / `107,724` asserts / `fail=0` / `skip=0` (JUnit) |
| Local `clang-cl-release -WarningsAsErrors` + `~[hw]` | **pass** | `5906407` | `107,650` asserts / `fail=0` / `skip=0` (JUnit) |
| Local `clang-tidy` (`clang-cl-relwithdebinfo`, D15) | **pass** | `5906407` | `0` warnings on modified `host/gfx/angle_backend.cpp` (`58/58` clean on `f4dfd54`, hosted `Windows x64 ASan & Clang-Tidy` ran full repo `0` warnings on `5906407`) |
| Local `tools/check_hygiene.py` & `check_actions_pinned.py` | **pass** | `5906407` | `spdx_files=146, lf_files=24, fuzz_corpus_files=117, adb_loopback_verified=1`; `workflow_uses=19, cmake_git_tags=5, docker_froms=1` |
| Local WSL2 `tools/ci_linux_check.sh` | **pass** (`8/8`) | `f4dfd54` | Passed on `f4dfd54`; zero Linux-compiled files modified in `1a02df9`/`ca81631`/`5906407`, and hosted `Linux C11/C++23 ABI & ASan/UBSan` passed on `5906407` (`7m14s`) |
| Local Windows `clang-cl-asan` execution | `not run` (D15) | `5906407` | Local LLVM 19.1.5 `interception_win` startup crash on Win11 26H2 (`FOLLOW-UPS.md` #15); verified via hosted `Windows x64 ASan & Clang-Tidy` (`pass`) |

### 2. Development Flavour — Quiet-State 51-Filter D16 Hardware Gate Including 15m Soak

- **D16 Completeness Check (`5906407`):** `qiv_host_tests.exe "[hw]" --list-tests` = **`101`**, sum across `51` disjoint filters = **`101`**, unique names = **`101`** (`0` overlaps, `0` missing; `174` `~[hw]` + `101` `[hw]` = `275` total tests).
- **Machine State (Full 51-filter quiet run on `ca81631`, `2026-12-18 21:08:28 +06:00`):** `12/12` consecutive 5 s windows `<10%` CPU (`61.3 s` wait, avg `6.78%`); Power `Online (AC, NoSystemBattery)` `Balanced`; RAM `30.36 GiB` free / `63.92 GiB`; `Docker: none`; `vmmemWSL`: stopped (`vmmem` `0 MiB`, `vmmemCmZygote` `0 MiB` WS / `834.4 MiB` priv); Disk `C:=146.15 GiB`, `J:=146.20 GiB`; `ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED` held; `hash_diffs=0`.
- **Machine State (Targeted quiet re-verification on `5906407`, `2026-12-18 23:03:46 +06:00`):** `12/12` consecutive 5 s windows `<10%` CPU (`61.1 s` wait, avg `6.41%`); Power `Online (AC, NoSystemBattery)` `Balanced`; RAM `35.56 GiB` free / `63.92 GiB`; `Docker: none`; `vmmemWSL`: stopped; Disk `C:=145.94 GiB`, `J:=146.04 GiB`; `ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED` held; `hash_diffs=0`.
- **Phase 4 Boot Metric vs D16 Series B Quiet Median (`11.123 s`):** `first_frame_sec = 6.410 s`, **`boot_completed_sec = 14.502 s`** (`+3.379 s` vs `11.123 s` median, `< 15.0 s` limit, `halt_exits = 0`, `readbacks = 0`).
- **Soak Summary (`5906407`, owner-approved `QIV_SOAK_MINUTES=15`, `ES_DISPLAY_REQUIRED`, `0` reruns):**
  - **Laptop 4 GB Cap (`[hw][laptop][soak]`, 1280x720@240, 15 min, `67` samples):** **PASS** — `peak_rss = 1237.03 MiB` (`< 3686 MiB`), `peak_commit = 1457.98 MiB`, `slabs = 16 -> 10` (reclaim verified), **`handles = 825 -> 806` (`-19` growth, `<= 96`)**, **`idle_cpu = 0.000%` (`< 1.0%`)**, `readbacks = 0`, `hlt = 0`, clean teardown (`963.3 s`).
  - **Desktop 1440p@120Hz (`[hw][desktop][soak]`, 2560x1440@120Hz Vulkan 1.2 + ANGLE zero-copy, 15 min, `62` samples):** **PASS** — `peak_rss = 2288.76 MiB`, `peak_commit = 3427.11 MiB`, `slabs = 32 -> 32`, **`handles = 1075 -> 1070` (`-5` growth, `<= 96`)**, **`peak_p99_ms = 3.60 ms` (`<= 20.0 ms`)**, **`idle_cpu = 0.586%` (`< 1.0%`)**, `readbacks = 0`, `hlt = 0`, clean teardown (`963.7 s`).

| # | Filter | Final Status | Verified Commit | Cases | Skips | Asserts | Time (s) | Notes |
|---:|---|---|---|---:|---:|---:|---:|---|
| 01 | `[phase7a][hw]` | **PASS** | `ca81631` | 11 | 0 | 33,811 | 94.9 |  |
| 02 | `[phase5][hw]` | **PASS** | **`5906407`** | 1 | 0 | 71 | 90.9 | Re-verified on `5906407` after `ca81631` hit `idle_cpu=1.015%` |
| 03 | `[phase6h][gpu][hw]` | **PASS** | `ca81631` | 1 | 0 | 322 | 596.8 |  |
| 04 | `[phase6g][multiwindow][hw]` | **PASS** | `ca81631` | 1 | 0 | 21 | 22.3 |  |
| 05 | `[angle][hw]` | **PASS** | **`5906407`** | 13 | 0 | 12,796 | 3.8 | Includes new D3D11 deferred-handle flush test (`growth=-1`) |
| 06 | `[vulkan][hw]~[phase7a]~[phase7a5]` | **PASS** | `ca81631` | 3 | 0 | 137 | 1.3 |  |
| 07 | `[d3d11][hw]` | **PASS** | `ca81631` | 2 | 0 | 31 | 0.7 |  |
| 08 | `[interop][hw]` | **PASS** | `ca81631` | 2 | 0 | 19 | 0.6 |  |
| 09 | `[cache][hw]` | **PASS** | `ca81631` | 2 | 0 | 34 | 1.0 |  |
| 10 | `[transcode][hw]` | **PASS** | `ca81631` | 3 | 0 | 37,271 | 0.8 |  |
| 11 | `[whpx][hw]` | **PASS** | `ca81631` | 2 | 0 | 20 | 0.1 |  |
| 12 | `[vm][hw]` | **PASS** | `ca81631` | 2 | 0 | 15 | 0.2 |  |
| 13 | `[qiv_bus][hw]` | **PASS** | `ca81631` | 4 | 0 | 47 | 0.2 |  |
| 14 | `[slab][hw]` | **PASS** | `ca81631` | 4 | 0 | 115 | 1.3 |  |
| 15 | `[blk][hw]` | **PASS** | `ca81631` | 2 | 0 | 1,606 | 0.5 |  |
| 16 | `[adb][hw]~[phase7a5]` | **PASS** | `ca81631` | 3 | 0 | 92 | 5.4 |  |
| 17 | `[asg][hw]` | **PASS** | `ca81631` | 4 | 0 | 5,243,637 | 1.8 | Includes `QivAsgDevice::stop()` deadlock regression test |
| 18 | `[balloon][hw]` | **PASS** | `ca81631` | 2 | 0 | 43 | 2.6 |  |
| 19 | `[touch][hw]` | **PASS** | `ca81631` | 2 | 0 | 49 | 2.3 |  |
| 20 | `[audio][hw]~[phase7a5]` | **PASS** | `ca81631` | 2 | 0 | 22 | 4.3 |  |
| 21 | `[net][hw]~[audio]~[phase7a5]` | **PASS** | `ca81631` | 2 | 0 | 343 | 4.1 |  |
| 22 | `[wifi][hw]` | **PASS** | `ca81631` | 1 | 0 | 12 | 4.1 |  |
| 23 | `[kernel][hw]` | **PASS** | `ca81631` | 1 | 0 | 21 | 3.3 |  |
| 24 | `[phase1][hw]` | **PASS** | `ca81631` | 1 | 0 | 12 | 5.7 |  |
| 25 | `[phase2][hw]` | **PASS** | `ca81631` | 1 | 0 | 278 | 23.1 |  |
| 26 | `[phase3][hw]` | **PASS** | **`5906407`** | 1 | 0 | 35 | 1.1 | Re-verified on `5906407` |
| 27 | `[phase4][hw]` | **PASS** | `ca81631` | 1 | 0 | 52 | 96.5 | `first_frame=6.410 s`, `boot_completed=14.502 s` vs `11.123 s` median |
| 28 | `[phase6a][hw]~[gms]` | **PASS** | `ca81631` | 1 | 0 | 59 | 96.3 |  |
| 29 | `[phase6a][gms][hw]` | `ALLOW_SKIP` | `ca81631` | 1 | 1 | 0 | 0.1 | D16 allow-listed: no `gms_overlay.ext4.img` in candidate stage |
| 30 | `[phase6b][hw]~[gms]` | **PASS** | `ca81631` | 1 | 0 | 70 | 104.0 |  |
| 31 | `[phase6b][gms][hw]` | `ALLOW_SKIP` | `ca81631` | 1 | 1 | 0 | 0.1 | D16 allow-listed: no `gms_overlay.ext4.img` in candidate stage |
| 32 | `[phase6d][multires][hw]` | **PASS** | `ca81631` | 6 | 0 | 135 | 312.2 |  |
| 33 | `[phase6e][media][hw]` | **PASS** | `ca81631` | 1 | 0 | 26 | 77.0 |  |
| 34 | `[phase6e][storage][hw]` | **PASS** | `ca81631` | 1 | 0 | 31 | 76.0 |  |
| 35 | `[phase6e][reboot][hw]` | **PASS** | `ca81631` | 1 | 0 | 31 | 94.7 |  |
| 36 | `[phase6e][identity][hw]` | **PASS** | `ca81631` | 1 | 0 | 24 | 56.2 |  |
| 37 | `[phase6f][gpu_text][hw]` | **PASS** | `ca81631` | 1 | 0 | 131 | 318.0 |  |
| 38 | `[phase6f][identity][hw]` | **PASS** | `ca81631` | 1 | 0 | 23 | 55.8 |  |
| 39 | `[phase6f][storage][hw]` | **PASS** | `ca81631` | 1 | 0 | 32 | 78.2 |  |
| 40 | `[phase6f][media][hw]` | **PASS** | `ca81631` | 1 | 0 | 29 | 64.0 |  |
| 41 | `[phase6g][tabs][hw]` | **PASS** | `ca81631` | 1 | 0 | 22 | 74.5 |  |
| 42 | `[phase6h][compat][hw]` | **PASS** | `ca81631` | 1 | 0 | 61 | 124.1 |  |
| 43 | `[phase6h][camera][hw]` | **PASS** | `ca81631` | 2 | 0 | 52 | 74.2 |  |
| 44 | `[phase7a5][hw][ownership]` | **PASS** | `ca81631` | 2 | 0 | 121 | 86.1 |  |
| 45 | `[phase7a5][hw][vulkan]` | **PASS** | `ca81631` | 2 | 0 | 136 | 236.8 |  |
| 46 | `[phase7a5][hw][audio]` | **PASS** | `ca81631` | 1 | 0 | 32 | 102.1 |  |
| 47 | `[phase7a5][hw][features]` | **PASS** | `ca81631` | 1 | 0 | 57 | 150.7 |  |
| 48 | `[phase7a5][hw][net]` | **PASS** | `ca81631` | 1 | 0 | 28 | 112.2 |  |
| 49 | `[phase7a5][hw][adb]` | **PASS** | `ca81631` | 1 | 0 | 22 | 54.1 |  |
| 50 | `[hw][laptop][soak]` | **PASS** | **`5906407`** | 1 | 0 | 44 | 963.3 | 15m soak: `peak_rss=1237.0 MiB`, `slabs 16->10`, `handles 825->806 (-19)`, `idle=0.000%` |
| 51 | `[hw][desktop][soak]` | **PASS** | **`5906407`** | 1 | 0 | 25 | 963.7 | 15m soak: `peak_rss=2288.8 MiB`, `p99=3.60 ms`, `handles 1075->1070 (-5)`, `idle=0.586%` |

### 3. Shipping Flavour (`user-dryrun` + `shipping` Kernel)

- **Signing status (D8):** Built with **throwaway dry-run keys** (`signing.kind = "throwaway-dryrun"`, keys wiped on container exit) because real owner release keys are kept outside the repository/CI per decision D8. `tools/scan_image_certs.py` passed with **`0` violations** (`scanned_apks=105, scanned_apexes=64, test_x509=89, test_avbpubkeys=59`). Real release-key signing remains an owner step (`#10`).
- **Commit verified:** `ca81631` (19/19 PASS, `690.7 s`, `dev` `bzImage` verified restored byte-identically; archived at `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-ca81631\s64_user\`).
- **Root-requiring Android gates:** `[phase4][hw]`, `[phase5][hw]`, `[phase6a..6h]` root suites, `[phase7a][hw]`, `[phase7a5][hw][vulkan]`, and `[soak]` are **`not run: needs root on user image`** (cleanly skipped via `read_stage_image_flavour` / `adb root` refusal on `user` builds, verified on `[phase5][hw]` `rc=4, skip=1`).

| Group | Filters Passed (19 / 19 PASS) | Result | Time (s) |
|---|---|---|---:|
| Linux 6.1 `shipping` kernel (`10` filters) | `[asg][hw]`, `[balloon][hw]`, `[touch][hw]`, `[audio][hw]~[phase7a5]`, `[net][hw]~[audio]~[phase7a5]`, `[wifi][hw]`, `[kernel][hw]` (KASLR + hardened `.config`), `[phase1][hw]`, `[phase2][hw]`, `[phase3][hw]` | **10 / 10 PASS** (`5,244,462` asserts, `0` skips) | 52.1 |
| Non-root `user-dryrun` AOSP (`6` filters) | `[phase6f][identity][hw]`, `[phase6g][tabs][hw]`, `[phase7a5][hw][audio]` (`QIV_TEST_APKS_DIR`), `[phase7a5][hw][features]` (`angle=56`/`vk12=59`), `[phase7a5][hw][net]`, `[phase7a5][hw][adb]` | **6 / 6 PASS** (`184` asserts, `0` skips) | 548.8 |
| Mixed host+guest (`2` filters) | `[phase7a5][hw][ownership]` (`30` asserts, `1` root-only skip), `[phase6h][camera][hw]` (`19` asserts, `1` root-only skip) | **2 / 2 PASS** | 89.5 |
| Root-skip preflight (`1` filter) | `[phase5][hw]` (`rc=4`, `skip=1`, `not run: needs root on user image`) | **1 / 1 PASS** | 0.1 |

### 4. Project Limits (Both Flavours), Pre-W1 Refusal & Clean Windows Release Package (`#15`)

- **Project limits on both `dev` and `user-dryrun`:** `SELinux Enforcing` (`getenforce == Enforcing`) with `0` QivPlayer AVCs outside negative tests; settled idle host CPU `< 1.0%` (`0.000%` laptop soak, `0.586%` desktop soak, `0.000%` kernel); `0` HLT exits; `0` presentation CPU readbacks.
- **Pre-W1 Image Manifest Refusal (`5906407` `qivplayer.exe`, `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-5906407\s64_prew1\`):**
  1. Missing `IMAGE_MANIFEST.json`: `[QivBoot] Startup failed: Failed preparing Android launch plan: This Android image is missing IMAGE_MANIFEST.json in <dir>. Rebuild or restage the Android image matching this QivPlayer build.`
  2. Edited manifest (`abi.asg = 1`): `[QivBoot] Startup failed: Failed preparing Android launch plan: This Android image does not match this QivPlayer build: the graphics control ring version is 1 in the image (built from f4dfd5498a68a06c72c0f234f26f3872ed3591fc), and this build needs 2.`
- **Clean Windows Release Package (`#15`, `5906407`, `J:\DevDrive\qiv-deps\evidence\phase7a5-w6-5906407\s64_pkg\`):**
  - Package: `QivPlayer-0.1.0-w6-5906407-win-x64-unsigned.zip` (SHA-256 `6218181886584bf0eed31cc176a57be953d220d3f1822c13f9367e927d3fc367`), `PACKAGE_MANIFEST.json` `signed=false` (D12), `repo_dirty=false`, **`14/14` extracted files SHA-256 verified**.
  - Isolation method: Same-machine isolated `%TEMP%\qiv_s64_clean_pkg_14da09a5` extraction with `QIV_ANGLE_DIR`, `QIV_ANGLE_STAGE_BIN`, and `QIV_DEPS_DIR` removed from the process environment and `PATH` restricted to `System32` only (no separate clean Windows VM was provisioned; owner may optionally smoke-test the zip on a separate clean Windows machine/account).
  - Live boot result: Booted `aosp16-w6-dev` in `66.5 s`, `sku=angle`, `SELinux Enforcing`, SurfaceFlinger alive (`pid=430`), `GLES: Google Inc. (NVIDIA), ANGLE (NVIDIA, NVIDIA GeForce RTX 3060 Direct3D11 vs_5_0 ps_5_0, D3D11-32.0.16.2147), OpenGL ES 3.0 (ANGLE 2.1.1 git hash: 63ca6dbc76b6)`, `vk_feature_count=0`, `stderr_lines=0`, `exit_code=0`, screenshot `602,833 B`, and all 3 bundled DLLs verified loaded strictly from the extracted package directory (`libEGL.dll`, `libGLESv2.dll`, `D3DCOMPILER_47.dll`).

---

## S6.5: Decision `D2` (Default Renderer) Recommendation & Owner Handoff

### Numbers for Owner Decision `D2` (ANGLE Default vs Vulkan Default)

| Criterion | ANGLE D3D11 (Current Default) | Vulkan 1.2 (Current Opt-In Preview) |
|---|---|---|
| **Conformance (`S6.1`)** | GLES 3.0 passes all Phase 3–6H & 7A.5 gates | `dEQP-VK.info.*` **17 Pass / 2 NotSupported / 0 Fail** (`device_mandatory_features` **Pass**); `dEQP-VK.api.smoke.*` **6/6 Pass** |
| **Real 3rd-party apps (`S6.2`)** | Chromium, Firefox, Launcher3QuickStep, Gallery2, Camera2 | Sascha Willems `gears` (`888 fps`), Godot `4.8-stable` Material Testers PBR, Khronos `Vulkan-Samples` Sponza (`2.2 ms`) — all 3 **PASS** 60 s, `0` stderr, co-app unaffected |
| **Fuzzing & Security (`S6.3`)** | Mature single-process ANGLE D3D11 with per-UID quotas & CB capability tokens | `8.41` CPU-h Lavapipe+VVL oracle (`50.0M` units) + `0.54` CPU-h fast (`33.8M` units): **`0` findings**, **`106` fixed / `0` open / `0` waived**, `73.75%`/`71.11%` coverage |
| **Soak & Performance (`S6.4`)** | Laptop 15m soak **PASS** (`1237 MiB`, `handles -19`, `0.000%` idle) | Desktop 1440p@120Hz 15m soak **PASS** (`p99 = 3.60 ms`, `handles -5`, `0.586%` idle, `0` readbacks) |
| **Remaining Known Residuals** | None blocking default | (1) Shared host `VkDevice` caps API at **Vulkan 1.2** (D5) and does not zero **device-local** memory between apps (`FOLLOW-UPS.md` #1/#2); (2) full dEQP must-pass deferred (`FOLLOW-UPS.md` #9). Both architectural residuals close in **Phase 7B.6** (`qiv_gpu_worker.exe` per-UID `VkDevice`). |

**Recommendation on `D2`:** Keep **ANGLE D3D11** as the default (`--gfx-backend auto`) and **Vulkan 1.2** as an opt-in setting until **Phase 7B.6** lands the isolated GPU process (`qiv_gpu_worker.exe`) and per-UID `VkDevice` — **or** flip `D2` to Vulkan default now if you accept the documented shared-device device-local memory residual (`FOLLOW-UPS.md` #2) during beta. The switch is a single setting (`S0.4`) and awaits the owner's decision.

### Remaining Owner-Only Items (Open Issues After PR `#38`)

| Issue | Status on PR `#38` Merge | Remaining Owner Action |
|---|---|---|
| **`#6` (F1)** | **Closes (`Closes #6`)** | None — all 6/6 `ISSUE-MAP.md` boxes ticked with `S6.3` proof. |
| **`#9` (F4)** | **Closes (`Closes #9`)** | None — all 5/5 `ISSUE-MAP.md` boxes ticked with `S6.1` & `S6.2` proof. |
| **`#15` (F10)** | **Closes (`Closes #15`)** | None — all 3/3 `ISSUE-MAP.md` boxes ticked with `S6.4` isolated Release package proof (owner may optionally test the unsigned zip on a separate clean Windows machine). |
| **`#7` (F2)** | **Stays open (`Refs #7`)** | (1) Commit `D14` `age` public recipient `.github/fuzz-artifact-recipient.txt` and trigger `fuzz-nightly.yml` (`gh workflow run fuzz-nightly.yml -f seconds=60`); (2) register `D7` Windows Task Scheduler nightly task (`docs/OPERATIONS-NIGHTLY.md`) for 7 consecutive green nights on `main` (or explicitly waive). |
| **`#10` (F5)** | **Stays open (`Refs #10`)** | Generate real `D8` Android release keys outside repo/CI, run `QIV_IMAGE_FLAVOUR=shipping QIV_RELEASE_KEYS_DIR=... tools/build_aosp16.sh`, verify `scan_image_certs.py` `0` violations, and promote the signed `user` image. |
| **`#19` (F15)** | **Stays open (`Refs #19`)** | Explicitly kept open per owner instruction for: (1) project-controlled Digitalis fork mirror (`tools/sync_digitalis.sh`), (2) release Android image attestation, and (3) `D12` Windows Authenticode code signing (if/when certificate is acquired). |
