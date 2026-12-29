<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.1 Implementation Plan (Digitalis ARM64 Completeness, 4 KB / 16 KB Page-Size Gate & WebView Audit)

> **For agentic workers:** REQUIRED SUB-SKILL: Use `superpowers:subagent-driven-development` (recommended) or `superpowers:executing-plans` to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
>
> **Approved Execution Scope (2026-12-28):** Executed inline (`Native`) on `feat/phase-7b1-digitalis-pagesize-webview` after PR `#40` merged into `main` (`452ff13`). Keeps strict Phase 7B.1 scope (Digitalis ARM64 4 KB/16 KB page-size gate, NDK proxy completeness audit, WebView provider overlay); standard Phone DPI (`320/420/480` + `20:9`) stays grouped with HWC3 multi-mode and runtime rotation in Phase 7B.4.

---

## 0. Context from Phase 7B.0: When Each Target App Gets Unlocked (`7B.1` -> `7B.7`)

Phase `7B.0` ([7B0-TRIAGE-REPORT.md](7B0-TRIAGE-REPORT.md)) fixed silent guest IPv6 drops (`95.1 ms` fast-fallback) and proved the exact root cause keeping each of the four target apps blocked or crashing.

| Target App | Exact Blocker Proven in `7B.0` | Phases Required to Unblock | Expected Milestone When Usable |
|---|---|---|---|
| **Google Chrome** (`com.android.chrome`) | Play Store served legacy 2022 **Monochrome 101** (`x86` 32-bit browser + `x86_64` WebView) because `x86_64` precedes `arm64-v8a`; throws `crbug.com/1303857` on 64-bit-only AOSP 16. | **7B.1** (`config_webview_packages.xml` + 64-bit Trichrome/ABI delivery verification) -> **7B.7** (final Chrome regression fix; or **7C** if Play Store never serves 64-bit `x86_64` Chrome and `arm64-v8a` Trichrome is not selected). | **7B.1** (diagnostic proof & WebView foundation) / **7B.7** (verified Chrome launch) |
| **Facebook (full app)** (`com.facebook.katana`) | Play Store *"Your device isn't compatible"* due to: (1) **Tablet** `280 dpi` / `sw617dp` layout, (2) missing `location.gps`, (3) missing `microphone`, (4) missing `camera.autofocus`, (5) ARM64 NDK/16 KB `.so` readiness & Reels video decode. | **7B.1** (ARM64 4 KB/16 KB + NDK proxies + WebView) -> **7B.2** (`IGnss` GPS) -> **7B.3** (WASAPI microphone) -> **7B.4** (Phone `420/480 dpi` + `20:9` presets) -> **7B.5** (Codec2 Reels video). | Installable after **7B.2 + 7B.3 + 7B.4**; smooth Reels after **7B.5** |
| **PUBG Mobile** (`com.tencent.ig`) | Play Store *"Your device isn't compatible"* due to: (1) `reqGlEsVersion=0x30000` (GLES 3.0 only, no Vulkan on ANGLE SKU), (2) **Tablet** `280 dpi` layout, (3) missing `microphone` + `location.gps`, (4) 90/120 Hz + present fences + GPU ASTC. | **7B.1** (ARM64 4 KB/16 KB + NDK proxies) -> **7B.2** (GPS) -> **7B.3** (mic + `FAST` 10 ms AAudio) -> **7B.4** (Phone DPI + 90/120 Hz + VBlank sync + MSAA) -> **7B.6** (GLES 3.1/3.2 + Vulkan 1.3 + `sync_file` fences). | Installable & smooth high-FPS after **7B.4 + 7B.6** (or opt-in Vulkan after **7B.4**) |
| **Clash of Clans** (`com.supercell.clashofclans`) | Native `x86_64` loads cleanly, then **Promon SHIELD** throws `xjsxw.r: 02` in 68 ms after probing `/proc/net/unix`, `ro.debuggable`, and `/sys/fs/selinux/enforce` on our `userdebug`/`test-keys` dev image. | **Owner `D8` signed `shipping` (`user`/`release-keys`, no `su`, `ro.debuggable=0`) image re-test**. Per `S3.6` Q2, QivPlayer will **not** spoof hardware attestation or implement anti-cheat bypasses. | Re-tested once owner generates `D8` release keys |
| **Graphics & UI Lag** (all apps, e.g. YouTube & Modern Ops) | `SurfaceFlinger: trackPendingFrame: Invalid present fence` 60x/s (`presentFence=-1`), `85.6%` `High input latency`, fixed 60 Hz, MSAA(2) fallback, 170 ms `Legacy` AAudio. | **7B.3** (`FAST` AAudio) -> **7B.4** (60/90/120/144 Hz HWC3 + host VBlank sync + MSAA + P-core sets) -> **7B.6** (real guest `sync_file` fences + out-of-process `qiv_gpu_worker.exe`). | Major jump in **7B.4**; zero present-fence errors in **7B.6** |

