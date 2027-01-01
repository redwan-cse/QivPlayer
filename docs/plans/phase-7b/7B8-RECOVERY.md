<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.8 — Operator Recovery Runbook (`QivRoot` Developer Root Access)

**Date:** 2027-01-01
**Scope:** Optional per-instance Developer root access (`Device Settings → Developer options → Root access`) on QivPlayer (`aosp16-7b8-stock` / `aosp16-7b8-dev` / `Magisk v31.1` / `QivRoot 0.1.1`).
**Default posture:** **Stock** remains the default, unrooted environment. Every recovery path below preserves Stock data and never silently recreates missing Stock disks.

---

## 1. Offline **Boot stock now** Recovery Procedure

Use **Boot stock now** whenever Developer mode cannot boot, `.developer/<instance-uuid>/` metadata is corrupt or ambiguous, ADB is unavailable, or networking is offline.

1. Stop the affected instance gracefully if it is still open (close the window or click **Stop** in Multi-Device Manager).
2. Either:
   - Click **Boot stock now** in **Device Settings → Developer options → Root access** (or on the in-window recovery banner), **or**
   - Launch directly from Windows PowerShell / Command Prompt:
     ```powershell
     .\qivplayer.exe --force-stock-offline --instance <instance-id>
     ```
     *(If using a non-default instances directory, add `--instances-dir <INSTANCE_ROOT>`.)*
3. **What `--force-stock-offline` guarantees:**
   - Bypasses `.developer/<instance-uuid>/` journals, Android UI, ADB, and network access completely.
   - Verifies that the original Stock `userdata.ext4.img`, `system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, and `bzImage` exist and are regular non-reparse files.
   - **Never** recreates a missing `userdata.ext4.img` (fails closed with `stockMissing` instead of masking data loss).
   - Boots clean Stock (`androidboot.selinux=enforcing`, `0` permissive runtime AVCs, `0` QivPlayer AVCs, `ro.adb.secure=1` loopback-only ADB, neither `QivRoot` nor `Magisk` present).
   - Preserves developer generation files untouched inside `.developer/<instance-uuid>/` for later inspection or explicit removal.
4. **Mutually exclusive / hardened CLI rules:** `--force-stock-offline` cannot be combined with `--activate-root-pending`, `--headless`, or raw disk/kernel/initramfs/cmdline/GMS overrides.

---

## 2. Error Code Action Matrix (`RootErrorCode`)

Every `RootErrorCode` emitted by `root_status_contract`, `root_workspace`, `root_controller`, or Settings diagnostics maps to **one concrete operator next step**:

| `errorCode` | Meaning | Concrete Operator Next Step |
|---|---|---|
| `runtimeUnavailable` | Magisk daemon (`magisk -V`) is not responding or stopped (for example, incomplete `/data/adb/magisk/` setup or crashed boot). | Open **Device Settings → Developer options → Root access** and click **Retry** (after completing Magisk's one-time setup prompt and restart), or click **Boot stock now** if Android cannot boot. |
| `managerUnavailable` | Official `com.topjohnwu.magisk` is absent or failed to verify on owner user `0` while Developer data remains preserved (`Degraded`). | Reinstall the exact pinned `Magisk-v31.1.apk` matching the approved catalog hash (developer data stays preserved), then re-check status in **Root access**. |
| `incompatible` | Host build, guest image (`system`/`vendor`/`kernel`/`ramdisk`), `boot.json`, derived ramdisk hash, or APK signer/version does not match an entry in `builtin_approved_root_catalog()`. | Do not force-boot Developer mode; click **Boot stock now** and update or rebuild to a matching qualified tuple before re-enabling. |
| `ambiguousPair` | `.developer/<instance-uuid>/state.json`, `operation.json`, or `generations/<n>/` is corrupt, interrupted mid-update, missing a matching pair file, or flagged `ambiguous=true`. | Click **Boot stock now** (uses `--force-stock-offline` without touching either pair), export a sanitized diagnostic if needed, then reconcile or remove the stopped developer workspace before creating a fresh one. |
| `busy` | Another QivPlayer process holds the exclusive `instance.lock`, or a stale operation epoch conflicts with committed state. | Close the running window or wait for the active enable/update operation to finish (`instance.lock` released), then retry the action. |
| `timeout` | Guest boot, private loopback ADB probe, or `Magisk` verification exceeded its bounded deadline (without committing the candidate). | Confirm the host is not severely overloaded, inspect the sanitized diagnostic export, and click **Retry** — or click **Boot stock now** to return to untouched Stock immediately. |
| `stockMissing` | One or more original Stock files (`userdata.ext4.img`, `system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, or `bzImage`) are missing or unreadable. **QivPlayer refused to recreate the disk.** | Restore the missing Stock file(s) from your backup or re-stage the Stock image set without overwriting `userdata.ext4.img`, then relaunch `--force-stock-offline`. |

