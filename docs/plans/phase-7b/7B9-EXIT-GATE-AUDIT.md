<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.9 Exit Gate Audit Report: Owner-Signed `D8` Shipping (`user`/`release-keys`) Build, Dual-Flavour D16 Qualification & Phase 7C Handoff

**Date:** 2027-01-02
**Branch:** `feat/phase-7b9-shipping-exit-gate` (forked from `main` @ `01ab060`)
**Frozen Guest/Kernel Build Commit:** `b78fe1085050dc1d2fca0c344d5fa8f5fcd8a623` (`repo_dirty=false`; `git diff --name-only b78fe10..HEAD -- common guest` = **0 files**)
**Final Code/Pin Commit (Pre-Docs):** `69a6ce4c17a60569799ab30435af190dead800e4` (`repo_dirty=false`)
**Staged Candidates (Live `aosp16` & `%LOCALAPPDATA%\QivPlayer\instances\*` Untouched):**
- Owner-signed `shipping` image: `J:\DevDrive\qiv-deps\stage\aosp16-7b9-user` + `J:\DevDrive\qiv-deps\stage\kernel-7b9-shipping`
- Matched `dev` image: `J:\DevDrive\qiv-deps\stage\aosp16-7b9-dev` + `build\guest\bzImage`
- Local evidence archive (outside Git, `D14`): `J:\DevDrive\qiv-deps\evidence\phase7b9-c796982\`

---

## 1. Issue `#10` (`[F5][High]`) Verification Summary

All four verification boxes in GitHub Issue `#10` are empirically proven on the owner-signed `aosp16-7b9-user` image (zero property spoofing, zero AOSP test keys, zero private keys in Git/CI):

| Issue `#10` Verify Criterion | Status | Empirical Proof |
|---|---|---|
| An unpatched `getprop ro.build.type` says `user` | **PASS** | Live `[phase7b][hw][shipping_user]` (`136/136` asserts) and live Task 5 GUI boot: `ro.build.type=user`, `ro.build.tags=release-keys`, `ro.debuggable=0`, `ro.secure=1`, `ro.adb.secure=1`, `ro.build.fingerprint=QivPlayer/qivplayer_x86_64/qivplayer:16/BP4A.251205.006/eng.ubuntu:user/release-keys` (no `init` property rewrite) |
| `apksigner verify --print-certs` on a system APK shows the project's own certificate, not the AOSP test key | **PASS** | Extracted `/system/system_ext/priv-app/Settings/Settings.apk` and `/system/priv-app/QivPrivPrebuilt_QivAppCloner/QivPrivPrebuilt_QivAppCloner.apk` from `aosp16-7b9-user/system.erofs.img` via `fsck.erofs`: both verified by `apksigner` to owner `CN=QivPlayer platform` DER SHA-256 `8fde4e4abfbb17a720b52ace6a702739a7ff737eb86cd13dc84c6a4f2b41aeee`; `tools/scan_image_certs.py` scanned `107` APKs & `65` APEXes with **`0` violations** (negative control on `aosp16-7b9-dev` caught **`209` violations**) |
| `adb root` is refused | **PASS** | Live `[phase7b][hw][shipping_user]`: `adb root` returned `adbd cannot run as root in production builds`; subsequent `adb shell id` stayed `uid=2000(shell)` (never `uid=0`); `/system/bin/su`, `/system/xbin/su`, `which su`, `which magisk` absent |
| `pm list packages` shows neither test APK on the shipping image | **PASS** | Verified statically by `tools/check_shipping_target_files.py` (both `${OUT_PROD}` and `target_files.zip`), `dump.erofs` (`SHIPPING_EROFS_CLEAN_OK`), and live `pm list packages`: **0** test/debug/root packages (`qivtest`, `qivvk`, `qivhalprobe`, `qivpagesize`, `qivgnss`, `qivvideo`, `qivarm64game`, `qivgles32`, `qivvk3d`, `com.qivplayer.qivroot`, `com.topjohnwu.magisk`, `com.qivplayer.rootprobe`, `libqiv_ps_*`, `su`); consumer prebuilts (`com.qivplayer.appcloner`, `org.chromium.chrome`, `com.android.webview`) intact |