---

## 1. Phase 7B.1 Plan Header

**Goal:** Prove and harden QivPlayer's **Digitalis ARM64** translation stack for both legacy 4 KB-aligned and modern Android 16 16 KB-aligned `arm64-v8a` native libraries with app-private `qiv_pcache` and zero hot-path `logd` spam, audit Digitalis NDK proxy completeness against flagship ARM64 apps/engines, and deploy a clean AOSP `config_webview_packages.xml` resource overlay with a verified `com.android.chrome` 64-bit delivery audit.

**Architecture:** Add a pure, zero-Win32 C++23 ELF64 `PT_LOAD` page-alignment inspector (`guest/android/patches/digitalis/qiv_elf_page_audit.hpp`) verified under both Windows Catch2 and Linux ASan/UBSan, an automated Digitalis NDK proxy completeness auditor (`tools/audit_digitalis_proxies.py`), a dual-alignment `arm64-v8a`-only verification APK (`guest/tests/qiv_pagesize_arm64_apk/`) exercising both `-Wl,-z,max-page-size=4096` and `-Wl,-z,max-page-size=16384` shared libraries with `dl_iterate_phdr` + NEON + `qiv_pcache`, an AOSP framework resource overlay registering `com.android.webview`, `com.google.android.webview`, and `com.android.chrome` (`guest/android/device/qiv/qivplayer/overlay/.../config_webview_packages.xml`), and a new live WHPX hardware gate `[phase7b][hw][pagesize]` verified on an isolated candidate image `..\qiv-deps\stage\aosp16-7b1`.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 `/W4 /WX`, `clang-tidy`, WSL2 `clang` ASan/UBSan), Catch2 v3.7.1, Python 3, AOSP 16 Soong/Make (`android16-qpr2-release`, Digitalis commit `66b3fa60c507b98b226593b18c94787859d77de3`), WHPX AOSP 16 (`SELinux Enforcing`).

**Spec:** [docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md](../2026-12-15-phase-7b-app-game-compat-polish.md) (Section 3, Workstream `7B.1`) and [docs/plans/phase-7b/7B0-TRIAGE-REPORT.md](7B0-TRIAGE-REPORT.md) (Sections 2, 4.1, 6).

## Global Constraints

- **Frozen Phase 7A.5 ABI:** Do NOT change `QIV_ASG_VERSION` (`2`), `QIV_VK_WIRE_PROTOCOL_VERSION` (`4`), `QIV_VK_OPCODE_TABLE_HASH` (`0x4794dda3ad649715`), `QIV_GRALLOC_HANDLE_NUM_INTS` (`12`), or `QIV_NET_VERSION`.
- **C++23 & Secure Coding:** Zero raw owning `new`/`delete`, strict `std::span` / overflow-checked ELF64 header & program-header parsing (every `e_phoff + i * e_phentsize` checked against input span length before read), `[[nodiscard]]`, `noexcept` parsers, `/W4 /WX` + `clang-tidy` 0 warnings, Linux ASan/UBSan clean.
- **License & Clean-Room Hygiene:** `SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on all new host/test/script/XML files (Apache-2.0 only on upstream Digitalis patches under `guest/android/patches/digitalis/`), LF line endings on `.sh` files, zero proprietary binaries/APKs/translators (`libndk_translation`, `libhoudini`, Google APKs) in Git or base image, zero third-party commercial emulator names anywhere.
- **Zero Fake Features & Zero Attestation Spoofing:** Never add unbacked feature XMLs without a real HAL + `feature_evidence.tsv` row; never add anti-cheat or Play Integrity bypass hooks.
- **Host Safety & Candidate Image Isolation:** Never write to `..\qiv-deps\stage\aosp16`, `..\qiv-deps\stage\pre-w1-*`, or `%LOCALAPPDATA%\QivPlayer\instances\*`. Build the Phase 7B.1 AOSP image strictly into `..\qiv-deps\stage\aosp16-7b1` and verify `out=/mnt/wsl/aosp-out` (ext4). Never run WHPX hardware tests while a user `qivplayer.exe` is running.
- **Core Runtime Invariants:** `SELinux Enforcing` (`0` permissive domains, `0` QivPlayer AVCs), `< 1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `QivPageSizeArm64Apk` excluded from `shipping` (`user`) images (`PRODUCT_PACKAGES_DEBUG` only), and D16 `tools/run_hw_nightly.ps1` synced with `qiv_host_tests.exe "[hw]" --list-tests`.