---

## 3. Stopped-Instance Workspace Removal

Developer workspaces live outside the ordinary instance directory at `<INSTANCE_ROOT>/.developer/<instance-uuid>/` and are **never** deleted automatically by `delete_instance()` or **Return to stock & restart**.

1. Stop the instance and confirm `instance.lock` is released.
2. In **Device Settings → Developer options → Root access**, use **Remove developer workspace** (or manually inspect and delete `<INSTANCE_ROOT>/.developer/<instance-uuid>/` only after confirming the instance is stopped and switched back to Stock).
3. Stock `<INSTANCE_ROOT>/<instance-id>/userdata.ext4.img` remains untouched.

---

## 4. Catalog Withdrawal Procedure

When a previously qualified `(host, kernel, system, vendor, pristine ramdisk, derived ramdisk, QivRoot, Magisk)` tuple exhibits a regression, security defect, or policy issue:

1. **Immediate withdrawal:** Remove the affected `RootTupleEntry` from `builtin_approved_root_catalog()` in `host/app/root_catalog.cpp` (or update the external catalog pin) and ship the hotfix host build.
2. **Fail-closed enforcement:** Existing Developer instances whose `generations/<n>/boot.json` references the withdrawn tuple fail closed on normal launch (`Developer root tuple is not approved by the built-in catalog.`) — they never silently downgrade or wipe data.
3. **User recovery without data loss:** Affected users run **Boot stock now** (`--force-stock-offline --instance <instance-id>`) immediately with zero ADB or network access. Developer generations remain preserved on disk for forensic export or explicit user-confirmed removal.
4. **Re-qualification:** Re-adding a replacement tuple requires fresh G0–G3 evidence (clean Stock control, SELinux diff, live `30+10` cycles, interop matrix, and updated `7B8-QIVROOT-AUDIT.md`) plus owner approval.

---

## 5. Executed Rollback Drill Record (G3)

Executed live on 2027-01-01 inside an isolated disposable lab directory (`<LAB_DIR>/g3/`) via `tools/run_phase7b8_g3_cycles.py --phase interop`:

- **Scenario simulated:** Withdrawn / mismatched catalog hash — mutated `generations/1/boot.json` `ramdiskSha256` to `0000...0000` while `state.json` selected Developer generation `1`.
- **Step 1 — Normal launch rejected (fail closed):** `qivplayer.exe --instances-dir <G3_INSTANCES> --instance g3-main --android-profile low --gfx-backend angle --adb-port 15804` refused to boot the mismatched Developer image (`withdrawn_dev_rejected=true`, GUI error banner displayed with `exit_code=0` after `WM_CLOSE`, zero VM/ADB started).
- **Step 2 — Offline Stock recovery succeeded:** `qivplayer.exe --force-stock-offline --instances-dir <G3_INSTANCES> --instance g3-main --android-profile low --gfx-backend angle --adb-port 15804` booted clean Stock (`offline_stock_recovered=true`, `getenforce=Enforcing`, neither `com.qivplayer.qivroot` nor `com.topjohnwu.magisk` present, `stock_data_intact=true` confirming `QIV_G3_STOCK_SENTINEL_V1`, `0` stuck locks, `0` leaked `adb.exe`).
- **Step 3 — Clean restoration:** Restored original `boot.json` and returned `state.json` to `stock` (`generation=0`, `lastCommittedGeneration=1`).
- **Companion missing-disk check (`fault 09/10 MissingStockDisk`):** Renamed Stock `userdata.ext4.img` aside and launched `--force-stock-offline` → refused to launch (`not_recreated=true`, Stock disk was NOT recreated). Restored `userdata.ext4.img` → offline Stock boot succeeded with `QIV_G3_STOCK_SENTINEL_V1` intact.

*(**Approval Gate D** and **Approval Gate E** remain explicitly **OPEN** pending final owner sign-off.)*
