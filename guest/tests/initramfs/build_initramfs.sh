#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
INIT_SRC="${SCRIPT_DIR}/init"
ADBD_SRC="${REPO_ROOT}/guest/tests/qiv_adbd/qiv_adbd.c"

OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-staging-dir>" >&2
    exit 2
fi

for tool in busybox cpio gzip find gcc; do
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
mkdir -p "${STAGE_DIR}"/{bin,sbin,usr/bin,usr/sbin,proc,sys,dev,tmp,mnt/sys,mnt/data}
mkdir -p "${OUT_DIR}"

cp "${BUSYBOX_BIN}" "${STAGE_DIR}/bin/busybox"
chmod 0755 "${STAGE_DIR}/bin/busybox"
ln -sf busybox "${STAGE_DIR}/bin/sh"

echo "[QivPlayer] Compiling static guest qiv_adbd..."
gcc -O2 -static -std=gnu11 -Wall -Wextra -Werror \
    -I"${REPO_ROOT}/common/include" \
    "${ADBD_SRC}" \
    -o "${STAGE_DIR}/bin/qiv_adbd"
chmod 0755 "${STAGE_DIR}/bin/qiv_adbd"
if ldd "${STAGE_DIR}/bin/qiv_adbd" >/dev/null 2>&1; then
    echo "[QivPlayer] ERROR: qiv_adbd is dynamically linked; static binary required." >&2
    exit 1
fi

cat > "${STAGE_DIR}/bin/logcat" <<'EOF'
#!/bin/sh
exec /bin/busybox dmesg
EOF
chmod 0755 "${STAGE_DIR}/bin/logcat"

tr -d '\r' < "${INIT_SRC}" > "${STAGE_DIR}/init"
chmod 0755 "${STAGE_DIR}/init"

OUT_ARCHIVE="${OUT_DIR}/initramfs.cpio.gz"
(
    cd "${STAGE_DIR}"
    find . -print0 | cpio --null -o --format=newc --quiet | gzip -9 > "${OUT_ARCHIVE}"
)

echo "[QivPlayer] Verifying initramfs /init console redirect precedes QIV_PHASE1_READY..."
EXTRACTED_INIT="$(gzip -dc "${OUT_ARCHIVE}" | cpio -i --to-stdout init 2>/dev/null)"
REDIR_LINE="$(printf '%s\n' "${EXTRACTED_INIT}" | grep -n '^exec </dev/console >/dev/console 2>&1$' | head -n1 | cut -d: -f1 || true)"
READY_LINE="$(printf '%s\n' "${EXTRACTED_INIT}" | grep -n '^echo "QIV_PHASE1_READY"$' | head -n1 | cut -d: -f1 || true)"
if [[ -z "${REDIR_LINE}" || -z "${READY_LINE}" || "${REDIR_LINE}" -ge "${READY_LINE}" ]]; then
    echo "[QivPlayer] ERROR: initramfs ./init must redirect /dev/console before QIV_PHASE1_READY (redir=${REDIR_LINE:-none}, ready=${READY_LINE:-none})." >&2
    exit 1
fi

echo "[QivPlayer] Initramfs staged to ${OUT_ARCHIVE}:"
ls -lh "${OUT_ARCHIVE}"
