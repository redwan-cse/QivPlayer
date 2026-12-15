#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Overlays QivPlayer's stripped device tree, HALs, and adbd shmem patch onto /mnt/aosp/src,
# builds qivplayer_x86_64 inside the Ubuntu 24.04 Docker container (-j12 default),
# and stages images outside the Git repo under J:\DevDrive\qiv-deps\stage\aosp16\.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DEFAULT_DEPS_DIR="${QIV_DEPS_DIR:-$(cd "${REPO_ROOT}/.." && pwd)/qiv-deps}"

AOSP_ROOT="${AOSP_ROOT:-/mnt/wsl/aosp}"
AOSP_OUT_ROOT="${AOSP_OUT_ROOT:-/mnt/wsl/aosp-out}"
STAGE_DIR="${STAGE_DIR:-${DEFAULT_DEPS_DIR}/stage/aosp16}"
DOCKER_IMAGE="${DOCKER_IMAGE:-qivplayer-aosp16:ubuntu24.04}"
LUNCH_TARGET="${LUNCH_TARGET:-qivplayer_x86_64-bp4a-userdebug}"
BUILD_JOBS="${BUILD_JOBS:-}"
DOCKER_CPUS="${DOCKER_CPUS:-}"
DOCKER_MEMORY="${DOCKER_MEMORY:-30g}"
DOCKER_MEMORY_SWAP="${DOCKER_MEMORY_SWAP:-42g}"
SOONG_GOMAXPROCS="${SOONG_GOMAXPROCS:-4}"
USE_CCACHE="${USE_CCACHE:-0}"
BUILD_TARGETS_EXPLICIT=0
if [[ -n "${BUILD_TARGETS:-}" ]]; then
    BUILD_TARGETS_EXPLICIT=1
fi
BUILD_TARGETS="${BUILD_TARGETS:-systemimage vendorimage userdataimage ramdisk QivTestApk QivVkTestApk QivArm64GameApk QivVk3DTestApk libqiv_vk3d_test}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -j|--jobs) BUILD_JOBS="$2"; shift 2 ;;
        --aosp-root) AOSP_ROOT="$2"; shift 2 ;;
        --out-root) AOSP_OUT_ROOT="$2"; shift 2 ;;
        --stage-dir) STAGE_DIR="$2"; shift 2 ;;
        --target) LUNCH_TARGET="$2"; shift 2 ;;
        --targets) BUILD_TARGETS="$2"; BUILD_TARGETS_EXPLICIT=1; shift 2 ;;
        --image) DOCKER_IMAGE="$2"; shift 2 ;;
        --cpus) DOCKER_CPUS="$2"; shift 2 ;;
        --memory) DOCKER_MEMORY="$2"; shift 2 ;;
        --gomaxprocs) SOONG_GOMAXPROCS="$2"; shift 2 ;;
        --use-ccache) USE_CCACHE="1"; shift 1 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [[ "${BUILD_TARGETS_EXPLICIT}" -eq 0 ]] && [[ "${LUNCH_TARGET}" == *-user ]]; then
    # Never build debug/test APK targets alongside systemimage for `user` builds.
    BUILD_TARGETS="systemimage vendorimage userdataimage ramdisk"
fi

AOSP_SRC="${AOSP_ROOT}/src"
if [[ ! -d "${AOSP_SRC}/build/make" ]]; then
    echo "[QivPlayer AOSP Build] ERROR: AOSP source tree not found at ${AOSP_SRC}. Run tools/sync_aosp16.sh first." >&2
    exit 1
fi

USE_EXTERNAL_OUT=0
if [[ -d "${AOSP_OUT_ROOT}" ]] && [[ "$(findmnt -n -o FSTYPE "${AOSP_OUT_ROOT}" 2>/dev/null || true)" == "ext4" ]]; then
    USE_EXTERNAL_OUT=1
fi