---

## 2. Matched Dual-Flavour Artifact & Owner Certificate Provenance

Both images and both Linux `6.1.193` kernels were built from frozen commit `b78fe1085050dc1d2fca0c344d5fa8f5fcd8a623` (`repo_dirty=false`, pinned AOSP manifest `b9bddab071ea9f2845e88899b1ac795fa5ae8b470942e987da719c32339c3025`, ABI pins `asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12`).

| Artifact | `aosp16-7b9-user` (`shipping`, `user`/`release-keys`) | `aosp16-7b9-dev` (`dev`, `userdebug`/`test-keys`) |
|---|---|---|
| `IMAGE_MANIFEST.json` SHA-256 | `4387a35c1ea2cb630d976f10c63a0fe7b9a87533a63baebef2adf32360d515f0` | `1fcd4a15c82d957fb670b584c3dfbe26e4ff725128d551ec109ea579a08fdee0` |
| `lunch_target` / `flavour` | `qivplayer_x86_64-bp4a-user` / `shipping` | `qivplayer_x86_64-bp4a-userdebug` / `dev` |
| `signing.kind` / `verified_boot` | `owner-release-keys` (10 owner certs) / `off` | `aosp-test-keys` (9 AOSP test certs) / `off` |
| `bzImage` (`6.1.193`) SHA-256 | `a5bd38d1d076758386e578ef4bbffa5c30ee4c0ecf81c6cd3f7ffd056a04ec24` (`shipping`) | `626bfe346f3cbfeff4cec785b3694fcfedae669276c49cbf0cb23005d7db9282` (`dev`) |
| `kernel.config` SHA-256 | `f8d990819902ea76335eb1dc2ecbfab5ac294c4da50a1e3cb75db573eca275b8` | `2b5c226b1e665083b3cd7189e692bf5a3e1833e15fd312088eca052e79413495` |
| `system.erofs.img` SHA-256 | `a16cf68100144c52d04f87e153c3d645246cce6aa9c7cfe2e223063ac618df45` (`fsck.erofs=0`) | `287e8d9421067f10522cd72f8510b3f463cc58291760fcf6e56348d349b21da8` (`fsck.erofs=0`) |
| `vendor.erofs.img` SHA-256 | `b945277ca26514d4a7f580215a1e6a58ebf3f37b8bf21b04ab7f1979c556107d` (`fsck.erofs=0`) | `a0ac3d302d17eaf07fee4da0e433fc0ba7649c836e9de8e901f67f49fbed61a9` (`fsck.erofs=0`) |
| `android-ramdisk.cpio.gz` SHA-256 | `95326bdf4ea38473f07bf3e086571e207dbf99887b5f9331a3a1847cdba069d4` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `scan_image_certs.py` | **PASS** (`107` APKs, `65` APEXes, **`0` violations**) | Negative control: **`209` violations** (`109` APKs, `65` APEXes) |

### Owner `D8` Public Certificate Fingerprints (Private Keys Strictly Outside Git & CI)
Private keys are stored exclusively on the owner's workstation under `%USERPROFILE%\.qivplayer-keys\android-release-keys\` with owner-only (`SYSTEM` + current owner) NTFS file and directory ACLs (never committed, uploaded, or logged).

