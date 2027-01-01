<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.8 — Optional Per-Instance Developer Root Access (`QivRoot` Companion Integration & Magisk Qualification)

**Date:** 2027-01-01 (Synchronized with `QivRoot 0.1.1` @ `c8a700e`, Phase 7B.8 G0–G3 qualification, PR `#52` @ `6afdc7d`, and Owner Gate D Approval)
**Status:** **`G0`–`G3` Verified · Approval Gate D (Local Developer Preview) APPROVED (2027-01-01) · Approval Gate E (Optional Public Distribution) OPEN / Deferred to Phase 7E** — Stock remains clean, unrooted, and default; `30/30` live enable/restart/disable cycles, `10/10` live fault-injection recovery cycles, interop matrix, quiet Stock regression baseline, rollback drill, and `7B8-RECOVERY.md` completed. See `docs/plans/phase-7b/7B8-QIVROOT-AUDIT.md` and `docs/plans/phase-7b/7B8-RECOVERY.md`.
**Roadmap Position:** `Phase 7B.0–7B.7 (DONE, main @ 30635c6)` → **Phase 7B.8 (`QivRoot` Integration & Qualification — this workstream)** → **Phase 7B.9 (Phase 7B Exit Gate & Owner-Signed `D8` Shipping Verification)** → **Phase 7C (`x86` + `armeabi-v7a` 32-bit Multilib ABI & Binary Translation)**
**Companion Repository:** `..\QivRoot\` ([redwan-cse/QivRoot](https://github.com/redwan-cse/QivRoot), separate repository boundary analogous to `..\QivAppCloner\`; zero Magisk APKs, private keys, raw logs, or machine-specific paths in Git)

---

## 1. Product Promise & Mandatory Architectural Boundaries

A developer can opt into root access (**Device Settings → Developer options → Root access**) on **one selected QivPlayer instance**, manage per-app grants, modules, and Zygisk strictly through the **official Magisk manager (`com.topjohnwu.magisk`)**, and return to the untouched original **Stock** Android environment from Windows even when the rooted guest cannot boot, ADB is unavailable, or networking is offline.

### Non-Negotiable Security & Data-Safety Boundaries
1. **Stock remains the default environment:** New, migrated, and cloned instances default to **Stock**. Neither `QivRoot` nor `Magisk` ever ships in the stock `system.erofs.img` / `vendor.erofs.img`, public release installers, or Git. Stock maintains `androidboot.selinux=enforcing`, **zero permissive domains**, `0` QivPlayer AVCs, `ro.adb.secure=1` loopback-only ADB, `< 1.0%` idle host CPU, `0` HLT exits, and `0` presentation CPU readbacks.
2. **Stock must remain independently recoverable:** Offline **Boot stock now** resolves the original Stock boot/data pair independently of developer journals, Android UI, ADB, or network access. Missing stock files surface an explicit repair action and **never** trigger silent replacement-disk recreation.
3. **Existing user data preserved & per-instance isolation:** Rooted execution uses a separate host-private sibling store (`developer/<instance-uuid>/generations/<id>/`) keyed by a persistent, non-reused instance UUID — strictly outside the ordinary instance tree deleted by `delete_instance()`. Matching boot artifacts (`android-ramdisk.cpio.gz` + `boot.json`) and writable `userdata.ext4.img` are selected, committed, and rolled back atomically as a pair. Rooted writes are never merged back into Stock, and developer workspaces are **never** deleted automatically (removal requires a separate stopped-instance owner workflow).
4. **Host owns authority; guest status is read-only diagnostic only:** Windows owns boot selection, owner confirmation, exclusive instance locking, transactional journaling, and recovery. Guest-reported status (`contract/v1/status.schema.json`) cannot authorize host operations, commit an activation, or redirect boot files. `QivRoot` remains an unprivileged Android system companion app with zero privileged permissions, zero general shell, zero root permission broker, and zero production preview or debug bypass hooks.
5. **No policy weakening, implicit grants, elevation, or integrity bypass:** Global SELinux enforcement remains mandatory in both Stock and Developer modes; Stock must contain **zero permissive domains**, and any developer-specific policy exception (`u:r:magisk:s0` and associated rule diffs) requires separate written owner review against a matched stock control before any developer boot. Zero automatic superuser grants (for apps, ADB, `QivRoot`, or `QivAppCloner` profiles), zero Windows host elevation, zero arbitrary host command interfaces, and zero root concealment or Play Integrity bypass.
6. **Unsupported combinations unavailable & clean licensing isolation:** Unsupported host/guest/kernel/adapter/APK pairings remain unavailable until independently qualified (a release tag alone never enables a pairing). Upstream Magisk is GPLv3+ and is never bundled in Git, stock images, or normal installers; it is obtained separately after explicit user consent and verified by exact SHA-256 + single APK Signature Scheme v2 certificate SHA-256. `QivRoot` signing identity and distribution license remain owner decisions prior to release.

---

## 2. QivRoot 0.1.1 — Verified Standalone Baseline

Independently verified read-only against `..\QivRoot\` (`main` @ `c8a700e9e629ae241be8e16a7593289b3f61611c`, clean working tree) and GitHub Actions (`redwan-cse/QivRoot`) on 2027-01-01.

| Field | Independently Verified Value |
|---|---|
| **Repository & Branch** | `https://github.com/redwan-cse/QivRoot` · `main` |
| **Final Verified Commit** | `c8a700e9e629ae241be8e16a7593289b3f61611c` |
| **Application Source Commit** | `f5cd719cf704578d16172fdb8d816a9aec637c59` (verified ancestor of `c8a700e`) |
| **Version / Version Code** | `0.1.1` / `2` |
| **Android Package** | `com.qivplayer.qivroot` (`minSdk=36`, `targetSdk=36`, `permissions=[]`) |
| **Manifest Hardening** | Private target `.RootActivity` (`exported=false`), default-disabled `.Launcher` alias (`enabled=false`, `exported=true`), `zipalign -c -P 16 4` |
| **Unsigned Release APK** | `app-release-unsigned.apk` · `2,313,231` bytes · SHA-256 `d97937f344e7a80763e689abbee18772480226eae03e8b6e481764249d82cb25` |
| **Source Input SHA-256** | `7cfac5601567418fe3efe4b6f1f2f74ed14ddb246bbc66b3c3ed5e7346c2f0bd` (`docs/evidence/qivroot-candidate.json`) |
| **Release & Signing Status** | `unsigned-review-only` (`signer_sha256: null`, `approved_pairing: null`) — review input only; no production signing identity or approved host/guest pairing exists |
| **Research Manager Pin** | Upstream `Magisk-v31.1.apk` (`com.topjohnwu.magisk`, `31100`, `10,679,283` B, APK SHA-256 `89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7`, single v2 signer SHA-256 `b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6`, approval `unapproved`) |
| **Live Gate Status** | **`G0`–`G3` Verified** · **Gate D (Local Developer Preview): APPROVED (2027-01-01)** · **Gate E (Optional Public Distribution): OPEN / Deferred to Phase 7E** |

