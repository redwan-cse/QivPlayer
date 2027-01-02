#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FRAGMENT="${SCRIPT_DIR}/../configs/linux-6.1-qiv-x86_64.fragment"
HARDENING_FRAGMENT="${SCRIPT_DIR}/../configs/linux-6.1-qiv-hardening.fragment"
SHIPPING_FRAGMENT="${SCRIPT_DIR}/../configs/linux-6.1-qiv-shipping.fragment"

OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-staging-dir>" >&2
    exit 2
fi

KERNEL_FLAVOUR="${QIV_KERNEL_FLAVOUR:-dev}"
if [[ "${KERNEL_FLAVOUR}" != "dev" && "${KERNEL_FLAVOUR}" != "shipping" ]]; then
    echo "[QivPlayer] ERROR: QIV_KERNEL_FLAVOUR must be 'dev' or 'shipping' (got '${KERNEL_FLAVOUR}')." >&2
    exit 2
fi

KERNEL_VERSION="${QIV_KERNEL_VERSION:-6.1.193}"
# Verified against kernel.org signed sha256sums.asc (autosigner@kernel.org RSA key
# B886 8C80 BA62 A1FF FAF5 FDA9 632D 3A06 589D A6B1) and linux-6.1.193.tar.sign
# (Greg Kroah-Hartman RSA key 647F 2865 4894 E3BD 4571 99BE 38DB BDC8 6092 693E).
# Update KERNEL_TARBALL_SHA256 together with KERNEL_VERSION.
KERNEL_TARBALL_SHA256="e47276bbbc8aa191c5421ff2f6e0da87e25073042bc242e4afb1e53ab4ddcd80"
KERNEL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${KERNEL_VERSION}.tar.xz"

WORK_ROOT="${QIV_KERNEL_WORK_ROOT:-${HOME}/qiv-build}"
DL_DIR="${WORK_ROOT}/downloads"
TARBALL="${DL_DIR}/linux-${KERNEL_VERSION}.tar.xz"
SRC_DIR="${WORK_ROOT}/linux-${KERNEL_VERSION}"
BUILD_DIR="${WORK_ROOT}/out-linux-${KERNEL_VERSION}-${KERNEL_FLAVOUR}"

verify_tarball() {
    local file="$1"
    if [[ "${KERNEL_VERSION}" != "6.1.193" ]]; then
        echo "[QivPlayer] ERROR: KERNEL_VERSION=${KERNEL_VERSION} has no pinned SHA-256 in build_kernel.sh." >&2
        return 1
    fi
    if [[ ! "${KERNEL_TARBALL_SHA256}" =~ ^[0-9a-f]{64}$ ]]; then
        echo "[QivPlayer] ERROR: KERNEL_TARBALL_SHA256 is not a 64-hex-char SHA-256." >&2
        return 1
    fi
    if [[ ! -f "${file}" ]]; then
        echo "[QivPlayer] ERROR: kernel tarball missing: ${file}" >&2
        return 1
    fi
    if ! echo "${KERNEL_TARBALL_SHA256}  ${file}" | sha256sum --check --strict --status; then
        echo "[QivPlayer] ERROR: kernel tarball SHA-256 mismatch: ${file}" >&2
        return 1
    fi
}

for tool in clang ld.lld make bc bison flex perl tar xz sha256sum; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[QivPlayer] Missing required WSL2 build tool: ${tool}" >&2
        exit 1
    fi
done

# Linux 6.1 supports LLVM=1 (unversioned) or LLVM=-<ver> (Ubuntu versioned llvm-*-21).
if command -v llvm-ar >/dev/null 2>&1 && command -v llvm-objcopy >/dev/null 2>&1; then
    LLVM_ARG="1"
else
    CLANG_MAJOR="$(clang -dumpversion | cut -d. -f1)"
    LLVM_ARG="-${CLANG_MAJOR}"
    for tool in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-strip; do
        if ! command -v "${tool}${LLVM_ARG}" >/dev/null 2>&1; then
            echo "[QivPlayer] Missing versioned LLVM tool: ${tool}${LLVM_ARG}" >&2
            exit 1
        fi
    done
fi
echo "[QivPlayer] Using Linux Makefile LLVM=${LLVM_ARG}"

if [[ ! -f "${FRAGMENT}" ]] || [[ ! -f "${HARDENING_FRAGMENT}" ]] || [[ ! -f "${SHIPPING_FRAGMENT}" ]]; then
    echo "[QivPlayer] Missing kernel config fragment(s) under ${SCRIPT_DIR}/../configs" >&2
    exit 1
fi

mkdir -p "${DL_DIR}" "${BUILD_DIR}" "${OUT_DIR}"

