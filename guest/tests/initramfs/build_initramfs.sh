#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INIT_SRC="${SCRIPT_DIR}/init"

OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-staging-dir>" >&2
    exit 2
fi

for tool in busybox cpio gzip find; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[QivPlayer] Missing required WSL2 initramfs tool: ${tool}" >&2
        exit 1
    fi
done

BUSYBOX_BIN="$(command -v busybox)"
if ldd "${BUSYBOX_BIN}" >/dev/null 2>&1; then
    echo "[QivPlayer] ERROR: ${BUSYBOX_BIN} is dynamically linked; install busybox-static." >&2
    exit 1
fi

STAGE_DIR="${HOME}/qiv-build/initramfs-root"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}"/{bin,sbin,usr/bin,usr/sbin,proc,sys,dev,tmp}
mkdir -p "${OUT_DIR}"

cp "${BUSYBOX_BIN}" "${STAGE_DIR}/bin/busybox"
chmod 0755 "${STAGE_DIR}/bin/busybox"
ln -sf busybox "${STAGE_DIR}/bin/sh"

tr -d '\r' < "${INIT_SRC}" > "${STAGE_DIR}/init"
chmod 0755 "${STAGE_DIR}/init"

OUT_ARCHIVE="${OUT_DIR}/initramfs.cpio.gz"
(
    cd "${STAGE_DIR}"
    find . -print0 | cpio --null -o --format=newc --quiet | gzip -9 > "${OUT_ARCHIVE}"
)

echo "[QivPlayer] Initramfs staged to ${OUT_ARCHIVE}:"
ls -lh "${OUT_ARCHIVE}"