> **Historical baseline note:** Earlier records (`2026-12-29` `codex/offline-feasibility` @ `0685374` with `86`/`93` Python & `13`/`13` JVM tests, `QivRoot 0.1.0` receipt `qivroot-0.1.0.json`, and historical isolated debug host builds on QivPlayer `052591cf9d07` / `aosp16-7b2`) remain preserved in `..\QivRoot\docs\evidence\` as archival snapshots only; `QivRoot 0.1.1` (`c8a700e`) supersedes them as the authoritative standalone baseline.

---

## 3. Completed Offline Deliverables

`QivRoot 0.1.1` completed all seven offline readiness audit remediations inside `..\QivRoot\`:

1. **Lifecycle and commit safety (`T4`):** Unexpected runtime exit invalidates pending activation; writer ownership loss requires explicit reconciliation; stale boot identities cannot authorize a commit; commits require fresh evidence and verified host ownership; interrupted activation preserves the previous committed pair.
2. **Repeat activation and workspace recovery (`T4`):** Explicit reopening (`reopen`) of a previously committed developer workspace (`last_committed`) is modeled distinctly from separate retry handling (`retry`) for an interrupted first activation; existing developer data is preserved; missing stock files block ordinary retirement; `30` synthetic activation and recovery cycles are covered in the reference model *(at standalone `0.1.1` baseline those counted as `0` live cycles; `30/30` live physical cycles were subsequently executed in G3 — see `7B8-QIVROOT-AUDIT.md` Section 11)*.
3. **Status delivery and freshness (`T3`):** Interruptible off-UI-thread status reading (`SnapshotReader.read()`), `1,500 ms` deadline and cancellation handling, replay and stale callback protection, monotonic sequence floor preservation across reconnects, manager version consistency checks, and render-time freshness checks preventing expired observations from restoring readiness *(at standalone `0.1.1` baseline; subsequently verified live in G1/G3)*.
4. **Android instrumentation infrastructure (`T5`):** Pinned `AndroidJUnitRunner`, separate instrumentation APK (`app-debug-androidTest.apk`), `4` prepared device test cases (`RootDeviceTest.kt`), and CI verification of test-fixture isolation proving the production APK contains zero test-only provisioning fixtures *(subsequently executed live in G1: `OK (4 tests)` in `0.037 s`)*.
5. **Manager navigation reliability (`T5`/`T6`):** Bounded `10 s` manager inspection deadlines, coalescing of superseded checks, `2 s` single re-inspection recovery when successful dispatch produces no pause callback (never a second launch), fresh owner eligibility and package verification on every entry/dispatch, explicit-only manager launch, and automated consistency checks across pinned identities and UI guidance.
6. **Candidate verification and provenance (`T7`):** Strict unsigned candidate receipt verification (`tools/verify_qivroot.py`), Git source ancestry and raw input digest validation (`tools/ci/check_android.sh`), byte-for-byte reproducible unsigned release builds, synthetic signed-review policy tests (independent signer, receipt, expiry, and pairing record requirements), and improved SDK tool failure diagnostics *(trusted signed-review allowlist remains empty until owner signing approval)*.
7. **First-launch provisioning contract (`T5`/`T8`):** Synthetic `ProvisioningFixture.kt` covering foreground unlocked non-headless owner-user (user 0) eligibility, secondary-user / profile / clone denial, original system application placement directly under `/product/app/QivRoot/` or `/system/product/app/QivRoot/`, package/signer/APK identity requirements, and reset/update/repeated provisioning scenarios *(production provisioning belongs to Phase 7B.8 `T8` QivPlayer integration)*.

### Phase 7B.8 Task Completion Tracking

| Task | Current Status | Notes |
|---|---|---|
| **T0 — Project and build foundation** | Complete | SDK 36, JDK 17, Gradle 8.11.1 wrapper checksum pinned |
| **T1a — Feasibility inventory** | Complete | Clean NVMe post-7B.7 candidate measured & verified (`7B8-QIVROOT-AUDIT.md`) |
| **T1b — Live feasibility (`G0`)** | **Verified** | Sequential Stock / Manager-only / Developer (`Magisk v31.1`) controls, SELinux diff, cold boots, offline Stock recovery (`13a3620`, `3df07b8`) |
| **T2 — Release verification** | Complete (distribution approval Gate E open) | `Magisk-v31.1.apk` verified offline & live (`root_catalog.cpp` v2 trailing zero fix) |
| **T3 — Status contract** | Complete | `contract/v1/status.schema.json` + bounded read-only `/data/misc/qivroot/status.json` live transport verified |
| **T4 — Lifecycle reference model** | Complete | Reference model + C++23 host `RootWorkspaceStore` verified (`75d33ae`, `3b60862`) |
| **T5 — Android companion UI** | **G1 Verified** | Private `.RootActivity`, owner-user-0-only `.Launcher`, `RootDeviceTest` `4/4` live (`6de5c83`, `4f75169`) |
| **T6 — Manager identity and navigation** | **G1 Verified** | Live `Magisk` verification & `Open Magisk` navigation verified (`7B8-QIVROOT-AUDIT.md` Section 8) |
| **T7 — APK verification** | Complete (production signing Gate E open) | Owner-local `QivRoot 0.1.1` signed & verified via `verify_qivroot.py` |
| **T8 — QivPlayer integration (`G2`)** | **Verified** | Host lifecycle, private ADB, `BootMemory`/`QivBlkDevice::adopt`, opt-in dev image, Settings UI, 5-stage activation, offline recovery (`75d33ae`..`5e43dbb`) |
| **T9 — Reliability qualification (`G3`)** | **Verified** | `30/30` live cycles + `10/10` fault recoveries + interop matrix + `QivAppCloner` + quiet Stock baseline + rollback drill (`3269679`) |
| **Final release and distribution gates (`G4`)** | **Gate D APPROVED · Gate E Deferred (Phase 7E)** | Gate D approved 2027-01-01 for local developer preview; Gate E (public distribution, legal/GPLv3 review, owner GO) deferred to Phase 7E |

---

## 4. Verified Test Evidence

### GitHub Actions (`redwan-cse/QivRoot`, commit `c8a700e9e629ae241be8e16a7593289b3f61611c`)
- **Pre-merge verification (`ci/phase-7b8-hardening`):** [Run 52727300905](https://github.com/redwan-cse/QivRoot/actions/runs/52727300905) — **4/4 jobs passed** (`Python and contracts (ubuntu-24.04)`, `Python and contracts (windows-2025)`, `Windows handle ownership`, `Android 36 builds, lint, JVM and reproducibility`).
- **Post-merge verification (`main`):** [Run 52728222296](https://github.com/redwan-cse/QivRoot/actions/runs/52728222296) — **4/4 jobs passed** *(preceding audit run `52726101646` on `0fe5c71` also passed 4/4 before the lint-ID reporting commit `c8a700e`)*.

| Verification Check | Verified Result (Run `52728222296`) | Scope Distinction |
|---|---|---|
| Ubuntu Python (`ubuntu-24.04`) | **119 passed**, 1 platform skip (`test_rejects_windows_junction`) | Synthetic fixtures + 5 real ext4 private-cache tests in hosted runner temp home (does not requalify local WSL storage) |
| Windows Python (`windows-2025`) | **113 passed**, 7 platform skips (5 native ext4 + 2 POSIX cache) | Synthetic fixtures + Windows junction/path checks |
| Distinct Python cases across both platforms | **120 / 120 passed** | Offline unit/contract tests only |
| Debug JVM unit tests (`:app:testDebugUnitTest`) | **49 / 49 passed** (`0` failures/errors/skips) | Pure JVM unit tests (5 suites) |
| Release JVM unit tests (`:app:testReleaseUnitTest`) | **49 / 49 passed** (`0` failures/errors/skips) | Pure JVM unit tests (5 suites) |
| Windows handle ownership (`[handles]`) | **4 / 4 passed**, `11` assertions | Compiled standalone against Windows SDK + pinned Catch2 v3.8.1 from `qivplayer-handoff.patch` (`HandleCloser` skips both `nullptr` and `INVALID_HANDLE_VALUE`) |
| Lifecycle model (`test_lifecycle_model.py`) | **43 passed** | Pure reference state machine; `30` synthetic cycles count as `0` live cycles |
| Lifecycle return statements exercised | **79 / 79** | Verified via AST trace (`tools/ci/check_repository.py`) |
| Shared status fixtures (`contract/v1/fixtures/`) | **12 validated** (9 valid, 3 invalid rejected) | JSON Schema Draft 2020-12 + Kotlin/Python contract checks |
| Debug & Release APK builds | **Passed** | Local debug-signed + unsigned release (`2,313,231` B) |
| Instrumentation APK assembly (`:app:assembleDebugAndroidTest`) | **Passed** (`4` cases in `RootDeviceTest.kt`, test-only class isolation verified) | Historical standalone baseline; subsequently executed live on `aosp16-7b8-dev` in G1 (`OK (4 tests)`, `0.037 s`) |
| Android lint (Debug & Release) | **0 errors**, 3 non-blocking version warnings per variant | Per variant: `1` `AndroidGradlePluginVersion` + `2` `GradleDependency` |
| Release reproducibility (`tools/ci/check_android.sh`) | **Passed** (`d97937f3...cb25`) | Primary checkout, clean clone, two fresh Git exports, and GitHub Actions produced byte-identical unsigned release APK bytes |
| Git integrity & whitespace checks | **Passed** | `git diff --check`, wrapper checksums, source ancestry, input SHA-256 |

---

## 5. Ownership Split Across Repositories

| Component | Owner | Responsibilities |
|---|---|---|
| **Host Lifecycle, UI, ADB Supervision & Opt-In Dev Image** | **`QivPlayer`** (`host/app/`, `host/devices/`, `host/vmm/`, `host/shell/`, `tools/build_aosp16.sh`) | Persistent non-reused instance UUID, sibling `.developer/<uuid>/` transactional store & durable commit journal (`host/app/root_workspace.*`), Device Settings → **Developer options → Root access** UI + Windows owner confirmation + cancellable progress + offline **Boot stock now** + stopped-instance **Remove developer workspace**, `BootMemory` / `VerifiedLoader` / `QivBlkDevice::adopt` verified-handle handoff (preserving `QIV_BLK_OP_DISCARD` and guarded `HandleCloser`), unified private loopback ADB server supervision across all clients (`AppTabBridge`, GUI tools, tests), dedicated opt-in developer AOSP product module `QivRoot` installing strictly to **`/product/app/QivRoot/QivRoot.apk`** (never `QivPrebuilt_QivRoot` and never in Stock), owner-user-0-only first-launch alias provisioning, and bounded `<= 4,096 B` read-only host→guest status delivery. |
| **Companion App, Contract & Verification Tools** | **`QivRoot`** (`..\QivRoot\`) | `com.qivplayer.qivroot` Kotlin Android 16 system app (`0.1.1`, disabled `.Launcher` alias, private `.RootActivity`, owner-only `UserManager`/`KeyguardManager` + `/product/app/QivRoot` placement enforcement, verified explicit launch of `com.topjohnwu.magisk`, zero permissions or shell), versioned `contract/v1/status.schema.json` + fixtures + `RootSnapshot.kt`, pure reference `lifecycle_model.py` + `transitions.md`, offline `verify_release.py` + `verify_qivroot.py`, and sanitized compatibility evidence. |
| **Superuser Policy, Modules & Zygisk** | **Official Magisk Manager** (`com.topjohnwu.magisk`, upstream) | Obtained separately by user consent; verified by exact asset SHA-256 + single v2 certificate SHA-256; owns all Superuser grants (pre-granted in v31.1), modules, Zygisk, and logs. |
| **App Cloning Compatibility** | **`QivAppCloner`** (`..\QivAppCloner\`) | Stays independent; included in `7B.8` `G3` interoperability testing to prove `USER_TYPE_PROFILE_CLONE` secondary profiles cannot see `QivRoot`, inherit root grants, or trigger host actions. |

---

## 6. Phase Entry Criteria

All entry prerequisites below must be satisfied and reviewed before launching any live Phase 7B.8 experiment:

- [x] **Preceding QivPlayer phases through `7B.7` completed:** `7B.0`–`7B.7` merged into `main` @ `30635c6` (`PR #50`, 11/11 CI & CodeQL green, `0` open alerts) and promoted to live `aosp16` (`30e1ba2`, `repo_dirty=false`, 100% AIDL vendor HALs, `Developer options` Settings tab slot ready).
- [x] **Historical D-drive rebuild proposal superseded:** The earlier `288 GiB` SATA `D:` fresh-userdata rebuild proposal (`t1b-userdata-proposal.md`) is permanently superseded; Phase 7B.8 generates clean unbooted `userdata.img` provenance directly from QivPlayer's own NVMe AOSP build on `/mnt/wsl/aosp-out` without touching live `stage/aosp16` or `%LOCALAPPDATA%\QivPlayer\instances\*`.
- [x] **Clean NVMe candidate build & provenance established:** Build and record exact `repo_dirty=false` host executable (`relwithdebinfo`/`release`), `bzImage`, `kernel.config`, `IMAGE_MANIFEST.json`, `system.erofs.img`, `vendor.erofs.img`, pristine `android-ramdisk.cpio.gz`, and clean unbooted `userdata.img` (`userdata_image_info.txt`, `e2fsck -fn`, recursive `debugfs` inventory, SHA-256), plus the 5 frozen ABI fields.
- [x] **Guarded Windows host implementation requalified:** Historical isolated builds (`052591cf9d07` / `qivplayer-handoff.patch`) are archival evidence only; implemented and requalified `BootMemory` + `QivBlkDevice::adopt` (with guarded `HandleCloser` and preserved `discard_enabled_`) cleanly on post-`7B.7` `main`.
- [x] **Unified private loopback ADB supervision demonstrated:** Routed `AppTabBridge`, GUI tools, and test runners through one owner-bound private loopback server (`-H 127.0.0.1 -P <S>`, never `5037`, isolated `ANDROID_USER_HOME` + `USERPROFILE`, pinned `ADB_VENDOR_KEYS`) and proved unauthorized fallback keys are rejected (`FOLLOW-UPS.md` `#20`, `#25`).
- [x] **Disposable lab storage budget & isolation boundaries confirmed:** Executed strictly inside `<LAB_DIR>` outside live `stage/aosp16`, `%LOCALAPPDATA%\QivPlayer\instances\*`, and `..\QivRoot\`.

---

## 7. Integration Work Checklist (Updated Through G3)

### A. Entry & Host Foundations (Pre-G0)
- [x] Add persistent non-reused RFC 4122 lowercase UUIDv4 `instance_uuid` in `host/app/instance_manager.*`, regenerate on `clone_instance()`, block `delete_instance()` while `.developer/<uuid>/` exists, and add strict non-recreating Stock check for offline recovery (`757386e`, `c26ae2e`).
- [x] Implement unified `PrivateAdbSupervisor` (`-H 127.0.0.1 -P <S>`, isolated key home, Job Object ownership, PID/image check) across `AppTabBridge`, `main.cpp`, and hardware tests (`a3aa11f`..`3d4402c`, `FOLLOW-UPS.md` `#20`, `#25`).
- [x] Implement `BootMemory` / `VerifiedLoader` and `QivBlkDevice::adopt` / `attach_verified` (guarded `HandleCloser`, preserving `QIV_BLK_OP_DISCARD`).
- [x] Implement clean NVMe unbooted `userdata.img` provenance export (`e2fsck -fn`, `debugfs` inventory, SHA-256) and pass the live Stock Control baseline (`3fc56d3`, `a6e17e7`).

