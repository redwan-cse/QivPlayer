#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Builds a real EROFS RO image (sys.erofs) + SHA-256 fixture and a 160 MiB sparse
# ext4 RW image (data.ext4) for the Phase 2 Verification Gate.
set -euo pipefail

OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-dir>" >&2
    exit 2
fi

for tool in mkfs.erofs mke2fs truncate sha256sum dd; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[QivPlayer] Missing required WSL2 disk tool: ${tool}" >&2
        exit 1
    fi
done

mkdir -p "${OUT_DIR}"
STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "${STAGE_DIR}"' EXIT

printf 'QivPlayer Phase 2 EROFS Read-Only System Fixture\n' > "${STAGE_DIR}/hello.txt"

# Deterministic 256 KiB binary fixture for EROFS SHA-256 verification.
python3 - "${STAGE_DIR}/payload.bin" <<'PY'
import sys
out_path = sys.argv[1]
buf = bytearray(256 * 1024)
x = 0x514956504C415932
for i in range(0, len(buf), 8):
    x ^= (x >> 12) & 0xFFFFFFFFFFFFFFFF
    x ^= (x << 25) & 0xFFFFFFFFFFFFFFFF
    x ^= (x >> 27) & 0xFFFFFFFFFFFFFFFF
    v = (x * 0x2545F4914F6CDD1D) & 0xFFFFFFFFFFFFFFFF
    buf[i:i+8] = v.to_bytes(8, "little")
with open(out_path, "wb") as f:
    f.write(buf)
PY

sha256sum "${STAGE_DIR}/payload.bin" | awk '{print $1}' > "${OUT_DIR}/payload.sha256"

rm -f "${OUT_DIR}/sys.erofs" "${OUT_DIR}/data.ext4"
mkfs.erofs --quiet "${OUT_DIR}/sys.erofs" "${STAGE_DIR}"

truncate -s 160M "${OUT_DIR}/data.ext4"
# Disable newer e2fsprogs features not needed by Linux 6.1 LTS to guarantee clean mount.
mke2fs -t ext4 -q -F -O ^orphan_file,^metadata_csum_seed "${OUT_DIR}/data.ext4"
