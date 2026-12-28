#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch.mk)
$(call inherit-product, frameworks/native/build/phone-xhdpi-6144-dalvik-heap.mk)
$(call inherit-product, hardware/qcom-caf/common/common.mk)

PRODUCT_SHIPPING_API_LEVEL := 34
# Preserve the original GRF API 31 (FCM 6) instead of the platform board API.
PRODUCT_VENDOR_PROPERTY_BLACKLIST += ro.board.api_level
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# Keep recovery separate from the GKI boot and vendor boot images.
PRODUCT_BUILD_BOOT_IMAGE := true
PRODUCT_BUILD_VENDOR_BOOT_IMAGE := true
PRODUCT_BUILD_RECOVERY_IMAGE := false
PRODUCT_BUILD_VENDOR_IMAGE := true
PRODUCT_BUILD_ODM_IMAGE := true
PRODUCT_BUILD_VENDOR_DLKM_IMAGE := true

# Prebuilt GKI 5.10 kernel
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)-kernel/images/Image:kernel

PRODUCT_ODM_PROPERTIES += ro.vendor.qti.va_odm.support=1

PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    hardware/google/interfaces \
    hardware/google/pixel \
    hardware/lineage/interfaces/power-libperfmgr \
    hardware/qcom-caf/bootctrl \
    hardware/qcom-caf/common/libqti-perfd-client \
    hardware/qcom-caf/common/memtrack \
    vendor/qcom/opensource/usb/etc

# Display
TARGET_SCREEN_WIDTH := 1264
TARGET_SCREEN_HEIGHT := 2780

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/display/starbrightness.xml:$(TARGET_COPY_OUT_VENDOR)/etc/display/starbrightness.xml \
    $(LOCAL_PATH)/configs/displayconfig/display_id_4630947233747351938.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_id_4630947233747351938.xml

# Fingerprint
PRODUCT_PACKAGES += \
    android.hardware.biometrics.fingerprint-service.mvenus

# Power (LineageOS libperfmgr AIDL + ADPF)
PRODUCT_PACKAGES += \
    android.hardware.power-service.lineage-libperfmgr

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/powerhint.json:$(TARGET_COPY_OUT_VENDOR)/etc/powerhint.json \
    $(LOCAL_PATH)/rootdir/etc/init.mvenus.power.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.mvenus.power.rc

# Sensors (Multi-HAL 2.1, pickup wrapper, and screen-off UDFPS sub-HAL)
PRODUCT_PACKAGES += \
    android.hardware.sensors@2.1-service.multihal \
    sensors.ssc_wrapper \
    sensors.udfps.mvenus

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/sensors/hals.conf:$(TARGET_COPY_OUT_VENDOR)/etc/sensors/hals.conf

# Rootdir
PRODUCT_PACKAGES += mvenus_gsi_avb_keys

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/fstab.default:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.default \
    $(LOCAL_PATH)/rootdir/etc/fstab.default:$(TARGET_COPY_OUT_VENDOR_RAMDISK)/first_stage_ramdisk/fstab.default \
    $(LOCAL_PATH)/rootdir/etc/fstab.emmc:$(TARGET_COPY_OUT_VENDOR_RAMDISK)/first_stage_ramdisk/fstab.emmc \
    $(LOCAL_PATH)/rootdir/etc/init.qcom.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qcom.rc \
    $(LOCAL_PATH)/rootdir/etc/init.qti.kernel.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qti.kernel.rc \
    $(LOCAL_PATH)/rootdir/etc/init.target.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.target.rc \
    $(LOCAL_PATH)/rootdir/etc/init.vendor.sensors.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.vendor.sensors.rc \
    $(LOCAL_PATH)/rootdir/etc/ueventd.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc

# Vibrator
PRODUCT_PACKAGES += \
    android.hardware.vibrator-service.mvenus

# Wi-Fi
PRODUCT_PACKAGES += \
    android.hardware.wifi-service \
    wpa_supplicant \
    wpa_cli \
    hostapd \
    hostapd_cli \
    libwifi-hal \
    libwifi-hal-ctrl \
    libwifi-hal-qcom \
    libwpa_client \
    libkeystore-wifi-hidl \
    libkeystore-engine-wifi-hidl