### B. `G0` — Live Feasibility Gate (**Verified**)
- [x] **Stock control:** Boot clean Stock candidate (`SELinux Enforcing`, `0` permissive runtime domains, `0` QivPlayer AVCs, `ro.adb.secure=1`, private ADB isolation including distinct unauthorized fallback-key negative control, neither `QivRoot` nor `Magisk` present, `< 1.0%` idle CPU, `0` HLT exits, `0` readbacks).
- [x] **Manager-only control:** Installed verified `Magisk-v31.1.apk` on a separate disposable Stock disk without a patched ramdisk; verified `magisk -V` negative/absent (`rc=127`).
- [x] **Developer candidate (`Magisk v31.1`):** Derived `derived-dev-ramdisk.cpio.gz` reproducibly (`71c937dd...`), verified `PREINITDEVICE=qiv_blk2`, captured exact SELinux policy diff (`+1` permissive domain `magisk` only), verified `magisk -V == 31100`, default-deny, grant/revocation/denial, 2 cold boots, and offline return to untouched Stock (`13a3620`, `3df07b8`).

### C. `G1` — Android Application Qualification (**Verified**)
- [x] Signed `QivRoot 0.1.1` with owner-local certificate outside Git/CI; verified with `verify_qivroot.py` and `apksigner verify`.
- [x] Staged signed `QivRoot.apk` strictly in `aosp16-7b8-dev` at `/system/product/app/QivRoot/QivRoot.apk` (absent from `aosp16-7b8-stock`).
- [x] Verified private `.RootActivity` (`exported=false`), disabled-by-default `.Launcher` alias (`enabled=false`), and owner-user-0-only provisioning (`6de5c83`, `4f75169`).
- [x] Verified secondary-user, profile, and `QivAppCloner` clone isolation (no launcher entry, no inherited grants, no host action).
- [x] Verified real `PackageManager` visibility, signer reporting, and explicit `com.topjohnwu.magisk` navigation & Windows repair wording on device (note: wrong-signer live APK swap inside the guest was not performed; covered by host unit tests).
- [x] Discovered and executed all `4` prepared instrumentation tests (`RootDeviceTest.kt` → `OK (4 tests)`).
- [x] Verified dark mode, `font_scale=1.6`, rotation, force-stop/relaunch, and lifecycle recovery on device.

