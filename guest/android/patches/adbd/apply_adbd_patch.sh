#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently overlays QivPlayer's /dev/qiv_adb shmem transport into AOSP packages/modules/adb.
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
ADB_DIR="${AOSP_SRC}/packages/modules/adb"

if [[ ! -d "${ADB_DIR}/daemon" ]]; then
    echo "[QivPlayer adbd patch] ERROR: ${ADB_DIR}/daemon not found." >&2
    exit 1
fi

cp -f "${SCRIPT_DIR}/qiv_adb_framing.hpp" "${ADB_DIR}/daemon/qiv_adb_framing.hpp"
cp -f "${SCRIPT_DIR}/transport_qiv_shmem.cpp" "${ADB_DIR}/daemon/transport_qiv_shmem.cpp"
mkdir -p "${ADB_DIR}/daemon/qiv/abi"
cp -f "${REPO_ROOT}/common/include/qiv/abi/qiv_adb_abi.h" "${ADB_DIR}/daemon/qiv/abi/qiv_adb_abi.h"

# Idempotently register transport_qiv_shmem.cpp in packages/modules/adb/Android.bp and daemon/main.cpp.
MAIN_CPP="${ADB_DIR}/daemon/main.cpp"
if grep -q "init_qiv_shmem_transport" "${MAIN_CPP}" && ! grep -q "QIV_SHMEM_ANDROID_GUARD" "${MAIN_CPP}"; then
    git -C "${ADB_DIR}" checkout -- daemon/main.cpp
fi
if ! grep -q "QIV_SHMEM_ANDROID_GUARD" "${MAIN_CPP}"; then
    python3 - "${MAIN_CPP}" <<'PYEOF'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
txt = p.read_text(encoding="utf-8")
decl = "// QIV_SHMEM_ANDROID_GUARD\n#if defined(__ANDROID__)\nextern void init_qiv_shmem_transport();\n#endif\n"
marker = "adbd_auth_init();"
if marker not in txt:
    raise SystemExit(f"Could not find '{marker}' in {p}")
call = marker + "\n#if defined(__ANDROID__)\n    init_qiv_shmem_transport();\n#endif"
txt = decl + txt.replace(marker, call, 1)
p.write_text(txt, encoding="utf-8")
PYEOF
fi

ADB_BP="${ADB_DIR}/Android.bp"
if ! grep -q "daemon/transport_qiv_shmem.cpp" "${ADB_BP}"; then
    python3 - "${ADB_BP}" <<'PYEOF'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
txt = p.read_text(encoding="utf-8")
anchor = '"daemon/usb.cpp",'
if anchor not in txt:
    raise SystemExit(f"Could not find {anchor} in {p}")
txt = txt.replace(anchor, anchor + '\n        "daemon/transport_qiv_shmem.cpp",', 1)
p.write_text(txt, encoding="utf-8")
PYEOF
fi

echo "[QivPlayer adbd patch] Applied /dev/qiv_adb shmem transport cleanly to ${ADB_DIR}."
