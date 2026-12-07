<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Digitalis ARM64 Native Bridge Patches (OpenBook `berberis.pcache`)

QivPlayer pins upstream `DigitalisX64/platform_frameworks_libs_binary_translation` (Apache-2.0, `android16` branch, commit `66b3fa60c507b98b226593b18c94787859d77de3`) via [tools/sync_digitalis.sh](../../../../tools/sync_digitalis.sh) out-of-tree inside `/mnt/wsl/aosp/src/frameworks/libs/binary_translation`.

Upstream `66b3fa6` already includes:
- Full ARM64 → x86_64 Berberis backend (`libberberis_arm64.so`) + 57 guest NDK proxy libraries (`enable_arm64_to_x86_64.mk`).
- Targeted `InvalidateGuestRange()` without unnecessary `FlushGuestCodeCache()` stalls.
- Single-threaded Zygote `PreZygoteForkUnsafe()` safety (guest loader thread starts strictly after Zygote fork inside `NdktNativeBridge::Initialize()`).

`apply_digitalis_patches.sh` idempotently layers QivPlayer's OpenBook persistent cache (`qiv_pcache.hpp`) on top of `NdktNativeBridge::LoadGuestLibrary()`:
- Stores checksummed (`FNV-1a` 64-bit) `.pcache` metadata under `/data/misc/berberis/<hash>.pcache` atomically via temp-file + `rename()`.
- Validates magic (`QPCH`), version, library fingerprint (`path + size + mtime`), and payload checksum on load; corrupt files are automatically unlinked and regenerated cleanly (`QIV_PCACHE_CORRUPT_RECOVERED`).
- Spawns zero threads in Zygote.