### D. `G2` — Host Integration & Recovery (`T8` — **Verified**)
- [x] Implemented C++23 host transactional store (`host/app/root_workspace.*`) and status contract (`host/app/root_status_contract.*`) plus WSL2 ASan/UBSan fuzzer (`fuzz_root_status_json`).
- [x] Tracked independent `requestedMode`, `selectedMode`, and `runningMode`; bound writer exit and commits to `bootId` + exclusive `InstanceLock` + fresh evidence; implemented `reopen`, `retry`, and `switch_to_stock`.
- [x] Implemented verified release catalog & official Magisk verifier (`host/app/root_catalog.*`, incl. v2 trailing reserved zero fix).
- [x] Implemented bounded `<= 4,096 B` read-only host→guest status delivery (`publish_readonly_status_snapshot`, `0644`, `qivroot_status_file`).
- [x] Activated Device Settings → **Developer options → Root access** UI, confirmation/removal modals, 5-stage `--activate-root-pending` handoff, `--force-stock-offline` recovery, and `live_status.json` (`8c96fec`, `4329635`, `5e43dbb`).
- [x] Enforced concurrent instance isolation, clone/import/deletion safety, and rejection of developer mode in `--headless` or raw overrides; passed Windows/Linux CI, `clang-tidy`, and hygiene.

