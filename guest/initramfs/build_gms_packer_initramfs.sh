#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Builds QivPlayer's tiny headless Linux 6.1 microVM initramfs for packing read-only
# Google Play Store overlay images (gms_overlay.ext4.img) purely on Windows via WHPX.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-staging-dir>" >&2
    exit 2
fi

for tool in busybox mke2fs losetup cpio gzip find gcc ldd; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[QivPlayer] Missing required WSL2 GMS packer initramfs tool: ${tool}" >&2
        exit 1
    fi
done

BUSYBOX_BIN="$(command -v busybox)"
if ldd "${BUSYBOX_BIN}" >/dev/null 2>&1; then
    echo "[QivPlayer] ERROR: ${BUSYBOX_BIN} must be static (busybox-static)." >&2
    exit 1
fi

STAGE_DIR="${HOME}/qiv-build/gms-packer-initramfs-root"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}"/{bin,sbin,usr/bin,usr/sbin,usr/lib,lib,lib64,proc,sys,dev,tmp,mnt}
mkdir -p "${OUT_DIR}"

cp "${BUSYBOX_BIN}" "${STAGE_DIR}/bin/busybox"
chmod 0755 "${STAGE_DIR}/bin/busybox"
ln -sf busybox "${STAGE_DIR}/bin/sh"

echo "[QivPlayer] Compiling static qiv_super_scan (Android LpMetadata scanner)..."
gcc -O2 -static -std=gnu11 -Wall -Wextra -Werror \
    "${SCRIPT_DIR}/qiv_super_scan.c" \
    -o "${STAGE_DIR}/bin/qiv_super_scan"
chmod 0755 "${STAGE_DIR}/bin/qiv_super_scan"

stage_elf_deps() {
    local bin="$1"
    local lib
    while IFS= read -r lib; do
        [[ -z "${lib}" || ! -f "${lib}" ]] && continue
        [[ "${lib}" == "${STAGE_DIR}"* ]] && continue
        local dst="${STAGE_DIR}${lib}"
        mkdir -p "$(dirname "${dst}")"
        cp -L -f "${lib}" "${dst}"
    done < <(ldd "${bin}" | awk '/=> \//{print $3} /^\t\//{print $1}')
}

MKE2FS_BIN="$(command -v mke2fs)"
LOSETUP_BIN="$(command -v losetup)"
cp -L -f "${MKE2FS_BIN}" "${STAGE_DIR}/sbin/mke2fs"
cp -L -f "${LOSETUP_BIN}" "${STAGE_DIR}/sbin/losetup"
chmod 0755 "${STAGE_DIR}/sbin/mke2fs" "${STAGE_DIR}/sbin/losetup"
stage_elf_deps "${STAGE_DIR}/sbin/mke2fs"
stage_elf_deps "${STAGE_DIR}/sbin/losetup"

tr -d '\r' < "${SCRIPT_DIR}/gms_packer_init.sh" > "${STAGE_DIR}/init"
chmod 0755 "${STAGE_DIR}/init"

OUT_ARCHIVE="${OUT_DIR}/gms_packer_initramfs.cpio.gz"
(
    cd "${STAGE_DIR}"
    find . -print0 | cpio --null -o --format=newc --quiet | gzip -9 > "${OUT_ARCHIVE}"
)

echo "[QivPlayer] GMS packer initramfs staged to ${OUT_ARCHIVE}:"
ls -lh "${OUT_ARCHIVE}"
