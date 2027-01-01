# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
TARGET_ARCH := x86_64
TARGET_ARCH_VARIANT := x86_64
TARGET_CPU_ABI := x86_64

# Enable Digitalis ARM64 -> x86_64 native bridge (arm64-v8a) when synced in tree.
ifneq ($(wildcard frameworks/libs/binary_translation/enable_arm64_to_x86_64.mk),)
TARGET_NATIVE_BRIDGE_ARCH := arm64
TARGET_NATIVE_BRIDGE_ARCH_VARIANT := armv8-a
TARGET_NATIVE_BRIDGE_CPU_VARIANT := generic
TARGET_NATIVE_BRIDGE_ABI := arm64-v8a
else
TARGET_CPU_ABI_LIST := x86_64
TARGET_CPU_ABI_LIST_64_BIT := x86_64
endif

TARGET_NO_BOOTLOADER := true
TARGET_NO_KERNEL := true
TARGET_NO_RECOVERY := true

# Read-only raw LZ4-compressed EROFS /system & /vendor + raw ext4 /data (directly mountable via /dev/qiv_blk*).
BOARD_USES_VENDORIMAGE := true
BOARD_USES_METADATA_PARTITION := true
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_EROFS_COMPRESSOR := lz4
BOARD_EROFS_PCLUSTER_SIZE := 262144
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 2147483648
BOARD_VENDORIMAGE_PARTITION_SIZE := 268435456
TARGET_COPY_OUT_VENDOR := vendor

BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_USERDATAIMAGE_PARTITION_SIZE := 2147483648
BOARD_FLASH_BLOCK_SIZE := 4096
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_SPARSE_EXT_DISABLED := true
TARGET_USERIMAGES_SPARSE_EROFS_DISABLED := true

# Gzip ramdisk matching QivPlayer's direct Linux 6.1 x86_64 bzImage + initrd boot.
BOARD_RAMDISK_USE_LZ4 := false

# Minimal VINTF manifest & SELinux policy for /dev/qiv_* paravirtual devices.
DEVICE_MANIFEST_FILE := device/qiv/qivplayer/manifest_qiv.xml
BOARD_VENDOR_SEPOLICY_DIRS += device/qiv/qivplayer/sepolicy
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += device/qiv/qivplayer/sepolicy_system_ext/private
BOARD_SEPOLICY_VERS := 202504
-include device/qiv/qivplayer/prebuilt_apps/devroot_board.mk

# Virtual Wi-Fi (cfg80211 + virt_wifi wlan0 via standard nl80211 wpa_supplicant & libwifi-hal-emu).
BOARD_WLAN_DEVICE                := emulator
BOARD_HOSTAPD_DRIVER             := NL80211
BOARD_WPA_SUPPLICANT_DRIVER      := NL80211
BOARD_HOSTAPD_PRIVATE_LIB        := //device/generic/goldfish/wifi/wpa_supplicant_8_lib:lib_driver_cmd_simulated
BOARD_WPA_SUPPLICANT_PRIVATE_LIB := //device/generic/goldfish/wifi/wpa_supplicant_8_lib:lib_driver_cmd_simulated
WPA_SUPPLICANT_VERSION           := VER_0_8_X
WIFI_DRIVER_FW_PATH_PARAM        := "/dev/null"
WIFI_DRIVER_FW_PATH_STA          := "/dev/null"
WIFI_DRIVER_FW_PATH_AP           := "/dev/null"