if [[ ! -f "${TARBALL}" ]]; then
    echo "[QivPlayer] Downloading Linux ${KERNEL_VERSION} LTS from ${KERNEL_URL}..."
    if command -v curl >/dev/null 2>&1; then
        curl -fSL --retry 3 -o "${TARBALL}.tmp" "${KERNEL_URL}"
    elif command -v wget >/dev/null 2>&1; then
        wget -O "${TARBALL}.tmp" "${KERNEL_URL}"
    else
        echo "[QivPlayer] Neither curl nor wget is installed in WSL2." >&2
        exit 1
    fi
    if ! verify_tarball "${TARBALL}.tmp"; then
        rm -f "${TARBALL}.tmp"
        exit 1
    fi
    mv "${TARBALL}.tmp" "${TARBALL}"
else
    echo "[QivPlayer] Using cached kernel tarball: ${TARBALL}"
fi

# Always verify SHA-256 before unpacking (covers both fresh downloads and cached tarballs).
verify_tarball "${TARBALL}"
echo "[QivPlayer] Verified kernel tarball SHA-256 (${KERNEL_TARBALL_SHA256})."

if [[ ! -f "${SRC_DIR}/Makefile" ]]; then
    echo "[QivPlayer] Extracting Linux ${KERNEL_VERSION} to WSL2 native ext4 (${SRC_DIR})..."
    rm -rf "${SRC_DIR}" "${SRC_DIR}.extract"
    mkdir -p "${SRC_DIR}.extract"
    tar -xf "${TARBALL}" -C "${SRC_DIR}.extract" --strip-components=1
    mv "${SRC_DIR}.extract" "${SRC_DIR}"
fi