### E. `G3` — Reliability & Regression Qualification (`T9` — **Verified**)
- [x] Executed **`30/30` complete live enable → restart → disable cycles** and **`10/10` live fault-injection recovery cycles** (`0` data loss, `0` unintended grants, `0` cross-instance effects, `0` stuck locks, `100%` offline stock recovery).
- [x] Executed lock contention, stale `bootId`, corrupt-journal, missing-Stock-disk (`not_recreated=true`), degraded preservation, and offline recovery tests.
- [x] Executed Stock regression and quiet-baseline performance comparisons (`0.078%` / `0.644%` settled idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `0` stock permissive/QivPlayer AVCs).
- [x] Executed interoperability matrix: `Low`/`Desktop`, `ANGLE`/`Vulkan`, subsystems, Digitalis `x86_64` & `arm64-v8a`, Magisk feature matrix (`Zygisk` `unsupported`, `Safe Mode` `supported`), and **`QivAppCloner`** profile isolation + grant non-inheritance.
- [x] Registered `[phase7b][hw][qivroot_stock]` and opt-in `[phase7b][hw][qivroot]` in `tools/run_hw_nightly.ps1` (`65` disjoint filters = `139` tests) and recorded complete evidence in `7B8-QIVROOT-AUDIT.md`.

### F. `G4` — Release Readiness (**Gate D APPROVED 2027-01-01 · Gate E Deferred to Phase 7E**)
- [x] **Gate D — Local Developer Preview sign-off:** Approved by owner (2027-01-01) after `G0`–`G3` verification (`30/30` cycles, `10/10` fault recoveries, `QivAppCloner` clone isolation, quiet Stock baseline) and PR `#52` (`6afdc7d`) 11/11 CI & CodeQL pass (`0` alerts). Stock remains default.
- [ ] *(Gate E / Phase 7E)* Production signing identity approval & repeatable signed build verification for public distribution.
- [ ] *(Gate E / Phase 7E)* Distribution and licensing review (including GPLv3+ separate acquisition of upstream Magisk and `QivRoot` project license).
- [ ] *(Gate E / Phase 7E)* Published supported compatibility matrix (`..\QivRoot\docs\compatibility.md` + `QivPlayer` audit).
- [x] Operator recovery runbook (`docs/plans/phase-7b/7B8-RECOVERY.md`) covering every `errorCode` (`runtimeUnavailable`, `managerUnavailable`, `incompatible`, `ambiguousPair`, `busy`, `timeout`, `stockMissing`), catalog withdrawal, and executed rollback drill.
- [ ] *(Gate E / Phase 7E)* Final security, performance, and qualification acceptance sign-off and explicit owner GO for optional public developer distribution (Stock remains default).

