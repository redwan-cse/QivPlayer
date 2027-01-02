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
QIV_IMAGE_FLAVOUR="${QIV_IMAGE_FLAVOUR:-dev}"
QIV_RELEASE_KEYS_DIR="${QIV_RELEASE_KEYS_DIR:-}"
QIV_SHIPPING_KERNEL_DIR="${QIV_SHIPPING_KERNEL_DIR:-}"
QIV_SIGNING_LABEL="${QIV_SIGNING_LABEL:-RELEASE}"
QIV_DEV_ROOT_APK="${QIV_DEV_ROOT_APK:-}"
QIV_DEV_ROOT_SIGNER_SHA256="${QIV_DEV_ROOT_SIGNER_SHA256:-}"
QIV_ROOT_TOOL_DIR="${QIV_ROOT_TOOL_DIR:-$(cd "${REPO_ROOT}/.." && pwd)/QivRoot}"
QIV_DEV_JDK_HOME="${QIV_DEV_JDK_HOME:-/mnt/j/DevDrive/QivAppCloner/.gradle/qiv-wsl/jdk17}"
QIV_DEV_ANDROID_HOME="${QIV_DEV_ANDROID_HOME:-/mnt/j/DevDrive/QivAppCloner/.gradle/qiv-wsl/android-sdk}"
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
BUILD_TARGETS="${BUILD_TARGETS:-systemimage vendorimage userdataimage ramdisk QivTestApk QivVkTestApk QivArm64GameApk QivVk3DTestApk libqiv_vk3d_test QivGles32TestApk libqiv_gles32_test QivPageSizeArm64Apk QivGnssTestApk QivHalProbeApk QivVideoTestApk}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -j|--jobs) BUILD_JOBS="$2"; shift 2 ;;
        --aosp-root) AOSP_ROOT="$2"; shift 2 ;;
        --out-root) AOSP_OUT_ROOT="$2"; shift 2 ;;
        --stage-dir) STAGE_DIR="$2"; shift 2 ;;
        --flavour) QIV_IMAGE_FLAVOUR="$2"; shift 2 ;;
        --release-keys-dir) QIV_RELEASE_KEYS_DIR="$2"; shift 2 ;;
        --kernel-dir) QIV_SHIPPING_KERNEL_DIR="$2"; shift 2 ;;
        --signing-label) QIV_SIGNING_LABEL="$2"; shift 2 ;;
        --dev-root-apk) QIV_DEV_ROOT_APK="$2"; shift 2 ;;
        --dev-root-signer-sha256) QIV_DEV_ROOT_SIGNER_SHA256="$2"; shift 2 ;;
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

if [[ "${QIV_IMAGE_FLAVOUR}" != "dev" ]] && [[ "${QIV_IMAGE_FLAVOUR}" != "shipping" ]]; then
    echo "[QivPlayer AOSP Build] ERROR: QIV_IMAGE_FLAVOUR must be 'dev' or 'shipping' (got '${QIV_IMAGE_FLAVOUR}')." >&2
    exit 2
fi

