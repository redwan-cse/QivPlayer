<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.8 — G0 Disposable Feasibility Audit (`Magisk v31.1` on Clean NVMe AOSP 16)

**Date:** 2027-01-01
**Branch:** `feat/phase-7b8b-qivroot-qualification` (forked from `main` @ `3d4402c`)
**Status:** **G0 Disposable Lab Feasibility Executed** — Sequential Stock, Manager-only, and Developer (`Magisk v31.1`) controls completed on WHPX inside an isolated disposable lab directory (`<LAB_DIR>`, owner-only ACLs). Stock staging, live user instances, and the companion `QivRoot` repository remained unmodified. **No pairing or signing identity is approved** (`builtin_approved_root_catalog()` remains empty; `approval=unapproved`).

---

## 1. Verified Inputs & Provenance

All immutable Stock inputs were verified by SHA-256 before launch and again after offline Stock recovery.

| Artifact | Size (bytes) | SHA-256 | Role |
|---|---:|---|---|
| `system.erofs.img` | `1,113,182,208` | `a89232097367230b015662bcf12dec53758b53f7e2a5edc647bfa4230ba7a64b` | Immutable Stock `/system` (`ro`, `qiv_blk0`) |
| `vendor.erofs.img` | `78,745,600` | `3415c2f182af98cb56c264505f05d015ec9080e0fbe6ff1bded92f6d52df0b9a` | Immutable Stock `/vendor` (`ro`, `qiv_blk1`) |
| `android-ramdisk.cpio.gz` (pristine) | `1,658,130` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | Stock first-stage initramfs (`fstab.qivplayer` SHA-256 `d4e706462b7301b18643c794b7913ff840014c7d1ef079c6a2078ddba0755beb`) |
| `bzImage` (Linux `6.1.193`) | `6,513,664` | `32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399` | Guest kernel |
| `userdata.clean.ext4.img` | `2,147,483,648` | `cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1` | Unbooted Stock `/data` template (`e2fsck -fn` = `0`) |
| `Magisk-v31.1.apk` (research pin) | `10,679,283` | `89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7` | Upstream GPLv3+ manager (outside Git; v2 cert SHA-256 `b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6`) |

Independent offline verification via `QivRoot/tools/verify_release.py` (`_archive`, `_sdk_identity`, `sdk_verify` in WSL2 with JDK 17 + Android SDK 36 Build Tools `35.0.0`, read-only against `QivRoot`) returned `com.topjohnwu.magisk`, version `31.1` (`31100`), single v2 signer match, `approval=unapproved`.

**First-party harmless probe fixtures** (`guest/tests/qiv_root_probe_apk/`, excluded from `PRODUCT_PACKAGES` and `PRODUCT_PACKAGES_DEBUG`, built standalone with JDK 17 + SDK 36 and signed with a throwaway disposable-lab keystore outside Git):

| Fixture | Package | Size (bytes) | SHA-256 |
|---|---|---:|---|
| `QivRootProbeA.apk` | `com.qivplayer.rootprobe.a` | `12,492` | `5886771e9217fb31565a923b0508ed9ab8365d67ec2108923218f8c64c4feb12` |
| `QivRootProbeB.apk` | `com.qivplayer.rootprobe.b` | `12,492` | `0f559aaa06218d99d1003b0bdb7a23ac6851684f09f710835e4d8fd654f938f7` |

---

## 2. Reproducible Developer Ramdisk Derivation

`tools/derive_dev_ramdisk.py` produced the developer initramfs deterministically using two independent temporary workspaces (sorted SVR4 `newc` CPIO entries, `mtime=0`, sequential inodes, CRC32 XZ payloads, `gzip -n` header `mtime=0`).