## Review Focus

1. **Hostile/malformed ELF64 program headers in `qiv_elf_page_audit.hpp`:** Crafted ELF headers with `e_phoff` past EOF, `e_phnum * e_phentsize` integer overflow, `e_phentsize < 56`, non-AArch64 `e_machine != 183`, `p_align == 0` or non-power-of-two `p_align`, or `p_memsz < p_filesz` must fail closed (`std::nullopt`) with zero OOB reads under ASan/UBSan -> pinned in Task 1.
2. **16 KB-aligned `.so` compatibility with `qiv_pcache.hpp` (`S3.4`):** A 16 KB-aligned ARM64 library (`p_align = 0x4000`, executable `PT_LOAD` starting at offset `0x4000`, spanning > 16 KB) must record Gear-2 hot PCs into app-private `0700` `berberis_pcache` and warm-promote on relaunch without hitting `PcacheLoadStatus::Corrupt` on `exec_span_bytes` or `guest_offset` alignment checks -> pinned in Task 1 & Task 5.
3. **Accidental `x86_64` slice inside `QivPageSizeArm64Apk`:** If Soong or `repackage_arm64_multi_so_apk` ever leaves an `x86_64` `.so` inside `qiv_pagesize_arm64.apk`, Android 16 would run native `x86_64` and silently bypass Digitalis! Must enforce `#if !defined(__aarch64__) #error` inside all three JNI libs, `unzip -l` rejection of `lib/x86_64/`, and `readelf -l` build-time verification that `libqiv_ps_4k.so` has `Align 0x1000` and `libqiv_ps_16k.so` has `Align 0x4000` -> pinned in Task 3.
4. **WebView fallback safety on clean GMS-free AOSP builds:** Adding `config_webview_packages.xml` via `PRODUCT_PACKAGE_OVERLAYS` must never break `dumpsys webviewupdate` when Play Store / Google WebView are absent (`com.android.webview` must remain `availableByDefault="true"` and valid) and must pin Google WebView/Chrome entries to official release certificate signatures (never unsigned wildcard packages) -> pinned in Task 4 & Task 5.
5. **Debug test APK exclusion from `shipping` (`user`) builds:** `QivPageSizeArm64Apk` and its `libqiv_ps_*` `.so` libs must never leak into `/system/app` on `QIV_IMAGE_FLAVOUR=shipping` builds -> pinned in Task 3 (`PRODUCT_PACKAGES_DEBUG` + `tools/build_aosp16.sh` shipping assertion).

---

## File Structure

