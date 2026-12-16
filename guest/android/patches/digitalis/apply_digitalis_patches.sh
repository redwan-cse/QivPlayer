#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently applies QivPlayer's Digitalis ARM64 hardening patches to
# frameworks/libs/binary_translation (pinned commit 66b3fa60c507b98b226593b18c94787859d77de3):
#   1. Gates hot-path translator logd spam (trans#, interp#, post-interp, dispatch#)
#      behind IsConfigFlagSet(kVerboseTranslation) [QIV_DIGITALIS_LOG_GATE_V1].
#   2. Wires OpenBook berberis.pcache v2 Hot-PC Gear-2 promotion & recording across
#      NdktNativeBridge::LoadGuestLibrary() and runtime/arm64/translator_x86_64.cc
#      [QIV_OPENBOOK_PCACHE_V2_HOOK] while preserving single-threaded Zygote safety.
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <AOSP_SRC_DIR>" >&2
    exit 2
fi

AOSP_SRC="$1"
PATCH_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BT_DIR="${AOSP_SRC}/frameworks/libs/binary_translation"
NB_CC="${BT_DIR}/native_bridge/native_bridge.cc"
TR_CC="${BT_DIR}/runtime/arm64/translator_x86_64.cc"
BASE_INC_DIR="${BT_DIR}/base/include/berberis/base"
DEST_HDR="${BASE_INC_DIR}/qiv_pcache.hpp"

if [[ ! -f "${NB_CC}" ]] || [[ ! -f "${TR_CC}" ]]; then
    echo "[QivPlayer Digitalis Patch] Skipping: Digitalis sources not found under ${BT_DIR} (run tools/sync_digitalis.sh first)."
    exit 0
fi

# Install qiv_pcache.hpp into libberberis_base_headers so both native_bridge and
# runtime/arm64/translator_x86_64.cc include the exact same header without touching Android.bp.
mkdir -p "${BASE_INC_DIR}"
if ! cmp -s "${PATCH_DIR}/qiv_pcache.hpp" "${DEST_HDR}"; then
    cp -f "${PATCH_DIR}/qiv_pcache.hpp" "${DEST_HDR}"
fi
# Clean up any legacy v1 header placement so only one canonical copy exists.
rm -f "${BT_DIR}/native_bridge/qiv_pcache.hpp"

python3 - "${NB_CC}" "${TR_CC}" <<'PYEOF'
import pathlib
import sys

nb_path = pathlib.Path(sys.argv[1])
tr_path = pathlib.Path(sys.argv[2])

# ---------------------------------------------------------------------------
# 1. Patch native_bridge/native_bridge.cc (QIV_OPENBOOK_PCACHE_V2_HOOK)
# ---------------------------------------------------------------------------
nb_text = nb_path.read_text(encoding="utf-8")
nb_changed = False

if "QIV_OPENBOOK_PCACHE_V2_HOOK" not in nb_text:
    # Upgrade cleanly if an older v1 QIV_OPENBOOK_PCACHE_HOOK was previously applied.
    v1_inc = '\n#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n#include "qiv_pcache.hpp" // QIV_OPENBOOK_PCACHE_HOOK\n#endif'
    v1_call = '\n#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n  qiv::pcache::on_guest_library_loaded(libpath);\n#endif'
    if "QIV_OPENBOOK_PCACHE_HOOK" in nb_text:
        nb_text = nb_text.replace(v1_inc, "", 1)
        nb_text = nb_text.replace(v1_call, "", 1)

    inc_anchor = '#include "native_bridge.h"'
    if inc_anchor not in nb_text:
        raise SystemExit("ERROR: Could not locate native_bridge.h include anchor")
    nb_text = nb_text.replace(
        inc_anchor,
        inc_anchor
        + '\n#if defined(__ANDROID__) && defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n'
        + '#include "berberis/base/qiv_pcache.hpp"  // QIV_OPENBOOK_PCACHE_V2_HOOK\n'
        + '#endif',
        1,
    )

    fn_anchor = "void* NdktNativeBridge::LoadGuestLibrary("
    fn_idx = nb_text.find(fn_anchor)
    if fn_idx == -1:
        raise SystemExit("ERROR: Could not locate NdktNativeBridge::LoadGuestLibrary")
    ret_anchor = "  return guest_loader_->DlOpenExt(libpath, flags, extinfo);"
    ret_idx = nb_text.find(ret_anchor, fn_idx)
    if ret_idx == -1:
        raise SystemExit("ERROR: Could not locate DlOpenExt return inside LoadGuestLibrary")

    replacement = (
        "  void* handle = guest_loader_->DlOpenExt(libpath, flags, extinfo);\n"
        "#if defined(__ANDROID__) && defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n"
        "  // QIV_OPENBOOK_PCACHE_V2_HOOK: invoke post-DlOpenExt so the guest .so is mapped\n"
        "  // in /proc/self/maps; skip RTLD_NOLOAD probes (including native_bridge_preZygoteFork).\n"
        "  if (handle != nullptr && (flags & RTLD_NOLOAD) == 0) {\n"
        "    qiv::pcache::on_guest_library_loaded(libpath);\n"
        "  }\n"
        "#endif\n"
        "  return handle;"
    )
    nb_text = nb_text[:ret_idx] + replacement + nb_text[ret_idx + len(ret_anchor):]
    nb_changed = True
    print("[QivPlayer Digitalis Patch] Applied QIV_OPENBOOK_PCACHE_V2_HOOK to native_bridge.cc.")
