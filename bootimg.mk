#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Custom boot.img packaging for Meizu Lucky 08 (mvenus).
#
# Meizu's ABL concatenates vendor_boot (~9.7 MiB) + boot + recovery (~63.6 MiB
# for OrangeFox) ramdisks into a fixed buffer. Soong installs unused bionic
# shared libraries (libc.so, libdl.so, ld-android.so) into generic ramdisk
# even though all ramdisk binaries (init, e2fsck) are statically linked and
# linker64 is absent. Stripping system/lib64 reduces the LZ4 ramdisk from
# ~2.83 MiB to ~2.32 MiB so both LineageOS and OrangeFox boot reliably.
#

SLIM_RAMDISK_STAGE := $(PRODUCT_OUT)/obj/PACKAGING/boot_ramdisk_slim
SLIM_RAMDISK_IMG := $(PRODUCT_OUT)/ramdisk-slim.img

$(SLIM_RAMDISK_IMG): $(INSTALLED_RAMDISK_TARGET) $(MKBOOTFS) $(RAMDISK_NODE_LIST) $(LZ4)
	$(call pretty,"Target slim ramdisk: $@")
	$(hide) rm -rf $(SLIM_RAMDISK_STAGE) && mkdir -p $(SLIM_RAMDISK_STAGE)
	$(hide) cp -a $(TARGET_RAMDISK_OUT)/. $(SLIM_RAMDISK_STAGE)/
	$(hide) rm -rf $(SLIM_RAMDISK_STAGE)/system/lib64
	$(hide) $(MKBOOTFS) -n $(RAMDISK_NODE_LIST) -d $(TARGET_OUT) $(SLIM_RAMDISK_STAGE) | $(LZ4) -l -12 --favor-decSpeed > $@

$(INSTALLED_BOOTIMAGE_TARGET): $(MKBOOTIMG) $(AVBTOOL) $(INSTALLED_KERNEL_TARGET) $(SLIM_RAMDISK_IMG) $(BOARD_AVB_BOOT_KEY_PATH)
	$(call pretty,"Target boot image (slim ramdisk): $@")
	$(hide) $(MKBOOTIMG) \
		--kernel $(INSTALLED_KERNEL_TARGET) \
		--ramdisk $(SLIM_RAMDISK_IMG) \
		$(INTERNAL_MKBOOTIMG_VERSION_ARGS) \
		$(BOARD_MKBOOTIMG_ARGS) \
		--output $@
	$(call assert-max-image-size,$@,$(call get-hash-image-max-size,$(BOARD_BOOTIMAGE_PARTITION_SIZE)))
	$(hide) $(AVBTOOL) add_hash_footer \
		--image $@ \
		$(call get-partition-size-argument,$(BOARD_BOOTIMAGE_PARTITION_SIZE)) \
		--salt `sha256sum "$(INSTALLED_KERNEL_TARGET)" | cut -d " " -f 1` \
		--partition_name boot \
		$(INTERNAL_AVB_BOOT_SIGNING_ARGS) \
		$(BOARD_AVB_BOOT_ADD_HASH_FOOTER_ARGS)

$(call declare-container-license-metadata,$(INSTALLED_BOOTIMAGE_TARGET),SPDX-license-identifier-GPL-2.0-only SPDX-license-identifier-Apache-2.0,restricted notice,$(BUILD_SYSTEM)/LINUX_KERNEL_COPYING build/soong/licenses/LICENSE,"Boot Image",boot)
$(call declare-container-license-deps,$(INSTALLED_BOOTIMAGE_TARGET),$(INSTALLED_KERNEL_TARGET) $(SLIM_RAMDISK_IMG),$(PRODUCT_OUT)/:/)

UNMOUNTED_NOTICE_VENDOR_DEPS += $(INSTALLED_BOOTIMAGE_TARGET)