- **Create:** `guest/android/patches/digitalis/qiv_elf_page_audit.hpp` — Pure header-only C++23 ELF64 AArch64 `PT_LOAD` alignment parser & page-size compatibility validator (`4096` vs `16384` `p_align`, zero Win32 includes, usable on Windows host tests, Linux ASan/UBSan tests, and Android guest).
- **Modify:** `host/tests/test_android_hal_logic.cpp` — Catch2 unit tests for `qiv_elf_page_audit.hpp` (4 KB, 16 KB, malformed/overflow ELF64 inputs), `qiv_pcache.hpp` 16 KB segment offsets, `config_webview_packages.xml` structure/fallback invariants, and `qivplayer_x86_64.mk` overlay/debug-package wiring.
- **Modify:** `guest/tests/linux_vk_pcache_test.cpp` — Linux Clang ASan/UBSan unit + adversarial fuzzing assertions exercising `qiv_elf_page_audit.hpp` and `qiv_pcache.hpp` with 4 KB and 16 KB executable segments.
- **Create:** `tools/audit_digitalis_proxies.py` — Deterministic Python 3 auditor verifying Digitalis `enable_arm64_to_x86_64.mk` proxy library coverage & exported NDK symbol tables against flagship ARM64 app/engine baselines (Facebook, Chrome/Trichrome, Unity, Unreal Engine 4/5, Godot), with self-test mode wired into `tools/ci_linux_check.sh` Step 1/8.
- **Modify (conditional on Task 2 audit findings):** `guest/android/patches/digitalis/apply_digitalis_patches.sh` & `guest/android/patches/digitalis/README.md` — Idempotent Apache-2.0 proxy thunk additions strictly for any missing NDK symbols proven by `audit_digitalis_proxies.py` against pinned Digitalis `66b3fa60...`.
- **Create:** `guest/tests/qiv_pagesize_arm64_apk/{Android.bp,AndroidManifest.xml,jni/lib_4k.cpp,jni/lib_16k.cpp,jni/runner.cpp}` — Strictly `arm64-v8a`-only verification APK packaging both a 4 KB-aligned `.so` (`-Wl,-z,max-page-size=4096`) and a 16 KB-aligned `.so` (`-Wl,-z,max-page-size=16384`), verifying `sysconf(_SC_PAGESIZE) == 4096`, `dl_iterate_phdr` `p_align` values, hot ARM64 NEON/FP loops (Gear-2 `qiv_pcache` promotion), and structured log marker output.
- **Modify:** `tools/build_aosp16.sh` — Overlay `QivPageSizeArm64Apk`, build `libqiv_ps_runner.native_bridge` + `libqiv_ps_4k.native_bridge` + `libqiv_ps_16k.native_bridge`, verify `readelf -l` `Align 0x1000` / `0x4000` at build time, repackage strictly `arm64-v8a` `qiv_pagesize_arm64.apk`, and assert exclusion from `shipping` images.
- **Create:** `guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/xml/config_webview_packages.xml` — Clean AOSP framework overlay registering `com.android.webview` (default fallback), `com.google.android.webview` (Play Store official cert signature), and `com.android.chrome` (opt-in Play Store official cert signature).
- **Modify:** `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` — Wire `PRODUCT_PACKAGE_OVERLAYS += device/qiv/qivplayer/overlay` and add `QivPageSizeArm64Apk` to `PRODUCT_PACKAGES_DEBUG`.
- **Modify:** `host/tests/test_phase7b_hw.cpp` & `tools/run_hw_nightly.ps1` — Add live WHPX hardware gate `[phase7b][hw][pagesize]` and sync D16 nightly filter list (`51` disjoint filters = `101` `[hw]~[soak]`, `103` total `[hw]`).
- **Create:** `docs/plans/phase-7b/7B1-DIGITALIS-WEBVIEW-AUDIT.md` — Recorded output of `audit_digitalis_proxies.py`, 4 KB / 16 KB gate evidence on `aosp16-7b1`, WebView provider verification, and the controlled `com.android.chrome` 64-bit delivery experiment result feeding Phase `7B.7`.

---

### Task 1: Pure C++23 ELF64 AArch64 `PT_LOAD` Page-Alignment Validator & 16 KB `qiv_pcache` Tests

**Files:**
- Create: `guest/android/patches/digitalis/qiv_elf_page_audit.hpp`
- Modify: `host/tests/test_android_hal_logic.cpp`
- Modify: `guest/tests/linux_vk_pcache_test.cpp`

**Interfaces:**
- Consumes: `guest/android/patches/digitalis/qiv_pcache.hpp` (`QivPcacheHeader`, `PcacheEntry`, `PcacheLoadStatus`, `serialize_pcache`, `validate_and_load_pcache`)
- Produces (in `namespace qiv::elf_audit`):
  - `inline constexpr uint16_t kElfMachineAarch64 = 183u;`
  - `inline constexpr uint64_t kPageAlign4K = 4096ULL;`
  - `inline constexpr uint64_t kPageAlign16K = 16384ULL;`
  - `struct ElfLoadSummary { uint64_t min_pt_load_align = 0ULL; uint64_t max_pt_load_align = 0ULL; uint64_t exec_span_bytes = 0ULL; uint32_t load_segment_count = 0u; bool has_exec_load = false; };`
  - `[[nodiscard]] inline constexpr bool is_power_of_two(uint64_t v) noexcept`
  - `[[nodiscard]] inline std::optional<ElfLoadSummary> inspect_aarch64_elf_loads(std::span<const uint8_t> elf_bytes) noexcept`
  - `[[nodiscard]] inline constexpr bool is_compatible_with_4k_host_kernel(const ElfLoadSummary& s) noexcept`

- [ ] **Step 1: Write failing Catch2 unit tests in `host/tests/test_android_hal_logic.cpp`**
- [ ] **Step 2: Run Windows build to verify RED failure**
- [ ] **Step 3: Implement `guest/android/patches/digitalis/qiv_elf_page_audit.hpp`**
- [ ] **Step 4: Add Linux ASan/UBSan tests in `guest/tests/linux_vk_pcache_test.cpp` and verify GREEN**
- [ ] **Step 5: Commit (`feat(digitalis): add ELF64 4KB/16KB page-alignment validator and pcache span tests`)**

---

### Task 2: Digitalis ARM64 NDK Proxy Completeness Auditor (`tools/audit_digitalis_proxies.py`) & Targeted Proxy Patching

