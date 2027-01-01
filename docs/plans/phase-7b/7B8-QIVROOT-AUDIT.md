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
