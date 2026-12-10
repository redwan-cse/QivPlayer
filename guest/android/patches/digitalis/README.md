<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Digitalis ARM64 Native Bridge Patches (Hardening + OpenBook `berberis.pcache` v2)

QivPlayer pins upstream `DigitalisX64/platform_frameworks_libs_binary_translation` (Apache-2.0, `android16` branch, commit `66b3fa60c507b98b226593b18c94787859d77de3`) via [tools/sync_digitalis.sh](../../../../tools/sync_digitalis.sh) out-of-tree inside `/mnt/wsl/aosp/src/frameworks/libs/binary_translation`.

Upstream `66b3fa6` already includes:
- Full ARM64 -> x86_64 Berberis backend (`libberberis_arm64.so`) + 57 guest NDK proxy libraries (`enable_arm64_to_x86_64.mk`).
- Targeted `InvalidateGuestRange()` without unnecessary `FlushGuestCodeCache()` stalls.
- Single-threaded Zygote `PreZygoteForkUnsafe()` safety (guest loader thread starts strictly after Zygote fork inside `NdktNativeBridge::Initialize()`).
- `/system/etc/init/berberis.rc` which already mounts `binfmt_misc` at `/proc/sys/fs/binfmt_misc` on `early-init` (so QivPlayer's `init.qivplayer.system_ext.rc` does not issue a duplicate mount).

`apply_digitalis_patches.sh` idempotently layers two QivPlayer hardening patches into `libberberis_arm64.so` (installing `qiv_pcache.hpp` under `base/include/berberis/base/qiv_pcache.hpp` so both `native_bridge/native_bridge.cc` and `runtime/arm64/translator_x86_64.cc` share a single default-visibility `HotPcRegistry` singleton with zero `Android.bp` edits):

1. **Hot-Path `logd` Silencing (`QIV_DIGITALIS_LOG_GATE_V1`)**:
   - Gates `berberis: trans#...`, `berberis: interp #...`, `berberis: post-interp ...`, and `berberis: dispatch#...` in `runtime/arm64/translator_x86_64.cc` behind `IsConfigFlagSet(kVerboseTranslation)` so normal ARM64 gaming avoids hot-path `logd` IPC stalls while retaining opt-in diagnostics via `berberis.flags=verbose-translation`.
2. **Real Hot-PC Gear-2 Profile (`QIV_OPENBOOK_PCACHE_V2_HOOK`)**:
   - Version `2` (`kPcacheVersion = 2u`, `kMaxPcacheEntriesPerLib = 4096u`, `kPcacheFlagHotGear2 = 1u`) checksummed (`FNV-1a` 64-bit) `.pcache` files stored per-UID under `/data/misc/berberis/u<uid>_<hash>.pcache` atomically via `O_EXCL | O_NOFOLLOW` temp-file + `rename()`.
   - `NdktNativeBridge::LoadGuestLibrary()` calls `qiv::pcache::on_guest_library_loaded(libpath)` strictly **after** `guest_loader_->DlOpenExt()` succeeds (skipping `RTLD_NOLOAD` probes), discovers the guest library's executable VA span via `/proc/self/maps` (with `dl_iterate_phdr` fallback), and loads persisted ASLR-relative offsets into the thread-safe `HotPcRegistry`.
   - `TranslateRegion<TranslationGear::kFirst>()` checks `qiv::pcache::is_known_hot_pc(pc)` and promotes previously-hot regions straight to `HeavyOptimizeAndInstallRegion(pc)` (emitting a one-time-per-process `QIV_PCACHE_WARM_PROMOTED` log on success via `note_warm_promotion(pc)`, or falling back to `TryLiteTranslateAndInstallRegion` with `allow_in_region_loops = true` on heavy-optimizer bail).
   - `berberis_HandleLiteCounterThresholdReached()` records newly promoted guest PCs via `qiv::pcache::record_hot_pc(state->cpu.insn_addr)` (deduplicated, clamped at `4096` entries per library, flushed atomically via a serialized `PcacheFlushCoordinator` at early bootstrap milestones `{1, 8, 32}`, every `64` new entries thereafter, and on clean exit via `std::atexit(&flush_all_dirty_profiles)` with zero background threads and RAII `errno` preservation).
   - Stale v1 headers, bad magic, size mismatches, or bitflipped payloads return `PcacheLoadStatus::Corrupt`, triggering automatic unlink and clean v2 regeneration (`QIV_PCACHE_CORRUPT_RECOVERED`); cache files owned by a foreign UID inside sticky `/data/misc/berberis` (`1777`) are rejected without trusting or unlinking (`QIV_PCACHE_FOREIGN_OWNER`).