# Vendor symlinks
PRODUCT_PACKAGES += \
    CneApp.libvndfwk_detect_jni.qti_vendor_symlink \
    mvenus_adreno_egl_lib_symlink \
    mvenus_adreno_glesv2_lib_symlink \
    mvenus_adreno_q3dtools_lib_symlink \
    mvenus_adreno_egl_lib64_symlink \
    mvenus_adreno_glesv2_lib64_symlink \
    mvenus_adreno_q3dtools_lib64_symlink \
    mvenus_wlan_adrastea_cfg_symlink \
    mvenus_wlan_adrastea_mac_symlink \
    mvenus_wlan_qca6490_cfg_symlink \
    mvenus_wlan_qca6490_mac_symlink \
    mvenus_wlan_qca6750_cfg_symlink \
    mvenus_wlan_qca6750_mac_symlink \
    mvenus_wlanmdsp_otaupdate_symlink

# The current CAF thermal service is AIDL; Flyme ships the HIDL 2.0 binary.
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/android.hardware.thermal@2.0-service.qti-v2.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/android.hardware.thermal@2.0-service.qti-v2.rc

# Select the owners of the CAF init scripts and VINTF fragments so they
# are included in vendorimage as well as in the target files.
PRODUCT_PACKAGES += \
    android.hardware.graphics.mapper@4.0-impl-qti-display \
    init.qti.display_boot.rc \
    ipacm \
    vendor.qti.hardware.display.allocator-service \
    vendor.qti.hardware.display.composer-service \
    vendor.qti.hardware.display.demura-service

# Both audio services are 64-bit. Retain the matching Flyme stack for
# legacy 32-bit consumers and use the HIDL-compatible codec bundle.
$(call soong_config_set,android_hardware_audio,run_64bit,true)
PRODUCT_SOURCE_ROOT_DIRS += -hardware/qcom-caf/sm8450/audio/pal/plugins/codecs

PRODUCT_PACKAGES += \
    audio.primary.parrot \
    libagm \
    libar-pal \
    lib_bt_bundle_mvenus

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/android.hardware.audio.service_64.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/android.hardware.audio.service_64.rc \
    $(LOCAL_PATH)/rootdir/etc/vendor.qti.audio-adsprpc-service.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/vendor.qti.audio-adsprpc-service.rc \
    $(LOCAL_PATH)/rootdir/etc/vendor.qti.hardware.AGMIPC@1.0-service.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/vendor.qti.hardware.AGMIPC@1.0-service.rc

# Audio - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.audio.common-util.vendor \
    android.hardware.audio.common@2.0-util.vendor \
    android.hardware.audio.common@4.0-util.vendor \
    android.hardware.audio.common@4.0.vendor \
    android.hardware.audio.common@5.0-util.vendor \
    android.hardware.audio.common@5.0.vendor \
    android.hardware.audio.common@6.0-util.vendor \
    android.hardware.audio.common@6.0.vendor \
    android.hardware.audio.common@7.0-enums.vendor \
    android.hardware.audio.common@7.0-util.vendor \
    android.hardware.audio.common@7.0.vendor \
    android.hardware.audio.effect@2.0-impl \
    android.hardware.audio.effect@2.0-util.vendor \
    android.hardware.audio.effect@2.0.vendor \
    android.hardware.audio.effect@4.0-impl \
    android.hardware.audio.effect@4.0-util.vendor \
    android.hardware.audio.effect@4.0.vendor \
    android.hardware.audio.effect@5.0-impl \
    android.hardware.audio.effect@5.0-util.vendor \
    android.hardware.audio.effect@5.0.vendor \
    android.hardware.audio.effect@6.0-impl \
    android.hardware.audio.effect@6.0-util.vendor \
    android.hardware.audio.effect@6.0.vendor \
    android.hardware.audio.effect@7.0-impl \
    android.hardware.audio.effect@7.0-util.vendor \
    android.hardware.audio.effect@7.0.vendor \
    android.hardware.audio@2.0-impl \
    android.hardware.audio@2.0-util.vendor \
    android.hardware.audio@2.0.vendor \
    android.hardware.audio@4.0-impl \
    android.hardware.audio@4.0-util.vendor \
    android.hardware.audio@4.0.vendor \
    android.hardware.audio@5.0-impl \
    android.hardware.audio@5.0-util.vendor \
    android.hardware.audio@5.0.vendor \
    android.hardware.audio@6.0-impl \
    android.hardware.audio@6.0-util.vendor \
    android.hardware.audio@6.0.vendor \
    android.hardware.audio@7.0-impl \
    android.hardware.audio@7.0-util.vendor \
    android.hardware.audio@7.0.vendor \
    android.hardware.bluetooth.audio@2.0-impl \
    android.hardware.bluetooth.audio@2.0.vendor \
    android.hardware.bluetooth.audio@2.1.vendor \
    android.hardware.soundtrigger@2.1-impl_32 \
    android.hardware.soundtrigger@2.1.vendor \
    android.hardware.soundtrigger@2.2-impl \
    android.hardware.soundtrigger@2.2.vendor \
    android.hardware.soundtrigger@2.3-impl \
    android.hardware.soundtrigger@2.3.vendor \
    audio.bluetooth.default \
    audio.r_submix.default \
    audio.usb.default \
    libalsautils \
    libaudiopreprocessing \
    libaudioroute.vendor \
    libbluetooth_audio_session \
    libbundlewrapper \
    libdownmix \
    libdynproc \
    libeffectproxy \
    libeffects \
    libeffectsconfig.vendor \
    libhapticgenerator \
    libldnhncr \
    libnbaio_mono \
    libreverbwrapper \
    libtinycompress \
    libvisualizer \
    vendor.qti.hardware.bluetooth_audio@2.0.vendor \
    vendor.qti.hardware.bluetooth_audio@2.1.vendor

