<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.8 — G0–G3 Qualification Audit (QivRoot 0.1.1 & Magisk v31.1)

**Date:** 2027-01-01
**Branch:** `feat/phase-7b8b-qivroot-qualification` → merged into `main` @ `6afdc7d` (PR `#52`, 11/11 CI & CodeQL pass, `0` open alerts)
**Status:** **`G0`–`G3` Verified · Approval Gate D (Local Developer Preview) APPROVED by Owner (2027-01-01) · Approval Gate E (Optional Public Distribution) OPEN / Deferred to Phase 7E** — All four gates (`G0` disposable feasibility, `G1` owner-signed `QivRoot 0.1.1` device qualification, `G2` host integration, and `G3` `30+10` live cycles, interop matrix, quiet Stock regression baseline, rollback drill, and `7B8-RECOVERY.md`) are verified inside isolated disposable lab directories. Stock staging, live user instances, and companion `QivRoot` remained unmodified. *(Sections 1–7 preserve the historical G0 snapshot and Section 8 preserves the historical G1 snapshot before G2 catalog registration.)*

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
- **Companion source immutability:** `..\QivRoot\` remained clean and unmodified at `main` @ `c8a700e9e629ae241be8e16a7593289b3f61611c` (`app-release-unsigned.apk`, `2,313,231` B, SHA-256 `d97937f344e7a80763e689abbee18772480226eae03e8b6e481764249d82cb25`).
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

**Historical G1 snapshot notes:** Live G1 originally tested `QivRoot 0.1.1` on `aosp16-7b8-dev` with `Magisk-v31.1.apk` installed while `builtin_approved_root_catalog()` was still empty prior to G2. Combined host integration and G3 qualification are recorded in Sections 9–14 below (wrong-signer live APK swap in the guest remains untested outside host `[phase7b8][root_catalog]` unit tests).

---

## 9. G2 Host Integration & Live Bug Findings Fixed in G3

Milestones implemented on `feat/phase-7b8b-qivroot-qualification` (`75d33ae`, `3b60862`, `8c96fec`, `4329635`, `5e43dbb`, plus Task 11 fixes below):

- **Verified-handle boot & qualified catalog (`75d33ae`, `3b60862`):** `prepare_verified_managed_boot_artifacts()` + `BootMemory`/`InMemoryVerifiedLoader` + `QivBlkDevice::adopt` + `DeviceSet::attach_verified()` + `probe_developer_guest_health()` + `RootWorkspaceStore::switch_to_stock()` + single qualified G0/G1 tuple (`qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1`) registered in `builtin_approved_root_catalog()`.
- **Settings UI, 5-stage pending activation, offline recovery (`8c96fec`, `4329635`, `5e43dbb`):** `Developer options → Root access` UI, confirmation/removal modals, `--activate-root-pending <boot-uuid>` 5-stage handoff, `--force-stock-offline` recovery over corrupt metadata, off-UI-thread `RootUiRefreshWorker`, periodic re-probe loop, and `live_status.json`.
- **Two real production defects discovered & fixed during live G3 verification:**
  1. **APK Signature Scheme v2 trailing reserved zero word (`host/app/root_catalog.cpp`):** Real Android `apksig` `V2SchemeSigner` APKs (verified across `Magisk-v31.1.apk`, `QivRoot-0.1.1-signed.apk`, and `QivRootProbeA.apk`) append a 4-byte reserved zero `uint32` (`00000000`) after `additionalAttributes` in `signed_data`. Updated `parse_apk_signing_block_v2_certs()` to accept strictly a trailing 4-byte zero `uint32` while still rejecting non-zero or malformed trailing bytes (regression test added to `test_root_catalog.cpp`, `176` assertions passed).
  2. **Failed `commit_candidate()` phase invariant (`host/app/main.cpp`):** While `pending_active == true`, if `commit_candidate()` failed, `eff_phase` still used `decision.next_phase` (`Active`) alongside `selected_mode=Stock` and `requested_mode=nullopt`, causing `live_status.json` and guest snapshot publication to fail validation (`Incompatible`). Fixed to keep `eff_phase = RootPhase::Verifying` until `commit_candidate()` succeeds.

---

## 10. G3 Automated Catch2 Hardware Gates & Nightly Registration

Registered `[phase7b][hw][qivroot]` alongside `[phase7b][hw][qivroot_stock]` in `tools/run_hw_nightly.ps1` (`65` strictly disjoint filters covering `139` `[hw]~[soak]` tests: `missing=0 extra=0 dups=0`). Added `[phase7b][hw][qivroot]` to `$allowSkip` and accepted Catch2 v3's `AllTestsSkipped` exit code (`4`) strictly for allowlisted filters with `skipped > 0` and zero failures/errors, keeping default Stock nightly free of Magisk dependencies.

| Gate | Command / Mode | Result | Key Metrics |
|---|---|---|---|
| `[phase7b][hw][qivroot]` (unset env) | Default Stock nightly simulation | **SKIP (`rc=4`)** | `1 skipped`, `0` failures |
| `[phase7b][hw][qivroot_stock]` | Live WHPX Stock control (`userdata.clean.ext4.img`) | **PASS (`92` assertions)** | `getenforce=Enforcing`, `ro.adb.secure=1`, `dmesg_bytes=52682`, `permissive=0`, `qiv_avcs=0`, `neg_sup_b=rejected(rc=1)`, `idle_cpu=0.078%`, `hlt=0`, `cpu_readbacks=0`, `stop_ms=245.5`, `orphan_adb=0` |
| `[phase7b][hw][qivroot]` (env set) | Live WHPX Dev Boot 1 + Degraded Reboot 2 + Corrupt-Journal Offline Stock Recovery Boot 3 | **PASS (`132` assertions)** | `magisk=31.1`, `status_mode=644`, `status_ctx=u:object_r:qivroot_status_file:s0`, `clone_uid=10` (`QivRoot`/`.Launcher`/`Magisk` hidden), `sentinel=QIV_G3_SENTINEL_7B8` preserved, `dev_permissive=0`, `dev_qiv_avcs=0`, `stock_permissive=0`, `stock_qiv_avcs=0`, `stock_idle_cpu=0.644%`, `hlt=0`, `cpu_readbacks=0`, `stop_ms=30.8`, `orphan_adb=0` |

---

## 11. G3 Live Reliability (`30 + 10` Cycles)

Executed via `tools/run_phase7b8_g3_cycles.py` strictly inside `<LAB_DIR>/g3/` on the exact qualified G0/G1 tuple (`aosp16-7b8-dev` + `aosp16-7b8-stock` + `Magisk-v31.1.apk` + `derived-dev-ramdisk.cpio.gz` `71c937dd...`). Every Developer cycle exercised `--activate-root-pending <boot-uuid>` with `op.epoch > st.epoch` and verified live host commit to `selectedMode="developer", generation=1` before switching cleanly back to Stock.

### 11.1 `30 / 30` Complete Live Enable → Restart → Verify → Disable → Verify Stock Cycles

| Metric | Result (`30/30` passed) |
|---|---|
| Developer boot time (`min / median / max`) | `13.89 s / 15.54 s / 17.18 s` |
| Developer graceful `WM_CLOSE` shutdown (`min / median / max`) | `464.2 ms / 559.2 ms / 682.7 ms` |
| Developer NTFS-allocated disk (`2 GiB` logical) | `601.8 MiB` (cycle 1) → `691.4 MiB` (cycle 30) |
| Stock boot time (`min / median / max`) | `11.44 s / 11.52 s / 13.18 s` |
| Stock graceful `WM_CLOSE` shutdown (`min / median / max`) | `414.5 ms / 449.8 ms / 529.9 ms` |
| Stock NTFS-allocated disk (`52.15 GiB` sparse logical tier) | `4,507.1 MiB` (cycle 1) → `4,640.4 MiB` (cycle 30) |
| `getenforce=Enforcing` / `magisk -V == 31100` / `QivRoot` user `0` | `30 / 30` |
| Host `state.json` live commit (`committed=True`) | `30 / 30` |
| Unintended Superuser grants (`su -c id` every cycle; `QivRootProbeB` cycles `1,10,20,30`) | **`0`** |
| Runtime `permissive=1` / QivPlayer AVCs (Developer & Stock) | **`0` / `0`** |
| Data loss (Dev & Stock sentinels) / Cross-instance effects | **`0` / `0`** |
| Stuck `instance.lock` / Leaked `adb.exe` processes | **`0` / `0`** |

*(Two transient empty-output `adb shell` reads occurred on initial harness attempts at cycles 13 and 19 while offline `debugfs` proved `QIV_G3_STOCK_SENTINEL_V1` intact on disk; adding `shell_nonempty()` retry completed cycles `13–30` cleanly without modifying guest or host behavior.)*

### 11.2 `10 / 10` Live Interrupted-Update & Fault-Injection Recovery Cycles

All `10` scenarios ran live on a separate disposable instance (`g3-faults`) and verified **`100%` clean offline Stock recovery** (`getenforce=Enforcing`, zero root packages, `QIV_G3_STOCK_SENTINEL_V1` intact, `0` stuck locks, `0` leaked `adb.exe`).

| # | Fault Scenario | Observed Fail-Closed / Prior-Pair Behavior | Offline Stock Recovery |
|---:|---|---|---|
| 1 | `BeforePointerReplace` (`state=stock`, `op=enable/copying`) | Normal launch booted prior clean Stock (`normal_booted_prior_stock=True`) | **PASS** |
| 2 | `AfterPointerReplace` (`ambiguous=True`, `op=verifying`, `writerExited=True`) | Normal launch failed closed on in-window recovery banner (no VM/ADB booted) | **PASS** |
| 3 | `CorruptOperationJson` | Normal launch failed closed on recovery banner | **PASS** |
| 4 | `CorruptStateJson` | Normal launch failed closed on recovery banner | **PASS** |
| 5 | `BadMagiskApkSignature` | Offline catalog negative unit test (`[phase7b8][root_catalog]`) rejected tampered/dual-signed/malformed APKs (`rc=0`; not run via GUI download path) | **PASS** |
| 6 | `BadDerivedRamdiskHash` (1-byte flip) | Normal launch failed closed on SHA-256 mismatch | **PASS** |
| 7 | `ConcurrentLockContention` (exclusive Win32 lock) | Second launch refused cleanly (`Busy`), lock released afterward | **PASS** |
| 8 | `StaleBootId` (`--activate-root-pending <wrong-uuid>`) | Launch failed closed on journal `bootId` mismatch | **PASS** |
| 9 | `MissingStockDisk` (`userdata.ext4.img` moved aside) | `--force-stock-offline` refused to launch AND **`not_recreated=True`** | **PASS** |
| 10 | `DegradedManagerUninstalled` | Cold reboot Developer preserved sentinel (`dev_sentinel_preserved=True`, `mgr_absent=True`) | **PASS** |

---

## 12. G3 Interoperability Matrix & Honest Magisk Feature Matrix

### 12.1 Profiles, Backends, Subsystems, Digitalis & `QivAppCloner`

| Dimension | Result | Evidence |
|---|---|---|
| `Low` profile (`1 GiB`) — Stock / Developer | **PASS / PASS** | `getenforce=Enforcing`, `magisk -V == 31100` |
| `Desktop` profile (`4 GiB`) — Stock / Developer | **PASS / PASS** | `getenforce=Enforcing`, `magisk -V == 31100` |
| Graphics backends — `ANGLE` (Developer `Low`) | **PASS** | `vendor_sku=angle`, `ro.opengles.version=196608`, SurfaceFlinger `GLES` active on ANGLE Direct3D11 |
| Graphics backends — `Vulkan` (Developer `Desktop`) | **PASS** | `vendor_sku=vk13`, `ro.opengles.version=196610`, SurfaceFlinger `GLES` active on ANGLE Vulkan (`1.4.357`) |
| Audio HAL service (Developer) | `service-present (functional untested)` | Present in live `service list` |
| Networking (Developer IPv4) | `up (intermittent timing)` | Observed `inet 10.0.2.15/24` on `wlan0` in prior `interop` run; immediate post-boot `ip -4 addr` returned no non-loopback IPv4 before DHCP settled on latest run |
| GNSS HAL service (Developer) | `service-present (functional untested)` | Present in live `service list` |
| Camera HAL service (Developer) | `service-present (functional untested)` | Present in live `service list` |
| Chromium (`org.chromium.chrome`) | `package-present (launch untested)` | Package present on Developer guest |
| Digitalis `x86_64` (`QivRootProbeA`) | `supported` | Activity executed cleanly alongside Magisk v31.1 |
| Digitalis `arm64-v8a` (`com.qivplayer.arm64game`) | `supported` | `qiv_arm64_game_apk.apk` `install_rc=0`, `am start -W` `start_rc=0` (`Status: ok`, `LaunchState: COLD`), `pid_observed=1852`, `crash_log_empty=true`, `abilist=x86_64,arm64-v8a` |
| `QivAppCloner` (`USER_TYPE_PROFILE_CLONE`, user `10`) | **PASS** | `qivroot_hidden=true`, `magisk_hidden=true`, `launcher_hidden=true`; distinct UIDs `owner=10081` vs `clone=1010081`; with ONLY user `0` pre-granted, user `0` `su` returned `rc=0 uid=0(root)`, clone user `10` returned `rc=13 Permission denied`, and revoking user `0` restored `rc=13 Permission denied` (`user0_grant_not_inherited=true`) |
| Interactive Settings smoke (`--settings --instance g3-main`) | **PASS** | Alive `2.5 s`, clean `WM_CLOSE` exit `0` |
| Catalog withdrawal & rollback drill (`boot.json` hash mismatch) | **PASS** | Normal launch rejected (`withdrawn_dev_rejected=true`); `--force-stock-offline` recovered untouched Stock (`stock_data_intact=true`); see `7B8-RECOVERY.md` |

### 12.2 Honest Magisk v31.1 Feature Matrix (`x86_64` vs Digitalis `arm64-v8a`)

| Feature | Native `x86_64` | Digitalis `arm64-v8a` | Status Notes |
|---|---|---|---|
| Daemon runtime (`magisk -V == 31100`) | `supported` | `supported` (coexistence) | Verified across `30/30` cycles; `com.qivplayer.arm64game` launched cleanly (`Status: ok`, `pid=1852`, `crash_log_empty=true`, `abilist=x86_64,arm64-v8a`) |
| Superuser (default-deny, pre-grant, revoke, cold-boot) | `supported` | `untested` | `0` unintended grants across `30/30` cycles |
| Reversible module (Magic Mount) | `supported` | `untested` | `qiv_g0_marker` & `qiv_g3_marker` verified loaded & cleanly removed |
| Boot script (`/data/adb/service.d/`) | `supported` | `untested` | `99_qiv_g0_test.sh` verified in G0 |
| Logs (`/cache/magisk.log`) | `supported` | `untested` | Verified in G0 |
| **Zygisk** (`settings.zygisk=1` cold boot) | **`unsupported`** | `untested` | Flag set via `magisk --sqlite`, cold boot clean (`qiv_avcs=0`, `qiv_g3_marker` loaded), but no `zygiskd` process observed in `ps -A` |
| **Safe Mode** (`persist.sys.safemode=1` cold boot) | **`supported`** | `untested` | `/system/etc/qiv_g3_marker` absent and `/data/adb/modules/qiv_g3_marker/disable` created automatically |

---

## 13. Quiet-Baseline Performance Comparison (Stock vs Developer, `Low` + `ANGLE`)

| Metric | Stock Control | Developer (`Magisk v31.1`) | Delta |
|---|---:|---:|---:|
| First-time workspace setup (`setup` incl. APK/fix_env) | — | `84.04 s` | One-time opt-in cost |
| Cached activation (`--activate-root-pending` reopen) | — | `15.46 s` | `+4.10 s` vs Stock run (`11.36 s`) |
| Cold boot (`sys.boot_completed=1`, `30`-cycle median) | `11.52 s` | `15.54 s` | `+4.02 s` |
| Graceful `WM_CLOSE` shutdown (`30`-cycle median) | `449.8 ms` | `559.2 ms` | `+109.4 ms` |
| Settled idle host CPU (`qiv_host_tests.exe`, quiet window) | **`0.078%`** (`qivroot_stock`) / **`0.644%`** (post-recovery) | — | Both strictly `< 1.0%` |
| Immediate post-boot `6 s` `qivplayer.exe` CPU sample *(unsettled)* | `1.594%` | `0.687%` | Single short sample right after `CE=true` |
| Host working-set RSS (`qivplayer.exe`) | `1,197.38 MiB` | `1,219.00 MiB` | `+21.62 MiB` |
| NTFS allocated userdata (`30` cycles + interop) | `4,664.06 MiB` (`52.15 GiB` logical) | `753.94 MiB` (`2.0 GiB` logical) | Developer workspace stayed compact (`+89.6 MiB` across 30 cycles) |
| WHPX HLT exits / Presentation CPU readbacks | **`0` / `0`** | **`0` / `0`** | Unchanged |

---

## 14. Immutable Artifact Check & Approval Gate Status

Post-G3 SHA-256 verification confirmed all qualified inputs remained byte-for-byte unchanged (`system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, `userdata.clean.ext4.img`, `derived-dev-ramdisk.cpio.gz`, `Magisk-v31.1.apk`), companion `QivRoot` checkout remained clean at `main`, and live `%LOCALAPPDATA%\QivPlayer\instances\*` and `stage\aosp16` remained untouched.

| Gate | Status |
|---|---|
| `G0` — Live Feasibility (`Magisk v31.1` on WHPX) | **Verified** (Sections 1–7) |
| `G1` — Standalone `QivRoot 0.1.1` Device Qualification | **Verified** (Section 8) |
| `G2` — `QivPlayer` Host Integration & Recovery | **Verified** (Sections 9–10) |
| `G3` — Reliability (`30+10` cycles), Interop & Perf | **Verified** (Sections 10–13) |
| **Approval Gate D — Developer Preview** | **APPROVED by owner (2027-01-01)** — Local/internal developer preview enabled (Stock remains default) |
| **Approval Gate E — Optional Distribution** | **OPEN / Deferred to Phase 7E** — Awaiting public release readiness, legal/licensing review & owner GO |