---

## 8. Acceptance and Exit Gates

| Gate | Current State | Mandatory Acceptance Criteria | Rollback / Failure Behavior |
|---|---|---|---|
| **G0 — Feasibility (`T1b`)** | **Verified** | Clean NVMe candidate + provenance, private ADB isolation + fallback-key negative control, sequential Stock / Manager-only / Developer (`Magisk v31.1`) controls, reproducible pre-overlay ramdisk hash, verified `PREINITDEVICE`, measured SELinux diff (`0` stock permissive domains, global enforcing ON), explicit grant + revocation + denial, 2 cold boots, offline Stock recovery without ADB/network. | Any policy mismatch, unknown permissive domain, missing `PREINITDEVICE`, or stock mutation stops the gate immediately; disposable lab preserves failed state for inspection without touching Stock. |
| **G1 — Standalone App (`T5`–`T7`)** | **Verified** | Owner-signed `QivRoot` APK verified independently (`verify_qivroot.py`), exact `/product/app/QivRoot/QivRoot.apk` placement in dev image only, real user-0-only `.Launcher` provisioning, real `MagiskManager` verification/replacement/navigation, `4/4` `RootDeviceTest` instrumentation tests passing on device, full accessibility/input/lifecycle verification. | Signing trust list stays empty until approved; any manifest/path/signer mismatch blocks provisioning and fails closed. |
| **G2 — Host Integration (`T8`)** | **Verified** | Isolated feature PR in `QivPlayer`, persistent UUID + `.developer/<uuid>/` transactional store, `BootMemory` + `QivBlkDevice::adopt`, `Developer options → Root access` UI + offline `Boot stock now`, read-only status transport, fault-injection suite, CI/CodeQL/`clang-tidy`/hygiene green, Stock baseline untouched. | Crash before atomic pointer replacement recovers to prior pair; crash after replacement keeps new pair; corrupt/ambiguous records preserve both pairs and allow independent Stock boot. |
| **G3 — Reliability (`T9`)** | **Verified** | `30` live enable/restart/disable cycles + `10` interrupted-update cycles, full `Low`/`Desktop` + ANGLE/Vulkan + Digitalis + `QivAppCloner` interop matrix, quiet Stock baseline (`< 1.0%` idle CPU, `0` HLT, `0` readbacks, `0` stock AVCs). | Any data loss, unintended grant, stuck lock, or failed offline recovery blocks Gate D preview sign-off. |
| **G4 — Optional Distribution** | **Gate D APPROVED · Gate E Deferred (Phase 7E)** | Gate D approved 2027-01-01 for local developer preview; Gate E (repeatable public signed build, legal/license sign-off, owner GO) deferred to Phase 7E. `7B8-RECOVERY.md` + catalog withdrawal & rollback drill verified. | Regressed tuple is immediately withdrawn from catalog for new activations while existing workspaces retain offline **Boot stock now** without silent deletion or mutation. |