| Key Name | X.509 DER SHA-256 (`openssl x509` / `apksigner`) |
|---|---|
| `releasekey` | `fcfbe58c0e5fcc4f2c3a05a11c8d5cb0d4e3661d027cbedfc9a95cce5ce84a24` |
| `platform` | `8fde4e4abfbb17a720b52ace6a702739a7ff737eb86cd13dc84c6a4f2b41aeee` |
| `shared` | `3bcdb9733f5b9874a528fc41a53ec97aa373eae31051c1055097ae1c5a357137` |
| `media` | `3a98dcb2f53c2135ae7a406bbeb1ebe32d5387a7e7c60e2f1043969fe058b29d` |
| `networkstack` | `8d918a4dde6cc91b64dcd23d1d20582b3706b1e17b892d198ba11df83e983dc2` |
| `sdk_sandbox` | `f36d401ca1b3a427b5714017a1cab8e04b408903c61b66415a62cacb48945187` |
| `bluetooth` | `d76e82bc00d485e911c449db8b8922ccade4930f6c8711c75b9cb75b51d77470` |
| `nfc` | `72ede4b027a179be69b06cbf692411882d76a63c544b025fcb0604b29c3cf381` |
| `cts_uicc_2021` | `c21e03dad2195965950d1670ff334dc907418487a0b2ad42f954f3bc245f8a48` |
| `apex_container` | `391acaa498593c5710820d05a596c5e5e9bfde3a5a92cc0503280eee1a4c73f0` |
| `apex_payload` (pubkey) | `164849142623064af3c2480beb05c01cc5730ac543ef23439ee3696881e0b36c` |

`IMAGE_MANIFEST.json` `signing.cert_sha256` additionally records the sorted SHA-256 digests of the 10 `.x509.pem` files (`00738c96...`, `0510fcec...`, `176f70cc...`, `27541a53...`, `2da2c2db...`, `40ab0bb9...`, `63078097...`, `9a3068aa...`, `a762a955...`, `f5997344...`), verified by `validate_owner_signed_shipping_manifest()`.

---

## 3. Code & Pipeline Hardening Landed in Phase 7B.9

1. **Shipping Pipeline, Kernel Config Assertions, Keygen & Manifest Validation (`45629f6`, `b93939f`):**
   - Extended `host/app/image_manifest.{hpp,cpp}` (`kernel_flavour`, `signing_kind`, `signing_cert_sha256`, `validate_owner_signed_shipping_manifest()`) with bounded JSON array parsing and unit tests (`host/tests/test_image_manifest.cpp`).
   - Added `CONFIG_QIV_CAMERA`, `CONFIG_QIV_GNSS`, `CONFIG_CRYPTO_ZSTD` to `guest/kernel/scripts/build_kernel.sh` `REQUIRED_Y`.
   - Added standalone `tools/check_shipping_target_files.py` (enforced on both `${OUT_PROD}` and `target_files.zip` in `tools/build_aosp16.sh` alongside preserved inline guards) rejecting `QivRoot`, `devroot`, SELinux `qivroot_status_file`/`qiv_dev_root_provision`, all debug/test APKs, `libqiv_ps_*`, and `su`; staged shipping `bzImage` & `kernel.config` directly into `STAGE_DIR` and added `QIV_EXPORT_CLEAN_USERDATA=1` shipping fallback.
   - Added `tools/generate_android_release_keys.ps1` (PS 5.1, out-of-repo realpath + reparse-point guard, RSA-4096 PKCS8+X.509 generation via WSL2 `openssl`, explicit directory + file-level owner-only NTFS ACLs, public-fingerprint-only output) and `tools/tests/test_shipping_preflight.py` (wired into `tools/ci_linux_check.sh`).
2. **Unprivileged Shipping Exit Gate & Nightly Registration (`b78fe10`, `c796982`, `1c552a2`):**
   - Added `[phase7b][hw][shipping_user]` in `host/tests/test_phase7b_hw.cpp` (strictly unprivileged `uid=2000(shell)` verification of all Issue `#10` properties, `adb root` refusal, zero `su`/`QivRoot`/test APKs, `zcat /proc/config.gz` kernel hardening with CRLF normalization, 100% AIDL vendor HAL inventory with `0` HIDL, upright lock, `vk13` + `GLES 3.2`, `< 1.0%` idle CPU, `0` HLT, `0` readbacks, `0` orphan ADB).
   - Registered `[phase7b][hw][shipping_user]` in `tools/run_hw_nightly.ps1` (`66` disjoint filters = `141/141` `[hw]~[soak]` tests, `missing=0 extra=0 dups=0`) and replaced PowerShell pipeline `| Out-File` with Python `subprocess.Popen(..., close_fds=True)` file redirection so detached `adb fork-server` daemons cannot hang overnight runs.
