#
# Copyright (C) 2024 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)
$(call inherit-product, device/meizu/mvenus/device.mk)
$(call inherit-product, vendor/meizu/mvenus/mvenus-vendor.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

PRODUCT_PACKAGES += \
    MvenusImsFrameworkOverlay \
    MvenusImsOverlay \
    ims-ext-common \
    ims_ext_common.xml \
    privapp-permissions-mvenus-ims.xml \
    qti-telephony-hidl-wrapper \
    qti_telephony_hidl_wrapper.xml \
    qti-telephony-utils \
    qti_telephony_utils.xml

# Let users enable IMS calling even when the carrier profile hides the controls.
PRODUCT_SYSTEM_PROPERTIES += \
    persist.dbg.volte_avail_ovr=1 \
    persist.dbg.wfc_avail_ovr=1

PRODUCT_NAME := lineage_mvenus
PRODUCT_DEVICE := mvenus
PRODUCT_MANUFACTURER := Meizu
PRODUCT_BRAND := meizu
PRODUCT_MODEL := MEIZU Lucky 08
