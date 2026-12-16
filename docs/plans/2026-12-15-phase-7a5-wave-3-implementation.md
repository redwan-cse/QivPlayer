<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 Wave 3 Implementation Plan: Guest Image Hardening + CodeQL Alert #23

**Date:** 2026-12-15  
**Base:** `main` at `16136b59d316d711a605165e18090d266d1ccc00` (after PR #32 oracle CI hotfix merge; post-merge CI `49545924878` 9/9 PASS)  
**Target Branch:** `feat/phase-7a5-w3-guest-image` (Draft PR targeting `main`)  
**Scope:** CodeQL Alert #23 (`cpp/memset-may-be-deleted`) + Phase 7A.5 stories **`S3.1`–`S3.7`** (GitHub Issues `#10`, `#11`, `#12`, `#16`, `#17`, part of `#19`)  
**Authoritative Spec & Guardrails:**
- [docs/design/2026-12-12-phase-7a5-hardening-design.md](../design/2026-12-12-phase-7a5-hardening-design.md) (Section 8)
- [docs/plans/phase-7a5/W3-guest-image.md](phase-7a5/W3-guest-image.md)
- [docs/plans/phase-7a5/DECISIONS.md](phase-7a5/DECISIONS.md) (`D8`, `D9` + Phase 6I `D17`, `D10`, `D15`, `D16`)
- [.agents/rules/phase-7a5-guardrails.md](../../.agents/rules/phase-7a5-guardrails.md)

---

## 1. Engineering & Secure-Coding Standards (Enforced Across Every Story)

- **Strict TDD story loop:** One story per commit (`RED` failing test -> minimal `GREEN` fix -> verify -> update `PROGRESS.md` -> push -> verify hosted CI including `Windows x64 ASan & Clang-Tidy` and `CodeQL`).
- **Modern C/C++23 & secure coding:** RAII ownership, `std::span`/`std::string_view` bounds checking, overflow-safe integer math, fail-closed parsers, `SecureZeroMemory`/`explicit_bzero` (zero dead-store `memset` on sensitive buffers — CWE-14), `O_NOFOLLOW` + `lstat` ownership checks, zero secret logging, `/W4 /WX` (0 warnings), `clang-tidy` (0 warnings), `tools/check_hygiene.py` PASS, `tools/ci_linux_check.sh` PASS.
- **Host & live-stage safety:**
  - Never write to `..\qiv-deps\stage\aosp16` (live W2 stage), `..\qiv-deps\stage\pre-w*`, or `%LOCALAPPDATA%\QivPlayer\instances\*`, and never kill owner-launched `qivplayer.exe`.
  - Candidate W3 builds stage exclusively to `..\qiv-deps\stage\aosp16-w3` (`dev`) and `..\qiv-deps\stage\aosp16-w3-user` (`user` / DRYRUN).
  - Zero third-party commercial emulator brand names anywhere in code, tests, or docs.
- **Batching strategy:** Stories `S3.0`–`S3.4` + `S3.6` run first (**Batch 1**, no AOSP Docker rebuild required until ready), followed by **Owner Gate 1** (AOSP VHDX remount + Docker Desktop + `qivplayer.exe` closed + `S3.6` legal record), followed by **Batch 2** (`S3.5a`, `S3.5b` DRYRUN, and `S3.7` dual-flavour D16 hardware gate).

---

## 2. Story-by-Story Execution Plan

### Batch 1 — Code, Kernel, Policy & Tooling (Immediate Execution After Approval)

#### S3.0 — Patch CodeQL Code-Scanning Alert #23 (`cpp/memset-may-be-deleted`, CWE-14, High)
- **Root cause verified:** CodeQL alert `#23` flags [host/tests/test_android_hal_logic.cpp:504](../../host/tests/test_android_hal_logic.cpp#L504) (`std::memset(bad_gh.cb_token, 0, sizeof(bad_gh.cb_token))`), where `bad_gh` is not read after the `REQUIRE_FALSE` call and `cb_token` is matched as secret-named data. Sibling site at [host/tests/test_android_hal_logic.cpp:69](../../host/tests/test_android_hal_logic.cpp#L69) has the exact same pattern.
- **Changes:**
  - Replace lines 69 and 504 in `host/tests/test_android_hal_logic.cpp` with explicit zero-initialized `constexpr uint8_t kZeroTok[QIV_GRALLOC_TOKEN_BYTES] = {};` passed into `qiv_gralloc_handle_init(...)` (zero `memset` calls on token buffers).
  - Add a tiny reusable `qiv::secure_zero(void* ptr, size_t len) noexcept` helper (`SecureZeroMemory` on Windows, `explicit_bzero` / `volatile` fallback on POSIX) in `common/include/qiv/abi/` or `host/` for any future sensitive buffer wipes, with a unit test.
  - Audit all remaining `memset` calls on secret/token/key identifiers (`host/gfx/render_thread.cpp:209` initializes an out-param; `host/gfx/vulkan_wire_recorder.hpp:42` zeros sanitized output buffer that is returned to caller — both read afterwards, confirm clean under CodeQL).
- **Verify:** `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`, `qiv_host_tests.exe "~[hw]"`, `clang-tidy`, and hosted `CodeQL` = `0` open alerts on PR.

#### S3.1 — Audio Node for the Audio Stack Only (`#12`)
- **Opener audit (already verified):** Only `guest/android/hardware/qiv/audio/qiv_audio_hal.cpp`, `guest/android/patches/audio/qiv_audio_driver.hpp` (AIDL `com.android.hardware.audio` running as `audioserver`/`audio`), and `guest/tests/qiv_arm64_game_apk/jni/main.cpp` open `/dev/qiv_audio`.
- **Changes:**
  - `guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc`: `/dev/qiv_audio 0660 audioserver audio` (was `0666`).
  - `guest/kernel/drivers/qiv/qiv_audio.c:185`: `adev->misc.mode = 0660;` (was `0666`) so the node is never `0666` before `ueventd`.
  - `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`: remove `allow appdomain qiv_audio_device:chr_file ...;` and add `neverallow appdomain qiv_audio_device:chr_file { open read write ioctl };`.
  - `guest/android/device/qiv/qivplayer/sepolicy/device.te`: remove `mlstrustedobject` from `qiv_audio_device`.
  - `guest/tests/qiv_arm64_game_apk/jni/main.cpp` (+ `Android.bp` / dynamic `dlopen("libaaudio.so")` via Digitalis `libaaudio` proxy): replace direct `/dev/qiv_audio` write with AAudio (`AAudioStream_write` 2,400 stereo S16 frames = `9,600` bytes, wait for `AAudioStream_getFramesRead >= 2400` before stop/close, keep `QIV_ARM64_AUDIO_BYTES=9600` marker for `[phase5][hw]` compatibility); add an explicit negative probe mode attempting `open("/dev/qiv_audio", O_WRONLY)` and logging `errno` (`EACCES=13`).
  - `host/tests/test_phase7a5_hw.cpp`: add `[phase7a5][hw][audio]` verifying app `open("/dev/qiv_audio")` fails `EACCES`, host WASAPI frame counter still rises via AudioFlinger/AAudio, and `qiv_audio_avc_delta <= 1u` with `other_qiv_avcs == 0u` (Linux VFS DAC check runs before SELinux, yielding `0` or `1` AVC).
- **Verify:** Unit/build checks now; full image build + `[phase7a5][hw][audio]` + `[phase5][hw]` in Batch 2 (`S3.7`).

#### S3.2 — Feature Flags With Evidence (`#17`)
- **Changes:**
  - Create `guest/android/device/qiv/qivplayer/feature_evidence.tsv` (4 tab-separated columns: `file`, `hal_or_service`, `verification_command`, `observed_result`) covering every legitimate feature XML in `qivplayer_x86_64.mk` (including S2.8's `sku_vk11` and `sku_vk12` XMLs).
  - Remove unbacked copies from `qivplayer_x86_64.mk`:
    - `android.hardware.location.gps.xml` *(honestly restored in **Phase 7B.2** once `android.hardware.gnss-service.qiv` lands)*
    - `android.hardware.audio.low_latency.xml` *(honestly restored in **Phase 7B.3** once `AUDIO_OUTPUT_FLAG_FAST` lands)*
    - `android.hardware.camera.{full,concurrent,flash-autofocus,autofocus}.xml` *(keep only `camera.xml` + `camera.front.xml` matching what `EmulatedCamera` reports)*
  - Add `<unavailable-feature name="android.hardware.microphone" />` to `guest/android/device/qiv/qivplayer/qiv_unavailable_features.xml` *(honestly restored in **Phase 7B.3** once bidirectional WASAPI mic capture lands)*.
  - Create `tools/check_feature_evidence.py` (checking both `frameworks/native/data/etc/*.xml` and local `device/qiv/qivplayer/android.hardware.*.xml` copies!) + unit test proving exit `1` on a missing row; wire it into `tools/ci_linux_check.sh`.
  - Add golden files `guest/tests/golden/features_{angle,vk11,vk12}.txt` (populated from live rebuilt image in Batch 2) and `[phase7a5][hw][features]` in `host/tests/test_phase7a5_hw.cpp` asserting exact `pm list features | sort` equality.
- **Verify:** `python3 tools/check_feature_evidence.py ...` (both positive and negative test) + `tools/ci_linux_check.sh`; live `[phase7a5][hw][features]` in `S3.7`.

#### S3.3 — Kernel Hardening & Verified Tarball (`#16`, `D10`)
- **Changes:**
  - Verify official Linux `6.1.193` tarball SHA-256 directly against `https://cdn.kernel.org/pub/linux/kernel/v6.x/sha256sums.asc` after GPG signature verification (record exact GPG key fingerprint in the commit message; never copy from memory).
  - Pin `KERNEL_TARBALL_SHA256` and add `verify_tarball()` before unpacking in `guest/kernel/scripts/build_kernel.sh`. Add a tampered-tarball shell test (appending 1 byte fails before unpack) to `tools/ci_linux_check.sh`.
  - Split `docs/plans/phase-7a5/snippets/hardening.fragment` into:
    - `guest/kernel/configs/linux-6.1-qiv-hardening.fragment` (both `dev` and `shipping` flavours: `RELOCATABLE`, `RANDOMIZE_BASE`, `RANDOMIZE_MEMORY`, `RANDOMIZE_KSTACK_OFFSET_DEFAULT`, `STACKPROTECTOR_STRONG`, `VMAP_STACK`, `SCHED_STACK_END_CHECK`, `INIT_STACK_ALL_ZERO`, `HARDENED_USERCOPY`, `FORTIFY_SOURCE`, `SLAB_FREELIST_RANDOM`, `SLAB_FREELIST_HARDENED`, `SHUFFLE_PAGE_ALLOCATOR`, `INIT_ON_ALLOC_DEFAULT_ON`, `STRICT_KERNEL_RWX`, `STRICT_MODULE_RWX`, `BUG_ON_DATA_CORRUPTION`, `DEBUG_LIST`, `SPECULATION_MITIGATIONS`, `PAGE_TABLE_ISOLATION`, `RETPOLINE`, `LEGACY_VSYSCALL_NONE`, `SECURITY_DMESG_RESTRICT`, `BPF_JIT_ALWAYS_ON`, `BPF_UNPRIV_DEFAULT_OFF`, `MODULE_SIG`, `MODULE_SIG_FORCE`, `MODULE_SIG_SHA256`, `IKCONFIG_PROC`; disable `DEVMEM`, `PROC_KCORE`, `KEXEC`, `KEXEC_FILE`, `HIBERNATION`, `COMPAT_BRK`).
    - `guest/kernel/configs/linux-6.1-qiv-shipping.fragment` (`shipping` only: disable `DEBUG_FS`, `USER_NS`, `SECURITY_SELINUX_DEVELOP` after checking AOSP `kernel/configs/android-6.1` requirements — log any Android-required deviation in `DECISIONS.md`).
  - Update `linux-6.1-qiv-x86_64.fragment` (remove conflicting `CONFIG_RANDOMIZE_BASE=n`), support `QIV_KERNEL_FLAVOUR=dev|shipping` in `build_kernel.sh`, and add every hardening option to `REQUIRED_Y` / `REQUIRED_DISABLED` so `olddefconfig` can never silently drop one.
  - **KASLR proof:** `host/vmm/linux_boot_loader.cpp` already enters compressed `bzImage` via 64-bit `startup_64` with full E820 map and `relocatable` header — verify `_text` address differs across two boots on the `dev` kernel in `host/tests/test_phase7a5_hw.cpp` (or boot log) and verify boot time & idle CPU stay inside limits (`< 15 s` warm boot, `< 1.0%` idle CPU, `0` HLT exits).
- **Verify:** Build both `dev` and `shipping` kernels in WSL2, inspect `.config`, pass tampered-tarball test & `tools/ci_linux_check.sh`, and run `[phase5][hw]` + `[phase4][hw]` on the new `dev` kernel.

#### S3.4 — Hot-PC Profile Cache (`qiv_pcache`) in App-Private Directory (`#19`)
- **Changes (incorporating pre-flight correction #6):**
  - `guest/android/patches/digitalis/qiv_pcache.hpp`:
    - Add `pcache_dir_is_private(const char* path)` (`lstat`: must be real directory, not symlink, `st_uid == geteuid()`, `(st_mode & (S_IRWXG | S_IRWXO)) == 0`).
    - Add `pcache_prepare(private_dir, out_dir)` creating `<private_dir>/berberis_pcache` with mode `0700` and failing closed if `private_dir` is empty or fails `pcache_dir_is_private`.
    - Open cache files strictly with `O_NOFOLLOW`; reject any loaded offset outside the guest library's executable VA span (`offset >= exec_span_bytes`) before feeding to Gear-2 promotion.
  - `guest/android/patches/digitalis/apply_digitalis_patches.sh`: capture the app's private data directory in `NdktNativeBridge::Initialize()` and pass it into `LoadGuestLibrary()` -> `on_guest_library_loaded()`.
  - Remove `mkdir /data/misc/berberis 1777 system system` from `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`, remove `/data/misc/berberis` from `sepolicy/file_contexts` and any shared-directory SELinux rules, and update `guest/android/patches/digitalis/README.md` (noting no release has shipped so no migration is needed).
  - Update unit/host/HW tests referencing `/data/misc/berberis`:
    - `guest/tests/linux_vk_pcache_test.cpp` (add RED->GREEN test refusing group/world-writable dir, foreign UID dir, symlink dir, and out-of-range offsets)
    - `host/tests/test_android_hal_logic.cpp`
    - `host/tests/test_phase5_gaming_stack.cpp` (clear/corrupt cache via `adb shell run-as <pkg>` so it works on `user` images!)
    - `host/tests/test_phase7a_hw.cpp` (same `run-as` path!)
    - `host/tests/test_phase7a5_hw.cpp` (verify `ls -ld /data/misc/berberis` fails and cache hits work via app-private dir).
- **Verify:** `tools/ci_linux_check.sh` (`linux_vk_pcache_test` under ASan+UBSan), Windows `~[hw]` tests; live HW check in Batch 2 (`S3.7`).

#### S3.6 — Identity & Play Flow Policy (`#11`, `D9` + Phase 6I `D17`)
- **Changes (respecting Phase 6I `D17` note in `W3-guest-image.md:431-437`):**
  - Add single explicit `IdentityPolicy` switch in `host/app/device_presets.{hpp,cpp}` + unit test in `host/tests/test_phase6i_unit.cpp` (preserving `D17`: new instances default to Samsung Galaxy S23 Ultra + Adreno 740, while `NeutralOnly` remains a one-line reversible policy switch and the Play Store overlay flow stays strictly opt-in behind an explicit user action with zero background downloads).
  - Verify `host/app/gms_installer.cpp` and UI entry points never trigger any Play Store download without explicit user click/CLI flag (`--install-gms`).
  - Create `docs/legal/identity-and-play-flow.md` structured template listing the exact legal questions for the owner (use of OEM manufacturer/model names, build fingerprint claims, Play Store overlay terms on an uncertified device, and exact user-facing notice text). Do **not** write legal conclusions on the owner's behalf; stop for the owner's record before closing `#11`.
- **Verify:** `qiv_host_tests.exe "[app][identity]"` + `qiv_host_tests.exe "[phase6i]"` + hosted CI 11/11.

---

### Owner Gate 1 (Required Before Batch 2 AOSP Image Builds)
Stop after Batch 1 passes 11/11 hosted CI & CodeQL and request:
1. Remount `/mnt/wsl/aosp` & `/mnt/wsl/aosp-out` and start Docker Desktop (verify both are `ext4` mounts and `qivplayer-aosp16:ubuntu24.04` exists).
2. Confirm `qivplayer.exe` is closed.
3. Fill in or confirm `docs/legal/identity-and-play-flow.md` (`S3.6`), and give GO for `S3.5a`, `S3.5b` (throwaway DRYRUN), and `S3.7` dual-flavour D16 gate.

---

### Batch 2 — Real `user` Image, Signing Pipeline & Dual-Flavour D16 Gate

#### S3.5a — Add `user` Lunch Target, Boot, and Audit ADB / Root Gates (`#10`)
- **Changes:**
  - `guest/android/device/qiv/qivplayer/AndroidProducts.mk`: add `qivplayer_x86_64-bp4a-user` to `COMMON_LUNCH_CHOICES`.
  - `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`: move `QivTestApk`, `QivVkTestApk` (and any other test packages) from `PRODUCT_PACKAGES` to `PRODUCT_PACKAGES_DEBUG`.
  - `guest/android/patches/init/apply_init_patch.sh`: remove the `userdebug` -> `user` and `test-keys` -> `release-keys` build-tag/fingerprint rewrite (bump patch tag cleanly; keep `ro.config.low_ram`, dynamic `ro.product.*`, `ro.vendor.qiv_gpu_*`, and `/qiv_host_adb_key` sync!).
  - Update `host/tests/test_phase6f_hw.cpp` (and any other test asserting `ro.build.type == "user"` on a `userdebug` image) so tests assert the honest truth for the flavour they run on, and any test requiring root reports `"not run: needs root"` on the `user` image instead of passing silently.
  - Build and boot `qivplayer_x86_64-bp4a-user` (unsigned/test-keyed build in `..\qiv-deps\stage\aosp16-w3-user` for S3.5a only).
  - Record in PR & `PROGRESS.md`:
    1. Whether `adbd` works cleanly with `/qiv_host_adb_key` on the `user` image (`ro.adb.secure=1`).
    2. Complete inventory of every host ADB command & hardware gate command that needs root (escalate any command with no non-root path as a blocker).
    3. Whether `OVERRIDE_TARGET_FLATTEN_APEX := true` still has any effect on AOSP 16.
    4. Confirmation that `tools/build_aosp16.sh` copies `system.img` directly (already raw EROFS via `BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs`) rather than repacking.

#### S3.5b — Owner-Key Signing Pipeline (Throwaway DRYRUN) & Certificate Scan (`#10`, `D8`)
- **Changes (without owner keys):**
  - `tools/build_aosp16.sh`: add `QIV_IMAGE_FLAVOUR=shipping` mode:
    - Refuse to run if `QIV_RELEASE_KEYS_DIR` is unset or points inside the repository (`realpath` guard).
    - Run `lunch qivplayer_x86_64-bp4a-user` + `m dist`, inspect `META/apkcerts.txt` & `META/apexkeys.txt`, map every APK key and APEX payload key to `QIV_RELEASE_KEYS_DIR`, run `sign_target_files_apks` -> `img_from_target_files`, and stage signed EROFS images into candidate dir.
  - Create `tools/scan_image_certs.py`: dynamically compute SHA-256 fingerprints of every AOSP test cert under `build/make/target/product/security/` and every APEX test key in the tree (never hard-coded), then scan every APK and APEX inside the built image zip / mounted images and fail if any test fingerprint appears.
  - Execute a complete **DRYRUN** using throwaway keys in a temporary directory outside the repo: prove `scan_image_certs.py` **PASSES** on the DRYRUN signed image and **FAILS** on the `dev` (`userdebug`) image.
  - Hand exact owner commands to generate real release keys outside repo/CI (`D8`) and run the real signed build.

#### S3.7 — Wave 3 Dual-Flavour Hardware Gate (`#10`, `#12`, `#16`, `#17`, `D16`)
- Build final `dev` kernel + `dev` image (`..\qiv-deps\stage\aosp16-w3`) and `shipping` kernel + DRYRUN `user` image (`..\qiv-deps\stage\aosp16-w3-user`) from the exact Wave 3 head commit; record all SHA-256 hashes (verifying live `..\qiv-deps\stage\aosp16` and backups untouched).
- Update golden `guest/tests/golden/features_{angle,vk11,vk12}.txt` from the rebuilt image and commit before the final gate run.
- Enter D16 quiet state (Docker stopped + `wsl --shutdown` + 60 s CPU `< 10%`) and record full machine state.
- Run the complete **D16 non-soak hardware suite** (`45 + 2 = 47` filters, incl. `[phase7a5][hw][audio]` and `[phase7a5][hw][features]`) on the `dev` image; record Phase 4 `boot_completed_sec` vs Series B median (`11.123 s`).
- Run every non-root gate on the DRYRUN `user` image (`ro.build.type == "user"`, `ro.build.tags == "release-keys"`, `pm list packages | grep -i qivtest` empty, clean `scan_image_certs.py`, `ls -ld /data/misc/berberis` fails, app `open("/dev/qiv_audio")` fails `EACCES`, `SELinux Enforcing` `0` unexpected AVCs, `< 1.0%` idle CPU, `0` HLT exits, `0` readbacks).
- Archive evidence to `..\qiv-deps\evidence\phase7a5-w3-<commit>`, update `PROGRESS.md` & `ISSUE-MAP.md`, push, verify **11/11 hosted CI & CodeQL PASS (`0` open alerts)**, and stop at the **W3 Owner Review Gate**.

---

## 3. Updated D16 Filter Inventory Delta (After Wave 3)

| New Filter | File | Switch | Needs Image | Purpose |
|---|---|---|---|---|
| `[phase7a5][hw][audio]` | `host/tests/test_phase7a5_hw.cpp` | `QIV_REQUIRE_PHASE7A_HW=1` | yes | `S3.1`: app `open("/dev/qiv_audio")` `EACCES` + AudioFlinger AAudio playback (`#12`) |
| `[phase7a5][hw][features]` | `host/tests/test_phase7a5_hw.cpp` | `QIV_REQUIRE_PHASE7A_HW=1` | yes | `S3.2`: `pm list features` exact golden match per SKU + `S3.3` KASLR `_text` delta + `S3.4` `/data/misc/berberis` absent (`#16`, `#17`, `#19`) |