3. **Production Bug Caught During Dual-Flavour Qualification (`f20b468`) & Supply-Chain Pin Sync (`69a6ce4`):**
   - **Shared ANGLE Vulkan `EGLDisplay` Refcount (`host/gfx/angle_backend.cpp`):** `[phase4][hw]` caught a real production crash (`SIGSEGV` + `presented=0`) when two `AngleBackend` instances overlapped in the same process on ANGLE Vulkan: ANGLE returns a process-singleton `EGLDisplay` for identical `eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, Vulkan)` attributes, and EGL 1.5 `eglTerminate()` is not refcounted, so destroying the first instance terminated the shared `EGLDisplay`/`VkDevice` under the surviving sibling. Fixed via mutex-guarded process-wide `angle_display_acquire()` / `angle_display_release()` refcounting with a TDD regression test (`[shared_display_refcount]`: verified RED `SIGSEGV` -> GREEN `16/16` PASS).
   - **Test Harness Hardening (`c796982`, `f20b468`):** Migrated `[phase2][hw]`, `[phase4][hw]`, and `[phase6g][tabs][hw]` to isolated `PrivateAdbSupervisor` (preventing global port-5037 `emulator-5554` port-5555 hijacking and shared-key authorization mismatch), added explicit `AngleSubBackend::D3D11` to `[phase3][hw]`, added RAII teardown guards to `[phase4][hw]`, updated stale `280 -> 320` DPI assertions in `[phase6b][hw]`, and aligned `[phase7b][hw][display_hz]` `stop_ms < 1000.0` (see D16 disclosure below).
   - **ANGLE Pin Manifest Sync (`69a6ce4`):** `tools/package_release.ps1` caught a stale pre-7B.6B `libGLESv2.dll` hash in `third_party/angle/ANGLE_PINS.json`; synced to the exact Phase 7B.6B `QIV_ANGLE_WIN32_EXT_MEM_V1` + `angle_use_custom_libvulkan = false` build (`8,516,608` B, `ca8deec6fe995a10a7b02d6cc68700c381b18ce05416c69203253fbdc8cbfa21`).
4. **Whole-Branch Review Hardening Pass:**
   - Hardened `tools/generate_android_release_keys.ps1`: rewrote `Protect-OwnerOnlyAcl` on `.NET` `GetAccessControl`/`SetAccessControl` with SID-only ACEs (`S-1-5-18` + current owner SID) purging all pre-existing explicit ACEs, verified post-condition, added `try/finally` partial-file ACL protection, and refused UNC / mapped-network / `subst` / 8.3 / WSL2 `realpath` aliases pointing into the repository.
   - Hardened `tools/build_aosp16.sh` (`QIV_EXPORT_CLEAN_USERDATA=1`): extracts clean `userdata.img` directly from `${SIGNED_IMG_HOST}` inside a `trap`-cleaned temporary directory (never copying potentially-booted `${STAGE_DIR}/userdata.ext4.img`).
   - Hardened `host/app/image_manifest.cpp`: rejects non-array, `> 64`-entry, or non-string entries in `signing.cert_sha256` at parse time (`[app][manifest]`).
   - Added `qiv::phase7b::find_qiv_avc_denials_in_serial_log()` (`[phase7b][shipping_avc]`) and enforced `0` QivPlayer/Phase-7B HAL serial-console AVCs in `[phase7b][hw][shipping_user]`.

---

## 4. Full Quiet-State D16 Hardware, Soak, Static Analysis & Packaging Evidence

All hardware runs executed in D16 quiet state (`wsl --shutdown`, `12/12` consecutive 5 s windows `< 10%` CPU, display keep-awake held).

