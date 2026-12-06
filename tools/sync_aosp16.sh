#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Syncs a pinned Android 16 QPR2 (android16-qpr2-release) tree into /mnt/aosp/src
# inside the isolated Ubuntu 24.04 Docker container and exports manifest-pinned.xml.
set -euo pipefail

AOSP_ROOT="${AOSP_ROOT:-/mnt/wsl/aosp}"
AOSP_SRC="${AOSP_ROOT}/src"
AOSP_BRANCH="${AOSP_BRANCH:-android16-qpr2-release}"
SYNC_JOBS="${SYNC_JOBS:-8}"
DOCKER_IMAGE="${DOCKER_IMAGE:-qivplayer-aosp16:ubuntu24.04}"
STAGE_DIR="${STAGE_DIR:-/mnt/j/DevDrive/qiv-deps/stage/aosp16}"
MIN_FREE_GB="${MIN_FREE_GB:-400}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --aosp-root) AOSP_ROOT="$2"; AOSP_SRC="${AOSP_ROOT}/src"; shift 2 ;;
        --branch) AOSP_BRANCH="$2"; shift 2 ;;
        -j|--jobs) SYNC_JOBS="$2"; shift 2 ;;
        --stage-dir) STAGE_DIR="$2"; shift 2 ;;
        --image) DOCKER_IMAGE="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

echo "[QivPlayer AOSP Sync] Target root=${AOSP_ROOT} branch=${AOSP_BRANCH} jobs=${SYNC_JOBS}"

if ! mountpoint -q "${AOSP_ROOT}"; then
    echo "[QivPlayer AOSP Sync] ERROR: ${AOSP_ROOT} is not mounted (run setup_phase4_aosp_env.ps1 first)." >&2
    exit 1
fi

# Verify case-sensitive ext4 filesystem (NTFS/DrvFs breaks AOSP builds).
TEST_CASE_DIR="$(mktemp -d "${AOSP_ROOT}/.qiv_case_check.XXXXXX")"
trap 'rm -rf "${TEST_CASE_DIR}"' EXIT
touch "${TEST_CASE_DIR}/case_test" "${TEST_CASE_DIR}/CASE_TEST"
CASE_COUNT="$(find "${TEST_CASE_DIR}" -maxdepth 1 -type f | wc -l)"
if [[ "${CASE_COUNT}" -ne 2 ]]; then
    echo "[QivPlayer AOSP Sync] ERROR: ${AOSP_ROOT} is NOT case-sensitive (ext4 VHDX required)." >&2
    exit 1
fi

# Verify >= MIN_FREE_GB total capacity (or remaining + already synced).
TOTAL_GB="$(df -BG --output=size "${AOSP_ROOT}" | tail -n1 | tr -dc '0-9')"
AVAIL_GB="$(df -BG --output=avail "${AOSP_ROOT}" | tail -n1 | tr -dc '0-9')"
echo "[QivPlayer AOSP Sync] Filesystem capacity: total=${TOTAL_GB}G avail=${AVAIL_GB}G"
if [[ "${TOTAL_GB}" -lt "${MIN_FREE_GB}" ]]; then
    echo "[QivPlayer AOSP Sync] ERROR: ${AOSP_ROOT} total size ${TOTAL_GB}G < ${MIN_FREE_GB}G minimum." >&2
    exit 1
fi

mkdir -p "${AOSP_SRC}" "${AOSP_ROOT}/ccache" "${STAGE_DIR}"

UID_NUM="$(id -u)"
GID_NUM="$(id -g)"

docker run --rm \
    --user "${UID_NUM}:${GID_NUM}" \
    -e HOME=/tmp \
    -e GIT_CONFIG_COUNT=5 \
    -e GIT_CONFIG_KEY_0=user.name \
    -e GIT_CONFIG_VALUE_0="QivPlayer Builder" \
    -e GIT_CONFIG_KEY_1=user.email \
    -e GIT_CONFIG_VALUE_1="builder@qivplayer.local" \
    -e GIT_CONFIG_KEY_2=color.ui \
    -e GIT_CONFIG_VALUE_2=false \
    -e GIT_CONFIG_KEY_3=http.lowSpeedLimit \
    -e GIT_CONFIG_VALUE_3=1000 \
    -e GIT_CONFIG_KEY_4=http.lowSpeedTime \
    -e GIT_CONFIG_VALUE_4=60 \
    -e "AOSP_BRANCH=${AOSP_BRANCH}" \
    -e "SYNC_JOBS=${SYNC_JOBS}" \
    -v "${AOSP_ROOT}:/aosp" \
    "${DOCKER_IMAGE}" \
    bash -ceu '
        cd /aosp/src
        if [[ ! -d .repo ]]; then
            echo "[QivPlayer AOSP Sync] Initializing shallow repo for ${AOSP_BRANCH}..."
            repo init --depth=1 \
                -u https://android.googlesource.com/platform/manifest \
                -b "${AOSP_BRANCH}" \
                --git-lfs < /dev/null
        fi
        echo "[QivPlayer AOSP Sync] Running repo sync -j${SYNC_JOBS}..."
        repo sync -c --no-tags --no-clone-bundle --optimized-fetch --prune --retry-fetches=3 -j"${SYNC_JOBS}" < /dev/null
        echo "[QivPlayer AOSP Sync] Exporting pinned revision manifest..."
        repo manifest -r -o /aosp/manifest-pinned.xml
    '

cp -f "${AOSP_ROOT}/manifest-pinned.xml" "${STAGE_DIR}/manifest-pinned.xml"
echo "[QivPlayer AOSP Sync] Pinned manifest exported to ${STAGE_DIR}/manifest-pinned.xml."
