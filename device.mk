#
# Copyright (C) 2024 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#
LOCAL_PATH := device/meizu/mvenus

$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch.mk)

PRODUCT_SHIPPING_API_LEVEL := 34
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# Use Flyme boot, vendor_boot and DTBO directly from the same firmware.
PRODUCT_BUILD_BOOT_IMAGE := false
PRODUCT_BUILD_VENDOR_BOOT_IMAGE := false

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/prebuilt/fs3001_haptic.bin:$(TARGET_COPY_OUT_RECOVERY)/root/lib/firmware/fs3001_haptic.bin

PRODUCT_EXTRA_VNDK_VERSIONS += 32
PRODUCT_SOONG_NAMESPACES += $(LOCAL_PATH)
PRODUCT_PACKAGES += \
    MvenusApertureOverlay \
    MvenusDisplayColorOverlay \
    MvenusDisplayColorSettingsOverlay \
    MvenusStatusBarOverlay \
    android.hardware.boot-service.default_recovery \
    android.hardware.fastboot@1.1-impl-mock \
    com.android.vndk.v32 \
    fastbootd

# Let SurfaceFlinger lower the panel refresh rate when frames stop arriving.
PRODUCT_PRODUCT_PROPERTIES += ro.surface_flinger.set_idle_timer_ms=1000

# Match Flyme's default network mode, including NR on both SIM slots.
PRODUCT_PRODUCT_PROPERTIES += ro.telephony.default_network=33,33

# Select the stock SM7435 recording profiles, including rear-camera 4K.
PRODUCT_PRODUCT_PROPERTIES += ro.media.xml_variant.profiles=_parrot_v0

# Restore the stock Bluetooth profiles needed by audio accessories.
PRODUCT_PRODUCT_PROPERTIES += \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    bluetooth.profile.hfp.ag.enabled=true
