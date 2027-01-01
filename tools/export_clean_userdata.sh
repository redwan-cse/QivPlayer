#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Exports an unbooted, verified raw ext4 userdata.img with provenance metadata
# into a non-live candidate staging directory. Fails closed on live .../stage/aosp16.
set -euo pipefail

DEFAULT_AOSP_OUT="/mnt/wsl/aosp-out/target/product/qivplayer"
AOSP_OUT="${DEFAULT_AOSP_OUT}"
OUT_STAGE_DIR=""
SELF_TEST=0

TMP_IMG=""
TMP_SHA=""
TMP_INFO=""
SELF_TEST_DIR=""

cleanup() {
    if [[ -n "${TMP_IMG}" ]] && [[ -e "${TMP_IMG}" ]]; then
        rm -f -- "${TMP_IMG}"
    fi
    if [[ -n "${TMP_SHA}" ]] && [[ -e "${TMP_SHA}" ]]; then
        rm -f -- "${TMP_SHA}"
    fi
    if [[ -n "${TMP_INFO}" ]] && [[ -e "${TMP_INFO}" ]]; then
        rm -f -- "${TMP_INFO}"
    fi
    if [[ -n "${SELF_TEST_DIR}" ]] && [[ -d "${SELF_TEST_DIR}" ]]; then
        rm -rf -- "${SELF_TEST_DIR}"
    fi
}
trap cleanup EXIT

usage() {
    cat >&2 <<'EOF'
Usage: export_clean_userdata.sh [--aosp-out <dir>] <out_stage_dir>
       export_clean_userdata.sh --self-test
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --aosp-out)
            if [[ $# -lt 2 ]]; then
                echo "[export_clean_userdata] ERROR: --aosp-out requires a directory argument." >&2
                exit 2
            fi
            AOSP_OUT="$2"
            shift 2
            ;;
        --self-test)
            SELF_TEST=1
            shift 1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "[export_clean_userdata] ERROR: unknown option: $1" >&2
            usage
            exit 2
            ;;
        *)
            if [[ -n "${OUT_STAGE_DIR}" ]]; then
                echo "[export_clean_userdata] ERROR: unexpected extra positional argument: $1" >&2
                usage
                exit 2
            fi
            OUT_STAGE_DIR="$1"
            shift 1
            ;;
    esac
done

run_self_test() {
    if ! command -v mke2fs >/dev/null 2>&1; then
        echo "[export_clean_userdata] ERROR: --self-test requires mke2fs." >&2
        exit 1
    fi
    SELF_TEST_DIR="$(mktemp -d)"
    local synth_in="${SELF_TEST_DIR}/in"
    local synth_out="${SELF_TEST_DIR}/out_candidate"
    local synth_live="${SELF_TEST_DIR}/stage/aosp16"
    local synth_root="${SELF_TEST_DIR}/root_content"
    mkdir -p "${synth_in}" "${synth_root}"
    printf 'clean-userdata-selftest\n' > "${synth_root}/marker.txt"
    mke2fs -q -t ext4 -d "${synth_root}" -L data "${synth_in}/userdata.img" 16M

    # Negative guard: live promoted stage path (and child path) must fail closed.
    if bash "$0" --aosp-out "${synth_in}" "${synth_live}" >/dev/null 2>&1; then
        echo "[export_clean_userdata] ERROR: self-test expected refusal on ${synth_live}" >&2
        exit 1
    fi
    if bash "$0" --aosp-out "${synth_in}" "${synth_live}/sub" >/dev/null 2>&1; then
        echo "[export_clean_userdata] ERROR: self-test expected refusal on ${synth_live}/sub" >&2
        exit 1
    fi

    bash "$0" --aosp-out "${synth_in}" "${synth_out}"
    if [[ ! -f "${synth_out}/userdata.clean.ext4.img" ]] || \
       [[ ! -f "${synth_out}/userdata.clean.ext4.img.sha256" ]] || \
       [[ ! -f "${synth_out}/userdata_image_info.txt" ]]; then
        echo "[export_clean_userdata] ERROR: self-test missing expected output artifacts." >&2
        exit 1
    fi
    (cd "${synth_out}" && sha256sum -c userdata.clean.ext4.img.sha256 >/dev/null)
    e2fsck -fn "${synth_out}/userdata.clean.ext4.img" >/dev/null
    grep -q '^e2fsck_exit_code=0$' "${synth_out}/userdata_image_info.txt"
    echo "[export_clean_userdata] SELF-TEST PASSED"
}