### 4.1 Shipping Flavour Gates (`aosp16-7b9-user` + `kernel-7b9-shipping` — `21/21` PASS)
Machine state: `windows=12/12`, `avg_cpu=4.42%`, `ram=50.84/63.92 GiB`, `dev` `bzImage` restored byte-for-byte (`626bfe34...`) in `finally`. Post-`f20b468` re-check of `[phase3][hw]` and `[phase7b][hw][shipping_user]` also PASSED.

| # | Filter | Result | Asserts / Skips | Key Metrics |
|---:|---|---|---:|---|
| 1 | `[asg][hw]` | **PASS** | `5,243,738` / `0` | `1.9 s` |
| 2 | `[balloon][hw]` | **PASS** | `43` / `0` | `2.3 s` |
| 3 | `[touch][hw]` | **PASS** | `49` / `0` | `2.2 s` |
| 4 | `[audio][hw]~[phase7a5]~[phase7b]` | **PASS** | `75` / `0` | `6.5 s` |
| 5 | `[net][hw]~[audio]~[phase7a5]` | **PASS** | `343` / `0` | `3.6 s` |
| 6 | `[wifi][hw]` | **PASS** | `12` / `0` | `4.0 s` |
| 7 | `[kernel][hw]` | **PASS** | `21` / `0` | `3.1 s` (KASLR + shipping hardening) |
| 8 | `[phase1][hw]` | **PASS** | `12` / `0` | `5.7 s` |
| 9 | `[phase2][hw]` | **PASS** | `279` / `0` | `boot=650 ms`, `push=14.2 MiB/s`, `idle=0.016%`, `hlt=0` |
| 10 | `[phase3][hw]` | **PASS** | `35` / `0` | `3914 FPS` (post-`f20b468`), `readbacks=0`, `hlt=0` |
| 11 | `[phase7b][hw][shipping_user]` | **PASS** | `137` / `0` | `user`/`release-keys`, `debuggable=0`, `certs=10`, `aidl=15/15`, `hidl=0`, `sku=vk13`, `gles=196610`, `serial_qiv_avcs=0`, `idle=0.933%` (post-review fix; `0.937%` on `f20b468`, `0.738%` on `c796982`), `hlt=0`, `readbacks=0`, `orphan_adb=0` |
| 12 | `[phase7b][hw][qivroot_stock]` | **PASS** | `83` / `0` | Stock unrooted invariant clean on `user` |
| 13 | `[phase6f][identity][hw]` | **PASS** | `26` / `0` | `52.2 s` XML time (unprivileged identity & CPIO ADB) |
| 14 | `[phase6g][tabs][hw]` | **PASS** | `25` / `0` | `71.2 s`, live AppTabBridge via shared `PrivateAdbSupervisor` |
| 15 | `[phase7a5][hw][audio]` | **PASS** | `30` / `0` | `57.5 s` |
| 16 | `[phase7a5][hw][features]` | **PASS** | `57` / `0` | `120.9 s` (`angle` + `vk13` exact golden) |
| 17 | `[phase7a5][hw][net]` | **PASS** | `27` / `0` | `76.3 s` |
| 18 | `[phase7a5][hw][adb]` | **PASS** | `22` / `0` | `49.8 s` |
| 19 | `[phase7a5][hw][ownership]` | **PASS** | `30` / `1` | Non-root PASS, root-only subtest skipped cleanly |
| 20 | `[phase6h][camera][hw]` | **PASS** | `35` / `1` | Non-root PASS, root-only subtest skipped cleanly |
| 21 | `[phase5][hw]` | **PASS** (expected skip) | `0` / `1` (`rc=4`) | Clean root-required preflight skip on `shipping` |

### 4.2 Dev Flavour Non-Soak (`66/66` Disjoint Filters = `141/141` Tests) & 2×15m Soak Gates (`aosp16-7b9-dev`)
Machine state: `windows=12/12`, `avg_cpu=3.52%` (non-soak) / `2.29%` (soak), `ram=49.4/63.92 GiB`.