if [[ -n "${QIV_DEV_ROOT_APK}" ]] || [[ -n "${QIV_DEV_ROOT_SIGNER_SHA256}" ]]; then
    if [[ "${QIV_IMAGE_FLAVOUR}" == "shipping" ]] || [[ "${LUNCH_TARGET}" == *-user ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_DEV_ROOT_APK is strictly forbidden on shipping/user builds." >&2
        exit 1
    fi
    if [[ -z "${QIV_DEV_ROOT_APK}" ]] || [[ -z "${QIV_DEV_ROOT_SIGNER_SHA256}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_DEV_ROOT_APK and QIV_DEV_ROOT_SIGNER_SHA256 must both be set together." >&2
        exit 1
    fi
    if [[ ! -f "${QIV_DEV_ROOT_APK}" ]] || [[ -L "${QIV_DEV_ROOT_APK}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_DEV_ROOT_APK must be an existing regular non-symlink file: ${QIV_DEV_ROOT_APK}" >&2
        exit 1
    fi
    if ! [[ "${QIV_DEV_ROOT_SIGNER_SHA256}" =~ ^[0-9a-f]{64}$ ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_DEV_ROOT_SIGNER_SHA256 must be 64 lowercase hex characters." >&2
        exit 1
    fi
fi

if [[ "${QIV_IMAGE_FLAVOUR}" == "shipping" ]]; then
    if [[ -z "${QIV_RELEASE_KEYS_DIR}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_IMAGE_FLAVOUR=shipping requires QIV_RELEASE_KEYS_DIR to be set." >&2
        exit 1
    fi
    if [[ ! -d "${QIV_RELEASE_KEYS_DIR}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_RELEASE_KEYS_DIR does not exist: ${QIV_RELEASE_KEYS_DIR}" >&2
        exit 1
    fi
    REAL_KEYS_DIR="$(realpath "${QIV_RELEASE_KEYS_DIR}")"
    REAL_REPO_ROOT="$(realpath "${REPO_ROOT}")"
    case "${REAL_KEYS_DIR}" in
        "${REAL_REPO_ROOT}"|"${REAL_REPO_ROOT}"/*)
            echo "[QivPlayer AOSP Build] ERROR: release keys must not live inside the repository (${REAL_KEYS_DIR})." >&2
            exit 1
            ;;
    esac
    for req_key in releasekey platform shared media networkstack sdk_sandbox bluetooth nfc cts_uicc_2021 apex_container; do
        if [[ ! -f "${REAL_KEYS_DIR}/${req_key}.pk8" ]] || [[ ! -f "${REAL_KEYS_DIR}/${req_key}.x509.pem" ]]; then
            echo "[QivPlayer AOSP Build] ERROR: missing required key pair ${req_key}.{pk8,x509.pem} in ${REAL_KEYS_DIR}" >&2
            exit 1
        fi
    done
    if [[ ! -f "${REAL_KEYS_DIR}/apex_payload.pem" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: missing required APEX payload key apex_payload.pem in ${REAL_KEYS_DIR}" >&2
        exit 1
    fi
    if [[ -z "${QIV_SHIPPING_KERNEL_DIR}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_IMAGE_FLAVOUR=shipping requires QIV_SHIPPING_KERNEL_DIR (or --kernel-dir) containing the shipping bzImage and kernel.config." >&2
        exit 1
    fi
    if [[ ! -f "${QIV_SHIPPING_KERNEL_DIR}/bzImage" ]] || [[ ! -f "${QIV_SHIPPING_KERNEL_DIR}/kernel.config" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: QIV_SHIPPING_KERNEL_DIR must contain bzImage and kernel.config: ${QIV_SHIPPING_KERNEL_DIR}" >&2
        exit 1
    fi
    REAL_KERNEL_DIR="$(realpath "${QIV_SHIPPING_KERNEL_DIR}")"
    if ! grep -q '^CONFIG_SECURITY_SELINUX=y$' "${REAL_KERNEL_DIR}/kernel.config" || ! grep -q '^CONFIG_QIV_BUS=y$' "${REAL_KERNEL_DIR}/kernel.config"; then
        echo "[QivPlayer AOSP Build] ERROR: ${REAL_KERNEL_DIR}/kernel.config is missing required QivPlayer shipping options (CONFIG_SECURITY_SELINUX=y, CONFIG_QIV_BUS=y)." >&2
        exit 1
    fi
    if grep -Eq '^(CONFIG_DEBUG_FS|CONFIG_USER_NS|CONFIG_SECURITY_SELINUX_DEVELOP)=[ym]' "${REAL_KERNEL_DIR}/kernel.config"; then
        echo "[QivPlayer AOSP Build] ERROR: ${REAL_KERNEL_DIR}/kernel.config is a development kernel config (shipping forbids CONFIG_DEBUG_FS, CONFIG_USER_NS, CONFIG_SECURITY_SELINUX_DEVELOP)." >&2
        exit 1
    fi
    if [[ ! -f "${AOSP_ROOT}/manifest-pinned.xml" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: shipping build requires ${AOSP_ROOT}/manifest-pinned.xml for provenance." >&2
        exit 1
    fi
    LUNCH_TARGET="qivplayer_x86_64-bp4a-user"
    BUILD_TARGETS="dist target-files-package otatools ramdisk"
elif [[ "${BUILD_TARGETS_EXPLICIT}" -eq 0 ]] && [[ "${LUNCH_TARGET}" == *-user ]]; then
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
while IFS= read -r -d '' f; do
    if grep -q $'\r' "${f}"; then
        sed -i 's/\r$//' "${f}"
    fi
done < <(find "${AOSP_SRC}/device/qiv/qivplayer" -type f \( -name '*.sh' -o -name '*.rc' -o -name '*.conf' -o -name '*.te' -o -name '*contexts' -o -name '*.mk' -o -name '*.bp' \) -print0)
rsync -a --delete --exclude=common "${REPO_ROOT}/guest/android/hardware/qiv/" "${AOSP_SRC}/hardware/qiv/"
while IFS= read -r -d '' f; do
    if grep -q $'\r' "${f}"; then
        sed -i 's/\r$//' "${f}"
    fi
done < <(find "${AOSP_SRC}/hardware/qiv" -type f \( -name '*.rc' -o -name '*.policy' -o -name '*.xml' -o -name '*.bp' \) -print0)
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
if [[ -d "${REPO_ROOT}/guest/tests/qiv_gles32_test_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivGles32TestApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_gles32_test_apk/" "${AOSP_SRC}/packages/apps/QivGles32TestApk/"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_pagesize_arm64_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivPageSizeArm64Apk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_pagesize_arm64_apk/" "${AOSP_SRC}/packages/apps/QivPageSizeArm64Apk/"
    cp -f "${REPO_ROOT}/guest/android/patches/digitalis/qiv_elf_page_audit.hpp" \
          "${AOSP_SRC}/packages/apps/QivPageSizeArm64Apk/jni/qiv_elf_page_audit.hpp"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_gnss_test_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivGnssTestApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_gnss_test_apk/" "${AOSP_SRC}/packages/apps/QivGnssTestApk/"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_hal_probe_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivHalProbeApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_hal_probe_apk/" "${AOSP_SRC}/packages/apps/QivHalProbeApk/"
    mkdir -p "${AOSP_SRC}/packages/apps/QivHalProbeApk/jni/qiv/abi"
    cp -f "${REPO_ROOT}/common/include/qiv/abi/qiv_asg_abi.h" \
          "${REPO_ROOT}/common/include/qiv/abi/qiv_bus_abi.h" \
          "${REPO_ROOT}/common/include/qiv/abi/qiv_ring.h" \
          "${AOSP_SRC}/packages/apps/QivHalProbeApk/jni/qiv/abi/"
fi
if [[ -d "${REPO_ROOT}/guest/tests/qiv_video_test_apk" ]]; then
    mkdir -p "${AOSP_SRC}/packages/apps/QivVideoTestApk"
    rsync -a --delete "${REPO_ROOT}/guest/tests/qiv_video_test_apk/" "${AOSP_SRC}/packages/apps/QivVideoTestApk/"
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

# Opt-in developer QivRoot staging (exact module name 'QivRoot' -> /product/app/QivRoot/QivRoot.apk).
if [[ -n "${QIV_DEV_ROOT_APK}" ]]; then
    VERIFY_SCRIPT="${QIV_ROOT_TOOL_DIR}/tools/verify_qivroot.py"
    if [[ ! -f "${VERIFY_SCRIPT}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: missing QivRoot verifier at ${VERIFY_SCRIPT}" >&2
        exit 1
    fi
    echo "[QivPlayer AOSP Build] Verifying opt-in developer QivRoot APK before staging..."
    mkdir -p "${PREBUILT_DIR}/devroot"
    cp -f "${QIV_DEV_ROOT_APK}" "${PREBUILT_DIR}/devroot/QivRoot.apk"
    if ! JAVA_HOME="${QIV_DEV_JDK_HOME}" \
        ANDROID_HOME="${QIV_DEV_ANDROID_HOME}" \
        PATH="${QIV_DEV_JDK_HOME}/bin:${QIV_DEV_ANDROID_HOME}/build-tools/35.0.0:${PATH}" \
        python3 - "${VERIFY_SCRIPT}" "${PREBUILT_DIR}/devroot/QivRoot.apk" "${QIV_DEV_ROOT_SIGNER_SHA256}" <<'PYEOF'
import importlib.util, json, pathlib, sys
verify_path = pathlib.Path(sys.argv[1])
apk_path = pathlib.Path(sys.argv[2])
signer = sys.argv[3]
spec = importlib.util.spec_from_file_location("verify_qivroot", verify_path)
if spec is None or spec.loader is None:
    raise SystemExit("ERROR: failed loading verify_qivroot.py")
mod = importlib.util.module_from_spec(spec)
sys.modules["verify_qivroot"] = mod
spec.loader.exec_module(mod)
data = apk_path.read_bytes()
src = mod.source_identity()
res = mod.verify_candidate(data, src, unsigned=False, trusted_signer=signer)
print(json.dumps({
    "package": res["package"],
    "version_name": res["version_name"],
    "version_code": res["version_code"],
    "apk_size": res["apk_size"],
    "apk_sha256": res["apk_sha256"],
    "signer_sha256": res["signer_sha256"],
    "status": res["status"],
}, sort_keys=True))
PYEOF
    then
        rm -f "${PREBUILT_DIR}/devroot/QivRoot.apk"
        echo "[QivPlayer AOSP Build] ERROR: staged QivRoot.apk failed verification and was removed." >&2
        exit 1
    fi
    cat > "${PREBUILT_DIR}/devroot/Android.bp" <<'EOF'
// Auto-generated by tools/build_aosp16.sh when QIV_DEV_ROOT_APK is set.
// Module name must remain strictly "QivRoot" so it installs to /product/app/QivRoot/QivRoot.apk.

android_app_import {
    name: "QivRoot",
    apk: "QivRoot.apk",
    presigned: true,
    preprocessed: true,
    product_specific: true,
    dex_preopt: {
        enabled: false,
    },
}
EOF
    cat > "${PREBUILT_DIR}/devroot_board.mk" <<'EOF'
# Auto-generated by tools/build_aosp16.sh when QIV_DEV_ROOT_APK is set.
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += device/qiv/qivplayer/devroot/sepolicy_devroot
EOF
    cat >> "${MK_FILE}" <<'EOF'
PRODUCT_PACKAGES += QivRoot qiv_dev_root_provision.sh init.qivplayer.devroot.rc preinstalled-packages-qivroot.xml
EOF
    echo "[QivPlayer AOSP Build] Staged opt-in developer QivRoot overlay (/product/app/QivRoot/QivRoot.apk)."
fi

echo "[QivPlayer AOSP Build] Applying idempotent adbd /dev/qiv_adb shmem transport patch..."
bash "${REPO_ROOT}/guest/android/patches/adbd/apply_adbd_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent AIDL Audio HAL /dev/qiv_audio sink patch..."
bash "${REPO_ROOT}/guest/android/patches/audio/apply_audio_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent AIDL Sensors HAL on-demand MEMS noise patch..."
bash "${REPO_ROOT}/guest/android/patches/sensors/apply_sensors_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent init Option A boot identity/GPU/low_ram patch..."
bash "${REPO_ROOT}/guest/android/patches/init/apply_init_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent framework MessageQueue/GpuWork compat patch..."
bash "${REPO_ROOT}/guest/android/patches/framework/apply_framework_compat_patch.sh" "${AOSP_SRC}"

echo "[QivPlayer AOSP Build] Applying idempotent EmulatedCamera /dev/qiv_camera hook patch..."
bash "${REPO_ROOT}/guest/android/patches/camera/apply_camera_patch.sh" "${AOSP_SRC}"

if [[ " ${BUILD_TARGETS} " == *" QivVk3DTestApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_vk3d_test "* ]]; then
    BUILD_TARGETS="${BUILD_TARGETS} libqiv_vk3d_test"
fi
if [[ " ${BUILD_TARGETS} " == *" QivGles32TestApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_gles32_test "* ]]; then
    BUILD_TARGETS="${BUILD_TARGETS} libqiv_gles32_test"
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
    if [[ " ${BUILD_TARGETS} " == *" QivGles32TestApk "* ]] && [[ " ${BUILD_TARGETS} " != *" libqiv_gles32_test.native_bridge "* ]]; then
        BUILD_TARGETS="${BUILD_TARGETS} libqiv_gles32_test.native_bridge"
    fi
    if [[ " ${BUILD_TARGETS} " == *" QivPageSizeArm64Apk "* ]]; then
        for nb_mod in libqiv_ps_runner.native_bridge libqiv_ps_4k.native_bridge libqiv_ps_16k.native_bridge; do
            if [[ " ${BUILD_TARGETS} " != *" ${nb_mod} "* ]]; then
                BUILD_TARGETS="${BUILD_TARGETS} ${nb_mod}"
            fi
        done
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
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivVk3DTestApk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivGles32TestApk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivPageSizeArm64Apk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivGnssTestApk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivHalProbeApk" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivVideoTestApk"
    rm -f "${HOST_OUT_DIR}/target/product/qivplayer/system/lib64"/libqiv_ps_*.so \
          "${HOST_OUT_DIR}/target/product/qivplayer/system/lib64/arm64"/libqiv_ps_*.so
    if [[ "${LUNCH_TARGET}" == *-user ]]; then
        rm -rf "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivTestApk" \
               "${HOST_OUT_DIR}/target/product/qivplayer/system/app/QivVkTestApk"
    fi
fi
# Always scrub incremental developer-root artifacts when QIV_DEV_ROOT_APK is unset.
if [[ -z "${QIV_DEV_ROOT_APK}" ]] && [[ -d "${HOST_OUT_DIR}/target/product/qivplayer" ]]; then
    rm -rf "${HOST_OUT_DIR}/target/product/qivplayer/system/product/app/QivRoot" \
           "${HOST_OUT_DIR}/target/product/qivplayer/product/app/QivRoot" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/system_ext/bin/qiv_dev_root_provision.sh" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system_ext/bin/qiv_dev_root_provision.sh" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/system_ext/etc/init/init.qivplayer.devroot.rc" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system_ext/etc/init/init.qivplayer.devroot.rc" \
           "${HOST_OUT_DIR}/target/product/qivplayer/system/product/etc/sysconfig/preinstalled-packages-qivroot.xml" \
           "${HOST_OUT_DIR}/target/product/qivplayer/product/etc/sysconfig/preinstalled-packages-qivroot.xml"
fi
if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer/vendor" ]]; then
    rm -f "${HOST_OUT_DIR}/target/product/qivplayer/vendor/bin/hw/android.hardware.health-service.example" \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/init/android.hardware.health-service.example.rc" \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/vintf/manifest/android.hardware.health-service.example.xml"
fi
if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions" ]]; then
    rm -f "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.vulkan.*.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.software.vulkan.deqp.level.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.software.opengles.deqp.level.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.autofocus.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.flash-autofocus.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.concurrent.xml \
          "${HOST_OUT_DIR}/target/product/qivplayer/vendor/etc/permissions"/android.hardware.camera.full.xml
fi

echo "[QivPlayer AOSP Build] Launching throttled Soong/Ninja build (${LUNCH_TARGET}, flavour=${QIV_IMAGE_FLAVOUR}, -j${BUILD_JOBS}, cpus=${DOCKER_CPUS}, mem=${DOCKER_MEMORY}, GOMAXPROCS=${SOONG_GOMAXPROCS}, ccache=${USE_CCACHE}, out=${HOST_OUT_DIR})..."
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
        DIST_DIR=/aosp/src/out/dist m -j'${BUILD_JOBS}' ${BUILD_TARGETS}
    "

if [[ -d "${HOST_OUT_DIR}/target/product/qivplayer" ]]; then
    OUT_PROD="${HOST_OUT_DIR}/target/product/qivplayer"
else
    OUT_PROD="${HOST_OUT_DIR}/target/product/qivplayer_x86_64"
fi

if [[ "${QIV_IMAGE_FLAVOUR}" == "shipping" ]]; then
    if [[ -e "${OUT_PROD}/system/xbin/su" ]] || [[ -e "${OUT_PROD}/system/bin/su" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: su binary unexpectedly present in shipping build!" >&2
        exit 1
    fi
    if [[ -e "${OUT_PROD}/system/app/QivTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivVkTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivGles32TestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivPageSizeArm64Apk" ]] || [[ -e "${OUT_PROD}/system/app/QivGnssTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivHalProbeApk" ]] || [[ -e "${OUT_PROD}/system/app/QivVideoTestApk" ]] || compgen -G "${OUT_PROD}/system/lib64/libqiv_ps_*.so" >/dev/null || compgen -G "${OUT_PROD}/system/lib64/arm64/libqiv_ps_*.so" >/dev/null; then
        echo "[QivPlayer AOSP Build] ERROR: debug test APK or libqiv_ps_*.so unexpectedly present in shipping build!" >&2
        exit 1
    fi
    python3 "${REPO_ROOT}/tools/check_shipping_target_files.py" --out-prod "${OUT_PROD}"

    echo "[QivPlayer AOSP Build] Signing shipping target-files (label=${QIV_SIGNING_LABEL}; AVB not enabled in BoardConfig.mk)..."
    SIGN_DOCKER_ARGS=(
        "${DOCKER_ARGS[@]}"
        -v "${REAL_KEYS_DIR}:/keys:ro"
        -v "${REPO_ROOT}/tools/check_shipping_target_files.py:/tmp/check_shipping_target_files.py:ro"
    )
    docker run "${SIGN_DOCKER_ARGS[@]}" \
        "${DOCKER_IMAGE}" \
        bash -ceu '
            cd /aosp/src
            if [[ -d /aosp/src/prebuilts/jdk/jdk21/linux-x86/bin ]]; then
                JDK_BIN="/aosp/src/prebuilts/jdk/jdk21/linux-x86/bin"
            else
                JDK_BIN="$(find /aosp/src/prebuilts/jdk -path "*linux-x86/bin" -type d 2>/dev/null | sort -V -r | head -n1 || true)"
            fi
            export PATH="/aosp/src/out/host/linux-x86/bin:${JDK_BIN}:${PATH}"
            DIST_DIR="/aosp/src/out/dist"
            mkdir -p "${DIST_DIR}"
            TARGET_FILES="$(ls -t "${DIST_DIR}"/qivplayer_x86_64-target_files*.zip 2>/dev/null | head -n1 || true)"
            if [[ -z "${TARGET_FILES}" ]]; then
                TARGET_FILES="/aosp/src/out/target/product/qivplayer/obj/PACKAGING/target_files_intermediates/qivplayer_x86_64-target_files.zip"
            fi
            if [[ ! -f "${TARGET_FILES}" ]]; then
                echo "ERROR: target_files zip not found under ${DIST_DIR} or intermediates" >&2
                exit 1
            fi
            python3 /tmp/check_shipping_target_files.py --target-files "${TARGET_FILES}"
            SIGNED_TF="${DIST_DIR}/signed-target_files.zip"
            SIGNED_IMG="${DIST_DIR}/signed-img.zip"
            PREP_TF="${DIST_DIR}/prep-target_files.zip"
            rm -f "${SIGNED_TF}" "${SIGNED_IMG}" "${PREP_TF}"
            KEYS_WORK="$(mktemp -d /tmp/qiv_keys_work_XXXXXX)"
            chmod 700 "${KEYS_WORK}"
            trap '\''rm -rf "${KEYS_WORK}"'\'' EXIT
            cp -a /keys/. "${KEYS_WORK}/"

            python3 - "${TARGET_FILES}" "${PREP_TF}" "${SIGNED_TF}" "${KEYS_WORK}" <<'\''PYEOF'\''
import os, pathlib, re, subprocess, sys, zipfile

tf_path, prep_tf, out_tf = sys.argv[1], sys.argv[2], sys.argv[3]
keys_dir = pathlib.Path(sys.argv[4])
apk_re = re.compile(r'\''certificate="([^"]+)"'\'')
apex_re = re.compile(r'\''name="([^"]+)"'\'')

key_maps = {}
apex_container_args = []
apex_payload_args = []
need_avbtool_entry = False

with zipfile.ZipFile(tf_path, "r") as zf:
    for entry in zf.namelist():
        if "QivPageSizeArm64Apk" in entry or "QivGnssTestApk" in entry or "QivHalProbeApk" in entry or "QivVideoTestApk" in entry or "libqiv_ps_" in entry:
            raise SystemExit(f"ERROR: debug test artifact leaked into shipping target_files: {entry}")
    misc_info = zf.read("META/misc_info.txt").decode("utf-8")
    if "avb_avbtool=" not in misc_info:
        need_avbtool_entry = True

    apkcerts = zf.read("META/apkcerts.txt").decode("utf-8")
    for line in apkcerts.splitlines():
        m = apk_re.search(line)
        if not m:
            continue
        cert = m.group(1)
        if cert in ("", "PRESIGNED", "EXTERNAL"):
            continue
        stem = cert[:-len(".x509.pem")] if cert.endswith(".x509.pem") else cert
        base = os.path.basename(stem)
        if base in ("testkey", "devkey"):
            dst = keys_dir / "releasekey"
        elif (keys_dir / f"{base}.pk8").is_file() and (keys_dir / f"{base}.x509.pem").is_file():
            dst = keys_dir / base
        else:
            dst = keys_dir / "releasekey"
        key_maps[stem] = str(dst)

    apexkeys = zf.read("META/apexkeys.txt").decode("utf-8")
    for line in apexkeys.splitlines():
        m = apex_re.search(line)
        if not m:
            continue
        apex_name = m.group(1)
        apex_stem = apex_name[:-len(".apex")] if apex_name.endswith(".apex") else apex_name
        if (keys_dir / f"{apex_stem}.pk8").is_file() and (keys_dir / f"{apex_stem}.x509.pem").is_file():
            c_dst = str(keys_dir / apex_stem)
        else:
            c_dst = str(keys_dir / "apex_container")
        if (keys_dir / f"{apex_stem}.pem").is_file():
            p_dst = str(keys_dir / f"{apex_stem}.pem")
        else:
            p_dst = str(keys_dir / "apex_payload.pem")
        apex_container_args.extend(["-e", f"{apex_name}={c_dst}"])
        apex_payload_args.extend(["--extra_apex_payload_key", f"{apex_name}={p_dst}"])

input_tf = tf_path
if need_avbtool_entry:
    # AOSP omits avb_avbtool from META/misc_info.txt when BOARD_AVB_ENABLE is unset,
    # even though sign_target_files_apks requires misc_info["avb_avbtool"] to re-sign APEX payloads.
    with zipfile.ZipFile(tf_path, "r") as zin, zipfile.ZipFile(prep_tf, "w") as zout:
        for item in zin.infolist():
            if item.filename == "META/misc_info.txt":
                body = zin.read(item.filename).decode("utf-8")
                if not body.endswith("\n"):
                    body += "\n"
                body += "avb_avbtool=avbtool\n"
                zout.writestr(item, body.encode("utf-8"))
            else:
                zout.writestr(item, zin.read(item.filename))
    input_tf = prep_tf

cmd = ["/aosp/src/out/host/linux-x86/bin/sign_target_files_apks", "-o", "-d", str(keys_dir)]
for src_stem, dst_stem in sorted(key_maps.items()):
    cmd.extend(["-k", f"{src_stem}={dst_stem}"])
cmd.extend(apex_container_args)
cmd.extend(apex_payload_args)
cmd.extend([input_tf, out_tf])
print(f"[sign_target_files_apks] mapped {len(key_maps)} APK cert stems and {len(apex_container_args)//2} APEX packages.")
try:
    subprocess.run(cmd, check=True)
finally:
    if need_avbtool_entry and os.path.exists(prep_tf):
        os.remove(prep_tf)
PYEOF
            /aosp/src/out/host/linux-x86/bin/img_from_target_files "${SIGNED_TF}" "${SIGNED_IMG}"
        '

    SIGNED_IMG_HOST="${HOST_OUT_DIR}/dist/signed-img.zip"
    if [[ ! -f "${SIGNED_IMG_HOST}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: expected signed image zip missing: ${SIGNED_IMG_HOST}" >&2
        exit 1
    fi

    echo "[QivPlayer AOSP Build] Scanning signed image certificates (label=${QIV_SIGNING_LABEL})..."
    python3 "${REPO_ROOT}/tools/scan_image_certs.py" \
        --tree "${AOSP_SRC}" \
        --out-dir "${HOST_OUT_DIR}" \
        --image-zip "${SIGNED_IMG_HOST}"

    echo "[QivPlayer AOSP Build] Staging signed shipping artifacts (${QIV_SIGNING_LABEL}) to ${STAGE_DIR}..."
    python3 - "${SIGNED_IMG_HOST}" "${STAGE_DIR}" "${OVERWRITE_USERDATA:-0}" <<'PYEOF'
import pathlib, sys, zipfile

img_zip = pathlib.Path(sys.argv[1])
stage = pathlib.Path(sys.argv[2])
overwrite_ud = sys.argv[3] == "1"

with zipfile.ZipFile(img_zip, "r") as zf:
    names = set(zf.namelist())
    for src, dst in (("system.img", "system.erofs.img"), ("vendor.img", "vendor.erofs.img")):
        if src not in names:
            raise SystemExit(f"ERROR: {src} missing from {img_zip}")
        with zf.open(src, "r") as r, (stage / dst).open("wb") as w:
            while chunk := r.read(4 * 1024 * 1024):
                w.write(chunk)
    ud_dst = stage / "userdata.ext4.img"
    if "userdata.img" in names and (not ud_dst.exists() or overwrite_ud):
        with zf.open("userdata.img", "r") as r, ud_dst.open("wb") as w:
            while chunk := r.read(4 * 1024 * 1024):
                w.write(chunk)
PYEOF
    if [[ -f "${OUT_PROD}/userdata.img" ]] && { [[ ! -f "${STAGE_DIR}/userdata.ext4.img" ]] || [[ "${OVERWRITE_USERDATA:-0}" == "1" ]]; }; then
        cp -f "${OUT_PROD}/userdata.img" "${STAGE_DIR}/userdata.ext4.img"
    fi
    if [[ -f "${OUT_PROD}/ramdisk.img" ]]; then
        cp -f "${OUT_PROD}/ramdisk.img" "${STAGE_DIR}/android-ramdisk.cpio.gz"
    fi
    cp -f "${REAL_KERNEL_DIR}/bzImage" "${STAGE_DIR}/bzImage"
    cp -f "${REAL_KERNEL_DIR}/kernel.config" "${STAGE_DIR}/kernel.config"
    if [[ -f "${AOSP_ROOT}/manifest-pinned.xml" ]]; then
        cp -f "${AOSP_ROOT}/manifest-pinned.xml" "${STAGE_DIR}/manifest-pinned.xml"
    fi
    SIGNING_KIND="owner-release-keys"
    if [[ "${QIV_SIGNING_LABEL}" == *"DRYRUN"* ]] || [[ "${QIV_SIGNING_LABEL}" == *"THROWAWAY"* ]]; then
        SIGNING_KIND="throwaway-dryrun"
    fi
    python3 "${REPO_ROOT}/tools/write_image_manifest.py" \
        --repo-root "${REPO_ROOT}" \
        --stage-dir "${STAGE_DIR}" \
        --flavour "shipping" \
        --lunch-target "${LUNCH_TARGET}" \
        --kernel-flavour "shipping" \
        --kernel-image "${REAL_KERNEL_DIR}/bzImage" \
        --kernel-config "${REAL_KERNEL_DIR}/kernel.config" \
        --aosp-manifest "${STAGE_DIR}/manifest-pinned.xml" \
        --signing-kind "${SIGNING_KIND}" \
        --signing-certs-dir "${REAL_KEYS_DIR}" \
        --verified-boot "off"
    if [[ "${QIV_EXPORT_CLEAN_USERDATA:-0}" == "1" ]]; then
        echo "[QivPlayer AOSP Build] Exporting clean unbooted userdata.clean.ext4.img to ${STAGE_DIR}..."
        (
            SHIP_UD_TMP="$(mktemp -d /tmp/qiv_ship_ud_export_XXXXXX)"
            trap 'rm -rf "${SHIP_UD_TMP}"' EXIT
            if python3 - "${SIGNED_IMG_HOST}" "${SHIP_UD_TMP}/userdata.img" <<'PYEOF'
import pathlib, sys, zipfile
with zipfile.ZipFile(sys.argv[1], "r") as zf:
    if "userdata.img" not in zf.namelist():
        raise SystemExit(1)
    with zf.open("userdata.img", "r") as r, pathlib.Path(sys.argv[2]).open("wb") as w:
        while chunk := r.read(4 * 1024 * 1024):
            w.write(chunk)
PYEOF
            then
                bash "${REPO_ROOT}/tools/export_clean_userdata.sh" --aosp-out "${SHIP_UD_TMP}" "${STAGE_DIR}"
            elif [[ -f "${OUT_PROD}/userdata.img" ]]; then
                bash "${REPO_ROOT}/tools/export_clean_userdata.sh" --aosp-out "${OUT_PROD}" "${STAGE_DIR}"
            else
                echo "[QivPlayer AOSP Build] ERROR: clean userdata.img not found in ${SIGNED_IMG_HOST} or ${OUT_PROD}." >&2
                exit 1
            fi
        )
    fi
    echo "[QivPlayer AOSP Build] Shipping signing complete (label=${QIV_SIGNING_LABEL}). Staged artifacts:"
    ls -lh "${STAGE_DIR}"
    exit 0
fi

if [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    if [[ -e "${OUT_PROD}/system/xbin/su" ]] || [[ -e "${OUT_PROD}/system/bin/su" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: su binary unexpectedly present in ${OUT_PROD}/system/{bin,xbin}/su!" >&2
        exit 1
    fi
    if [[ "${LUNCH_TARGET}" == *-user ]]; then
        if [[ -e "${OUT_PROD}/system/app/QivTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivVkTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivGles32TestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivPageSizeArm64Apk" ]] || [[ -e "${OUT_PROD}/system/app/QivGnssTestApk" ]] || [[ -e "${OUT_PROD}/system/app/QivHalProbeApk" ]] || [[ -e "${OUT_PROD}/system/app/QivVideoTestApk" ]] || compgen -G "${OUT_PROD}/system/lib64/libqiv_ps_*.so" >/dev/null || compgen -G "${OUT_PROD}/system/lib64/arm64/libqiv_ps_*.so" >/dev/null; then
            echo "[QivPlayer AOSP Build] ERROR: debug test APK or libqiv_ps_*.so unexpectedly present in user build!" >&2
            exit 1
        fi
    fi
    if [[ -z "${QIV_DEV_ROOT_APK}" ]]; then
        for leaked in \
            "${OUT_PROD}/system/product/app/QivRoot" \
            "${OUT_PROD}/product/app/QivRoot" \
            "${OUT_PROD}/system/system_ext/bin/qiv_dev_root_provision.sh" \
            "${OUT_PROD}/system_ext/bin/qiv_dev_root_provision.sh" \
            "${OUT_PROD}/system/system_ext/etc/init/init.qivplayer.devroot.rc" \
            "${OUT_PROD}/system_ext/etc/init/init.qivplayer.devroot.rc" \
            "${OUT_PROD}/system/product/etc/sysconfig/preinstalled-packages-qivroot.xml" \
            "${OUT_PROD}/product/etc/sysconfig/preinstalled-packages-qivroot.xml"; do
            if [[ -e "${leaked}" ]]; then
                echo "[QivPlayer AOSP Build] ERROR: developer QivRoot artifact leaked into Stock build: ${leaked}" >&2
                exit 1
            fi
        done
        if [[ -f "${OUT_PROD}/system/system_ext/etc/selinux/system_ext_sepolicy.cil" ]] && grep -q 'qivroot_status_file\|qiv_dev_root_provision' "${OUT_PROD}/system/system_ext/etc/selinux/system_ext_sepolicy.cil"; then
            echo "[QivPlayer AOSP Build] ERROR: developer QivRoot SELinux types leaked into Stock system_ext_sepolicy.cil!" >&2
            exit 1
        fi
        if [[ -f "${OUT_PROD}/system/system_ext/etc/selinux/system_ext_file_contexts" ]] && grep -q 'qivroot_status_file\|qiv_dev_root_provision' "${OUT_PROD}/system/system_ext/etc/selinux/system_ext_file_contexts"; then
            echo "[QivPlayer AOSP Build] ERROR: developer QivRoot file contexts leaked into Stock system_ext_file_contexts!" >&2
            exit 1
        fi
    else
        for required in \
            "${OUT_PROD}/system/product/app/QivRoot/QivRoot.apk" \
            "${OUT_PROD}/system/system_ext/bin/qiv_dev_root_provision.sh" \
            "${OUT_PROD}/system/system_ext/etc/init/init.qivplayer.devroot.rc" \
            "${OUT_PROD}/system/product/etc/sysconfig/preinstalled-packages-qivroot.xml"; do
            if [[ ! -f "${required}" ]]; then
                echo "[QivPlayer AOSP Build] ERROR: expected opt-in developer QivRoot artifact missing: ${required}" >&2
                exit 1
            fi
        done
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
            if [[ -x /aosp/src/prebuilts/jdk/jdk21/linux-x86/bin/java ]]; then
                JAVA_BIN="/aosp/src/prebuilts/jdk/jdk21/linux-x86/bin/java"
            else
                JAVA_BIN="$(find /aosp/src/prebuilts/jdk -path "*linux-x86/bin/java" -type f 2>/dev/null | sort -V -r | head -n1 || command -v java || true)"
            fi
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
if [[ "${BUILD_TARGETS}" == *"QivGles32TestApk"* ]] || [[ "${BUILD_TARGETS}" == *"systemimage"* ]]; then
    GLES32_APK_PATH="$(find "${OUT_PROD}" -name 'QivGles32TestApk.apk' -type f | head -n1 || true)"
    GLES32_X86_SO_PATH="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivGles32TestApk/libqiv_gles32_test" -maxdepth 2 -path '*x86_64*' -name 'libqiv_gles32_test.so' -type f | head -n1 || true)"
    GLES32_ARM64_SO_PATH="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivGles32TestApk/libqiv_gles32_test" -maxdepth 2 -path '*arm64*' -name 'libqiv_gles32_test.so' -type f | head -n1 || true)"
    if [[ -n "${GLES32_APK_PATH}" ]] && [[ -n "${GLES32_X86_SO_PATH}" ]]; then
        repackage_single_abi_apk \
            "${GLES32_APK_PATH}" "${GLES32_X86_SO_PATH}" "x86_64" "arm64-v8a" \
            "${STAGE_DIR}/qiv_gles32_x86_64.apk"
    fi
    if [[ -n "${GLES32_APK_PATH}" ]] && [[ -n "${GLES32_ARM64_SO_PATH}" ]]; then
        repackage_single_abi_apk \
            "${GLES32_APK_PATH}" "${GLES32_ARM64_SO_PATH}" "arm64-v8a" "x86_64" \
            "${STAGE_DIR}/qiv_gles32_arm64.apk"
    fi
fi
repackage_arm64_multi_so_apk() {
    local base_apk="$1"
    local out_apk="$2"
    local so_runner="$3"
    local so_4k="$4"
    local so_16k="$5"

    echo "[QivPlayer AOSP Build] Repackaging strictly arm64-v8a-only $(basename "${out_apk}") with 4KB/16KB ELF alignment checks..."
    local tmp_dir
    tmp_dir="$(mktemp -d)"
    cp -f "${base_apk}" "${tmp_dir}/raw.apk"
    mkdir -p "${tmp_dir}/lib/arm64-v8a"
    cp -f "${so_runner}" "${tmp_dir}/lib/arm64-v8a/libqiv_ps_runner.so"
    cp -f "${so_4k}" "${tmp_dir}/lib/arm64-v8a/libqiv_ps_4k.so"
    cp -f "${so_16k}" "${tmp_dir}/lib/arm64-v8a/libqiv_ps_16k.so"

    local apk_docker_args=(
        --rm
        --user "${UID_NUM}:${GID_NUM}"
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
            check_pt_load_align() {
                local so_file="$1"
                local expected_hex="$2"
                local aligns
                if command -v readelf >/dev/null 2>&1; then
                    aligns="$(readelf -lW "${so_file}" | awk '\''$1 == "LOAD" { print $NF }'\'')"
                else
                    local llvm_re
                    llvm_re="$(find /aosp/src/prebuilts/clang/host/linux-x86 -name llvm-readelf -type f 2>/dev/null | head -n1 || true)"
                    if [[ -z "${llvm_re}" ]]; then
                        echo "ERROR: neither readelf nor llvm-readelf found" >&2
                        exit 1
                    fi
                    aligns="$("${llvm_re}" -lW "${so_file}" | awk '\''$1 == "LOAD" { print $NF }'\'')"
                fi
                if [[ -z "${aligns}" ]]; then
                    echo "ERROR: no PT_LOAD segments found in ${so_file}" >&2
                    exit 1
                fi
                while IFS= read -r a; do
                    if [[ "${a}" != "${expected_hex}" ]]; then
                        echo "ERROR: ${so_file} has PT_LOAD Align=${a}, expected ${expected_hex}" >&2
                        exit 1
                    fi
                done <<< "${aligns}"
            }

            check_pt_load_align "lib/arm64-v8a/libqiv_ps_4k.so" "0x1000"
            check_pt_load_align "lib/arm64-v8a/libqiv_ps_16k.so" "0x4000"

            zip -d raw.apk "lib/*" "META-INF/*" >/dev/null 2>&1 || true
            zip -0 raw.apk \
                "lib/arm64-v8a/libqiv_ps_runner.so" \
                "lib/arm64-v8a/libqiv_ps_4k.so" \
                "lib/arm64-v8a/libqiv_ps_16k.so" >/dev/null
            ZIPALIGN="$(find /aosp/src/out/host/linux-x86 /aosp/src/prebuilts/build-tools/linux-x86 /aosp/src/prebuilts/sdk/tools/linux -name zipalign -type f 2>/dev/null | head -n1 || true)"
            APKSIGNER="$(find /aosp/src/out/host/linux-x86 /aosp/src/prebuilts -name apksigner.jar -type f 2>/dev/null | head -n1 || true)"
            if [[ -x /aosp/src/prebuilts/jdk/jdk21/linux-x86/bin/java ]]; then
                JAVA_BIN="/aosp/src/prebuilts/jdk/jdk21/linux-x86/bin/java"
            else
                JAVA_BIN="$(find /aosp/src/prebuilts/jdk -path "*linux-x86/bin/java" -type f 2>/dev/null | sort -V -r | head -n1 || command -v java || true)"
            fi
            if [[ -n "${ZIPALIGN}" ]]; then
                if ! "${ZIPALIGN}" -f -P 16 4 raw.apk aligned.apk 2>/dev/null; then
                    "${ZIPALIGN}" -f -p 4 raw.apk aligned.apk
                fi
            else
                cp -f raw.apk aligned.apk
            fi
            if [[ -n "${APKSIGNER}" ]] && [[ -n "${JAVA_BIN}" ]]; then
                "${JAVA_BIN}" -jar "${APKSIGNER}" sign \
                    --key /aosp/src/build/make/target/product/security/platform.pk8 \
                    --cert /aosp/src/build/make/target/product/security/platform.x509.pem \
                    --out final.apk aligned.apk
            else
                echo "ERROR: apksigner.jar or AOSP JDK java binary not found" >&2
                exit 1
            fi
            for req_so in libqiv_ps_runner.so libqiv_ps_4k.so libqiv_ps_16k.so; do
                unzip -l final.apk | grep -q "lib/arm64-v8a/${req_so}"
            done
            if unzip -l final.apk | grep -q "lib/x86_64/"; then
                echo "ERROR: repackaged qiv_pagesize_arm64.apk unexpectedly contains lib/x86_64/ .so" >&2
                exit 1
            fi
        '
    cp -f "${tmp_dir}/final.apk" "${out_apk}"
    rm -rf "${tmp_dir}"
}

if [[ "${BUILD_TARGETS}" == *"QivPageSizeArm64Apk"* ]] && [[ -f "${AOSP_SRC}/frameworks/libs/binary_translation/enable_arm64_to_x86_64.mk" ]]; then
    PS_APK_PATH="$(find "${OUT_PROD}" -name 'QivPageSizeArm64Apk.apk' -type f | head -n1 || true)"
    PS_RUNNER_SO="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivPageSizeArm64Apk/libqiv_ps_runner" -maxdepth 2 -path '*arm64*' -name 'libqiv_ps_runner.so' -type f | head -n1 || true)"
    PS_4K_SO="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivPageSizeArm64Apk/libqiv_ps_4k" -maxdepth 2 -path '*arm64*' -name 'libqiv_ps_4k.so' -type f | head -n1 || true)"
    PS_16K_SO="$(find "${HOST_OUT_DIR}/soong/.intermediates/packages/apps/QivPageSizeArm64Apk/libqiv_ps_16k" -maxdepth 2 -path '*arm64*' -name 'libqiv_ps_16k.so' -type f | head -n1 || true)"
    if [[ -z "${PS_APK_PATH}" ]] || [[ -z "${PS_RUNNER_SO}" ]] || [[ -z "${PS_4K_SO}" ]] || [[ -z "${PS_16K_SO}" ]]; then
        echo "[QivPlayer AOSP Build] ERROR: missing QivPageSizeArm64Apk build artifacts (apk=${PS_APK_PATH:-none} runner=${PS_RUNNER_SO:-none} 4k=${PS_4K_SO:-none} 16k=${PS_16K_SO:-none})" >&2
        exit 1
    fi
    repackage_arm64_multi_so_apk \
        "${PS_APK_PATH}" "${STAGE_DIR}/qiv_pagesize_arm64.apk" \
        "${PS_RUNNER_SO}" "${PS_4K_SO}" "${PS_16K_SO}"
fi
if [[ "${BUILD_TARGETS}" == *"QivGnssTestApk"* ]]; then
    GNSS_APK_PATH="$(find "${OUT_PROD}" -name 'QivGnssTestApk.apk' -type f | head -n1 || true)"
    if [[ -n "${GNSS_APK_PATH}" ]]; then
        cp -f "${GNSS_APK_PATH}" "${STAGE_DIR}/qiv_gnss_test.apk"
    else
        echo "[QivPlayer AOSP Build] ERROR: QivGnssTestApk.apk not found under ${OUT_PROD}" >&2
        exit 1
    fi
fi
if [[ "${BUILD_TARGETS}" == *"QivHalProbeApk"* ]]; then
    HAL_PROBE_APK_PATH="$(find "${OUT_PROD}" -name 'QivHalProbeApk.apk' -type f | head -n1 || true)"
    if [[ -n "${HAL_PROBE_APK_PATH}" ]]; then
        cp -f "${HAL_PROBE_APK_PATH}" "${STAGE_DIR}/qiv_hal_probe.apk"
    else
        echo "[QivPlayer AOSP Build] ERROR: QivHalProbeApk.apk not found under ${OUT_PROD}" >&2
        exit 1
    fi
fi
if [[ "${BUILD_TARGETS}" == *"QivVideoTestApk"* ]]; then
    VIDEO_APK_PATH="$(find "${OUT_PROD}" -name 'QivVideoTestApk.apk' -type f | head -n1 || true)"
    if [[ -n "${VIDEO_APK_PATH}" ]]; then
        cp -f "${VIDEO_APK_PATH}" "${STAGE_DIR}/qiv_video_test.apk"
    else
        echo "[QivPlayer AOSP Build] ERROR: QivVideoTestApk.apk not found under ${OUT_PROD}" >&2
        exit 1
    fi
fi
if [[ -f "${AOSP_ROOT}/manifest-pinned.xml" ]]; then
    cp -f "${AOSP_ROOT}/manifest-pinned.xml" "${STAGE_DIR}/manifest-pinned.xml"
fi
DEV_CERTS_ARGS=()
if [[ -d "${AOSP_SRC}/build/make/target/product/security" ]]; then
    DEV_CERTS_ARGS=(--signing-certs-dir "${AOSP_SRC}/build/make/target/product/security")
fi
DEV_KERNEL_ARGS=()
if [[ -n "${QIV_SHIPPING_KERNEL_DIR:-}" ]] && [[ -f "${QIV_SHIPPING_KERNEL_DIR}/bzImage" ]] && [[ -f "${QIV_SHIPPING_KERNEL_DIR}/kernel.config" ]]; then
    DEV_KERNEL_ARGS=(--kernel-image "${QIV_SHIPPING_KERNEL_DIR}/bzImage" --kernel-config "${QIV_SHIPPING_KERNEL_DIR}/kernel.config")
elif [[ -f "${STAGE_DIR}/bzImage" ]] && [[ -f "${STAGE_DIR}/kernel.config" ]]; then
    DEV_KERNEL_ARGS=(--kernel-image "${STAGE_DIR}/bzImage" --kernel-config "${STAGE_DIR}/kernel.config")
fi
python3 "${REPO_ROOT}/tools/write_image_manifest.py" \
    --repo-root "${REPO_ROOT}" \
    --stage-dir "${STAGE_DIR}" \
    --flavour "dev" \
    --lunch-target "${LUNCH_TARGET}" \
    --kernel-flavour "dev" \
    "${DEV_KERNEL_ARGS[@]}" \
    --signing-kind "aosp-test-keys" \
    "${DEV_CERTS_ARGS[@]}" \
    --verified-boot "off"

if [[ "${QIV_EXPORT_CLEAN_USERDATA:-0}" == "1" ]]; then
    echo "[QivPlayer AOSP Build] Exporting clean unbooted userdata.clean.ext4.img to ${STAGE_DIR}..."
    bash "${REPO_ROOT}/tools/export_clean_userdata.sh" --aosp-out "${OUT_PROD}" "${STAGE_DIR}"
fi

echo "[QivPlayer AOSP Build] Staged artifacts:"
ls -lh "${STAGE_DIR}"