# Bluetooth - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.bluetooth@1.0.vendor \
    com.dsi.ant@1.0.vendor \
    vendor.qti.hardware.btconfigstore@1.0.vendor \
    vendor.qti.hardware.btconfigstore@2.0.vendor

# Camera - vendor modules
PRODUCT_PACKAGES += \
    android.frameworks.cameraservice.common@2.0.vendor \
    android.frameworks.cameraservice.device@2.0.vendor \
    android.frameworks.cameraservice.device@2.1.vendor \
    android.frameworks.cameraservice.service@2.0.vendor \
    android.frameworks.cameraservice.service@2.1.vendor \
    android.frameworks.cameraservice.service@2.2.vendor \
    android.hardware.camera.common@1.0.vendor \
    android.hardware.camera.device@1.0.vendor \
    android.hardware.camera.device@3.2.vendor \
    android.hardware.camera.device@3.3.vendor \
    android.hardware.camera.device@3.4.vendor \
    android.hardware.camera.device@3.5.vendor \
    android.hardware.camera.device@3.6.vendor \
    android.hardware.camera.device@3.7.vendor \
    android.hardware.camera.metadata@3.2.vendor \
    android.hardware.camera.metadata@3.3.vendor \
    android.hardware.camera.metadata@3.4.vendor \
    android.hardware.camera.metadata@3.5.vendor \
    android.hardware.camera.metadata@3.6.vendor \
    android.hardware.camera.provider@2.4.vendor \
    android.hardware.camera.provider@2.5.vendor \
    android.hardware.camera.provider@2.6.vendor \
    android.hardware.camera.provider@2.7.vendor \
    camera.device@1.0-impl \
    libcamera2ndk_vendor:32 \
    vendor.qti.hardware.camera.device@1.0.vendor \
    vendor.qti.hardware.camera.postproc@1.0.vendor