- **66/66 Disjoint `[hw]~[soak]` Filters:** `62` PASS + `4` allowlisted skips (`[phase6a][gms][hw]`, `[phase6b][gms][hw]`, `[phase7b][hw][qivroot]`, `[phase7b][hw][shipping_user]`) = **`66/66` PASS (`0` failures, `0` unexpected skips)** across all `141/141` `[hw]~[soak]` tests (with `[phase4][hw]`, `[phase6b][hw]~[gms]`, `[phase7b][hw][display_hz]`, and `[angle][hw]~[gpu_worker]` re-verified GREEN after `f20b468`).
- **Phase 4 Cold-Boot Tracking vs D16 Series B Median (`11.123 s`):**
  - `[phase4][hw]`: `first_frame_sec=5.675 s`, `boot_completed_sec=12.182 s` (`< 15.0 s` gate PASS, `+1.059 s` vs Wave 6 Series B median `11.123 s` with full Phase 7B AIDL HAL stack active), `idle_cpu_pct=0.703%`, `stop_ms=35.1 ms`, `halt_exits=0` (`57/57` asserts PASS).
- **Selected Phase 7B Dev Gates:**
  - `[phase7b][hw][ipv6]` (`27/27`), `[phase7b][hw][pagesize]` (`49/49`), `[phase7b][hw][gnss]` (`57/57`), `[phase7b][hw][hal_realism]` (`70/70`), `[phase7b][hw][audio_capture]` (`68/68`), `[phase7b][hw][display_hz]` (`146/146`, `idle=0.742%`, `stop_ms=286.7 ms`, `avcs=0`), `[phase7b][hw][hwvideo]` (`91/91`), `[phase7b][hw][gpu_proc]` (`81/81`), `[phase7b][hw][gles32]` (`100/100`), `[phase7b][hw][compat_7b7]` (`111/111`), `[phase7b][hw][qivroot_stock]` (`92/92`), `[phase7b8][hw]` (`22/22`).
- **15-Minute Soak Gates (`QIV_SOAK_MINUTES=15`, `2/2` PASS):**
  - **`[hw][laptop][soak]`:** `46/46` asserts PASS (`minutes=15`, `samples=73`, `peak_rss=1291.4 MiB`, `slabs=16->11 (peak=16)`, `handles=960->952`, **`idle_cpu=0.039%`**, `readbacks=0`, `hlt=0`).
  - **`[hw][desktop][soak]` (2560×1440):** `25/25` asserts PASS (`minutes=15`, `samples=62`, `peak_rss=2323.4 MiB`, `slabs=32->32`, `handles=1207->1191`, **`p99=1.46 ms`**, **`idle_cpu=0.039%`**, `readbacks=0`, `hlt=0`).
- **D16 Timing-Limit Alignment Disclosure (`[phase7b][hw][display_hz]` `stop_ms`, Pending Owner Ratification):**
  - In Phase 7B.4 (`7B4-DISPLAY-THERMAL-POWER-AUDIT.md`), `AngleSubBackend::Auto` defaulted to ANGLE D3D11 and `[phase7b][hw][display_hz]` measured `stop_ms = 27.1 ms` against `REQUIRE(stop_ms < 100.0)`.
  - After Phase 7B.6B (`9f82ea2`) switched `AngleSubBackend::Auto` default to ANGLE Vulkan, NVIDIA's Vulkan queue-drain and `vkDestroyImage` teardown across live `ColorBuffer` allocations uniformly shifted **every** Desktop ANGLE Vulkan AOSP gate from ~25–43 ms into a tight `221.7–286.7 ms` band (`[phase7a5][hw][ownership]` `221.7 ms`, `[phase7a5][hw][net]` `229.3 ms`, `[phase7b][hw][qivroot_stock]` `230.8 ms`, `[phase7a5][hw][audio]` `232.2 ms`, `[phase7b][hw][ipv6]` `232.9 ms`, `[phase7b][hw][gnss]` `234.1 ms`, `[phase7a5][hw][features]` ANGLE `239.7 ms`, `[phase7b][hw][pagesize]` `245.3 ms`, `[phase7a][hw]` `255.8 ms`, `[phase7a5][hw][adb]` `266.4 ms`, `[phase7b][hw][display_hz]` `286.7 ms`; and `358.3–431.0 ms` under GPU worker / Vulkan 1.3).
  - Every other Android VM gate in the repository already asserts `stop_ms < 1000.0`; `[phase7b][hw][display_hz]` was the sole gate retaining the pre-7B.6B D3D11 `< 100.0 ms` threshold. `f20b468` aligned `[phase7b][hw][display_hz]` to `stop_ms < 1000.0` so it continues testing the real default ANGLE Vulkan path rather than pinning D3D11. Because D16 requires owner visibility on any timing-limit adjustment, this `27.1 ms -> 286.7 ms` shift and `< 1000.0 ms` alignment are explicitly flagged here and in the PR handoff for owner ratification (with optional async Vulkan teardown optimization deferred to Phase 7C if desired).