- **Upstream `v31.1` layout note:** Inspection of `Magisk-v31.1.apk` `assets/boot_patch.sh` confirmed `v31.1` contains no `assets/stub.apk`; it ships `lib/x86_64/libmagiskinit.so`, `lib/x86_64/libmagisk.so`, `lib/x86_64/libinit-ld.so`, and `lib/x86_64/libmagiskboot.so`. The derived ramdisk places `libmagiskinit.so` at `init` (`0750`), backs up Stock `init` to `.backup/init`, writes `overlay.d/sbin/{magisk.xz,init-ld.xz}` (CRC32 XZ), and stores `.backup/.magisk` with `PREINITDEVICE=qiv_blk2`.
- **Output:** `derived-dev-ramdisk.cpio.gz`, `1,922,274` bytes (`+264,144` B vs pristine `1,658,130` B), `entry_count=20`, pre-ADB-overlay SHA-256 `71c937dd238946d95cd3178dc7e825bdff9dd928a986ae38e08f611150a57754`, `reproducible=true`.
- **Bounds check:** Fits within the strictest `Low` profile `1 GiB` initramfs ceiling (`1,006,632,960` B) including `65,536` B ADB overlay headroom.
- **Stock `fstab.qivplayer` preserved:** SHA-256 `d4e706462b7301b18643c794b7913ff840014c7d1ef079c6a2078ddba0755beb` identical before and after derivation.
- **Cross-check:** Magisk v31.1's own `libmagiskboot.so cpio <ramdisk> test` returned exit code `1` (valid Magisk-patched ramdisk).
- **Unit tests:** `tools/tests/test_derive_dev_ramdisk.py` passed `6/6` on both Windows Python and WSL2 Ubuntu Python (rejects bad size/SHA-256, already-patched markers, protected `stage/aosp16` and `instances/` output paths, oversized ramdisks, invalid `--preinit-device`, and verifies byte-identical deterministic CPIO normalization).

---

## 3. Sequential Live G0 Control Results (WHPX)

All live runs used isolated disposable instance directories under `<LAB_DIR>` and owner-bound private loopback ADB (`PrivateAdbSupervisor`, server port `!= 5037`, isolated `ADB_VENDOR_KEYS`).

### Control 1 — Stock Control (Clean Baseline)
- **Automated C++ gate (`qiv_host_tests.exe "[phase7b][hw][qivroot_stock]"`):** **PASS** (`91` assertions, `1` test case).
  - `getenforce=Enforcing`, `/sys/fs/selinux/enforce=1`, `ro.adb.secure=1`
  - `dmesg_bytes=53151`, runtime `permissive=0`, `qiv_avcs=0`
  - Distinct unauthorized fallback `PrivateAdbSupervisor` B: `rejected(rc=1)`
  - `which su` = absent (`rc=1`), `which magisk` = absent (`rc=1`), `com.qivplayer.qivroot` and `com.topjohnwu.magisk` absent
  - Settled idle host CPU = `0.703%` (`< 1.0%`), `hlt=0`, `cpu_readbacks=0`, `stop_ms=232.9`, `orphan_adb=0`
- **Stock binary SELinux policy capture (`<LAB_DIR>/stock_check/stock.selinux.policy`):**
  - `policyvers=30`, `759,945` bytes, SHA-256 `2c7b44add5d438a79156cb2a0402b26ce713b4d257b8e3974b36822761b42068`
  - `sepolicy-analyze permissive`: `['su']` — **Disclosure:** AOSP `bp4a-userdebug` compiles the `su` domain as permissive in policy by default (runtime `dmesg` reported `permissive=0` AVCs because no `su` process executed). Production `user` builds omit `su`.

### Control 2 — Manager-Only Negative Control
- Booted a fresh disposable copy of `userdata.clean.ext4.img` with the **pristine Stock ramdisk**.
- Installed verified `Magisk-v31.1.apk` (`install_rc=0`, `pkg_present=true`).
- Unprivileged checks: `magisk -V` exited `127` (`inaccessible or not found`), `which magisk` exited `1`, `which su` exited `1`, `getenforce=Enforcing`.
- **Result:** **PASS** (`runtime_ready_negative=true`) — installing the manager APK alone does not establish runtime readiness.