if [[ -z "${BUILD_JOBS}" ]]; then
    if [[ "${USE_EXTERNAL_OUT}" -eq 1 ]]; then
        BUILD_JOBS=12
    else
        BUILD_JOBS=6
    fi
fi

if [[ -z "${DOCKER_CPUS}" ]]; then
    if [[ "${USE_EXTERNAL_OUT}" -eq 1 ]]; then
        DOCKER_CPUS=14
    else
        DOCKER_CPUS=8
    fi
fi

if [[ "${USE_EXTERNAL_OUT}" -eq 1 ]]; then
    HOST_OUT_DIR="${AOSP_OUT_ROOT}"
else
    HOST_OUT_DIR="${AOSP_SRC}/out"
fi

echo "[QivPlayer AOSP Build] Overlaying QivPlayer device tree, HALs, codecs, and test APK into ${AOSP_SRC}..."
mkdir -p \
    "${AOSP_SRC}/device/qiv/qivplayer" \
    "${AOSP_SRC}/hardware/qiv" \
    "${AOSP_SRC}/hardware/qiv/common/include" \
    "${AOSP_SRC}/hardware/qiv/common/generated/gfx/enc" \
    "${AOSP_SRC}/hardware/qiv/common/generated/vk" \
    "${AOSP_SRC}/hardware/qiv/common/qiv_gfx" \
    "${AOSP_SRC}/packages/apps/QivTestApk"

