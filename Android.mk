LOCAL_PATH := $(call my-dir)

ifeq ($(TARGET_DEVICE),mvenus)
$(BOARD_PREBUILT_VENDORIMAGE): $(LOCAL_PATH)/prebuilt/vendor.img \
    $(LOCAL_PATH)/tools/build-vendor-image.py \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration.xml \
    $(HOST_OUT_EXECUTABLES)/debugfs $(HOST_OUT_EXECUTABLES)/e2fsck \
    $(HOST_OUT_EXECUTABLES)/resize2fs $(HOST_OUT_EXECUTABLES)/avbtool \
    $(HOST_OUT_EXECUTABLES)/fec
	$(hide) python3 $(filter %/build-vendor-image.py,$^) \
	    $(HOST_OUT_EXECUTABLES) $(filter %/prebuilt/vendor.img,$^) \
	    $(filter %/bluetooth_audio_policy_configuration.xml,$^) $@

$(BOARD_PREBUILT_ODMIMAGE): $(LOCAL_PATH)/prebuilt/odm.img \
    $(LOCAL_PATH)/sepolicy/odm_sepolicy.cil \
    $(LOCAL_PATH)/sepolicy/odm_file_contexts \
    $(LOCAL_PATH)/sepolicy/odm_property_contexts \
    $(LOCAL_PATH)/tools/build-odm-image.sh \
    $(HOST_OUT_EXECUTABLES)/debugfs $(HOST_OUT_EXECUTABLES)/e2fsck
	$(hide) bash $(filter %/build-odm-image.sh,$^) \
	    $(HOST_OUT_EXECUTABLES)/debugfs $(HOST_OUT_EXECUTABLES)/e2fsck \
	    $(filter %/prebuilt/odm.img,$^) $(dir $(filter %/odm_sepolicy.cil,$^)) $@
endif
