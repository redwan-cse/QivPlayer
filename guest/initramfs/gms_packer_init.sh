#!/bin/sh
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# QivPlayer Headless MicroVM Google Play Store Overlay Packer (/init)
# Inputs:
#   /dev/qiv_blk0 (RO): Official Android 16 Play Store SDK system.img (GPT+super or raw ext4/erofs)
#                       or local GApps image
#   /dev/qiv_blk1 (RW): Pre-sized empty destination file formatted as read-only-mountable ext4
# Output:
#   Prints QIV_GMS_PACK_OK on success or QIV_GMS_PACK_ERR: <reason> on failure.

export PATH=/sbin:/usr/sbin:/bin:/usr/bin
/bin/busybox --install -s /bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
exec </dev/console >/dev/console 2>&1

is_mounted() {
    grep -q " $1 " /proc/mounts
}

unmount_all() {
    for M in /mnt/src_product /mnt/src_sysext /mnt/src_system /mnt/src_raw /mnt/dst; do
        if is_mounted "${M}"; then
            umount "${M}" 2>/dev/null || true
        fi
    done
    sync
}

fail() {
    echo "QIV_GMS_PACK_ERR: $1"
    unmount_all
    sleep 0.5
    poweroff -f 2>/dev/null || true
    while true; do
        sleep 60
    done
}

echo "[QivGmsPacker] Waiting for qiv_blk0 and qiv_blk1..."
WAIT=0
while [ ! -b /dev/qiv_blk0 ] || [ ! -b /dev/qiv_blk1 ]; do
    sleep 0.1
    WAIT=$((WAIT + 1))
    if [ "${WAIT}" -gt 100 ]; then
        fail "Timed out waiting for /dev/qiv_blk0 or /dev/qiv_blk1"
    fi
done

mkdir -p /mnt/dst /mnt/src_product /mnt/src_sysext /mnt/src_system /mnt/src_raw

echo "[QivGmsPacker] Formatting /dev/qiv_blk1 as ext4..."
/sbin/mke2fs -t ext4 -F -q -L qiv_gms_overlay /dev/qiv_blk1 || fail "mke2fs failed on /dev/qiv_blk1"
mount -t ext4 /dev/qiv_blk1 /mnt/dst || fail "mount /dev/qiv_blk1 failed"
mkdir -p /mnt/dst/product /mnt/dst/system_ext

mount_ro_fs() {
    DEV="$1"
    MNT="$2"
    mount -t erofs -o ro "${DEV}" "${MNT}" 2>/dev/null && return 0
    mount -t ext4 -o ro,noload "${DEV}" "${MNT}" 2>/dev/null && return 0
    mount -t ext4 -o ro "${DEV}" "${MNT}" 2>/dev/null && return 0
    return 1
}

LOOP_IDX=0
mount_super_partitions() {
    SDEV="$1"
    /bin/qiv_super_scan "${SDEV}" > /tmp/super_parts.txt 2>/dev/null || return 1
    [ -s /tmp/super_parts.txt ] || return 1
    echo "[QivGmsPacker] LpMetadata found on ${SDEV}:"
    cat /tmp/super_parts.txt
    while read -r PNAME POFF PSIZE; do
        MNT=""
        case "${PNAME}" in
            product|product_a)       MNT="/mnt/src_product" ;;
            system_ext|system_ext_a) MNT="/mnt/src_sysext" ;;
            system|system_a)         MNT="/mnt/src_system" ;;
            *) continue ;;
        esac
        LDEV="/dev/loop${LOOP_IDX}"
        LOOP_IDX=$((LOOP_IDX + 1))
        if /sbin/losetup -r -o "${POFF}" --sizelimit "${PSIZE}" "${LDEV}" "${SDEV}" 2>/dev/null; then
            if mount_ro_fs "${LDEV}" "${MNT}"; then
                echo "[QivGmsPacker] Mounted super logical partition '${PNAME}' -> ${MNT}"
            else
                /sbin/losetup -d "${LDEV}" 2>/dev/null || true
            fi
        fi
    done < /tmp/super_parts.txt
    if is_mounted /mnt/src_product || is_mounted /mnt/src_system || is_mounted /mnt/src_sysext; then
        return 0
    fi
    return 1
}

# Detect source layout: GPT partitions -> super dynamic partitions -> raw ext4/erofs.
MOUNTED_SUPER=0
for CAND in /dev/qiv_blk0p* /dev/qiv_blk0; do
    [ -b "${CAND}" ] || continue
    if mount_super_partitions "${CAND}"; then
        MOUNTED_SUPER=1
        break
    fi