rsync -a --delete "${REPO_ROOT}/guest/android/device/qiv/qivplayer/" "${AOSP_SRC}/device/qiv/qivplayer/"
find "${AOSP_SRC}/device/qiv/qivplayer" -type f \( -name '*.sh' -o -name '*.rc' -o -name '*.conf' -o -name '*.te' -o -name '*contexts' -o -name '*.mk' -o -name '*.bp' \) -exec sed -i 's/\r$//' {} +
rsync -a --delete --exclude=common "${REPO_ROOT}/guest/android/hardware/qiv/" "${AOSP_SRC}/hardware/qiv/"
rsync -a --delete "${REPO_ROOT}/common/include/" "${AOSP_SRC}/hardware/qiv/common/include/"
rsync -a --delete "${REPO_ROOT}/common/generated/gfx/enc/" "${AOSP_SRC}/hardware/qiv/common/generated/gfx/enc/"
rsync -a --delete "${REPO_ROOT}/common/generated/vk/" "${AOSP_SRC}/hardware/qiv/common/generated/vk/"
rsync -a --delete "${REPO_ROOT}/guest/libs/qiv_gfx/" "${AOSP_SRC}/hardware/qiv/common/qiv_gfx/"
rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_test_apk/" "${AOSP_SRC}/packages/apps/QivTestApk/"
if [[ -d "${REPO_ROOT}/guest/tests/qiv_vk_test_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivVkTestApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_vk_test_apk/" "${AOSP_SRC}/packages/apps/QivVkTestApk/"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_arm64_game_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivArm64GameApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_arm64_game_apk/" "${AOSP_SRC}/packages/apps/QivArm64GameApk/"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_vk3d_test_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivVk3DTestApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_vk3d_test_apk/" "${AOSP_SRC}/packages/apps/QivVk3DTestApk/"
fi
# QivAppCloner lives in a standalone clean-room repo (staged optionally via qiv-deps/apps/priv/).
rm -rf "${AOSP_SRC}/packages/apps/QivAppCloner"

# Stage out-of-tree prebuilt user/priv APKs from qiv-deps/apps/{user,priv} into Soong rules.
APPS_STAGE_ROOT="${QIV_APPS_DIR:-${DEFAULT_DEPS_DIR}/apps}"
PREBUILT_DIR="${AOSP_SRC}/device/qiv/qivplayer/prebuilt_apps"
rm -rf "${PREBUILT_DIR}"
mkdir -p "${PREBUILT_DIR}/user" "${PREBUILT_DIR}/priv"
BP_FILE="${PREBUILT_DIR}/Android.bp"
MK_FILE="${PREBUILT_DIR}/prebuilt_apps.mk"
cat > "${BP_FILE}" <<'EOF'
// Auto-generated by tools/build_aosp16.sh from qiv-deps/apps/{user,priv}.
EOF
cat > "${MK_FILE}" <<'EOF'
# Auto-generated by tools/build_aosp16.sh from qiv-deps/apps/{user,priv}.
EOF

sanitize_soong_stem() {
    printf '%s' "$1" | tr -c 'A-Za-z0-9_' '_' | sed 's/^_*\(.*\)_*$/\1/'
}

PREBUILT_COUNT=0
if [[ -d "${APPS_STAGE_ROOT}/user" ]]; then
    shopt -s nullglob
    for apk in "${APPS_STAGE_ROOT}/user"/*.apk; do
        fname="$(basename "${apk}")"
        stem="$(sanitize_soong_stem "${fname%.apk}")"
        mod_name="QivPrebuilt_${stem}"
        cp -f "${apk}" "${PREBUILT_DIR}/user/${fname}"
        cat >> "${BP_FILE}" <<EOF

android_app_import {
    name: "${mod_name}",
    apk: "user/${fname}",
    presigned: true,
    preprocessed: true,
    product_specific: true,
    dex_preopt: {
        enabled: false,
    },
}
EOF
        printf 'PRODUCT_PACKAGES += %s\n' "${mod_name}" >> "${MK_FILE}"
        PREBUILT_COUNT=$((PREBUILT_COUNT + 1))
    done
    shopt -u nullglob
fi

if [[ -d "${APPS_STAGE_ROOT}/priv" ]]; then
    shopt -s nullglob
    for apk in "${APPS_STAGE_ROOT}/priv"/*.apk; do
        fname="$(basename "${apk}")"
        stem="$(sanitize_soong_stem "${fname%.apk}")"
        mod_name="QivPrivPrebuilt_${stem}"
        cp -f "${apk}" "${PREBUILT_DIR}/priv/${fname}"
        cat >> "${BP_FILE}" <<EOF

android_app_import {
    name: "${mod_name}",
    apk: "priv/${fname}",
    certificate: "platform",
    privileged: true,
    dex_preopt: {
        enabled: false,
    },
}
EOF
        printf 'PRODUCT_PACKAGES += %s\n' "${mod_name}" >> "${MK_FILE}"
        PREBUILT_COUNT=$((PREBUILT_COUNT + 1))
    done
    for xml in "${APPS_STAGE_ROOT}/priv"/privapp-permissions-*.xml; do
        xname="$(basename "${xml}")"
        cp -f "${xml}" "${PREBUILT_DIR}/priv/${xname}"
        cat >> "${BP_FILE}" <<EOF

prebuilt_etc {
    name: "${xname}",
    src: "priv/${xname}",
    sub_dir: "permissions",
}
EOF
        printf 'PRODUCT_PACKAGES += %s\n' "${xname}" >> "${MK_FILE}"
    done
    shopt -u nullglob
fi
echo "[QivPlayer AOSP Build] Staged ${PREBUILT_COUNT} out-of-tree prebuilt APK(s) from ${APPS_STAGE_ROOT}."

echo "[QivPlayer AOSP Build] Applying idempotent adbd /dev/qiv_adb shmem transport patch..."
bash "${REPO_ROOT}/guest/android/patches/adbd/apply_adbd_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent AIDL Audio HAL /dev/qiv_audio sink patch..."
bash "${REPO_ROOT}/guest/android/patches/audio/apply_audio_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent init Option A boot identity/GPU/low_ram patch..."
bash "${REPO_ROOT}/guest/android/patches/init/apply_init_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent framework MessageQueue/GpuWork compat patch..."
bash "${REPO_ROOT}/guest/android/patches/framework/apply_framework_compat_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent EmulatedCamera /dev/qiv_camera hook patch..."
bash "${REPO_ROOT}/guest/android/patches/camera/apply_camera_patch.sh" "${AOSP_SRC}"

if [[ " ${BUILD_TARGETS} " == *" QivVk3DTestApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_vk3d_test "* ]]; then
    BUILD_TARGETS="${BUILD_TARGETS} libqiv_vk3d_test"
fi

if [[ -f "${AOSP_SRC}/frameworks/libs/binary_translation/enable_arm64_to_x86_64.mk" ]]; then
    echo "[QivPlayer AOSP Build] Applying idempotent Digitalis OpenBook berberis.pcache patch..."
    bash "${REPO_ROOT}/guest/android/patches/digitalis/apply_digitalis_patches.sh" "${AOSP_SRC}"
    if [[ " ${BUILD_TARGETS} " == *" QivArm64GameApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_arm64_game.native_bridge "* ]]; then
        BUILD_TARGETS="${BUILD_TARGETS} libqiv_arm64_game.native_bridge"
    fi
    if [[ " ${BUILD_TARGETS} " == *" QivVk3DTestApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_vk3d_test.native_bridge "* ]]; then
        BUILD_TARGETS="${BUILD_TARGETS} libqiv_vk3d_test.native_bridge"
    fi
fi

# Repair any 0-byte truncated Soong raw manifests left by an unexpected host reboot
# (excluding da39a3ee5e6b4b0d3255bfef95601890afd80709, which is the valid SHA-1 of an empty file).
if [[ -d "${HOST_OUT_DIR}/soong/raw-qivplayer_x86_64" ]]; then
    ZERO_RAW_COUNT="$(find "${HOST_OUT_DIR}/soong/raw-qivplayer_x86_64" -type f -size 0 ! -name 'da39a3ee5e6b4b0d3255bfef95601890afd80709' | wc -l)"
    if [[ "${ZERO_RAW_COUNT}" -gt 0 ]]; then
        echo "[QivPlayer AOSP Build] Repairing ${ZERO_RAW_COUNT} zero-byte raw manifests in ${HOST_OUT_DIR}/soong/..."
        find "${HOST_OUT_DIR}/soong/raw-qivplayer_x86_64" -type f -size 0 ! -name 'da39a3ee5e6b4b0d3255bfef95601890afd80709' -delete
        find "${HOST_OUT_DIR}/soong/.intermediates" -name '*.sbox.textproto' -size 0 -delete 2>/dev/null || true
        rm -f "${HOST_OUT_DIR}/soong"/build.qivplayer_x86_64*.ninja
    fi
fi

mkdir -p "${STAGE_DIR}"
if [[ "${USE_CCACHE}" == "1" ]]; then
    mkdir -p "${AOSP_ROOT}/ccache"
fi

UID_NUM="$(id -u)"
GID_NUM="$(id -g)"

DOCKER_ARGS=(
    --rm
    --user "${UID_NUM}:${GID_NUM}"
    --cpus="${DOCKER_CPUS}"
    --memory="${DOCKER_MEMORY}"
    --memory-swap="${DOCKER_MEMORY_SWAP}"
    -e HOME=/tmp
    -e "GOMAXPROCS=${SOONG_GOMAXPROCS}"
    -v "${AOSP_ROOT}:/aosp"
)
if [[ "${USE_CCACHE}" == "1" ]]; then
    DOCKER_ARGS+=(-e USE_CCACHE=1 -e CCACHE_DIR=/aosp/ccache)
elif [[ -f "${HOST_OUT_DIR}/.ninja_log" ]]; then
    # Preserve cached .ninja_log command-line hash while passing straight through with zero disk writes.
    DOCKER_ARGS+=(-e USE_CCACHE=0 -e CCACHE_DIR=/aosp/ccache -e CCACHE_DISABLE=1)
else
    DOCKER_ARGS+=(-e USE_CCACHE=)
fi
if [[ "${USE_EXTERNAL_OUT}" -eq 1 ]]; then
    mkdir -p "${AOSP_SRC}/out"
    DOCKER_ARGS+=(-v "${AOSP_OUT_ROOT}:/aosp/src/out")
fi

# Remove any stale su binary, removed static Vulkan/dEQP/unbacked permission XMLs, or previously staged QivPrebuilt_* APKs left in incremental out/.
if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer/system" ]]; then
    rm -f "${HOST_OUT_DIR}/target/product/qivplayer/system/xbin/su" \
          "${HOST_OUT_DIR}/target/product/qivplayer/system/bin/su"
    rm -rf "${HOST_OUT_DIR}/target/product/qivplayer/system/product/app"/QivPrebuilt_* \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/priv-app"/QivPrivPrebuilt_* \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivArm64GameApk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivVk3DTestApk"
    if [[ "${LUNCH_TARGET}" == *-user ]]; then
        rm -rf "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivTestApk" \
               "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivVkTestApk"
    fi
fi
if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions" ]]; then
    rm -f "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.vulkan.*.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.software.vulkan.deqp.level.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.software.opengles.deqp.level.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.location.gps.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.audio.low_latency.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.autofocus.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.flash-autofocus.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.concurrent.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.full.xml
fi

echo "[QivPlayer AOSP Build] Launching throttled Soong/Ninja build (${LUNCH_TARGET}, -j${BUILD_JOBS}, cpus=${DOCKER_CPUS}, mem=${DOCKER_MEMORY}, GOMAXPROCS=${SOONG_GOMAXPROCS}, ccache=${USE_CCACHE}, out=${HOST_OUT_DIR})..."
docker run "${DOCKER_ARGS[@]}" \
    "${DOCKER_IMAGE}" \
    nice -n 10 ionice -c 2 -n 7 bash -ceu "
        cd /aosp/src
        if [[ '${USE_CCACHE}' == '1' ]]; then
            ccache -M 32G || true
        fi
        set +u
        source build/envsetup.sh
        lunch '${LUNCH_TARGET}'
        set -u
        m -j'${BUILD_JOBS}' ${BUILD_TARGETS}
    "

if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer" ]]; then
    OUT_PROD="${HOST_OUT_DIR}/target/product/qivplayer"
else
    OUT_PROD="${HOST_OUT_DIR}/target/product/qivplayer_x86_64"
fi

if [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    if [[ -e "${OUT_PROD}/system/xbin/su" ]] || [[ -e "${OUT_PROD}/system/bin/su" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: su binary unexpectedly present in ${OUT_PROD}/system/{bin,xbin}/su!" >&2
        exit 1
    fi
    if [[ "${LUNCH_TARGET}" == *-user ]]; then
        if [[ -e "${OUT_PROD}/system/app/QivTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivVkTestApk" ]]; then
            echo "[QivPlayer AOSP Build] ERROR: debug test APK unexpectedly present in user build!" >&2
            exit 1
        fi
    fi
fi

echo "[QivPlayer AOSP Build] Staging built artifacts from ${OUT_PROD} to ${STAGE_DIR}..."
if [[ "${BUILD_TARGETS}" == *"systemimage"* ]] && [[ -f "${OUT_PROD}/system.img" ]]; then
    cp -f "${OUT_PROD}/system.img" "${STAGE_DIR}/system.erofs.img"
fi
if [[ "${BUILD_TARGETS}" == *"vendorimage"* ]] && [[ -f "${OUT_PROD}/vendor.img" ]]; then
    cp -f "${OUT_PROD}/vendor.img" "${STAGE_DIR}/vendor.erofs.img"
fi
if [[ "${BUILD_TARGETS}" == *"userdataimage"* ]] && [[ -f "${OUT_PROD}/userdata.img" ]]; then
    if [[ ! -f "${STAGE_DIR}/userdata.ext4.img" ]] || [[ "${OVERWRITE_USERDATA:-0}" == "1" ]]; then
        cp -f "${OUT_PROD}/userdata.img" "${STAGE_DIR}/userdata.ext4.img"
    else
        echo "[QivPlayer AOSP Build] Preserving existing ${STAGE_DIR}/userdata.ext4.img (set OVERWRITE_USERDATA=1 to replace)."
    fi
fi
if [[ "${BUILD_TARGETS}" == *"ramdisk"* ]] && [[ -f "${OUT_PROD}/ramdisk.img" ]]; then
    cp -f "${OUT_PROD}/ramdisk.img" "${STAGE_DIR}/android-ramdisk.cpio.gz"
fi
if [[ "${BUILD_TARGETS}" == *"QivTestApk"* ]] || [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    APK_PATH="$(find "${OUT_PROD}" -name 'QivTestApk.apk' -type f | head -n1 || true)"
    if [[ -n "${APK_PATH}" ]]; then
        cp -f "${APK_PATH}" "${STAGE_DIR}/qiv_test_apk.apk"
    fi
fi
if [[ "${BUILD_TARGETS}" == *"QivVkTestApk"* ]] || [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    VK_APK_PATH="$(find "${OUT_PROD}" -name 'QivVkTestApk.apk' -type f | head -n1 || true)"
    if [[ -n "${VK_APK_PATH}" ]]; then
        cp -f "${VK_APK_PATH}" "${STAGE_DIR}/qiv_vk_test_apk.apk"
    fi
fi
repackage_single_abi_apk() {
    local base_apk="$1"
    local so_path="$2"
    local abi="$3"
    local forbidden_abi="$4"
    local out_apk="$5"
    local so_name
    so_name="$(basename "${so_path}")"

    echo "[QivPlayer AOSP Build] Repackaging strictly ${abi}-only $(basename "${out_apk}") (stripping ${forbidden_abi})..."
    local tmp_dir
    tmp_dir="$(mktemp -d)"
    cp -f "${base_apk}" "${tmp_dir}/raw.apk"
    mkdir -p "${tmp_dir}/lib/${abi}"
    cp -f "${so_path}" "${tmp_dir}/lib/${abi}/${so_name}"

    local apk_docker_args=(
        --rm
        --user "${UID_NUM}:${GID_NUM}"
        -e "QIV_ABI=${abi}"
        -e "QIV_FORBIDDEN_ABI=${forbidden_abi}"
        -e "QIV_SO_NAME=${so_name}"
        -v "${AOSP_ROOT}:/aosp"
        -v "${tmp_dir}:/work"
    )
    if [[ "${USE_EXTERNAL_OUT}" -eq 1 ]]; then
        apk_docker_args+=(-v "${AOSP_OUT_ROOT}:/aosp/src/out")
    fi
    docker run "${apk_docker_args[@]}" \
        "${DOCKER_IMAGE}" \
        bash -ceu '
            cd /work
            zip -d raw.apk "lib/*" "META-INF/*" >/dev/null 2>&1 || true
            zip -0 raw.apk "lib/${QIV_ABI}/${QIV_SO_NAME}" >/dev/null
            ZIPALIGN="$(find /aosp/src/out/host/linux-x86 /aosp/src/prebuilts/build-tools/linux-x86 /aosp/src/prebuilts/sdk/tools/linux -name zipalign -type f 2>/dev/null | head -n1 || true)"
            APKSIGNER="$(find /aosp/src/out/host/linux-x86 /aosp/src/prebuilts -name apksigner.jar -type f 2>/dev/null | head -n1 || true)"
            JAVA_BIN="$(find /aosp/src/prebuilts/jdk -path "*linux-x86/bin/java" -type f 2>/dev/null | sort -r | head -n1 || command -v java || true)"
            if [[ -n "${ZIPALIGN}" ]]; then
                "${ZIPALIGN}" -f -p 4 raw.apk aligned.apk
            else
                cp -f raw.apk aligned.apk
            fi
            if [[ -n "${APKSIGNER}" ]] && [[ -n "${JAVA_BIN}" ]]; then
                "${JAVA_BIN}" -jar "${APKSIGNER}" sign \
                    --key /aosp/src/build/make/target/product/security/testkey.pk8 \
                    --cert /aosp/src/build/make/target/product/security/testkey.x509.pem \
                    --out final.apk aligned.apk
            else
                echo "ERROR: apksigner.jar or AOSP JDK java binary not found" >&2
                exit 1
            fi
            unzip -l final.apk | grep -q "lib/${QIV_ABI}/${QIV_SO_NAME}"
            if unzip -l final.apk | grep -q "lib/${QIV_FORBIDDEN_ABI}/"; then
                echo "ERROR: repackaged APK unexpectedly contains ${QIV_FORBIDDEN_ABI} .so" >&2
                exit 1
            fi
        '
    cp -f "${tmp_dir}/final.apk" "${out_apk}"
    rm -rf "${tmp_dir}"
}

if [[ "${BUILD_TARGETS}" == *"QivArm64GameApk"* ]] || [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    ARM64_APK_PATH="$(find "${OUT_PROD}" -name 'QivArm64GameApk.apk' -type f | head -n1 || true)"
    ARM64_SO_PATH="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivArm64GameApk/libqiv_arm64_game" -maxdepth 2 -path '*arm64*' -name 'libqiv_arm64_game.so' -type f | head -n1 || true)"
    if [[ -n "${ARM64_APK_PATH}" ]] && [[ -n "${ARM64_SO_PATH}" ]]; then
        repackage_single_abi_apk \
            "${ARM64_APK_PATH}" "${ARM64_SO_PATH}" "arm64-v8a" "x86_64" \
            "${STAGE_DIR}/qiv_arm64_game_apk.apk"
    elif [[ -n "${ARM64_APK_PATH}" ]]; then
        cp -f "${ARM64_APK_PATH}" "${STAGE_DIR}/qiv_arm64_game_apk.apk"
    fi
fi
if [[ "${BUILD_TARGETS}" == *"QivVk3DTestApk"* ]] || [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    VK3D_APK_PATH="$(find "${OUT_PROD}" -name 'QivVk3DTestApk.apk' -type f | head -n1 || true)"
    VK3D_X86_SO_PATH="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivVk3DTestApk/libqiv_vk3d_test" -maxdepth 2 -path '*x86_64*' -name 'libqiv_vk3d_test.so' -type f | head -n1 || true)"
    VK3D_ARM64_SO_PATH="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivVk3DTestApk/libqiv_vk3d_test" -maxdepth 2 -path '*arm64*' -name 'libqiv_vk3d_test.so' -type f | head -n1 || true)"
    if [[ -n "${VK3D_APK_PATH}" ]] && [[ -n "${VK3D_X86_SO_PATH}" ]]; then
        repackage_single_abi_apk \
            "${VK3D_APK_PATH}" "${VK3D_X86_SO_PATH}" "x86_64" "arm64-v8a" \
            "${STAGE_DIR}/qiv_vk3d_x86_64.apk"
    fi
    if [[ -n "${VK3D_APK_PATH}" ]] && [[ -n "${VK3D_ARM64_SO_PATH}" ]]; then
        repackage_single_abi_apk \
            "${VK3D_APK_PATH}" "${VK3D_ARM64_SO_PATH}" "arm64-v8a" "x86_64" \
            "${STAGE_DIR}/qiv_vk3d_arm64.apk"
    fi
fi
if [[ -f "${AOSP_ROOT}/manifest-pinned.xml" ]]; then
    cp -f "${AOSP_ROOT}/manifest-pinned.xml" "${STAGE_DIR}/manifest-pinned.xml"
fi

echo "[QivPlayer AOSP Build] Staged artifacts:"
ls -lh "${STAGE_DIR}"
