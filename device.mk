$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch.mk)

PRODUCT_SHIPPING_API_LEVEL := 34
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# First boot uses the boot, recovery, vendor and ODM partitions already installed.
PRODUCT_BUILD_BOOT_IMAGE := false
PRODUCT_BUILD_VENDOR_BOOT_IMAGE := false
PRODUCT_BUILD_RECOVERY_IMAGE := false
PRODUCT_BUILD_VENDOR_IMAGE := false
PRODUCT_BUILD_ODM_IMAGE := false
PRODUCT_BUILD_VENDOR_DLKM_IMAGE := false

# Flyme's vendor uses the Android 13 VNDK.
PRODUCT_EXTRA_VNDK_VERSIONS += 32
PRODUCT_PACKAGES += com.android.vndk.v32
