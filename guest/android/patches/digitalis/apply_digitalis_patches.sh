#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently applies QivPlayer's OpenBook berberis.pcache persistent translation cache
# hook to Digitalis (frameworks/libs/binary_translation) while preserving single-threaded
# Zygote LoadNativeBridge safety (zero threads spawned before fork).
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 <AOSP_SRC_DIR>" >&2
    exit 2
fi

AOSP_SRC="$1"
PATCH_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BT_DIR="${AOSP_SRC}/frameworks/libs/binary_translation"
NB_CC="${BT_DIR}/native_bridge/native_bridge.cc"

if [[ ! -f "${NB_CC}" ]]; then
    echo "[QivPlayer Digitalis Patch] Skipping: ${NB_CC} not found (run tools/sync_digitalis.sh first)."
    exit 0
fi

if ! cmp -s "${PATCH_DIR}/qiv_pcache.hpp" "${BT_DIR}/native_bridge/qiv_pcache.hpp"; then
    cp -f "${PATCH_DIR}/qiv_pcache.hpp" "${BT_DIR}/native_bridge/qiv_pcache.hpp"
fi

if grep -q "QIV_OPENBOOK_PCACHE_HOOK" "${NB_CC}"; then
    echo "[QivPlayer Digitalis Patch] OpenBook berberis.pcache hook already present."
    exit 0
fi

python3 - "${NB_CC}" <<'PYEOF'
import pathlib, sys

nb_path = pathlib.Path(sys.argv[1])
text = nb_path.read_text(encoding="utf-8")

inc_anchor = '#include "native_bridge.h"'
if inc_anchor not in text:
    raise SystemExit("ERROR: Could not locate native_bridge.h include anchor")

text = text.replace(
    inc_anchor,
    inc_anchor + '\n#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)\n#include "qiv_pcache.hpp" // QIV_OPENBOOK_PCACHE_HOOK\n#endif',
    1,
)

# Hook after guest library load inside NdktNativeBridge::LoadGuestLibrary (post-Zygote fork only).
fn_anchor = "void* NdktNativeBridge::LoadGuestLibrary("
idx = text.find(fn_anchor)
if idx == -1:
    raise SystemExit("ERROR: Could not locate NdktNativeBridge::LoadGuestLibrary")

brace_idx = text.find("{", idx)
if brace_idx == -1:
    raise SystemExit("ERROR: Could not locate body brace of LoadGuestLibrary")

hook = """{
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  qiv::pcache::on_guest_library_loaded(libpath);
#endif"""

text = text[:brace_idx] + hook + text[brace_idx + 1:]
nb_path.write_text(text, encoding="utf-8", newline="\n")
print("[QivPlayer Digitalis Patch] Applied OpenBook berberis.pcache hook cleanly.")
PYEOF