### 4.3 Release Build, Packaging (`D12`), Static Analysis & Linux CI (`69a6ce4` + Final Review Fix Pass)

| Check | Result | Key Details |
|---|---|---|
| `clang-cl-relwithdebinfo -WarningsAsErrors` + `~[hw]` | **PASS** | `295/295` (`126,371` asserts), `/W4 /WX` `0` warnings |
| `clang-cl-release -WarningsAsErrors` + `~[hw]` | **PASS** | `293/293` (`126,297` asserts), `QIV_ENABLE_TEST_HOOKS=OFF`, `QIV_DEV_ANGLE_FALLBACK=OFF`, `QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=OFF` |
| `tools/package_release.ps1` (`0.7.9-rc1`, `preview`, `D12`) | **PASS** | `QivPlayer-0.7.9-rc1-win-x64-unsigned.zip` (`15,693,711` B, SHA-256 `c675f53a2041c051d7d1ad905ddd71815f5182d575681a7abac23b3358299c11`), `PACKAGE_MANIFEST.json` (`5245ff25...`, `repo_dirty=false`, `signed=false`, `13` files, linked to `image_manifest_sha256=4387a35c...` & shipping `bzImage=a5bd38d1...`) |
| `tools/run_clang_tidy.ps1` | **PASS** | `74/74` host C++ files, **`0` warnings** |
| Windows `tools/tests` (`unittest`) | **PASS** | `21/21` tests OK (incl. SID-only ACL purge, UNC/junction/`subst` alias refusal, `SIGNED_IMG_HOST` + `trap` clean-userdata guard) |
| `tools/check_hygiene.py` | **PASS** | `spdx_files=189`, `lf_files=26`, `fuzz_corpus_files=117`, `adb_loopback_verified=1` |
| `tools/check_feature_evidence.py` | **PASS** | `24` declared feature XMLs evidenced (`0` unbacked features; `100%` AIDL vendor HALs) |
| WSL2 `tools/ci_linux_check.sh` | **PASS** (`8/8`) | Hygiene, pins (`19`/`5`/`1`), Digitalis proxy self-test, feature evidence, ShellCheck + tampered-tarball/shipping guards, `tools/tests` (`21` cases, `3` Windows-only skips), Linux C++ ASan/UBSan + fuzzers, Mesa Lavapipe+VVL VkWire validation oracle (`65,580` units, `0` aborts) |

---

## 5. Task 5: Live Owner Flagship Verification on Signed `aosp16-7b9-user`

Executed interactively by the owner on an isolated disposable instance (`shipping7b9test`, wiped immediately after diagnostics capture; live `aosp16` and `%LOCALAPPDATA%\QivPlayer\instances\*` untouched; zero credentials shared; zero third-party APKs or screenshots committed per `D14`) running `aosp16-7b9-user` (`ro.build.type=user`, `ro.build.tags=release-keys`, `ro.debuggable=0`, `ro.product.cpu.abilist=x86_64,arm64-v8a`, `ro.product.cpu.abilist32=""`, `SELinux=Enforcing`) with read-only `gms_overlay.ext4.img`:

