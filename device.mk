$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch.mk)

PRODUCT_SHIPPING_API_LEVEL := 34
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# Keep the installed Flyme boot chain, vendor and kernel modules during ODM bring-up.
PRODUCT_BUILD_BOOT_IMAGE := false
PRODUCT_BUILD_VENDOR_BOOT_IMAGE := false
PRODUCT_BUILD_RECOVERY_IMAGE := false
PRODUCT_BUILD_VENDOR_IMAGE := false
PRODUCT_BUILD_ODM_IMAGE := true
PRODUCT_BUILD_VENDOR_DLKM_IMAGE := false

PRODUCT_ODM_PROPERTIES += ro.vendor.qti.va_odm.support=1
$(call inherit-product, vendor/meizu/mvenus/odm-vendor.mk)

# Flyme's vendor uses the Android 13 VNDK.
PRODUCT_EXTRA_VNDK_VERSIONS += 32
PRODUCT_SOONG_NAMESPACES += device/meizu/mvenus
PRODUCT_PACKAGES += com.android.vndk.v32