else:
    print("[QivPlayer Digitalis Patch] native_bridge.cc already has QIV_OPENBOOK_PCACHE_V2_HOOK.")

if "QIV_OPENBOOK_PCACHE_V3_PRIVDIR" not in nb_text:
    init_anchor = "  SetAppPropertiesFromCodeCachePath(private_dir);"
    if init_anchor not in nb_text:
        raise SystemExit("ERROR: Could not locate SetAppPropertiesFromCodeCachePath(private_dir) in native_bridge.cc")
    privdir_snippet = (
        init_anchor
        + "\n#if defined(__ANDROID__) && defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n"
        + "  // QIV_OPENBOOK_PCACHE_V3_PRIVDIR: capture app-private dir for 0700 berberis_pcache storage.\n"
        + "  qiv::pcache::set_app_private_dir(private_dir);\n"
        + "#endif"
    )
    nb_text = nb_text.replace(init_anchor, privdir_snippet, 1)
    nb_changed = True
    print("[QivPlayer Digitalis Patch] Applied QIV_OPENBOOK_PCACHE_V3_PRIVDIR to native_bridge.cc.")
else:
    print("[QivPlayer Digitalis Patch] native_bridge.cc already has QIV_OPENBOOK_PCACHE_V3_PRIVDIR.")

if nb_changed:
    nb_path.write_text(nb_text, encoding="utf-8", newline="\n")

# ---------------------------------------------------------------------------
# 2. Patch runtime/arm64/translator_x86_64.cc
#    (QIV_DIGITALIS_LOG_GATE_V1 + QIV_OPENBOOK_PCACHE_V2_HOOK)
# ---------------------------------------------------------------------------
tr_text = tr_path.read_text(encoding="utf-8")
tr_changed = False

