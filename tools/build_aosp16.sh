#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Overlays QivPlayer's stripped device tree, HALs, and adbd shmem patch onto /mnt/aosp/src,
# builds qivplayer_x86_64 inside the Ubuntu 24.04 Docker container (-j12 default),
# and stages images outside the Git repo under J:\DevDrive\qiv-deps\stage\aosp16\.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

AOSP_ROOT="${AOSP_ROOT:-/mnt/wsl/aosp}"
STAGE_DIR="${STAGE_DIR:-/mnt/j/DevDrive/qiv-deps/stage/aosp16}"
DOCKER_IMAGE="${DOCKER_IMAGE:-qivplayer-aosp16:ubuntu24.04}"
LUNCH_TARGET="${LUNCH_TARGET:-qivplayer_x86_64-trunk_staging-userdebug}"
BUILD_JOBS="${BUILD_JOBS:-12}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -j|--jobs) BUILD_JOBS="$2"; shift 2 ;;
        --aosp-root) AOSP_ROOT="$2"; shift 2 ;;
        --stage-dir) STAGE_DIR="$2"; shift 2 ;;
        --target) LUNCH_TARGET="$2"; shift 2 ;;
        --image) DOCKER_IMAGE="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

AOSP_SRC="${AOSP_ROOT}/src"
if [[ ! -d "${AOSP_SRC}/build/make" ]]; then
    echo "[QivPlayer AOSP Build] ERROR: AOSP source tree not found at ${AOSP_SRC}. Run tools/sync_aosp16.sh first." >&2
    exit 1
fi

echo "[QivPlayer AOSP Build] Overlaying QivPlayer device tree, HALs, codecs, and test APK into ${AOSP_SRC}..."
mkdir -p \
    "${AOSP_SRC}/device/qiv/qivplayer" \
    "${AOSP_SRC}/hardware/qiv" \
    "${AOSP_SRC}/hardware/qiv/common/include" \
    "${AOSP_SRC}/hardware/qiv/common/generated/gfx/enc" \
    "${AOSP_SRC}/hardware/qiv/common/qiv_gfx" \
    "${AOSP_SRC}/packages/apps/QivTestApk"

rsync -a --delete "${REPO_ROOT}/guest/android/device/qiv/qivplayer/" "${AOSP_SRC}/device/qiv/qivplayer/"
rsync -a --delete --exclude=common "${REPO_ROOT}/guest/android/hardware/qiv/" "${AOSP_SRC}/hardware/qiv/"
rsync -a --delete "${REPO_ROOT}/common/include/" "${AOSP_SRC}/hardware/qiv/common/include/"
rsync -a --delete "${REPO_ROOT}/common/generated/gfx/enc/" "${AOSP_SRC}/hardware/qiv/common/generated/gfx/enc/"
rsync -a --delete "${REPO_ROOT}/guest/libs/qiv_gfx/" "${AOSP_SRC}/hardware/qiv/common/qiv_gfx/"
rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_test_apk/" "${AOSP_SRC}/packages/apps/QivTestApk/"

echo "[QivPlayer AOSP Build] Applying idempotent adbd /dev/qiv_adb shmem transport patch..."
bash "${REPO_ROOT}/guest/android/patches/adbd/apply_adbd_patch.sh" "${AOSP_SRC}"

mkdir -p "${STAGE_DIR}" "${AOSP_ROOT}/ccache"

UID_NUM="$(id -u)"
GID_NUM="$(id -g)"

echo "[QivPlayer AOSP Build] Launching Soong/Ninja build (${LUNCH_TARGET}, -j${BUILD_JOBS})..."
docker run --rm \
    --user "${UID_NUM}:${GID_NUM}" \
    -e HOME=/tmp \
    -e USE_CCACHE=1 \
    -e CCACHE_DIR=/aosp/ccache \
    -v "${AOSP_ROOT}:/aosp" \
    "${DOCKER_IMAGE}" \
    bash -ceu "
        cd /aosp/src
        ccache -M 32G || true
        set +u
        source build/envsetup.sh
        lunch '${LUNCH_TARGET}'
        set -u
        m -j'${BUILD_JOBS}' systemimage vendorimage userdataimage ramdisk QivTestApk
    "

OUT_PROD="${AOSP_SRC}/out/target/product/qivplayer_x86_64"
echo "[QivPlayer AOSP Build] Staging built images from ${OUT_PROD} to ${STAGE_DIR}..."

cp -f "${OUT_PROD}/system.img" "${STAGE_DIR}/system.erofs.img"
cp -f "${OUT_PROD}/vendor.img" "${STAGE_DIR}/vendor.erofs.img"
cp -f "${OUT_PROD}/userdata.img" "${STAGE_DIR}/userdata.ext4.img"
cp -f "${OUT_PROD}/ramdisk.img" "${STAGE_DIR}/android-ramdisk.cpio.gz"

APK_PATH="$(find "${OUT_PROD}" -name 'QivTestApk.apk' -type f | head -n1 || true)"
if [[ -n "${APK_PATH}" ]]; then
    cp -f "${APK_PATH}" "${STAGE_DIR}/qiv_test_apk.apk"
fi
if [[ -f "${AOSP_ROOT}/manifest-pinned.xml" ]]; then
    cp -f "${AOSP_ROOT}/manifest-pinned.xml" "${STAGE_DIR}/manifest-pinned.xml"
fi

echo "[QivPlayer AOSP Build] Staged artifacts:"
ls -lh "${STAGE_DIR}"