# Common - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.atrace@1.0-service \
    android.hardware.atrace@1.0.vendor \
    android.hardware.boot@1.0.vendor \
    android.hardware.boot@1.1.vendor \
    android.hardware.boot-service.qti \
    android.hardware.boot@1.2.vendor \
    android.hardware.common-V2-ndk_platform.vendor \
    android.hardware.light-V1-ndk_platform.vendor \
    android.hidl.allocator@1.0.vendor \
    android.hidl.memory.block@1.0.vendor \
    checkpoint_gc \
    libapexsupport.vendor \
    libbase_shim:64 \
    libhidlbase_shim:64 \
    libtinyxml2-v34 \
    libbinderdebug.vendor \
    libexif.vendor \
    libft2.vendor \
    libhwbinder.vendor \
    libjpeg.vendor \
    libjson \
    libjsoncpp.vendor \
    libmemunreachable.vendor \
    libpng.vendor \
    libprocessgroup.vendor:32 \
    libprotobuf-cpp-full-3.9.1-vendorcompat \
    libprotobuf-cpp-lite-3.9.1-vendorcompat \
    libpsi.vendor \
    libqti_vndfwk_detect.vendor \
    libqti_vndfwk_detect_vendor \
    libselinux.vendor \
    libsqlite.vendor \
    libvndfwk_detect_jni.qti.vendor \
    libvndfwk_detect_jni.qti_vendor \
    libyuv.vendor \
    libz_stable.vendor \
    local_time.default \
    mkshrc_vendor \
    vendor.qti.hardware.capabilityconfigstore@1.0.vendor \
    vendor.qti.hardware.memtrack-service \
    vendor.qti.hardware.servicetracker@1.0.vendor \
    vendor.qti.hardware.servicetracker@1.1.vendor \
    vendor.qti.hardware.servicetracker@1.2.vendor \
    vendor.qti.hardware.systemhelper@1.0.vendor \
    vndservice \
    vndservicemanager

# Display and graphics - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.graphics.composer@2.1.vendor \
    android.hardware.graphics.composer@2.2.vendor \
    android.hardware.graphics.composer@2.3.vendor \
    android.hardware.graphics.composer@2.4.vendor \
    android.hardware.renderscript@1.0-impl \
    libdrm.vendor \
    vendor.display.config@1.0.vendor \
    vendor.display.config@1.1.vendor \
    vendor.display.config@1.10.vendor \
    vendor.display.config@1.11.vendor \
    vendor.display.config@1.2.vendor \
    vendor.display.config@1.3.vendor \
    vendor.display.config@1.4.vendor \
    vendor.display.config@1.5.vendor \
    vendor.display.config@1.6.vendor \
    vendor.display.config@1.7.vendor \
    vendor.display.config@1.8.vendor \
    vendor.display.config@1.9.vendor \
    vendor.display.config@2.0.vendor \
    vendor.qti.hardware.display.allocator@1.0.vendor \
    vendor.qti.hardware.display.allocator@3.0.vendor \
    vendor.qti.hardware.display.allocator@4.0.vendor \
    vendor.qti.hardware.display.composer-service.xml \
    vendor.qti.hardware.display.composer@1.0.vendor \
    vendor.qti.hardware.display.composer@2.0.vendor \
    vendor.qti.hardware.display.composer@3.0.vendor \
    vendor.qti.hardware.display.composer@3.1.vendor \
    vendor.qti.hardware.display.demura@2.0.vendor \
    vendor.qti.hardware.display.mapper@1.0.vendor \
    vendor.qti.hardware.display.mapper@1.1.vendor \
    vendor.qti.hardware.display.mapper@2.0.vendor \
    vendor.qti.hardware.display.mapper@3.0.vendor \
    vendor.qti.hardware.display.mapper@4.0.vendor \
    vendor.qti.hardware.display.mapperextensions@1.0.vendor \
    vendor.qti.hardware.display.mapperextensions@1.1.vendor \
    vendor.qti.hardware.display.mapperextensions@1.2.vendor

# GNSS - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.gnss-V1-ndk_platform.vendor \
    android.hardware.gnss.measurement_corrections@1.0.vendor \
    android.hardware.gnss.measurement_corrections@1.1.vendor \
    android.hardware.gnss.visibility_control@1.0.vendor \
    android.hardware.gnss@1.0.vendor \
    android.hardware.gnss@1.1.vendor \
    android.hardware.gnss@2.0.vendor \
    android.hardware.gnss@2.1.vendor

# Media and DRM - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.cas.native@1.0.vendor \
    android.hardware.cas@1.0.vendor \
    android.hardware.cas@1.1.vendor \
    android.hardware.cas@1.2-service_32 \
    android.hardware.cas@1.2.vendor \
    android.hardware.drm@1.0.vendor \
    android.hardware.drm@1.1.vendor \
    android.hardware.drm@1.2.vendor \
    android.hardware.drm@1.3.vendor \
    android.hardware.drm@1.4.vendor \
    android.hardware.media.c2@1.0.vendor \
    android.hardware.media.omx@1.0-service_32 \
    libavservices_minijail.vendor \
    libcodec2_hidl@1.0.vendor \
    libcodec2_hidl_plugin \
    libcodec2_vndk.vendor \
    libmediautils_vendor.vendor \
    libopus.vendor \
    libstagefright_amrnb_common.vendor \
    libstagefright_bufferpool@2.0.1.vendor \
    libstagefright_enc_common.vendor \
    libstagefright_flacdec.vendor \
    libstagefright_omx.vendor \
    libstagefright_softomx.vendor \
    libstagefright_softomx_plugin.vendor \
    libstagefright_xmlparser.vendor \
    libvorbisidec.vendor \
    libvpx.vendor \
    libwfdaac_vendor

