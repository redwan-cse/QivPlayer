#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Downloads and SHA-256 verifies pinned out-of-tree open-source consumer APKs
# (Cromite x86_64 Chromium browser + Fossify Gallery x86_64) into
# J:\DevDrive\qiv-deps\apps\user\ and ensures qiv-deps\apps\priv\ exists for
# optional standalone companion repos (e.g. J:\DevDrive\QivAppCloner).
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
cleanup_tmp() {
    if [[ -n "${ACTIVE_TMP}" ]]; then
        rm -f "${ACTIVE_TMP}"
        ACTIVE_TMP=""
    fi
}
trap cleanup_tmp EXIT

CROMITE_TAG="v153.0.8010.37-11507ac1061b5ea227806f5e84db5a57df6ccf6a"
CROMITE_URL="https://github.com/uazo/cromite/releases/download/${CROMITE_TAG}/x64_ChromePublic.apk"
CROMITE_SHA256="f63e0c8e97a1796a82d1d2c18ae13115e5a88184e3911b43f903884fe358306a"

FOSSIFY_TAG="1.14.3"
FOSSIFY_URL="https://github.com/FossifyOrg/Gallery/releases/download/${FOSSIFY_TAG}/gallery-54-foss-x86_64-release.apk"
FOSSIFY_SHA256="b8c79529cd88edd87972a5d10e4deace6499cf45a4f31a4444535bc0bd4b6507"

mkdir -p "${APPS_DIR}/user" "${APPS_DIR}/priv"

sync_apk() {
    local name="$1"
    local url="$2"
    local expected_sha="$3"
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
    ACTIVE_TMP="${tmp}"
    echo "[QivApps] Downloading ${name} from ${url}..."
    if ! curl -fL --retry 3 --retry-delay 2 --connect-timeout 20 -o "${tmp}" "${url}"; then
        cleanup_tmp
        return 1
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

sync_apk "Chromium.apk" "${CROMITE_URL}" "${CROMITE_SHA256}"
sync_apk "FossifyGallery.apk" "${FOSSIFY_URL}" "${FOSSIFY_SHA256}"

echo "[QivApps] Ready: ${APPS_DIR}"
ls -lh "${APPS_DIR}/user"