if [[ "${SELF_TEST}" -eq 1 ]]; then
    run_self_test
    exit 0
fi

if [[ -z "${OUT_STAGE_DIR}" ]]; then
    echo "[export_clean_userdata] ERROR: <out_stage_dir> is required." >&2
    usage
    exit 2
fi

if ! command -v realpath >/dev/null 2>&1; then
    echo "[export_clean_userdata] ERROR: realpath is required." >&2
    exit 1
fi

REAL_OUT="$(realpath -m -- "${OUT_STAGE_DIR}")"
REAL_OUT_LOWER="$(printf '%s' "${REAL_OUT}" | tr '[:upper:]' '[:lower:]')"
case "${REAL_OUT_LOWER}" in
    /|*/stage/aosp16|*/stage/aosp16/*)
        echo "[export_clean_userdata] ERROR: refusing to export into protected stage path: ${REAL_OUT}" >&2
        exit 1
        ;;
esac

if [[ -e "${REAL_OUT}" ]] && [[ ! -d "${REAL_OUT}" ]]; then
    echo "[export_clean_userdata] ERROR: destination exists and is not a directory: ${REAL_OUT}" >&2
    exit 1
fi

SRC_IMG="${AOSP_OUT}/userdata.img"
if [[ ! -f "${SRC_IMG}" ]]; then
    echo "[export_clean_userdata] ERROR: source userdata.img not found: ${SRC_IMG}" >&2
    exit 1
fi

for req_tool in od e2fsck debugfs sha256sum stat; do
    if ! command -v "${req_tool}" >/dev/null 2>&1; then
        echo "[export_clean_userdata] ERROR: required tool not found: ${req_tool}" >&2
        exit 1
    fi
done

mkdir -p -- "${REAL_OUT}"
FINAL_IMG="${REAL_OUT}/userdata.clean.ext4.img"
FINAL_SHA="${REAL_OUT}/userdata.clean.ext4.img.sha256"
FINAL_INFO="${REAL_OUT}/userdata_image_info.txt"
TMP_IMG="${FINAL_IMG}.tmp"
TMP_SHA="${FINAL_SHA}.tmp"
TMP_INFO="${FINAL_INFO}.tmp"
rm -f -- "${TMP_IMG}" "${TMP_SHA}" "${TMP_INFO}"

# Detect Android sparse image magic (0xed26ff3a little-endian => bytes 3a ff 26 ed).
HEAD_MAGIC="$(od -An -tx1 -N 4 -- "${SRC_IMG}" | tr -d ' \t\n\r')"
SRC_FORMAT="raw-ext4"
if [[ "${HEAD_MAGIC}" == "3aff26ed" ]]; then
    SRC_FORMAT="android-sparse"
    SIMG2IMG_BIN="$(command -v simg2img || true)"
    if [[ -z "${SIMG2IMG_BIN}" ]]; then
        DERIVED_OUT_ROOT="$(dirname "$(dirname "$(dirname "${AOSP_OUT}")")")"
        if [[ -x "${DERIVED_OUT_ROOT}/host/linux-x86/bin/simg2img" ]]; then
            SIMG2IMG_BIN="${DERIVED_OUT_ROOT}/host/linux-x86/bin/simg2img"
        elif [[ -x "/mnt/wsl/aosp-out/host/linux-x86/bin/simg2img" ]]; then
            SIMG2IMG_BIN="/mnt/wsl/aosp-out/host/linux-x86/bin/simg2img"
        fi
    fi
    if [[ -z "${SIMG2IMG_BIN}" ]]; then
        echo "[export_clean_userdata] ERROR: source is Android sparse image (0xed26ff3a) but simg2img was not found." >&2
        exit 1
    fi
    echo "[export_clean_userdata] Converting sparse ${SRC_IMG} via ${SIMG2IMG_BIN}..."
    "${SIMG2IMG_BIN}" "${SRC_IMG}" "${TMP_IMG}"
else
    echo "[export_clean_userdata] Copying raw ext4 ${SRC_IMG} to ${TMP_IMG}..."
    cp -f -- "${SRC_IMG}" "${TMP_IMG}"
fi

# Verify ext4 superblock magic (0xef53 little-endian => bytes 53 ef at offset 1080).
EXT4_MAGIC="$(od -An -tx1 -j 1080 -N 2 -- "${TMP_IMG}" | tr -d ' \t\n\r')"
if [[ "${EXT4_MAGIC}" != "53ef" ]]; then
    echo "[export_clean_userdata] ERROR: invalid ext4 superblock magic '${EXT4_MAGIC}' (expected '53ef')." >&2
    exit 1
fi

# Strict read-only ext4 consistency verification; must exit 0.
E2FSCK_OUT=""
if ! E2FSCK_OUT="$(e2fsck -fn "${TMP_IMG}" 2>&1)"; then
    echo "[export_clean_userdata] ERROR: e2fsck -fn failed on ${TMP_IMG}:" >&2
    printf '%s\n' "${E2FSCK_OUT}" >&2
    exit 1
fi

DEBUGFS_OUT="$(debugfs -R "ls -l" "${TMP_IMG}" 2>&1)"
if command -v dumpe2fs >/dev/null 2>&1; then
    DUMPE2FS_OUT="$(dumpe2fs -h "${TMP_IMG}" 2>&1)"
else
    DUMPE2FS_OUT="dumpe2fs: unavailable"
fi

IMG_BYTES="$(stat -c '%s' -- "${TMP_IMG}")"
IMG_SHA256="$(sha256sum -- "${TMP_IMG}" | awk '{print $1}')"
EXPORTED_AT="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
SRC_REAL="$(realpath -- "${SRC_IMG}")"

printf '%s  userdata.clean.ext4.img\n' "${IMG_SHA256}" > "${TMP_SHA}"
{
    printf 'source_path=%s\n' "${SRC_REAL}"
    printf 'source_format=%s\n' "${SRC_FORMAT}"
    printf 'output_file=userdata.clean.ext4.img\n'
    printf 'ext4_superblock_magic=0xef53\n'
    printf 'size_bytes=%s\n' "${IMG_BYTES}"
    printf 'sha256=%s\n' "${IMG_SHA256}"
    printf 'exported_at_utc=%s\n' "${EXPORTED_AT}"
    printf 'e2fsck_exit_code=0\n'
    printf '\n=== e2fsck -fn ===\n%s\n' "${E2FSCK_OUT}"
    printf '\n=== debugfs -R "ls -l" ===\n%s\n' "${DEBUGFS_OUT}"
    printf '\n=== dumpe2fs -h ===\n%s\n' "${DUMPE2FS_OUT}"
} > "${TMP_INFO}"

mv -f -- "${TMP_IMG}" "${FINAL_IMG}"
TMP_IMG=""
mv -f -- "${TMP_SHA}" "${FINAL_SHA}"
TMP_SHA=""
mv -f -- "${TMP_INFO}" "${FINAL_INFO}"
TMP_INFO=""

echo "[export_clean_userdata] Exported clean userdata to ${FINAL_IMG} (${IMG_BYTES} bytes, sha256=${IMG_SHA256}, e2fsck=0)."