if "QIV_DIGITALIS_LOG_GATE_V1" not in tr_text:
    # 2a. Gate `berberis: trans#...` in TranslateRegion
    trans_old = (
        "  // Log first 20, then every 100th translation\n"
        "  if (g_translation_stats.total_translations <= 20 || g_translation_stats.total_translations % 100 == 0) {"
    )
    trans_new = (
        "  // QIV_DIGITALIS_LOG_GATE_V1: silence hot-path logd unless verbose translation is enabled\n"
        "  if (IsConfigFlagSet(kVerboseTranslation) &&\n"
        "      (g_translation_stats.total_translations <= 20 || g_translation_stats.total_translations % 100 == 0)) {"
    )
    if trans_old not in tr_text:
        raise SystemExit("ERROR: Could not locate trans# log anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(trans_old, trans_new, 1)

    # 2b. Gate `berberis: interp #...` and `berberis: post-interp ...` in berberis_HandleInterpret
    interp_old = (
        "  bool should_log = g_translation_stats.interpret_invocations <= 25 ||\n"
        "                    g_translation_stats.interpret_invocations % 5000000 == 0;"
    )
    interp_new = (
        "  bool should_log = IsConfigFlagSet(kVerboseTranslation) &&\n"
        "                    (g_translation_stats.interpret_invocations <= 25 ||\n"
        "                     g_translation_stats.interpret_invocations % 5000000 == 0);"
    )
    if interp_old not in tr_text:
        raise SystemExit("ERROR: Could not locate interp# log anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(interp_old, interp_new, 1)

    # 2c. Gate `berberis: dispatch#...` in berberis_GetDispatchAddress
    dispatch_old = (
        "  if (dispatch_count % 10000 == 0) {\n"
        '    TRACE_AND_ALOGD("berberis: dispatch#%lu pc=0x%lx x0=0x%lx x29=0x%lx x30=0x%lx sp=0x%lx",'
    )
    dispatch_new = (
        "  if (dispatch_count % 10000 == 0 && IsConfigFlagSet(kVerboseTranslation)) {\n"
        '    TRACE_AND_ALOGD("berberis: dispatch#%lu pc=0x%lx x0=0x%lx x29=0x%lx x30=0x%lx sp=0x%lx",'
    )
    if dispatch_old not in tr_text:
        raise SystemExit("ERROR: Could not locate dispatch# log anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(dispatch_old, dispatch_new, 1)

    tr_changed = True
    print("[QivPlayer Digitalis Patch] Applied QIV_DIGITALIS_LOG_GATE_V1 to translator_x86_64.cc.")
else:
    print("[QivPlayer Digitalis Patch] translator_x86_64.cc already has QIV_DIGITALIS_LOG_GATE_V1.")

if "QIV_OPENBOOK_PCACHE_V2_HOOK" not in tr_text:
    # 2d. Include berberis/base/qiv_pcache.hpp on Android
    tr_inc_anchor = '#include "berberis/runtime_primitives/translation_cache.h"'
    if tr_inc_anchor not in tr_text:
        raise SystemExit("ERROR: Could not locate translation_cache.h include anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(
        tr_inc_anchor,
        tr_inc_anchor
        + '\n\n#if defined(__ANDROID__)\n'
        + '#include "berberis/base/qiv_pcache.hpp"  // QIV_OPENBOOK_PCACHE_V2_HOOK\n'
        + '#endif',
        1,
    )

    # 2e. Promote known-hot PCs straight to HeavyOptimizeAndInstallRegion(pc) in kFirst gear
    #     with existing LiteTranslator fallback (allow_in_region_loops = true) on bail.
    first_gear_old = (
        "    LiteTranslateParams params;\n"
        "    if (g_translation_mode == TranslationMode::kTwoGear) {\n"
        "      params.enable_self_profiling = true;\n"
        "      params.counter_location = &entry->invocation_counter;\n"
        "    }\n"
        "    std::tie(success, host_code_piece, size, kind) = TryLiteTranslateAndInstallRegion(pc, params);"
    )
    first_gear_new = (
        "#if defined(__ANDROID__)\n"
        "    // QIV_OPENBOOK_PCACHE_V2_HOOK: warm-promote persisted hot PCs straight to Gear-2.\n"
        "    if (g_translation_mode == TranslationMode::kTwoGear &&\n"
        "        qiv::pcache::is_known_hot_pc(static_cast<uint64_t>(pc))) {\n"
        "      std::tie(success, host_code_piece, size, kind) = HeavyOptimizeAndInstallRegion(pc);\n"
        "      if (success) {\n"
        "        qiv::pcache::note_warm_promotion(static_cast<uint64_t>(pc));\n"
        "      } else {\n"
        "        LiteTranslateParams params;\n"
        "        params.allow_in_region_loops = true;\n"
        "        std::tie(success, host_code_piece, size, kind) =\n"
        "            TryLiteTranslateAndInstallRegion(pc, params);\n"
        "      }\n"
        "    } else {\n"
        "#endif\n"
        "      LiteTranslateParams params;\n"
        "      if (g_translation_mode == TranslationMode::kTwoGear) {\n"
        "        params.enable_self_profiling = true;\n"
        "        params.counter_location = &entry->invocation_counter;\n"
        "      }\n"
        "      std::tie(success, host_code_piece, size, kind) = TryLiteTranslateAndInstallRegion(pc, params);\n"
        "#if defined(__ANDROID__)\n"
        "    }\n"
        "#endif"
    )
    if first_gear_old not in tr_text:
        raise SystemExit("ERROR: Could not locate kFirst gear anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(first_gear_old, first_gear_new, 1)

    # 2f. Record newly-promoted hot PCs inside berberis_HandleLiteCounterThresholdReached
    gearup_old = (
        "  CHECK(g_translation_mode == TranslationMode::kTwoGear);\n"
        "  TranslateRegion<TranslationGear::kSecond>(state->cpu.insn_addr);"
    )
    gearup_new = (
        "  CHECK(g_translation_mode == TranslationMode::kTwoGear);\n"
        "#if defined(__ANDROID__)\n"
        "  qiv::pcache::record_hot_pc(static_cast<uint64_t>(state->cpu.insn_addr));\n"
        "#endif\n"
        "  TranslateRegion<TranslationGear::kSecond>(state->cpu.insn_addr);"
    )
    if gearup_old not in tr_text:
        raise SystemExit("ERROR: Could not locate berberis_HandleLiteCounterThresholdReached anchor in translator_x86_64.cc")
    tr_text = tr_text.replace(gearup_old, gearup_new, 1)

    tr_changed = True
    print("[QivPlayer Digitalis Patch] Applied QIV_OPENBOOK_PCACHE_V2_HOOK to translator_x86_64.cc.")
elif "note_warm_promotion" not in tr_text:
    v2_old = (
        "      std::tie(success, host_code_piece, size, kind) = HeavyOptimizeAndInstallRegion(pc);\n"
        "      if (!success) {"
    )
    v2_new = (
        "      std::tie(success, host_code_piece, size, kind) = HeavyOptimizeAndInstallRegion(pc);\n"
        "      if (success) {\n"
        "        qiv::pcache::note_warm_promotion(static_cast<uint64_t>(pc));\n"
        "      } else {"
    )
    if v2_old not in tr_text:
        raise SystemExit("ERROR: Could not upgrade QIV_OPENBOOK_PCACHE_V2_HOOK with note_warm_promotion")
    tr_text = tr_text.replace(v2_old, v2_new, 1)
    tr_changed = True
    print("[QivPlayer Digitalis Patch] Upgraded translator_x86_64.cc with note_warm_promotion.")
else:
    print("[QivPlayer Digitalis Patch] translator_x86_64.cc already has QIV_OPENBOOK_PCACHE_V2_HOOK.")

if tr_changed:
    tr_path.write_text(tr_text, encoding="utf-8", newline="\n")
if not nb_changed and not tr_changed:
    print("[QivPlayer Digitalis Patch] All Digitalis hardening hooks already present (idempotent no-op).")
PYEOF
