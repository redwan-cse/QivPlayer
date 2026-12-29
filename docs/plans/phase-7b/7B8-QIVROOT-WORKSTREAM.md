<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.8 — Optional Per-Instance Developer Root Access (`QivRoot` Companion Integration & Magisk Qualification)

**Date:** 2026-12-29
**Status:** Planned (offline companion work T0–T4 & T1b prep verified; G0 live lab on hold until Phase 7B.8 milestone & owner approval)
**Roadmap Position:** `Phase 7B.0–7B.3 (DONE)` → `Phase 7B.4–7B.7 (Display/Thermal/ADPF, HW Video, GPU Process/Vk1.3/ES3.2, Flagship Apps & AIDL Camera)` → **Phase 7B.8 (`QivRoot` Integration & Qualification — this workstream)** → **Phase 7B.9 (Phase 7B Exit Gate)** → **Phase 7C (`armeabi-v7a` 32-bit ARM)**
**Companion Repository:** `..\QivRoot\` (separate repository boundary analogous to `..\QivAppCloner\`; zero Magisk APKs, keys, raw logs, or machine-specific paths in Git)

---

## 1. Product Promise & Hard Security Boundaries

A developer can opt into root access (**Device Settings → Developer options → Root access**) on **one selected QivPlayer instance**, manage per-app grants, modules, and Zygisk strictly through the **official Magisk manager (`com.topjohnwu.magisk`)**, and return to the untouched original **Stock** Android environment from Windows even when the rooted guest cannot boot, ADB is unavailable, or networking is offline.

### Non-Negotiable Invariants
1. **Stock stays unrooted, clean, and default:** New, migrated, and cloned instances default to **Stock**. Neither `QivRoot` nor `Magisk` ever ships in the stock `system.erofs.img` / `vendor.erofs.img`, public release installers, or Git. Stock maintains `androidboot.selinux=enforcing`, **zero permissive domains**, `0` QivPlayer AVCs, `ro.adb.secure=1` loopback-only ADB, `< 1.0%` idle host CPU, `0` HLT exits, and `0` presentation CPU readbacks.
2. **Per-instance data isolation & atomic boot/data pairing:** Rooted execution uses a separate host-private sibling store (`developer/<instance-uuid>/generations/<id>/`) keyed by a persistent, non-reused instance UUID — completely outside the stock instance tree deleted by `delete_instance()`. Boot artifacts (`android-ramdisk.cpio.gz` + `boot.json`) and writable `userdata.ext4.img` are selected, committed, and rolled back atomically as a pair. Rooted writes are never merged back into Stock.
3. **Host owns authority; guest status is diagnostic only:** Windows owns boot selection, owner confirmation, instance locking, transactional journaling, and offline recovery. Guest status (`contract/v1/status.schema.json`) cannot authorize host mutations, trigger activation, or redirect boot files. Losing the Magisk manager after activation enters `degraded` status without silently wiping or rolling back developer data.
4. **Offline stock recovery without Android/ADB/network:** **Boot stock now** resolves the original Stock pair independently of developer journals, guest health, or ADB. Missing Stock files surface an explicit repair prompt and never trigger silent default-disk recreation.
5. **No policy weakening, implicit grants, or integrity bypass:** Global SELinux enforcement stays ON in both Stock and Developer modes (any permissive `magisk` domain difference is strictly Developer-workspace-only and requires explicit owner approval against a measured stock policy diff at G0). Zero automatic superuser grants (for apps, ADB, `QivRoot`, or `QivAppCloner` profiles), zero root concealment or Play Integrity bypass, zero arbitrary host command channels, and zero Windows elevation.
6. **Licensing & distribution isolation:** Upstream Magisk is GPLv3+ and is never bundled in Git or base AOSP images; it is obtained separately by explicit user consent and verified by exact SHA-256 + Android v2 signer certificate digest before use. `QivRoot` signing identity and distribution license require an explicit owner decision before G4.

---

## 2. Why Phase 7B.8 Is the Selected Milestone

Placing `QivRoot` integration at **Phase 7B.8** (immediately after **7B.7** and directly before the **7B.9** Phase 7B Exit Gate) satisfies every technical dependency without disrupting flagship app/game compatibility:

1. **Zero disruption to flagship compatibility (`7B.4`–`7B.7`):** Resolves Play Store/graphics/media blockers first (HWC3 multi-mode/VBlank/Thermal/ADPF in `7B.4`, Codec2 hardware video in `7B.5`, sandboxed `qiv_gpu_worker.exe` + Vulkan 1.3 + ES 3.2 in `7B.6`, and Chrome/flagship apps/AIDL Camera/Developer Options tab in `7B.7`).
2. **Builds once on the stabilized Android 16 stack:** `7B.4`–`7B.7` modify the guest Linux 6.1 kernel, vendor HALs (HWC3, Thermal, Power, Codec2, AIDL Camera), `qiv_blk` TRIM, and Settings Developer Options UI. Qualifying `QivRoot` at `7B.8` avoids invalidating G0/G3 Magisk boot tuples across four intermediate kernel/image churns.
3. **Complete interoperability matrix:** `QivRoot` G3 qualification requires interoperability testing across `Low` and `Desktop` profiles, ANGLE + Vulkan, audio, GNSS, camera, Chromium, Digitalis, and **`QivAppCloner`** (`USER_TYPE_PROFILE_CLONE` secondary profiles must never inherit root grants or see the `QivRoot` launcher).
4. **Parallel offline runway:** Offline `QivRoot` app/tool development (T5 UI, T6 `MagiskManager` verifier, T7 `verify_qivroot.py` — clearly separated from live G0/G1 device qualification) can advance inside `..\QivRoot\` while QivPlayer executes `7B.4`–`7B.7`.

---

## 3. Ownership Split Across Repositories

| Component | Owner | Responsibilities |
|---|---|---|
| **Host Lifecycle, UI & Boot Selection** | **`QivPlayer`** (`host/app/`, `host/devices/`, `host/vmm/`, `host/shell/`, `tools/build_aosp16.sh`) | Persistent non-reused instance UUID, sibling `developer/<uuid>/` transactional store & durable commit journal (`host/app/root_workspace.*`), Device Settings → **Developer options → Root access** UI + Windows owner confirmation + cancellable progress + offline **Boot stock now** recovery, `BootMemory` / `QivBlkDevice::adopt` verified-handle handoff, unified private loopback ADB server supervision across all clients (including `AppTabBridge` & GUI tools), separate opt-in developer AOSP product build (`QivPrebuilt_QivRoot` in `product/app`, never in stock), and read-only host→guest status delivery. |
| **Companion App, Contract & Verification Tools** | **`QivRoot`** (`..\QivRoot\`) | `com.qivplayer.qivroot` Kotlin Android 16 system app (disabled launcher alias enabled only for eligible foreground owner user 0; read-only status display; verified explicit launch of `com.topjohnwu.magisk`; zero privileged permissions or shell), versioned `contract/v1/status.schema.json` + fixtures + `RootSnapshot.kt`, pure reference `lifecycle_model.py` + `transitions.md`, offline `verify_release.py` + `verify_qivroot.py`, and sanitized G0–G4 compatibility evidence. |
| **Superuser Policy, Modules & Zygisk** | **Official Magisk Manager** (`com.topjohnwu.magisk`, upstream) | Obtained separately by user consent; verified by exact asset SHA-256 + v2 certificate SHA-256; owns all Superuser grants (pre-granted in v31.1), modules, Zygisk, and logs. |
| **App Cloning Compatibility** | **`QivAppCloner`** (`..\QivAppCloner\`) | Stays independent; included in `7B.8` G3 interoperability testing to prove clone profiles cannot see `QivRoot`, inherit root grants, or trigger host actions. |

---

## 4. Independent Audit of Current Companion Baseline (`..\QivRoot\`, 2026-12-29)

Audited read-only on `..\QivRoot\` branch `codex/offline-feasibility` (`0685374` + local unstaged/untracked deliverables):

### Verified & Reusable
- **Offline Python verification suite:** Independently re-executed read-only — **Windows Python: `86/94` passed (`8` skipped, `0` failed)** and **WSL Ubuntu Python: `93/94` passed (`1` skipped, `0` failed)**; all `94` distinct test cases pass across the two platforms (`test_preflight`, `test_verify_release`, `test_native_cache`, `test_lifecycle_model`, `test_harness_model`).
- **T3 Status Contract & Kotlin Reader:** Independently verified via offline WSL Gradle (`:app:testDebugUnitTest` + `:app:testReleaseUnitTest` `BUILD SUCCESSFUL`; JUnit XML reports confirm **`13/13` debug** and **`13/13` release** `RootSnapshotTest` cases passed, `0` failures/skips). Strict streaming Gson reader enforces 4,096 B cap, duplicate-key rejection, monotonic sequence, boot/generation/instance binding, 30 s TTL, and fail-closed rejection of paths/commands.
- **T4 Reference Lifecycle Model:** Pure state machine (`lifecycle_model.py`, `34` unit tests, `36` replayed transition rows in `contract/v1/transitions.md`) cleanly defines the durable commit boundary, crash recovery before/after pointer replacement, degraded resume without data loss, and offline stock recovery.
- **T2 Release Verifier:** Sealed `memfd_create` + `F_SEAL_*` inspection (`verify_release.py`) verified official `Magisk-v31.1.apk` (`10,679,283` B, SHA-256 `89cefac0...6e7`, single v2 signer `b4cb83b4...ee6`, `com.topjohnwu.magisk` `31100`, all `7` x86_64 `.so` ELF payloads); approval catalog stays empty (`unapproved`).
- **Reusable C++ seams from prototype patches (`tools/lab/qivplayer-{lab,handoff}.patch`):**
  1. `host/vmm/boot_memory.hpp` (`BootMemory` type-erased view over `SlabAllocator`) + `VerifiedLoader` hook in `VmConfig` — enables pathless verified kernel+initramfs loading and WHPX-free loader unit testing.
  2. `QivBlkDevice::adopt(DiskHandle, bool read_only)` + `attach(bus, slabs)` split — eliminates TOCTOU between overlapped handle verification and block-device attachment.

### Gaps, Corrections & Architecture Decisions Needed Before `7B.8`
1. **Re-baseline off mid-7B.3 commit `052591cf9d07`:** Prototype patches were built against `052591cf9d07` + `aosp16-7b2`; `QivPlayer` `main` is now at `2d5e608` (Phase 7B.3 merged, live stage promoted) with the 5 frozen ABI fields unchanged (`asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12`, `render_control_sha256=b88860b2...`). At `7B.8`, start fresh from the post-`7B.7` `main` commit and a clean `repo_dirty=false` candidate image (`relwithdebinfo`/`release`, not only `clang-cl-debug`).
2. **Keep prototype `--qiv-lab` harness out of production `qivplayer.exe`:** Do **not** apply `qivplayer-lab.patch` / `qivplayer-handoff.patch` blindly to `main`. Refactor only the reusable core (`BootMemory`, `QivBlkDevice::adopt` with an `INVALID_HANDLE_VALUE` guard in `HandleCloser`, and clean C++23 `host/app/root_workspace.*` using modern signing/verification without legacy PKCS#1 v1.5 test scaffolding).
3. **Replace the 288 GiB SATA `D:` fresh-userdata proposal:** Instead of allocating a separate 288 GiB VHDX on slow SATA `D:` to re-export 1.54M AOSP files solely to generate a 2 GiB empty `userdata.img`, generate the clean unbooted `userdata.img` directly from QivPlayer's own dedicated `7B.8` NVMe AOSP candidate build on `/mnt/wsl/aosp-out` (capturing `userdata_image_info.txt`, `file_list.txt`, `e2fsck -fn`, recursive `debugfs` inventory, and SHA-256) without touching live staged `userdata.ext4.img` or existing user instances.
4. **Key G0 technical risk — early writable `PREINITDEVICE` storage:** QivPlayer's `fstab.qivplayer` exposes `/dev/block/qiv_blk0` (`system` EROFS), `/dev/block/qiv_blk1` (`vendor` EROFS), and `/dev/block/qiv_blk2` (`data` unencrypted ext4, `latemount`), with no `/metadata` or `/persist` block device. G0 must verify how `magiskinit` selects `PREINITDEVICE` on QivPlayer's unencrypted `/data` (or whether an isolated developer-only metadata partition is required) without ever writing to Stock.
5. **Unified private loopback ADB server supervision:** Extend `host/app/app_tab_bridge.cpp` and GUI ADB helpers (aligning with `docs/plans/phase-7a5/FOLLOW-UPS.md` items #20 and #25) so every client targets one owner-bound private loopback server (`-H 127.0.0.1 -P <S> -s 127.0.0.1:<G>`, never `5037`) with strict `ANDROID_USER_HOME` + `USERPROFILE` key isolation before G0/G2.
6. **Complete offline T5–T7 in `..\QivRoot\`:** `QivRoot` currently has only T3 (`RootSnapshot.kt`); `RootActivity.kt`, `RootViewModel.kt`, disabled launcher alias + `UserManager` owner guard (T5), `MagiskManager.kt` package/signer/digest verifier (T6), and `verify_qivroot.py` (T7) remain to be implemented.

---

## 5. Gate Sequence, Tasks, Approval Points & Rollback

| Gate | Scope & Mandatory Acceptance Evidence | Explicit Owner Approval Required |
|---|---|---|
| **Pre-7B.8 Offline Prep** *(safe now in `..\QivRoot\`)* | Implement & JVM/Python unit-test T5 UI/alias/owner guard, T6 `MagiskManager` verifier, T7 `verify_qivroot.py`, and reconcile `QivRoot/README.md` (strictly labeled offline/synthetic — no G0/G1 live claim). | None beyond existing offline prep authorization (keep changes local/uncommitted unless authorized). |
| **G0 — Feasibility (`T1b` on post-7B.7 baseline)** | Clean `repo_dirty=false` NVMe candidate build (`userdata.img` provenance + `e2fsck -fn`), unified private loopback ADB isolation proof (including distinct fallback-key negative control), sequential fresh controls: (1) Stock control (`SELinux Enforcing`, `0` permissive domains, `0` AVCs, neither app), (2) Manager-only control (`magisk -V` negative), (3) Developer candidate (reproducible derived ramdisk hash pre-overlay, verified `PREINITDEVICE`, measured effective SELinux policy diff vs stock, `magisk -V == 31100`, explicit owner grant + revocation on harmless first-party fixture, denial for second fixture & ADB, two cold boots, and manual offline return to untouched Stock without ADB/network). | **Approval Gate A (Pre-G0):** Exact host/guest/kernel/Magisk v31.1 tuple, isolated disposable lab directory, and time-limited disposable developer-only SELinux exception for `u:r:magisk:s0` (global enforcing mandatory; zero permissive stock domains). |
| **G1 — Standalone `QivRoot` App (`T5`–`T7`)** | Clean reproducible release APK + manifest (`verify_qivroot.py`), zero privileged permissions, disabled launcher alias + private target, real `MagiskManager` explicit launch & mismatch/removal handling, Android interaction & accessibility tests on isolated G0 guest. | **Approval Gate B (Signing & License):** Owner-held `QivRoot` signing identity (outside Git/CI) and project license selection. |
| **G2 — `QivPlayer` Integration (`T8`)** | Dedicated feature branch in `QivPlayer`: persistent instance UUID + sibling `developer/<uuid>/` transactional store (`host/app/root_workspace.*`), `BootMemory` + `QivBlkDevice::adopt`, `Developer options → Root access` UI + owner confirmation + offline **Boot stock now**, separate opt-in developer AOSP build (`QivPrebuilt_QivRoot` in `product/app`, alias provisioning verified on clean install/reboot/reset, absent from stock & secondary users), read-only host→guest status transport, and full fault-injection + CI/CodeQL/clang-tidy/hygiene green. | **Approval Gate C (Integration Branch):** Explicit owner GO to land `QivRoot` host integration on an isolated `QivPlayer` PR branch. |
| **G3 — Reliability & Interoperability (`T9`)** | **30** complete enable → restart → disable cycles + **10** interrupted-update recovery cycles on exact qualified tuple; `0` data loss, `0` unintended grants, `0` stuck locks, `100%` offline stock recovery after every injected fault; full interop across `Low`/`Desktop`, ANGLE/Vulkan, Audio, GNSS, Camera, Chromium, Digitalis, and **`QivAppCloner`** secondary profiles; quiet idle CPU (`< 1.0%`), `0` HLT exits, `0` presentation readbacks. | **Approval Gate D (Developer Preview):** Owner sign-off for limited developer preview. |
| **G4 — Optional Developer Release** | Repeatable signed build, legal/GPLv3 separate-acquisition review, operator runbook (`RECOVERY.md`), catalog withdrawal & rollback drill, and published support matrix. | **Approval Gate E (Distribution):** Explicit owner GO for optional developer distribution (Stock remains default). |

### Rollback & Failure Recovery
- **Catalog withdrawal:** Any regressed host/guest/Magisk tuple is immediately removed from the approved catalog for new activations; existing developer workspaces keep offline **Boot stock now** recovery without silent data mutation or deletion.
- **Host crash before/after commit:** Crashes before atomic pointer replacement recover to the complete previous pair; crashes after replacement keep the new pair; ambiguous or corrupt developer state preserves all pairs and boots Stock independently.

---

## 6. Next Executable Offline Step

1. Keep `QivPlayer` focused on **Phase 7B.4** (Multi-Mode High-Refresh HWC3, Host VBlank Sync, Standard DPI/20:9, Runtime Rotation, P-Core Pacing, Thermal/Power ADPF HALs & Display Settings UX) — zero disruption to the active `7B.*` roadmap.
2. In parallel (optional, zero risk to `QivPlayer`), finish offline pure-code & unit-test implementation of **T5** (`RootActivity`/`RootViewModel`/owner guard/disabled alias), **T6** (`MagiskManager` signer+SHA-256 verifier), and **T7** (`verify_qivroot.py`) inside `..\QivRoot\` so the companion app is ready when QivPlayer reaches **Phase 7B.8**.
3. Do **not** allocate the proposed 288 GiB SATA `D:` VHDX or boot any rooted guest yet; re-baseline G0 cleanly on the post-`7B.7` NVMe candidate build and request **Approval Gate A** at the start of **Phase 7B.8**.