---

## 9. Owner Decisions Required

Implementation and live qualification of Phase 7B.8 pause at five explicit owner gates:

1. **Approval Gate A (Pre-G0 Disposable Feasibility):** Written approval of the exact post-`7B.7` clean NVMe host/guest/kernel/Magisk v31.1 tuple, disposable lab path and storage budget, confined upstream adapter invocation, and time-limited disposable developer-only SELinux policy diff exception for `u:r:magisk:s0` (global enforcing mandatory; zero stock permissive domains; expires with the experiment).
2. **Approval Gate B (`QivRoot` Signing & License):** Selection of an owner-controlled `QivRoot` release signing certificate stored strictly outside Git and CI, approval of `QivRoot`'s project license, and approval of the external public signing/pairing review record before populating the trusted signed-review allowlist.
3. **Approval Gate C (`QivPlayer` Integration Branch):** Explicit owner GO to land `T8` host lifecycle, private ADB, verified handoff, opt-in developer AOSP build, and Settings UI changes on an isolated `QivPlayer` feature branch.
4. **Approval Gate D (Developer Preview):** **APPROVED by owner (2027-01-01)** following review of `G3` `30+10` cycle evidence, interop matrix, performance comparisons, and PR `#52` (`6afdc7d`) green CI/CodeQL for local/internal developer preview (Stock remains default).
5. **Approval Gate E (Optional Distribution):** **OPEN / DEFERRED to Phase 7E** per owner decision (2027-01-01) — final legal/licensing review (including separate upstream Magisk acquisition), production key-rotation procedures, and explicit owner GO for public developer distribution while Stock remains the default.