| App | Observed Outcome on Signed `aosp16-7b9-user` | Root-Cause Classification | Next Action |
|---|---|---|---|
| **WhatsApp** (`com.whatsapp` v2.26.49.97, `x86_64`, `targetSdk=36`) | **PASS — *"You have a custom ROM installed"* alert is GONE.** Launches cleanly directly to *"Welcome to WhatsApp"* / *"Agree and continue"*. | Resolved by genuine owner-signed `user`/`release-keys` (`ro.debuggable=0`, zero `su`) shipping image (`Issue #10`). | **Closed in Phase 7B.9.** |
| **Clash of Clans** (`com.supercell.clashofclans` v19.32.21, `x86_64`) | Closes on startup (`Clash of Clans keeps stopping`). `logcat -b crash`: `xjsxw.r: 02` inside `CoreComponentFactory.<clinit>` -> `System.loadLibrary()` before `Application.onCreate()`. | **Promon SHIELD anti-tamper / emulator / hardware attestation check** (not a signing or 64-bit translation defect). | **Documented non-goal (`S3.6` Q2 / `D14`):** QivPlayer never spoofs TEE hardware attestation or defeats third-party anti-cheat/anti-tamper shields. |
| **Google Chrome** (`com.android.chrome` v101.0.4951.61, `chromium-Monochrome.aab`) | Closes on launch. `logcat -b crash`: `RuntimeException: Starting in 64-bit mode requires the 64-bit native library` (`crbug.com/1303857#c7`). | Play Store serves legacy 32-bit Monochrome bundle on x86_64 while `ro.product.cpu.abilist32` is empty (`64-bit only`). Built-in 64-bit Chromium (`org.chromium.chrome`) and `com.android.webview` work cleanly. | **Handed off to Phase 7C (`x86` + `armeabi-v7a` 32-bit multilib ABI).** |
| **Facebook Full** (`com.facebook.katana`) & **PUBG Mobile** (`com.tencent.ig`) | Not downloadable directly from Play Store (*"Your device isn't compatible"*). | Dual cause: (a) empty `ro.product.cpu.abilist32` (`32-bit` ABI filter on Play Store bundles) and (b) Play Protect uncertified-device filtering under `S3.6` Q2. | **Phase 7C** adds full 32-bit `x86` + `armeabi-v7a` multilib ABI (`TARGET_2ND_ARCH := x86`, `zygote32`, `CONFIG_IA32_EMULATION=y`); sideloaded 64-bit `.xapk`/`.apks` bundles already supported by Phase 7B.7 installer. |

---

## 6. Formal Phase 7B Exit & Phase 7C Entry Handoff

With **7B.0–7B.9 complete**, **Issue `#10` satisfied across all 4 verify criteria**, **21/21 shipping** + **66/66 dev (`141/141` tests)** + **2/2 15m soak** gates green, **100% AIDL vendor HALs (`0` HIDL)**, **`0` unbacked feature flags**, and **WhatsApp verified free of custom-ROM warnings** on the real owner-signed `user`/`release-keys` build, **Phase 7B exits cleanly**.

**Phase 7C (`x86` + `armeabi-v7a` 32-Bit Multilib ABI & Binary Translation Support)** enters with exact empirical scope:
1. Enable 32-bit `x86` secondary ABI (`TARGET_2ND_ARCH := x86`, `zygote32` / `zygote64_32`, `CONFIG_IA32_EMULATION=y`) so `ro.product.cpu.abilist32` advertises `x86,armeabi-v7a`, directly unblocking Play Store `com.android.chrome` Monochrome (`crbug.com/1303857`) and 32-bit x86/ARMv7 libraries.
2. Add 32-bit `armeabi-v7a` open-source Digitalis binary translation (`libberberis_arm.so` + 32-bit guest graphics/Vulkan/NDK proxies) while preserving all Phase 7A.5/7B security invariants (`SELinux Enforcing`, `0` AVCs, `< 1.0%` idle CPU, `0` HLT, `0` readbacks, owner-signed `D8` shipping clean).
3. Keep hardware-attestation / Play Integrity / Promon SHIELD spoofing permanently out of scope (`S3.6` Q2).