# Networking - vendor modules
PRODUCT_PACKAGES += \
    IPACM_Filter_cfg.xml \
    IPACM_cfg.xml \
    android.hardware.tetheroffload.config@1.0.vendor \
    android.hardware.tetheroffload.control@1.0.vendor \
    android.hardware.tetheroffload.control@1.1.vendor \
    android.system.net.netd@1.0.vendor \
    android.system.net.netd@1.1.vendor \
    libcurl.vendor \
    libnetfilter_conntrack \
    libnfnetlink

# Power, health and thermal - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.health@1.0.vendor \
    android.hardware.health@2.0.vendor \
    android.hardware.health@2.1-impl-qti \
    android.hardware.health@2.1-service \
    android.hardware.health@2.1.vendor \
    android.hardware.power-V1-ndk_platform.vendor:32 \
    android.hardware.power@1.0.vendor \
    android.hardware.power@1.1.vendor \
    android.hardware.power@1.2.vendor \
    android.hardware.thermal@1.0.vendor \
    android.hardware.thermal@2.0.vendor \
    vendor.qti.hardware.perf@2.0.vendor \
    vendor.qti.hardware.perf@2.1.vendor \
    vendor.qti.hardware.perf@2.2.vendor \
    vendor.qti.hardware.perf@2.3.vendor

# Radio - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.radio.config@1.0.vendor \
    android.hardware.radio.config@1.1.vendor \
    android.hardware.radio.config@1.2.vendor \
    android.hardware.radio.config@1.3.vendor \
    android.hardware.radio.deprecated@1.0.vendor \
    android.hardware.radio@1.0.vendor \
    android.hardware.radio@1.1.vendor \
    android.hardware.radio@1.2.vendor \
    android.hardware.radio@1.3.vendor \
    android.hardware.radio@1.4.vendor \
    android.hardware.radio@1.5.vendor \
    android.hardware.radio@1.6.vendor \
    libril \
    librilutils

# Telephony / IMS shared library permissions
PRODUCT_PACKAGES += \
    ims_ext_common.xml \
    qti_telephony_hidl_wrapper.xml \
    qti_telephony_utils.xml

# Security - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.authsecret@1.0.vendor \
    android.hardware.gatekeeper@1.0.vendor \
    android.hardware.keymaster-V3-ndk_platform.vendor \
    android.hardware.keymaster@3.0.vendor \
    android.hardware.keymaster@4.0.vendor \
    android.hardware.keymaster@4.1.vendor \
    android.hardware.secure_element@1.0.vendor \
    android.hardware.secure_element@1.1.vendor \
    android.hardware.secure_element@1.2.vendor \
    android.hardware.security.keymint-V1-ndk_platform.vendor \
    android.hardware.security.rkp-V3-ndk.vendor \
    android.hardware.security.secureclock-V1-ndk_platform.vendor \
    android.hardware.security.sharedsecret-V1-ndk_platform.vendor \
    libkeymaster_messages.vendor

# Sensors - vendor modules
PRODUCT_PACKAGES += \
    android.frameworks.sensorservice@1.0.vendor \
    android.hardware.sensors@1.0.vendor \
    android.hardware.sensors@2.0-ScopedWakelock.vendor \
    android.hardware.sensors@2.0.vendor \
    android.hardware.sensors@2.1.vendor \
    libsensorndkbridge

# USB - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.usb@1.0.vendor \
    android.hardware.usb@1.1.vendor \
    android.hardware.usb@1.2.vendor \
    android.hardware.usb-service.qti \
    init.qcom.usb.rc \
    init.qcom.usb.sh