---

## 10. Outstanding Risks and Dependencies

1. **[Resolved in G0] Early writable `PREINITDEVICE` storage on `fstab.qivplayer`:** G0 proved `magiskinit` cleanly resolves `PREINITDEVICE=/dev/block/qiv_blk2` (`/debug_ramdisk/.magisk/preinit -> /data/adb`) without mutating Stock `fstab.qivplayer`.
2. **Exact `/product/app/QivRoot/` Soong placement requirement:** `QivRoot 0.1.1`'s `RootActivity.kt::isVerifiedSystemProductApk()` strictly requires the original system APK's parent directory to equal `/product/app/QivRoot` or `/system/product/app/QivRoot`. Staging through the generic `QivPrebuilt_<stem>` rule in `tools/build_aosp16.sh` would install to `/product/app/QivPrebuilt_QivRoot/` and fail eligibility; `T8` must use a dedicated opt-in Soong module named `QivRoot` (and scrub it on every Stock build).
3. **Unified private loopback ADB supervision (`FOLLOW-UPS.md` `#20`, `#25`):** `AppTabBridge`, `main.cpp` GUI ADB helpers, and `[phase5][hw]` must be migrated off default port `5037` / inherited `%USERPROFILE%\.android` onto one owner-bound private loopback server with strict key confinement before `G0`/`G2`.
4. **Bounded read-only host→guest status transport & monotonic clock alignment:** `T3` (`RootSnapshot.kt`) currently has no live transport (displays **Runtime unknown**). `T8` must implement a strictly one-way, cancellation-aware `<= 4,096 B` delivery mechanism with guest-aligned `SystemClock.elapsedRealtime()` timestamps, `1..30,000 ms` TTL enforcement, zero guest write authority, and `0%` idle polling CPU.
5. **Owner-only first-launch provisioning before `QivRoot` ever runs:** Because `.Launcher` is disabled by default and `.RootActivity` is private, the developer image must prove reliable post-package-scan provisioning for eligible owner user 0 across clean install, reboot, update, and reset while keeping `.Launcher` disabled for secondary users and `QivAppCloner` clone profiles.
6. **Requalification of guarded Windows host implementation:** Historical `052591cf9d07` isolated A/B builds predate the `HandleCloser` guard fix and Phases `7B.3`–`7B.7`; host changes must be rebuilt and verified cleanly on post-`7B.7` `main` (`clang-cl` `/W4 /WX`, `clang-tidy`, hygiene, CodeQL).
7. **License and distribution boundary:** Upstream Magisk is GPLv3+ and must remain separately acquired by user consent; `QivRoot` licensing and signing identity remain open owner decisions until Gate B / Gate E.