**Files:**
- Create: `tools/audit_digitalis_proxies.py`
- Modify: `tools/ci_linux_check.sh` (wire `--self-test` into Step 1/8; preserve LF endings!)
- Modify (ONLY if audit discovers a genuinely missing NDK proxy/symbol on mounted AOSP Digitalis tree): `guest/android/patches/digitalis/apply_digitalis_patches.sh` & `guest/android/patches/digitalis/README.md`

- [ ] **Step 1: Write `tools/audit_digitalis_proxies.py` with built-in `--self-test` (TDD RED on negative fixtures first)**
- [ ] **Step 2: Wire `python3 tools/audit_digitalis_proxies.py --self-test` into `tools/ci_linux_check.sh` Step 1/8 and verify**
- [ ] **Step 3: Execute live audit against mounted Digitalis `66b3fa60...`**
- [ ] **Step 4: Commit (`chore(digitalis): add NDK proxy completeness auditor and CI self-test`)**

---

### Task 3: Dual 4 KB & 16 KB `arm64-v8a` Verification APK (`QivPageSizeArm64Apk`) & `build_aosp16.sh` Wiring

**Files:**
- Create: `guest/tests/qiv_pagesize_arm64_apk/{Android.bp,AndroidManifest.xml,jni/lib_4k.cpp,jni/lib_16k.cpp,jni/runner.cpp}`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` (`PRODUCT_PACKAGES_DEBUG`)
- Modify: `tools/build_aosp16.sh`
- Test: `host/tests/test_android_hal_logic.cpp`

- [ ] **Step 1: Write failing Catch2 config tests in `host/tests/test_android_hal_logic.cpp`**
- [ ] **Step 2: Build and verify RED failure**
- [ ] **Step 3: Create `guest/tests/qiv_pagesize_arm64_apk/` and wire into `qivplayer_x86_64.mk` & `tools/build_aosp16.sh`**
- [ ] **Step 4: Verify GREEN (`test_android_hal_logic`, `check_hygiene.py`, `ShellCheck`)**
- [ ] **Step 5: Commit (`test(phase7b1): add 4KB and 16KB arm64-v8a page-size verification APK`)**

---

### Task 4: WebView Provider Resource Overlay (`config_webview_packages.xml`) & Chrome 64-Bit Delivery Audit

**Files:**
- Create: `guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/xml/config_webview_packages.xml`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` (`PRODUCT_PACKAGE_OVERLAYS`)
- Test: `host/tests/test_android_hal_logic.cpp`

- [ ] **Step 1: Write failing Catch2 tests in `host/tests/test_android_hal_logic.cpp`**
- [ ] **Step 2: Build and run `[hal][webview]` to verify RED failure**
- [ ] **Step 3: Create `config_webview_packages.xml` (using exact AOSP upstream official signatures from mounted AOSP) and wire `PRODUCT_PACKAGE_OVERLAYS`**
- [ ] **Step 4: Verify GREEN (`[hal][webview]`, full `~[hw]` JUnit, `check_hygiene.py`, `check_feature_evidence.py`)**
- [ ] **Step 5: Commit (`feat(webview): add AOSP config_webview_packages overlay preserving GMS-free fallback`)**

---

### Task 5: Candidate AOSP 16 Build (`aosp16-7b1`), Live WHPX Gate `[phase7b][hw][pagesize]` & `7B1-DIGITALIS-WEBVIEW-AUDIT.md`

**Files:**
- Modify: `host/tests/test_phase7b_hw.cpp` (add `[phase7b][hw][pagesize]`)
- Modify: `tools/run_hw_nightly.ps1` (add `[phase7b][hw][pagesize]` -> `51` filters / `101` `[hw]~[soak]` / `103` total `[hw]`)
- Create: `docs/plans/phase-7b/7B1-DIGITALIS-WEBVIEW-AUDIT.md`

- [ ] **Step 1: Implement `[phase7b][hw][pagesize]` in `host/tests/test_phase7b_hw.cpp` and register in `tools/run_hw_nightly.ps1`**
- [ ] **Step 2: Build candidate AOSP 16 image into `..\qiv-deps\stage\aosp16-7b1`**
- [ ] **Step 3: Run live WHPX hardware gates on `QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b1`**
- [ ] **Step 4: Controlled `com.android.chrome` 64-bit WebView/Trichrome Delivery Check & Audit Report (`docs/plans/phase-7b/7B1-DIGITALIS-WEBVIEW-AUDIT.md`)**
- [ ] **Step 5: Full Local Verification, Whole-Branch Code Review & PR**