# Wi-Fi - vendor modules
PRODUCT_PACKAGES += \
    android.hardware.wifi.hostapd@1.0.vendor \
    android.hardware.wifi.hostapd@1.1.vendor \
    android.hardware.wifi.hostapd@1.2.vendor \
    android.hardware.wifi.hostapd@1.3.vendor \
    android.hardware.wifi.supplicant@1.0.vendor \
    android.hardware.wifi.supplicant@1.1.vendor \
    android.hardware.wifi.supplicant@1.2.vendor \
    android.hardware.wifi.supplicant@1.3.vendor \
    android.hardware.wifi.supplicant@1.4.vendor \
    android.hardware.wifi@1.0.vendor \
    android.hardware.wifi@1.1.vendor \
    android.hardware.wifi@1.2.vendor \
    android.hardware.wifi@1.3.vendor \
    android.hardware.wifi@1.4.vendor \
    android.hardware.wifi@1.5.vendor \
    android.system.wifi.keystore@1.0.vendor \
    vendor.qti.hardware.wifi.hostapd@1.0.vendor \
    vendor.qti.hardware.wifi.hostapd@1.1.vendor \
    vendor.qti.hardware.wifi.hostapd@1.2.vendor \
    vendor.qti.hardware.wifi.supplicant@2.0.vendor \
    vendor.qti.hardware.wifi.supplicant@2.1.vendor \
    vendor.qti.hardware.wifi.supplicant@2.2.vendor

# A/B OTA update engine
PRODUCT_BUILD_GENERIC_OTA_PACKAGE := true

PRODUCT_PACKAGES += \
    otapreopt_script \
    update_engine \
    update_engine_sideload \
    update_verifier

AB_OTA_POSTINSTALL_CONFIG += \
    RUN_POSTINSTALL_system=true \
    POSTINSTALL_PATH_system=system/bin/otapreopt_script \
    FILESYSTEM_TYPE_system=ext4 \
    POSTINSTALL_OPTIONAL_system=true

# Bluetooth profiles (Android 14)
PRODUCT_PRODUCT_PROPERTIES += \
    bluetooth.profile.asha.central.enabled?=true \
    bluetooth.profile.a2dp.source.enabled?=true \
    bluetooth.profile.avrcp.target.enabled?=true \
    bluetooth.profile.bas.client.enabled?=true \
    bluetooth.profile.gatt.enabled?=true \
    bluetooth.profile.hfp.ag.enabled?=true \
    bluetooth.profile.hid.device.enabled?=true \
    bluetooth.profile.hid.host.enabled?=true \
    bluetooth.profile.map.server.enabled?=true \
    bluetooth.profile.opp.enabled?=true \
    bluetooth.profile.pan.nap.enabled?=true \
    bluetooth.profile.pan.panu.enabled?=true \
    bluetooth.profile.pbap.server.enabled?=true \
    bluetooth.profile.sap.server.enabled?=true \
    ro.bluetooth.a2dp_offload.supported=true \
    persist.bluetooth.a2dp_offload.disabled=false

# Telephony (5G NR, VoLTE, VoWiFi, DSDS)
PRODUCT_PRODUCT_PROPERTIES += \
    persist.dbg.ims_volte_enable=1 \
    persist.dbg.volte_avail_ovr=1 \
    persist.dbg.vt_avail_ovr=1 \
    persist.dbg.wfc_avail_ovr=1 \
    persist.radio.multisim.config=dsds \
    ro.telephony.default_network=33,33 \
    telephony.lteOnCdmaDevice=1

# Audio policy
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/audio_policy_volumes.xml:$(TARGET_COPY_OUT_ODM)/etc/audio/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration_7_0.xml \
    $(foreach sku,parrot parrot_qssi, \
        $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_$(sku)/audio_policy_configuration.xml \
        $(LOCAL_PATH)/configs/audio/audio_policy_configuration_a2dp_offload_disabled.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_$(sku)/audio_policy_configuration_a2dp_offload_disabled.xml)

# Runtime resource overlays
PRODUCT_PACKAGES += \
    ApertureOverlay \
    CarrierConfigOverlay \
    FrameworkResOverlay \
    MvenusFaceEnroll \
    SettingsOverlay \
    SystemUIOverlay \
    TelephonyOverlay \
    WifiOverlay

# Proprietary vendor and ODM blobs
$(call inherit-product, vendor/meizu/mvenus/mvenus-vendor.mk)
