#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Downloads and SHA-256 verifies pinned out-of-tree permissively licensed consumer APKs
# (Official upstream Google Chromium Android x86_64 BSD-3-Clause) into
# J:\DevDrive\qiv-deps\apps\user\ and ensures qiv-deps\apps\priv\ exists for
# optional standalone companion repos (e.g. J:\DevDrive\QivAppCloner).
# Gallery uses AOSP Gallery2 (Apache-2.0) built directly from the AOSP 16 tree.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DEFAULT_DEPS_DIR="${QIV_DEPS_DIR:-$(cd "${REPO_ROOT}/.." && pwd)/qiv-deps}"
APPS_DIR="${APPS_DIR:-${DEFAULT_DEPS_DIR}/apps}"
VERIFY_ONLY=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --apps-dir)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --apps-dir" >&2
                exit 2
            fi
            APPS_DIR="$2"
            shift 2
            ;;
        --verify-only) VERIFY_ONLY=1; shift 1 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

ACTIVE_TMP=""
ACTIVE_ZIP=""
cleanup_tmp() {
    if [[ -n "${ACTIVE_TMP}" ]]; then
        rm -f "${ACTIVE_TMP}"
        ACTIVE_TMP=""
    fi
    if [[ -n "${ACTIVE_ZIP}" ]]; then
        rm -f "${ACTIVE_ZIP}"
        ACTIVE_ZIP=""
    fi
}
trap cleanup_tmp EXIT

# Official upstream Chromium Android x86_64 snapshot (BSD-3-Clause, package org.chromium.chrome, v153.0.8010.0, targetSdk 36).
CHROMIUM_REV="1681105"
CHROMIUM_ZIP_URL="https://storage.googleapis.com/chromium-browser-snapshots/AndroidDesktop_x64/${CHROMIUM_REV}/chrome-android-desktop.zip"
CHROMIUM_ZIP_ENTRY="chrome-android-desktop/apks/ChromePublic.apk"
CHROMIUM_APK_SHA256="315403fbc523b863b64fe831efe4d3c87b6f2efd94f6ac470977966c5e11266f"

mkdir -p "${APPS_DIR}/user" "${APPS_DIR}/priv"

# Remove retired GPL-3.0 FossifyGallery.apk if still cached from an older checkout (replaced by AOSP Gallery2 Apache-2.0).
if [[ "${VERIFY_ONLY}" -eq 0 ]] && [[ -f "${APPS_DIR}/user/FossifyGallery.apk" ]]; then
    echo "[QivApps] Removing retired FossifyGallery.apk (replaced by AOSP Gallery2 Apache-2.0)..."
    rm -f "${APPS_DIR}/user/FossifyGallery.apk"
elif [[ "${VERIFY_ONLY}" -eq 1 ]] && [[ -f "${APPS_DIR}/user/FossifyGallery.apk" ]]; then
    echo "[QivApps] ERROR: Retired GPL-3.0 FossifyGallery.apk still present in ${APPS_DIR}/user/" >&2
    exit 1
fi