### Control 3 — Developer `Magisk v31.1` Candidate
- **Host ADB key preservation:** Serial boot trace confirmed `magiskinit: First Stage Init` handed off to Stock `.backup/init`, which logged `Preserved host ADB pubkey in /second_stage_resources/qiv_host_adb_key`, followed by `magiskinit: Second Stage Init` (`SePatchStrategy: LD_PRELOAD`, `enforcing=1`), and second-stage init logged `Staged host ADB pubkey in init memory before umount`. Private loopback ADB authorized cleanly with zero changes to `magiskinit` or Stock `init`.
- **`PREINITDEVICE` resolution:** **Resolved on `/dev/block/qiv_blk2` (`/data/adb`).** `/debug_ramdisk/.magisk/preinit -> /data/adb` mounted cleanly on ext4 `qiv_blk2` without mutating Stock `fstab.qivplayer` and without adding a separate metadata block device.
- **First-time environment setup discovery:** On initial boots (before `/data/adb/magisk/` is populated), `magiskd` started (`Magisk 31.1(31100)`), `/debug_ramdisk/magisk -V` returned `31100`, while `post-fs-data` logged `* /data/adb is not present, abort` (Boot 1) and `* Magisk environment incomplete, abort` (Boot 2), leaving `/system_ext/bin/{magisk,su}` absent. Once `/data/adb/magisk/` was populated from the verified `Magisk-v31.1.apk` (`fix_env` contract matching `assets/app_functions.sh` — interactively triggered by Magisk Manager's "Requires additional setup" prompt), Boot 3 completed `post-fs-data`, `late_start`, and `boot-complete`, exposing `/system_ext/bin/magisk` and `/system_ext/bin/su` with `magisk -V` returning `31100` (`rc=0`).
- **Default-deny (`0` automatic grants):**
  - `adb shell su -c id` (`uid=2000`): `rc=13` (`Permission denied`; daemon logged `su: request rejected (2000)`)
  - `QivRootProbeA` (`uid=10080`): `rc=13` (`Permission denied`; daemon logged `su: request rejected (10080)`)
  - `QivRootProbeB` (`uid=10081`): `rc=13` (`Permission denied`; daemon logged `su: request rejected (10081)`)
- **Explicit pre-grant & isolation (`magisk --sqlite` `policies` table):**
  - Schema: `policies (uid INT, policy INT, until INT, logging INT, notification INT, PRIMARY KEY(uid))`, `settings (key TEXT, value INT, PRIMARY KEY(key))`, `denylist (package_name TEXT, process TEXT, PRIMARY KEY(package_name, process))`.
  - Pre-granted **only** `QivRootProbeA` (`uid=10080`, `policy=2, until=0, logging=1, notification=1`):
    - `ProbeA`: `rc=0`, `uid=0(root) gid=0(root) groups=0(root) context=u:r:magisk:s0`
    - `ProbeB` (`uid=10081`): `rc=13`, `Permission denied`
    - `adb shell su -c id` (`uid=2000`): `rc=13`, `Permission denied`
- **Revocation:** Deleted `uid=10080` from `policies` and restarted `ProbeA` in a fresh process -> `rc=13`, `Permission denied`.
- **Two consecutive cold boots after revocation (Boot 4 & Boot 5):** Both preserved `getenforce=Enforcing`, `magisk -V == 31100`, `ProbeA` denied, `ProbeB` denied, identical SELinux policy SHA-256 (`cc5e4b4b...`), `dmesg` `permissive=0`, `qiv_avcs=0`, `magisk_avcs=0`.
- **Note on launch profile:** `qivplayer.exe --create-instance` initialized `instance.json` with Desktop profile defaults (`androidboot.qiv_low_ram=0`); `qiv_host_tests.exe "[phase7b][hw][qivroot_stock]"` ran `Low` profile (`1 GiB`). Derived ramdisk size checks enforced the stricter `1 GiB` Low-profile ceiling.

---

## 4. Exact SELinux Policy Diff (Control 1 Stock vs Control 3 Developer)

Measured via AOSP `sepolicy-analyze` plus deterministic binary `policydb` v30 diffing on live `/sys/fs/selinux/policy` pulled from Control 1 and Control 3 (global `getenforce=Enforcing` and `/sys/fs/selinux/enforce=1` active throughout).

| Metric | Control 1 (Stock `userdebug`) | Control 3 (`Magisk v31.1`) | Delta |
|---|---:|---:|---:|
| Policy bytes | `759,945` | `777,719` | `+17,774` |
| SHA-256 | `2c7b44add5d4...42068` | `cc5e4b4bcca7...ca1a5` | Modified at boot via `LD_PRELOAD` |
| `policyvers` / `polcaps` | `30` / `[0, 1, 2, 5, 12]` | `30` / `[0, 1, 2, 5, 12]` | Unchanged |
| Booleans | Identical | Identical | `0` changes |
| Permissive domains (`sepolicy-analyze`) | `['su']` | `['magisk', 'su']` | **`+1` (`magisk` only)** |
| Runtime `dmesg` `permissive=1` / QivPlayer AVCs / Magisk AVCs | `0` / `0` / `0` | `0` / `0` / `0` | `0` |
| Types (excluding attributes) | `2,321` | `2,324` | `+3` (`magisk`, `magisk_file`, `magisk_log_file`), `0` removed |
| Attributes | Baseline | Baseline | `0` added |
| `avtab` rule keys | `40,223` | `41,550` | **`+1,327` added, `5` modified, `0` removed** |

Breakdown of the `+1,327` added and `5` modified `avtab` rule keys:
- **Added by rule type:** `allow`: `1,311`, `allowxperm`: `15`, `dontaudit`: `1`.
- **Directly referencing `{magisk, magisk_file, magisk_log_file}`:** `1,118` added rule keys.
- **Between existing Stock types:** `209` added rule keys (`kernel` source: `204` `file` rules, `zygote`: `2`, `rootfs`: `2`, `shell`: `1`) and `5` modified existing rule keys (`init`: `2`, `kernel`: `2`, `system_server`: `1`, targeting `system_server`, `tmpfs`, `kernel`, `sdcard_type`, `adb_data_file`).

---

## 5. Magisk v31.1 Feature Matrix (`x86_64` vs Digitalis `arm64-v8a`)

| Feature | Native `x86_64` | Digitalis `arm64-v8a` | Evidence / Notes |
|---|---|---|---|
| **Daemon runtime (`magisk -V == 31100`)** | `supported` | `untested` | Requires `/data/adb/magisk/` environment initialization (`fix_env` / Manager prompt) |
| **Superuser (default-deny, pre-grant, revoke, cold-boot)** | `supported` | `untested` | Verified live on `ProbeA`, `ProbeB`, and `adb shell su -c id` |
| **Reversible sample module (Magic Mount)** | `supported` | `untested` | `qiv_g0_marker` mounted `/system/etc` (`tmpfs ro` overlay with EROFS siblings); removal restored `ABSENT` on Cold Boot 5; requires `u:object_r:system_file:s0` label and `0644`/`0755` perms when staged manually |
| **Systemless file visibility (unprivileged app UID)** | `supported` | `untested` | `ProbeA` (`mode=marker`) read `/system/etc/qiv_root_probe_marker` (`rc=0`, `QIV_SYSTEMLESS_MARKER_OK`) |
| **Boot script (`/data/adb/service.d/`)** | `supported` | `untested` | `99_qiv_g0_test.sh` executed at `late_start` (logged `service.d: exec [99_qiv_g0_test.sh]`, wrote `QIV_BOOT_SCRIPT_OK` to `/data/adb` and `/data/local/tmp`) when labeled `u:object_r:magisk_file:s0` (`0755`) |
| **Logs (`/cache/magisk.log`)** | `supported` | `untested` | Recorded startup, `post-fs-data`, `late_start`, `boot-complete`, `preinit`, rejections, module loading, and `service.d` execution |
| **Zygisk** | `untested` | `untested` | Off by default in `magisk.db`; deferred to G3 interop qualification |
| **Safe Mode** | `untested` | `untested` | Deferred to G3 recovery/interop qualification |

---

## 6. Offline Stock Recovery & Hygiene Verification

- **Offline Stock boot:** Launched disposable Stock instance with `--no-adb` (note: current `qivplayer.exe` has no `--no-network` CLI flag); remained alive for the `10 s` verification window and exited cleanly (`offline_stock_boot_alive_10s=true`).
- **Offline Stock `/data` inspection:** `e2fsck -fn` and `debugfs` verification (`inspect_stock_userdata_offline` in `tools/run_phase7b8_g0_lab.py`) confirm zero filesystem errors and absence of `/adb/magisk`, `/adb/magisk.db`, `com.topjohnwu.magisk`, `com.qivplayer.rootprobe.a`, and `com.qivplayer.rootprobe.b` inside Stock `/data`.
- **Reproducible CLI commands:** `tools/run_phase7b8_g0_lab.py` provides `prepare` (including read-only `QivRoot/tools/verify_release.py` v2-cert verification), `control1`, `control2`, `control3`, `qualify` (post-`fix_env` grant/revoke/module/`service.d`/cold-boot loop), `diff-selinux` (exact `sepolicy-analyze` + binary `policydb` v30 diff), and `offline-recovery`.
- **Post-recovery immutable input check:** All 5 Stock digests (`system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, `bzImage`, `userdata.clean.ext4.img`) matched their pre-experiment SHA-256 values byte-for-byte.
- **Boundary checks:** Companion `QivRoot` checkout remained clean (`main` untouched), live user instances under `%LOCALAPPDATA%\QivPlayer\instances\*` remained untouched, and zero APKs, keystores, or lab files were added to Git.

---

## 7. Open Notes for Gate A / Subsequent Tasks

1. **Owner Gate A review of policy delta:** Review the exact `+1` permissive domain (`magisk`) and `+1,327` added / `5` modified `avtab` rule keys above (including the `209` added / `5` modified rules touching existing Stock types, notably `204` `kernel` `file` rules) before authorizing non-disposable developer integration.
2. **Stock `userdebug` vs `user` permissive baseline:** Document clearly that Stock `userdebug` already marks `su` permissive in compiled policy; `user` release images exclude `su`.
3. **Magisk Manager first-time setup UX:** Because `post-fs-data` aborts until `/data/adb/magisk/` is populated, Task 8+ developer onboarding must guide users through Magisk Manager's one-time setup prompt + restart before declaring full runtime readiness (modules/`su` on `PATH`).
4. **Deferred to G3:** `Zygisk`, `Safe Mode`, and translated Digitalis `arm64-v8a` workloads remain `untested`.

---

## 8. G1 Owner-Signed `QivRoot 0.1.1` Developer Image & Live Device Qualification

**Status:** **G1 Device Qualification Executed on `aosp16-7b8-dev`** — Owner-only local signing keystore generated outside Git/CI, opt-in developer image built and verified byte-exact, clean Stock parity verified after incremental rebuild, Ruling PF-1 ramdisk derivation verified byte-identical, `RootDeviceTest` `4/4` passed, and live C++ read-only status delivery passed with `0` SELinux AVCs. **Distribution license:** `PolyForm-Noncommercial-1.0.0`. No secret, keystore, or APK was committed to Git.

### 8.1 Gate B Local Keystore & Public Signed `QivRoot 0.1.1` Identity

- **Keystore boundary:** Dedicated RSA-4096 PKCS12 keystore stored strictly outside Git and CI under `%USERPROFILE%\.qivplayer-keys\qivroot-release.jks` with owner-only NTFS ACLs (`SYSTEM:(F)` + workstation owner `(F)`, inheritance disabled) and CSPRNG password in `%USERPROFILE%\.qivplayer-keys\qivroot-release.pass` (never logged, printed, or passed on command lines).
- **Companion source immutability:** `J:\DevDrive\QivRoot` remained clean and unmodified at `main` @ `c8a700e9e629ae241be8e16a7593289b3f61611c` (`app-release-unsigned.apk`, `2,313,231` B, SHA-256 `d97937f344e7a80763e689abbee18772480226eae03e8b6e481764249d82cb25`).
- **Signing scheme:** APK Signature Scheme v2 only (`v1=false`, `v2=true`, `v3=false`, `v4=false`), `CN=QivPlayer QivRoot Release`, `zipalign -c -P 16 4` passed.

| Artifact | Size (bytes) | Public SHA-256 | Notes |
|---|---:|---|---|
| `QivRoot-0.1.1-signed.apk` | `2,319,579` | `4a54a95a35d4c3158feaf56d4125b8a5551a013a482c1911ba36d02ad8516576` | Outside Git (`<LAB_DIR>/qivroot/`) |
| Signer #1 certificate (`v2`) | — | `46e3194ec1843cafa78b27b4b0f35fbb2f3c7afbdee8e5668846c8b909e83be8` | RSA-4096 owner-local release key |

Independent verification via `QivRoot/tools/verify_qivroot.py` (`verify_candidate(..., unsigned=False, trusted_signer=...)` in WSL2 with JDK 17 + Android SDK 36 Build Tools `35.0.0`, read-only) returned `status="signed-for-review"`, `package="com.qivplayer.qivroot"`, `version_name="0.1.1"`, `version_code=2`, `min_sdk=36`, `target_sdk=36`, `permissions=[]`, `target_exported=false`, `launcher_enabled=false`, `alignment={"page_kib": 16, "bytes": 4}`, `source_inputs_sha256="63eb0ca78fe44ab92e27ec00774eb65ce4b86ca188f41ff9c91d12d40a390c9d"`.

### 8.2 Opt-In Developer Image (`aosp16-7b8-dev`) vs Clean Stock Rebuild (`aosp16-7b8-stock`)

`tools/build_aosp16.sh` adds opt-in `QIV_DEV_ROOT_APK` + `QIV_DEV_ROOT_SIGNER_SHA256` staging (module name strictly `QivRoot`, rejected on `shipping` / `*-user` builds, preflight-verified via `verify_qivroot.py`) and unconditional incremental scrubbing of `devroot` outputs and `devroot_board.mk` when unset.

| Image / Stage | `system.erofs.img` SHA-256 | `vendor.erofs.img` SHA-256 | `android-ramdisk.cpio.gz` SHA-256 | EROFS Verification |
|---|---|---|---|---|
| `aosp16-7b8-dev` | `5fd5fbf0a86bbae8930785d2c59b7bcca01b0dae11f437a71371fd137a06ea52` | `36a3e1de5d28f5521baff16f70ebc8118fe88e7e57f8aee384083c4ba0d573bd` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | `/product -> /system/product`; `/system/product/app/QivRoot/QivRoot.apk` byte-identical (`cmp` = `0`, `4a54a95a...6576`); `qiv_dev_root_provision.sh`, `init.qivplayer.devroot.rc`, `preinstalled-packages-qivroot.xml`, `system_ext_file_contexts`, and `system_ext_sepolicy.cil` (`45` hits) present |
| `aosp16-7b8-stock` (rebuilt after dev) | `4b5fc23d89927ac203368dc92b5add6d98caabb4437b817d8bf13d896679cc8e` | `2991f16873efe23059c5c7740df14341dd170363d93cd25a12b1684d7c8edecd` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | `STOCK_EROFS_CLEAN=true`: zero `QivRoot`, `devroot`, `magisk`, or `qivroot_status_file`/`qiv_dev_root_provision` files or SELinux entries; `/system/product/app` = `Camera2 Gallery2 ModuleMetadata QivPrebuilt_Chromium webview` |

Clean Stock templates `aosp16-7b8-stock/userdata.clean.ext4.img` (`cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1`) and `userdata_image_info.txt` (`7c10e6cfa3679c0155a09d7d09de72c58007e7aa5bec72b713cb7b48ca6c4ab9`) remained byte-identical across both builds.

### 8.3 Ruling PF-1 Derived Ramdisk Check on `aosp16-7b8-dev`

`tools/derive_dev_ramdisk.py` re-ran against `aosp16-7b8-dev/android-ramdisk.cpio.gz` (`--preinit-device qiv_blk2`):

- `pristine_ramdisk_sha256`: `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` (`1,658,130` B)
- `derived_ramdisk_sha256`: `71c937dd238946d95cd3178dc7e825bdff9dd928a986ae38e08f611150a57754` (`1,922,274` B, `entry_count=20`, `reproducible=true`)
- `fstab_qivplayer_sha256`: `d4e706462b7301b18643c794b7913ff840014c7d1ef079c6a2078ddba0755beb` (unchanged)

### 8.4 Live G1 Qualification Results (`aosp16-7b8-dev`, WHPX, Private Loopback ADB)

- **Boot & SELinux posture:** `getenforce=Enforcing`, `/sys/fs/selinux/enforce=1`, `ro.adb.secure=1`.
- **System-product placement & permissions:** `pm path --user 0 com.qivplayer.qivroot` returned `package:/system/product/app/QivRoot/QivRoot.apk` (regular non-symlink, `2,319,579` B, SHA-256 `4a54a95a...6576`, `flags=[ SYSTEM HAS_CODE ALLOW_CLEAR_USER_DATA ]`, no `UPDATED_SYSTEM_APP`, `0` requested permissions). Direct `am start -n com.qivplayer.qivroot/.RootActivity` was denied (`SecurityException: ... not exported from uid 10048`).
- **Owner-user-0-only provisioning & clone/secondary isolation:** `qiv_dev_root_provision.sh` (`qiv_dev_root_provision` coredomain, triggered on `sys.boot_completed=1` and `sys.boot_completed=1 && sys.user.0.ce_available=true`) verifies `sys.user.0.ce_available=true`, foreground user `0`, and (inside a retry loop via anonymous pipe — avoiding `mksh` here-doc temp files) parses the exact `UserInfo{0:...}` `dumpsys user` block requiring `Type: android.os.usertype.full.SYSTEM`, `State: RUNNING_UNLOCKED`, `FLAG_PROFILE` (`0x1000`) clear, `FLAG_SYSTEM` (`0x0800`) set, and `FLAG_FULL` (`0x0400`) set without matching arbitrary display names. Verified live on both fresh clean first boot and cold reboot (`enabledComponents: com.qivplayer.qivroot.Launcher`, `resolve_settled=com.qivplayer.qivroot/.Launcher`, `0` AVCs), plus synthetic `mksh` parser checks (`profile_name_valid=ALLOW`, `locked=DENY`, `profile_flag=DENY`, `headless_flag=DENY`, `bad_hex=DENY`). Newly created `USER_TYPE_PROFILE_CLONE` (user `10`) reported `installed=false`, empty `pm path`, and `No activity found`; secondary user (`11`) reported empty `pm path` and `No activity found`.
- **UI states & resilience:**
  - `Magisk` absent: rendered `QivRoot 0.1.1 · Build 2`, `Runtime unknown`, `Magisk is missing for this user.`, disabled `Open Magisk` button (`enabled=false`), and `Repair on Windows` guidance.
  - Dark mode (`yes`/`no`), `font_scale=1.6`, rotation (`1` → `0`), and force-stop/relaunch (`pid 1744` → `2244`): zero crashes (`logcat -d -b crash` empty).
  - Genuine `Magisk-v31.1.apk` installed: rendered `Verified Magisk 31.1 (31100) · com.topjohnwu.magisk`, kept `Runtime unknown` (no overclaim from manager presence), and enabled `Open Magisk` (`enabled=true`, bounds `[800,567][1120,679]`). Tapping `Open Magisk` (`960,623`) started a new task (`t12`) surfacing Android 16's `com.android.permissioncontroller/.permission.ui.GrantPermissionsActivity` notification prompt on first launch of `com.topjohnwu.magisk`. (A negative wrong-signer `com.topjohnwu.magisk` APK swap was not performed in this run; signer pins remained unmodified.)
- **Instrumentation (`RootDeviceTest`):** Installed `app-debug.apk` and `app-debug-androidTest.apk` into the disposable G1 guest and ran `am instrument -w com.qivplayer.qivroot.debug.test/androidx.test.runner.AndroidJUnitRunner` → **`OK (4 tests)`** (`0.037 s`).
- **Live C++ read-only status snapshot delivery:** Invoked compiled `qiv::app::read_guest_monotonic_ms()` + `qiv::app::publish_readonly_status_snapshot()` over `PrivateAdbSupervisor` (`uptime_ms=88660`), atomically committing a `541`-byte schema-v1 JSON snapshot to `/data/misc/qivroot/status.json` (`0644`, `u:object_r:qivroot_status_file:s0`) inside `/data/misc/qivroot` (`0755 shell:system`, `u:object_r:qivroot_status_file:s0`). Verified via `run-as com.qivplayer.qivroot.debug` (`u:r:runas_app:s0`, member of `untrusted_app_all` in `plat_sepolicy.cil`): read succeeded (`rc=0`, exact `541` B payload), while append/write (`rc=1`), unlink (`rc=1`), and sibling creation (`rc=1`) all failed with `Permission denied`.
- **SELinux & crash audit:** `dmesg` on both initial qualification and cold-reboot tap run reported `permissive=0`, `qiv_avcs=0`, `magisk_avcs=0`, `devroot_avcs=0`, and empty `logcat -d -b crash`.

**Open notes:** Live G1 tested `QivRoot 0.1.1` on `aosp16-7b8-dev` with `Magisk-v31.1.apk` installed; combined runtime status UI rendering inside `QivRoot` (reading `/data/misc/qivroot/status.json`) and wrong-signer APK negative testing remain for subsequent G2/G3 work. `builtin_approved_root_catalog()` remains empty.