# Sync out-of-tree QivPlayer paravirtualized drivers + shared C11 ABI headers into drivers/qiv/
QIV_DRIVERS_SRC="${SCRIPT_DIR}/../drivers/qiv"
QIV_ABI_SRC="${SCRIPT_DIR}/../../../common/include/qiv/abi"
if [[ -d "${QIV_DRIVERS_SRC}" ]]; then
    echo "[QivPlayer] Syncing QivPlayer paravirt kernel drivers into ${SRC_DIR}/drivers/qiv..."
    mkdir -p "${SRC_DIR}/drivers/qiv/include/qiv/abi"
    cp -f "${QIV_DRIVERS_SRC}"/* "${SRC_DIR}/drivers/qiv/"
    cp -f "${QIV_ABI_SRC}"/*.h "${SRC_DIR}/drivers/qiv/include/qiv/abi/"
    for f in "${SRC_DIR}/drivers/qiv/"* "${SRC_DIR}/drivers/qiv/include/qiv/abi/"*.h; do
        [[ -f "${f}" ]] && sed -i 's/\r$//' "${f}"
    done
    if ! grep -q 'drivers/qiv/Kconfig' "${SRC_DIR}/drivers/Kconfig"; then
        sed -i '$i source "drivers/qiv/Kconfig"' "${SRC_DIR}/drivers/Kconfig"
    fi
    if ! grep -q 'CONFIG_QIV_BUS' "${SRC_DIR}/drivers/Makefile"; then
        # shellcheck disable=SC2016
        echo 'obj-$(CONFIG_QIV_BUS) += qiv/' >> "${SRC_DIR}/drivers/Makefile"
    fi
    if ! grep -q 'qiv_memfd_ashmem_ioctl' "${SRC_DIR}/mm/shmem.c"; then
        perl -0777 -i -pe 's/(static const struct file_operations shmem_file_operations = \{\n)/#ifdef CONFIG_QIV_BUS\nextern long qiv_memfd_ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg);\n#endif\n\1#ifdef CONFIG_QIV_BUS\n\t.unlocked_ioctl\t= qiv_memfd_ashmem_ioctl,\n#endif\n/s' "${SRC_DIR}/mm/shmem.c"
        if ! grep -q 'qiv_memfd_ashmem_ioctl' "${SRC_DIR}/mm/shmem.c"; then
            echo "[QivPlayer] ERROR: Failed to wire qiv_memfd_ashmem_ioctl into mm/shmem.c" >&2
            exit 1
        fi
    fi
fi

# Apply QivPlayer kernel patches (idempotent).
VIRT_WIFI_PATCH="${SCRIPT_DIR}/../patches/virt_wifi_ssid.patch"
if [[ -f "${VIRT_WIFI_PATCH}" ]]; then
    if ! grep -q 'virt_wifi_active_ssid' "${SRC_DIR}/drivers/net/wireless/virt_wifi.c"; then
        echo "[QivPlayer] Applying virt_wifi_ssid.patch..."
        tr -d '\r' < "${VIRT_WIFI_PATCH}" | patch -p1 -d "${SRC_DIR}"
    fi
fi

MAKE_ARGS=(
    ARCH=x86_64
    LLVM="${LLVM_ARG}"
    LLVM_IAS=1
    O="${BUILD_DIR}"
)

echo "[QivPlayer] Generating stripped x86_64 config (${KERNEL_FLAVOUR}) from allnoconfig + fragments..."
make -C "${SRC_DIR}" "${MAKE_ARGS[@]}" allnoconfig

# Normalize any accidental CRLF from a host checkout into temporary LF copies.
TMP_FRAGMENT="${BUILD_DIR}/qiv.fragment"
TMP_HARDENING="${BUILD_DIR}/qiv-hardening.fragment"
tr -d '\r' < "${FRAGMENT}" > "${TMP_FRAGMENT}"
tr -d '\r' < "${HARDENING_FRAGMENT}" > "${TMP_HARDENING}"
MERGE_FRAGMENTS=("${TMP_FRAGMENT}" "${TMP_HARDENING}")
if [[ "${KERNEL_FLAVOUR}" == "shipping" ]]; then
    TMP_SHIPPING="${BUILD_DIR}/qiv-shipping.fragment"
    tr -d '\r' < "${SHIPPING_FRAGMENT}" > "${TMP_SHIPPING}"
    MERGE_FRAGMENTS+=("${TMP_SHIPPING}")
fi

KCONFIG_CONFIG="${BUILD_DIR}/.config" \
    "${SRC_DIR}/scripts/kconfig/merge_config.sh" -m -O "${BUILD_DIR}" "${BUILD_DIR}/.config" "${MERGE_FRAGMENTS[@]}"

make -C "${SRC_DIR}" "${MAKE_ARGS[@]}" olddefconfig

echo "[QivPlayer] Verifying required kernel config symbols..."
REQUIRED_Y=(
    CONFIG_64BIT
    CONFIG_SMP
    CONFIG_X86_X2APIC
    CONFIG_HYPERVISOR_GUEST
    CONFIG_PARAVIRT
    CONFIG_HYPERV_TIMER
    CONFIG_ACPI
    CONFIG_RELOCATABLE
    CONFIG_HIGH_RES_TIMERS
    CONFIG_NO_HZ_IDLE
    CONFIG_BLK_DEV_INITRD
    CONFIG_RD_GZIP
    CONFIG_BINFMT_ELF
    CONFIG_BINFMT_SCRIPT
    CONFIG_BINFMT_MISC
    CONFIG_DEVTMPFS
    CONFIG_DEVTMPFS_MOUNT
    CONFIG_PROC_FS
    CONFIG_SYSFS
    CONFIG_TMPFS
    CONFIG_PRINTK
    CONFIG_EARLY_PRINTK
    CONFIG_SERIAL_8250
    CONFIG_SERIAL_8250_CONSOLE
    CONFIG_TTY
    CONFIG_PSI
    CONFIG_ZRAM
    CONFIG_ZRAM_DEF_COMP_LZ4
    CONFIG_CRYPTO_LZ4
    CONFIG_CRYPTO_ZSTD
    CONFIG_ANDROID_BINDER_IPC
    CONFIG_ANDROID_BINDERFS
    CONFIG_MEMFD_CREATE
    CONFIG_INPUT_EVDEV
    CONFIG_EXT4_FS
    CONFIG_EROFS_FS
    CONFIG_EROFS_FS_ZIP
    CONFIG_EROFS_FS_SECURITY
    CONFIG_OVERLAY_FS
    CONFIG_SECURITY_SELINUX
    CONFIG_SECCOMP_FILTER
    CONFIG_BPF_SYSCALL
    CONFIG_BPF_JIT
    CONFIG_USERFAULTFD
    CONFIG_HW_RANDOM
    CONFIG_NETFILTER_NETLINK_LOG
    CONFIG_NETFILTER_XT_TARGET_NFLOG
    CONFIG_CGROUP_FREEZER
    CONFIG_DMABUF_HEAPS_SYSTEM
    CONFIG_QIV_BUS
    CONFIG_QIV_BLK
    CONFIG_QIV_ADB
    CONFIG_QIV_ASG
    CONFIG_CONTIG_ALLOC
    CONFIG_QIV_BALLOON
    CONFIG_QIV_TOUCH
    CONFIG_QIV_AUDIO
    CONFIG_QIV_NET
    CONFIG_QIV_CAMERA
    CONFIG_QIV_GNSS
    CONFIG_QIV_VIDEO
    CONFIG_CFG80211
    CONFIG_VIRT_WIFI
    # S3.3 hardening options (both dev and shipping flavours).
    CONFIG_RANDOMIZE_BASE
    CONFIG_RANDOMIZE_MEMORY
    CONFIG_RANDOMIZE_KSTACK_OFFSET_DEFAULT
    CONFIG_STACKPROTECTOR
    CONFIG_STACKPROTECTOR_STRONG
    CONFIG_VMAP_STACK
    CONFIG_SCHED_STACK_END_CHECK
    CONFIG_INIT_STACK_ALL_ZERO
    CONFIG_HARDENED_USERCOPY
    CONFIG_FORTIFY_SOURCE
    CONFIG_SLAB_FREELIST_RANDOM
    CONFIG_SLAB_FREELIST_HARDENED
    CONFIG_SHUFFLE_PAGE_ALLOCATOR
    CONFIG_INIT_ON_ALLOC_DEFAULT_ON
    CONFIG_STRICT_KERNEL_RWX
    CONFIG_STRICT_MODULE_RWX
    CONFIG_BUG_ON_DATA_CORRUPTION
    CONFIG_DEBUG_LIST
    CONFIG_CPU_MITIGATIONS
    CONFIG_PAGE_TABLE_ISOLATION
    CONFIG_RETPOLINE
    CONFIG_LEGACY_VSYSCALL_NONE
    CONFIG_SECURITY_DMESG_RESTRICT
    CONFIG_BPF_JIT_ALWAYS_ON
    CONFIG_BPF_UNPRIV_DEFAULT_OFF
    CONFIG_MODULE_SIG
    CONFIG_MODULE_SIG_FORCE
    CONFIG_MODULE_SIG_SHA256
    CONFIG_IKCONFIG
    CONFIG_IKCONFIG_PROC
)

REQUIRED_DISABLED=(
    CONFIG_IPV6_SIT
    CONFIG_KSM
    CONFIG_PCI
    CONFIG_USB_SUPPORT
    CONFIG_BT
    CONFIG_NFC
    CONFIG_MAC80211
    CONFIG_DRM
    CONFIG_SOUND
    CONFIG_HYPERV_STORAGE
    CONFIG_HYPERV_NET
    CONFIG_HYPERV_UTILS
    CONFIG_HYPERV_BALLOON
    # S3.3 disabled attack surface (both flavours).
    CONFIG_DEVMEM
    CONFIG_PROC_KCORE
    CONFIG_KEXEC
    CONFIG_KEXEC_FILE
    CONFIG_HIBERNATION
    CONFIG_COMPAT_BRK
)

if [[ "${KERNEL_FLAVOUR}" == "shipping" ]]; then
    REQUIRED_DISABLED+=(
        CONFIG_DEBUG_FS
        CONFIG_USER_NS
        CONFIG_SECURITY_SELINUX_DEVELOP
    )
fi

CONFIG_OK=1
for sym in "${REQUIRED_Y[@]}"; do
    if ! grep -q "^${sym}=y$" "${BUILD_DIR}/.config"; then
        echo "[QivPlayer] ERROR: Required symbol ${sym}=y is NOT enabled in .config!" >&2
        grep -E "^(# )?${sym}[ =]" "${BUILD_DIR}/.config" || true
        CONFIG_OK=0
    fi
done

for sym in "${REQUIRED_DISABLED[@]}"; do
    if grep -qE "^${sym}=(y|m)$" "${BUILD_DIR}/.config"; then
        echo "[QivPlayer] ERROR: Stripped symbol ${sym} MUST be disabled in .config!" >&2
        grep -E "^${sym}=" "${BUILD_DIR}/.config" || true
        CONFIG_OK=0
    fi
done

if [[ "${CONFIG_OK}" -ne 1 ]]; then
    echo "[QivPlayer] Kernel config verification FAILED." >&2
    exit 1
fi

echo "ALL REQUIRED KERNEL CONFIGS VERIFIED"

JOBS="$(nproc)"
echo "[QivPlayer] Compiling Linux ${KERNEL_VERSION} (bzImage + vmlinux) with clang/lld (-j${JOBS})..."
make -C "${SRC_DIR}" "${MAKE_ARGS[@]}" -j"${JOBS}" bzImage vmlinux

cp -f "${BUILD_DIR}/arch/x86/boot/bzImage" "${OUT_DIR}/bzImage"
cp -f "${BUILD_DIR}/vmlinux" "${OUT_DIR}/vmlinux"
cp -f "${BUILD_DIR}/.config" "${OUT_DIR}/kernel.config"

echo "[QivPlayer] Kernel artifacts staged to ${OUT_DIR}:"
ls -lh "${OUT_DIR}/bzImage" "${OUT_DIR}/vmlinux" "${OUT_DIR}/kernel.config"
