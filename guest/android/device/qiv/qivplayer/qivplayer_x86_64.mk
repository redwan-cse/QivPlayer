# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Stripped, GMS-free Android 16 QPR2 standard handheld product (non-Android-Go).
# Preserves core Android frameworks (SurfaceFlinger, AMS, WMS, PMS, SystemUI, Launcher3,
# adbd, lmkd, keystore2) plus permissively licensed consumer apps (Chromium, Gallery2, Camera2,
# Contacts, Files, Settings) while omitting Bluetooth, NFC, Print, and GMS.

$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/generic_system.mk)
$(call inherit-product, hardware/interfaces/audio/aidl/default/audio_effects.mk)

# Retain compact dex/ART/Scudo RSS footprint without Android Go's low_ram or 128m/256m heap limits.
PRODUCT_SYSTEM_SERVER_COMPILER_FILTER := speed-profile
PRODUCT_ART_TARGET_INCLUDE_DEBUG_BUILD := false
PRODUCT_MINIMIZE_JAVA_DEBUG_INFO := true
ifeq (,$(filter eng, $(TARGET_BUILD_VARIANT)))
  MALLOC_LOW_MEMORY := true
endif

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

PRODUCT_SOONG_NAMESPACES += \
    device/generic/goldfish \
    hardware/google/camera/devices/EmulatedCamera

# Framework resource overlay (Phase 7B.1 WebView provider allowlist).
PRODUCT_PACKAGE_OVERLAYS += device/qiv/qivplayer/overlay

# Flatten APEX packages into /system/apex to eliminate loopback block mounts & cut cold-boot time.
OVERRIDE_TARGET_FLATTEN_APEX := true

# Standard handheld GMS-free hardware feature set (zero Bluetooth/NFC/Print/GMS).
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/handheld_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/handheld_core_hardware.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml \
    frameworks/native/data/etc/android.software.webview.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.webview.xml \
    device/qiv/qivplayer/init.qivplayer.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qivplayer.rc \
    device/qiv/qivplayer/init.qivplayer.system_ext.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.qivplayer.system_ext.rc \
    device/qiv/qivplayer/qiv_chromium_policy.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/qiv_chromium_policy.xml \
    device/qiv/qivplayer/privapp-permissions-com.android.wallpaper.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/permissions/privapp-permissions-com.android.wallpaper.xml \
    device/qiv/qivplayer/fstab.qivplayer:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.qivplayer \
    device/qiv/qivplayer/fstab.qivplayer:$(TARGET_COPY_OUT_RAMDISK)/fstab.qivplayer \
    device/qiv/qivplayer/ueventd.qivplayer.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    device/qiv/qivplayer/qiv_touch.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/qiv_touch.idc \
    device/qiv/qivplayer/qiv_kbd.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/qiv_kbd.kl \
    device/qiv/qivplayer/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    device/qiv/qivplayer/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    device/qiv/qivplayer/media_codecs_qiv_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_qiv_c2.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_video.xml \
    device/qiv/qivplayer/media_codecs_performance_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance_c2.xml \
    device/qiv/qivplayer/media_codecs_performance_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance.xml \
    device/generic/goldfish/codecs/media/profiles.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    device/qiv/qivplayer/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    device/qiv/qivplayer/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    device/qiv/qivplayer/qiv_unavailable_features.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/qiv_unavailable_features.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.hardware.wifi.passpoint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.passpoint.xml \
    frameworks/native/data/etc/android.hardware.ethernet.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.ethernet.xml \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.data.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.data.xml \
    frameworks/native/data/etc/android.hardware.telephony.subscription.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.subscription.xml \
    frameworks/native/data/etc/android.hardware.telephony.radio.access.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.radio.access.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.compute.xml \
    device/qiv/qivplayer/android.hardware.vulkan.version-1_2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.compute.xml \
    device/qiv/qivplayer/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk13/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk13/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk13/android.hardware.vulkan.compute.xml \
    frameworks/native/data/etc/android.hardware.audio.output.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.output.xml \
    frameworks/native/data/etc/android.hardware.audio.low_latency.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.low_latency.xml \
    frameworks/native/data/etc/android.hardware.camera.autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml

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
    com.android.hardware.gatekeeper.nonsecure \
    android.hardware.power-service.qiv \
    android.hardware.thermal-service.qiv \
    android.hardware.health-service.qiv \
    android.hardware.memtrack-service.qiv \
    android.hardware.drm-service.clearkey \
    android.hardware.camera.provider@2.7-service-google \
    libgooglecamerahwl_impl \
    emu_camera_back.json \
    emu_camera_front.json \
    emu_camera_depth.json \
    com.android.hardware.audio \
    com.android.hardware.sensors \
    libqiv_audio_hal \
    wificond \
    wpa_supplicant \
    android.hardware.wifi-service \
    qiv_setup_wifi \
    android.hardware.radio-service.qiv \
    android.hardware.gnss-service.qiv \
    android.hardware.media.c2-service.qiv \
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
    WallpaperPicker2 \
    Settings \
    SettingsIntelligence \
    StorageManager \
    Contacts \
    Camera2 \
    Gallery2 \
    webview \
    qiv_boot_complete.sh \
    qiv_resize_data \
    e2fsck \
    resize2fs \
    tune2fs \
    preinstalled-packages-handheld-system-ext.xml \
    Launcher3QuickStep

# Debug/test-only native verification APKs (excluded from `user` shipping builds).
# Arm64-only verification APKs are staged strictly via tools/build_aosp16.sh (never preinstalled in /system/app).
PRODUCT_PACKAGES_DEBUG += \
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
    debug.stagefright.c2inputsurface=-1 \
    ro.surface_flinger.vsync_event_phase_offset_ns=1000000 \
    ro.surface_flinger.vsync_sf_event_phase_offset_ns=1000000 \
    ro.lmk.use_psi=true \
    ro.lmk.psi_partial_stall_ms=70 \
    ro.lmk.psi_complete_stall_ms=700 \
    wifi.interface=wlan0 \
    wifi.direct.interface=p2p-dev-wlan0 \
    ro.telephony.default_network=9 \
    ro.telephony.sim_slots.count=1

# ADB security, transport, and standard handheld Dalvik heap defaults (system properties).
PRODUCT_SYSTEM_DEFAULT_PROPERTIES += \
    ro.adb.secure=1 \
    persist.sys.usb.config=adb \
    fw.max_users=10 \
    dalvik.vm.heapstartsize=16m \
    dalvik.vm.heapgrowthlimit=256m \
    dalvik.vm.heapsize=512m \
    dalvik.vm.heaptargetutilization=0.75 \
    dalvik.vm.heapminfree=2m \
    dalvik.vm.heapmaxfree=8m
