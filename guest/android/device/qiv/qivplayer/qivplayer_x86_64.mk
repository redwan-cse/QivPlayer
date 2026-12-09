# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Stripped, GMS-free Android 16 QPR2 product inheriting Android Go defaults.
# Preserves core Android frameworks (SurfaceFlinger, AMS, WMS, PMS, SystemUI, Launcher3,
# adbd, lmkd, keystore2) while omitting Telephony, Bluetooth, NFC, Camera, Print, and GMS.

$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/generic_system.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/go_defaults_common.mk)
$(call inherit-product, hardware/interfaces/audio/aidl/default/audio_effects.mk)

# Inherit Digitalis ARM64->x86_64 Berberis native bridge (57 guest proxy libs + libberberis_arm64.so)
# whenever tools/sync_digitalis.sh has populated frameworks/libs/binary_translation.
ifneq ($(wildcard frameworks/libs/binary_translation/enable_arm64_to_x86_64.mk),)
$(call inherit-product, frameworks/libs/binary_translation/enable_arm64_to_x86_64.mk)
endif

PRODUCT_NAME := qivplayer_x86_64
PRODUCT_DEVICE := qivplayer
PRODUCT_BRAND := QivPlayer
PRODUCT_MODEL := QivPlayer
PRODUCT_MANUFACTURER := QivPlayer

PRODUCT_SOONG_NAMESPACES += device/generic/goldfish

# Flatten APEX packages into /system/apex to eliminate loopback block mounts & cut cold-boot time.
OVERRIDE_TARGET_FLATTEN_APEX := true

# Stripped GMS-free hardware feature set (zero Telephony/BT/NFC/Camera/Print/GPS/Sensors).
PRODUCT_COPY_FILES += \
    device/qiv/qivplayer/init.qivplayer.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qivplayer.rc \
    device/qiv/qivplayer/init.qivplayer.system_ext.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.qivplayer.system_ext.rc \
    device/qiv/qivplayer/fstab.qivplayer:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.qivplayer \
    device/qiv/qivplayer/fstab.qivplayer:$(TARGET_COPY_OUT_RAMDISK)/fstab.qivplayer \
    device/qiv/qivplayer/ueventd.qivplayer.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    device/qiv/qivplayer/qiv_touch.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/qiv_touch.idc \
    device/qiv/qivplayer/qiv_kbd.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/qiv_kbd.kl \
    device/qiv/qivplayer/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    device/qiv/qivplayer/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_video.xml \
    device/qiv/qivplayer/media_codecs_performance_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance_c2.xml \
    device/qiv/qivplayer/media_codecs_performance_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance.xml \
    device/qiv/qivplayer/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    device/qiv/qivplayer/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    device/qiv/qivplayer/qiv_unavailable_features.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/qiv_unavailable_features.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.ethernet.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.ethernet.xml \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.data.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.data.xml \
    frameworks/native/data/etc/android.hardware.telephony.subscription.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.subscription.xml \
    frameworks/native/data/etc/android.hardware.telephony.radio.access.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.radio.access.xml \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level-1.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version-1_3.xml \
    frameworks/native/data/etc/android.hardware.audio.output.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.output.xml \
    frameworks/native/data/etc/android.hardware.audio.low_latency.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.low_latency.xml \
    frameworks/native/data/etc/android.software.app_widgets.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.app_widgets.xml

# QivPlayer paravirtual graphics HALs, first-stage init, vendor SELinux policy, & native Phase 4 test APK.
PRODUCT_PACKAGES += \
    init_first_stage \
    selinux_policy_nonsystem \
    selinux_policy_vendor \
    init_vendor \
    group_vendor \
    passwd_vendor \
    fs_config_files_nonsystem \
    fs_config_dirs_nonsystem \
    vendor_compatibility_matrix.xml \
    shell_and_utilities_vendor \
    android.hardware.security.keymint-service \
    android.hardware.gatekeeper-service.nonsecure \
    android.hardware.power-service.example \
    android.hardware.health-service.example \
    android.hardware.drm-service.clearkey \
    com.android.hardware.audio \
    libqiv_audio_hal \
    wificond \
    wpa_supplicant \
    android.hardware.wifi-service \
    qiv_setup_wifi \
    android.hardware.radio-service.qiv \
    TeleService \
    android.hardware.graphics.allocator-service.qiv \
    mapper.qiv \
    android.hardware.graphics.composer3-service.qiv \
    libEGL_qiv \
    libGLESv2_qiv \
    vulkan.qiv \
    ModuleMetadata \
    Provision \
    SystemUI \
    WallpaperCropper \
    Settings \
    Gallery2 \
    webview \
    qiv_boot_complete.sh \
    qiv_resize_data \
    e2fsck \
    resize2fs \
    preinstalled-packages-handheld-system-ext.xml \
    Launcher3QuickStep \
    QivTestApk \
    QivVkTestApk

# Optional out-of-tree prebuilt user/priv APKs staged from qiv-deps/apps/{user,priv} by build_aosp16.sh.
-include device/qiv/qivplayer/prebuilt_apps/prebuilt_apps.mk

# Graphics, PSI LMKD, and SkiaGL vendor properties (ro.sf.lcd_density set dynamically in init.qivplayer.rc).
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=qiv \
    ro.hardware.vulkan=qiv \
    ro.hardware.gralloc=qiv \
    ro.hardware.hwcomposer=qiv \
    ro.opengles.version=196608 \
    debug.hwui.renderer=skiagl \
    media.c2.hal.selection=aidl \
    debug.c2.use_dmabufheaps=1 \
    ro.surface_flinger.vsync_event_phase_offset_ns=2000000 \
    ro.surface_flinger.vsync_sf_event_phase_offset_ns=6000000 \
    ro.lmk.use_psi=true \
    ro.lmk.psi_partial_stall_ms=70 \
    ro.lmk.psi_complete_stall_ms=700 \
    wifi.interface=wlan0 \
    wifi.direct.interface=p2p-dev-wlan0 \
    ro.telephony.default_network=9 \
    ro.telephony.sim_slots.count=1

# ADB security & transport defaults (system properties).
PRODUCT_SYSTEM_DEFAULT_PROPERTIES += \
    ro.adb.secure=1 \
    persist.sys.usb.config=adb \
    fw.max_users=4