sync_zip_apk() {
    local name="$1"
    local zip_url="$2"
    local zip_entry="$3"
    local expected_sha="$4"
    local dst="${APPS_DIR}/user/${name}"

    if [[ -f "${dst}" ]]; then
        if printf '%s  %s\n' "${expected_sha}" "${dst}" | sha256sum -c --status -; then
            echo "[QivApps] Verified cached ${name} (SHA-256 OK)"
            return 0
        fi
        if [[ "${VERIFY_ONLY}" -eq 1 ]]; then
            echo "[QivApps] ERROR: SHA-256 mismatch for ${dst}" >&2
            return 1
        fi
        echo "[QivApps] Cached ${name} checksum changed; re-downloading..."
        rm -f "${dst}"
    elif [[ "${VERIFY_ONLY}" -eq 1 ]]; then
        echo "[QivApps] ERROR: Missing required APK ${dst}" >&2
        return 1
    fi

    local tmp="${dst}.tmp.$$"
    local tmp_zip="${dst}.zip.tmp.$$"
    ACTIVE_TMP="${tmp}"
    ACTIVE_ZIP="${tmp_zip}"

    echo "[QivApps] Extracting ${name} (${zip_entry}) from ${zip_url}..."
    if command -v python3 >/dev/null 2>&1 && python3 - "${zip_url}" "${zip_entry}" "${tmp}" <<'PYEOF'
import struct, sys, urllib.request, zlib

url, entry_name, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
with urllib.request.urlopen(urllib.request.Request(url, method="HEAD"), timeout=30) as resp:
    total = int(resp.headers["Content-Length"])

tail_len = min(total, 65536)
tail = urllib.request.urlopen(
    urllib.request.Request(url, headers={"Range": f"bytes={total - tail_len}-{total - 1}"}),
    timeout=30,
).read()
eocd = tail.rfind(b"PK\x05\x06")
if eocd < 0:
    raise RuntimeError("ZIP EOCD not found")
cd_size, cd_offset = struct.unpack("<II", tail[eocd + 12 : eocd + 20])
cd = urllib.request.urlopen(
    urllib.request.Request(url, headers={"Range": f"bytes={cd_offset}-{cd_offset + cd_size - 1}"}),
    timeout=30,
).read()

pos = 0
target = None
while pos + 46 <= len(cd) and cd[pos : pos + 4] == b"PK\x01\x02":
    method = struct.unpack("<H", cd[pos + 10 : pos + 12])[0]
    crc32, comp_sz, uncomp_sz, nlen, elen, clen = struct.unpack("<IIIHHH", cd[pos + 16 : pos + 34])
    local_off = struct.unpack("<I", cd[pos + 42 : pos + 46])[0]
    fname = cd[pos + 46 : pos + 46 + nlen].decode("utf-8", "replace")
    if fname == entry_name:
        target = (method, crc32, comp_sz, uncomp_sz, local_off)
        break
    pos += 46 + nlen + elen + clen

if target is None:
    raise RuntimeError(f"Entry not found in ZIP: {entry_name}")

method, expected_crc, comp_sz, uncomp_sz, local_off = target
lh = urllib.request.urlopen(
    urllib.request.Request(url, headers={"Range": f"bytes={local_off}-{local_off + 255}"}),
    timeout=30,
).read()
lh_nlen, lh_elen = struct.unpack("<HH", lh[26:30])
data_start = local_off + 30 + lh_nlen + lh_elen
data_end = data_start + comp_sz - 1

dec = zlib.decompressobj(-15) if method == 8 else None
if method not in (0, 8):
    raise RuntimeError(f"Unsupported ZIP compression method: {method}")

crc = 0
written = 0
with urllib.request.urlopen(
    urllib.request.Request(url, headers={"Range": f"bytes={data_start}-{data_end}"}),
    timeout=300,
) as resp, open(out_path, "wb") as outf:
    while True:
        chunk = resp.read(1024 * 1024)
        if not chunk:
            break
        data = dec.decompress(chunk) if dec else chunk
        if data:
            outf.write(data)
            crc = zlib.crc32(data, crc)
            written += len(data)
    if dec:
        rem = dec.flush()
        if rem:
            outf.write(rem)
            crc = zlib.crc32(rem, crc)
            written += len(rem)

if written != uncomp_sz or (crc & 0xFFFFFFFF) != expected_crc:
    raise RuntimeError("Extracted ZIP entry size/CRC mismatch")
PYEOF
    then
        :
    else
        echo "[QivApps] Range extract unavailable; falling back to full archive download..."
        if ! curl -fL --retry 3 --retry-delay 2 --connect-timeout 20 -o "${tmp_zip}" "${zip_url}"; then
            cleanup_tmp
            return 1
        fi
        if ! unzip -p "${tmp_zip}" "${zip_entry}" > "${tmp}"; then
            cleanup_tmp
            return 1
        fi
        rm -f "${tmp_zip}"
        ACTIVE_ZIP=""
    fi

    if ! printf '%s  %s\n' "${expected_sha}" "${tmp}" | sha256sum -c -; then
        echo "[QivApps] ERROR: SHA-256 verification failed for ${name}!" >&2
        cleanup_tmp
        return 1
    fi
    mv -f "${tmp}" "${dst}"
    ACTIVE_TMP=""
    echo "[QivApps] Staged ${dst}"
}

sync_zip_apk "Chromium.apk" "${CHROMIUM_ZIP_URL}" "${CHROMIUM_ZIP_ENTRY}" "${CHROMIUM_APK_SHA256}"

echo "[QivApps] Ready: ${APPS_DIR}"
ls -lh "${APPS_DIR}/user"