done

# Copy allowlisted minimal Google Play Store + GMS Core + GSF + permissions/sysconfig/framework.
copy_tree_allowlist() {
    SRC_ROOT="$1"
    DST_ROOT="$2"
    [ -d "${SRC_ROOT}" ] || return 0

    for SUB in priv-app app; do
        [ -d "${SRC_ROOT}/${SUB}" ] || continue
        mkdir -p "${DST_ROOT}/${SUB}"
        for DIR in \
            "${SRC_ROOT}/${SUB}"/Phonesky* \
            "${SRC_ROOT}/${SUB}"/PrebuiltGmsCore* \
            "${SRC_ROOT}/${SUB}"/GmsCore* \
            "${SRC_ROOT}/${SUB}"/GmsCoreSetupPrebuilt* \
            "${SRC_ROOT}/${SUB}"/GoogleServicesFramework* \
            "${SRC_ROOT}/${SUB}"/GoogleLoginService* \
            "${SRC_ROOT}/${SUB}"/GoogleAccountManager* \
            "${SRC_ROOT}/${SUB}"/GooglePartnerSetup* \
            "${SRC_ROOT}/${SUB}"/GoogleOneTimeInitializer* \
            "${SRC_ROOT}/${SUB}"/GooglePlayServicesUpdater* \
            "${SRC_ROOT}/${SUB}"/PlayAutoInstallConfig* \
            "${SRC_ROOT}/${SUB}"/ConfigUpdater* \
            "${SRC_ROOT}/${SUB}"/AndroidMigratePrebuilt* \
            "${SRC_ROOT}/${SUB}"/GoogleFeedback*; do
            if [ -d "${DIR}" ]; then
                NAME="$(basename "${DIR}")"
                echo "[QivGmsPacker] Copying ${SUB}/${NAME}..."
                cp -a "${DIR}" "${DST_ROOT}/${SUB}/" || fail "Failed copying ${SUB}/${NAME}"
            fi
        done
    done

    if [ -d "${SRC_ROOT}/overlay" ]; then
        mkdir -p "${DST_ROOT}/overlay"
        for OVL in \
            "${SRC_ROOT}/overlay"/*Gms* \
            "${SRC_ROOT}/overlay"/*Play* \
            "${SRC_ROOT}/overlay"/*Google*; do
            [ -e "${OVL}" ] || continue
            OBASE="$(basename "${OVL}")"
            case "${OBASE}" in
                *SystemUI*|*Launcher*|*Settings*|*WebView*|*FrameworkRes*)
                    continue
                    ;;
            esac
            echo "[QivGmsPacker] Copying overlay/${OBASE}..."
            cp -a "${OVL}" "${DST_ROOT}/overlay/" || true
        done
    fi

    for XMLDIR in etc/permissions etc/sysconfig etc/default-permissions etc/preferred-apps; do
        [ -d "${SRC_ROOT}/${XMLDIR}" ] || continue
        mkdir -p "${DST_ROOT}/${XMLDIR}"
        for F in "${SRC_ROOT}/${XMLDIR}"/*.xml; do
            [ -f "${F}" ] || continue
            BASE="$(basename "${F}")"
            case "${BASE}" in
                *google*|*Google*|*gms*|*Gms*|*vending*|*Vending*|*phonesky*|*Phonesky*|*play*|*Play*|nexus.xml|pixel*.xml)
                    cp -a "${F}" "${DST_ROOT}/${XMLDIR}/" || true
                    ;;
            esac
        done
    done

    if [ -d "${SRC_ROOT}/framework" ]; then
        mkdir -p "${DST_ROOT}/framework"
        for JAR in "${SRC_ROOT}/framework"/com.google.android.*.jar; do
            [ -f "${JAR}" ] || continue
            cp -a "${JAR}" "${DST_ROOT}/framework/" || true
        done
    fi

    for LIBDIR in lib64 lib; do
        [ -d "${SRC_ROOT}/${LIBDIR}" ] || continue
        mkdir -p "${DST_ROOT}/${LIBDIR}"
        for SO in "${SRC_ROOT}/${LIBDIR}"/lib*google*.so \
                  "${SRC_ROOT}/${LIBDIR}"/lib*gms*.so \
                  "${SRC_ROOT}/${LIBDIR}"/lib*cronet*.so \
                  "${SRC_ROOT}/${LIBDIR}"/lib*conscrypt*.so; do
            [ -f "${SO}" ] || continue
            cp -a "${SO}" "${DST_ROOT}/${LIBDIR}/" || true
        done
    done
}

# 1. Dedicated product partition (standard Android 10-16 super layout)
if is_mounted /mnt/src_product; then
    copy_tree_allowlist /mnt/src_product /mnt/dst/product
fi
# 2. Dedicated system_ext partition
if is_mounted /mnt/src_sysext; then
    copy_tree_allowlist /mnt/src_sysext /mnt/dst/system_ext
fi
# 3. System partition (only product/system_ext subtrees; never contaminate /product with base /system)
if is_mounted /mnt/src_system; then
    [ -d /mnt/src_system/system/product ] && copy_tree_allowlist /mnt/src_system/system/product /mnt/dst/product
    [ -d /mnt/src_system/product ] && copy_tree_allowlist /mnt/src_system/product /mnt/dst/product
    [ -d /mnt/src_system/system/system_ext ] && copy_tree_allowlist /mnt/src_system/system/system_ext /mnt/dst/system_ext
    [ -d /mnt/src_system/system_ext ] && copy_tree_allowlist /mnt/src_system/system_ext /mnt/dst/system_ext
fi
# 4. Non-super GPT partitions or single raw filesystem image (scan all GPT partitions without breaking early)
copy_raw_mount() {
    MOUNTED_SUBDIR=0
    if [ -d /mnt/src_raw/product ]; then
        copy_tree_allowlist /mnt/src_raw/product /mnt/dst/product
        MOUNTED_SUBDIR=1
    fi
    if [ -d /mnt/src_raw/system/product ]; then
        copy_tree_allowlist /mnt/src_raw/system/product /mnt/dst/product
        MOUNTED_SUBDIR=1
    fi
    if [ -d /mnt/src_raw/system_ext ]; then
        copy_tree_allowlist /mnt/src_raw/system_ext /mnt/dst/system_ext
        MOUNTED_SUBDIR=1
    fi
    if [ -d /mnt/src_raw/system/system_ext ]; then
        copy_tree_allowlist /mnt/src_raw/system/system_ext /mnt/dst/system_ext
        MOUNTED_SUBDIR=1
    fi
    # Standalone product.img / custom GApps ext4 without nested product/system_ext dirs
    if [ "${MOUNTED_SUBDIR}" -eq 0 ] && [ ! -d /mnt/src_raw/system/bin ]; then
        copy_tree_allowlist /mnt/src_raw /mnt/dst/product
    fi
}

if [ "${MOUNTED_SUPER}" -eq 0 ]; then
    SCANNED_GPT=0
    for CAND in /dev/qiv_blk0p*; do
        [ -b "${CAND}" ] || continue
        if mount_ro_fs "${CAND}" /mnt/src_raw; then
            echo "[QivGmsPacker] Scanning GPT partition ${CAND}..."
            SCANNED_GPT=1
            copy_raw_mount
            umount /mnt/src_raw 2>/dev/null || true
        fi
    done
    if [ "${SCANNED_GPT}" -eq 0 ] && mount_ro_fs /dev/qiv_blk0 /mnt/src_raw; then
        echo "[QivGmsPacker] Scanning raw image /dev/qiv_blk0..."
        copy_raw_mount
        umount /mnt/src_raw 2>/dev/null || true
    fi
fi

# Verify Play Store (Phonesky) or GMS Core was actually extracted.
FOUND_GMS=0
for CHECK in \
    /mnt/dst/product/priv-app/Phonesky* \
    /mnt/dst/product/priv-app/PrebuiltGmsCore* \
    /mnt/dst/product/priv-app/GmsCore* \
    /mnt/dst/system_ext/priv-app/GoogleServicesFramework*; do
    if [ -d "${CHECK}" ]; then
        FOUND_GMS=1
        break
    fi
done

if [ "${FOUND_GMS}" -eq 0 ]; then
    sync
    umount /mnt/dst 2>/dev/null || true
    fail "No Google Play Store (Phonesky) or GMS Core packages found in source image"
fi

echo "[QivGmsPacker] Packed overlay contents:"
find /mnt/dst/product /mnt/dst/system_ext -maxdepth 3 2>/dev/null || true

sync
umount /mnt/dst || fail "Failed unmounting /mnt/dst cleanly"
umount /mnt/src_product 2>/dev/null || true
umount /mnt/src_sysext 2>/dev/null || true
umount /mnt/src_system 2>/dev/null || true
umount /mnt/src_raw 2>/dev/null || true
sync

echo "QIV_GMS_PACK_OK"
sleep 0.5
poweroff -f 2>/dev/null || true
while true; do
    sleep 60
done
