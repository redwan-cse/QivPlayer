# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
TARGET_ARCH := x86_64
TARGET_ARCH_VARIANT := x86_64
TARGET_CPU_ABI := x86_64
TARGET_CPU_ABI_LIST := x86_64
TARGET_CPU_ABI_LIST_64_BIT := x86_64

TARGET_NO_BOOTLOADER := true
TARGET_NO_KERNEL := true
TARGET_NO_RECOVERY := true

# Read-only LZ4-compressed EROFS /system & /vendor (page-cache optimal, zero decompression heap bloat).
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_EROFS_COMPRESSOR := lz4
BOARD_EROFS_PCLUSTER_SIZE := 262144
TARGET_COPY_OUT_VENDOR := vendor

# Sparse 2 GiB ext4 /data partition.
BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_USERDATAIMAGE_PARTITION_SIZE := 2147483648
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_SPARSE_EXT_DISABLED := false

# Gzip ramdisk matching QivPlayer's direct Linux 6.1 x86_64 bzImage + initrd boot.
BOARD_RAMDISK_USE_LZ4 := false
BOARD_BUILD_SYSTEM_ROOT_IMAGE := false

# Minimal VINTF manifest & SELinux policy for /dev/qiv_* paravirtual devices.
DEVICE_MANIFEST_FILE := device/qiv/qivplayer/manifest_qiv.xml
BOARD_VENDOR_SEPOLICY_DIRS += device/qiv/qivplayer/sepolicy
BOARD_SEPOLICY_VERS := 202504
