#!/bin/bash
#
# SPDX-FileCopyrightText: 2016 The CyanogenMod Project
# SPDX-FileCopyrightText: 2017-2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

set -e

DEVICE=mvenus
VENDOR=meizu

# Load extract_utils and do some sanity checks
MY_DIR="${BASH_SOURCE%/*}"
if [[ ! -d "${MY_DIR}" ]]; then MY_DIR="${PWD}"; fi

ANDROID_ROOT="${MY_DIR}/../../.."

HELPER="${ANDROID_ROOT}/tools/extract-utils/extract_utils.sh"
if [ ! -f "${HELPER}" ]; then
    echo "Unable to find helper script at ${HELPER}"
    exit 1
fi
source "${HELPER}"

# Default to sanitizing the vendor folder before extraction
CLEAN_VENDOR=true

KANG=
SECTION=

while [ "${#}" -gt 0 ]; do
    case "${1}" in
        -n | --no-cleanup )
                CLEAN_VENDOR=false
                ;;
        -k | --kang )
                KANG="--kang"
                ;;
        -s | --section )
                SECTION="${2}"; shift
                CLEAN_VENDOR=false
                ;;
        * )
                SRC="${1}"
                ;;
    esac
    shift
done

if [ -z "${SRC}" ]; then
    SRC="adb"
fi

function blob_fixup() {
    case "${1}" in
        vendor/bin/hw/android.hardware.security.keymint-service-qti|vendor/lib/libqtikeymint.so|vendor/lib64/libqtikeymint.so)
            grep -q "android.hardware.security.rkp-V3-ndk.so" "${2}" || "${PATCHELF_0_17_2}" --add-needed "android.hardware.security.rkp-V3-ndk.so" "${2}"
            ;;
        vendor/etc/qcril_database/qcrilNr.db)
            sqlite3 "${2}" "UPDATE qcril_properties_table SET def_val='0', value='0' WHERE property='persist.vendor.radio.poweron_opt';"
            ;;
        vendor/bin/vendor_modprobe.sh)
            sed -i 's/^exit 1$/setprop vendor.all.modules.ready 1\nexit 0/' "${2}"
            ;;
        vendor/etc/vintf/manifest/c2_manifest_vendor.xml)
            sed -ni '/dolby/!p' "${2}"
            ;;
        vendor/etc/init/hw/init.target.rc)
            sed -i '/^#goodix fingerprint$/,+4d' "${2}"
            sed -i 's|chmod 0666 /mnt/vendor/persist/fingerprint|chmod 0770 /mnt/vendor/persist/fingerprint|' "${2}"
            ;;
    esac
}

# Initialize the helper
setup_vendor "${DEVICE}" "${VENDOR}" "${ANDROID_ROOT}" false "${CLEAN_VENDOR}"

extract "${MY_DIR}/proprietary-files.txt" "${SRC}" "${KANG}" --section "${SECTION}"

if [ -f "${ANDROID_ROOT}/vendor/${VENDOR}/${DEVICE}/proprietary/vendor/etc/media_profiles_parrot_v1.xml" ]; then
    cp "${ANDROID_ROOT}/vendor/${VENDOR}/${DEVICE}/proprietary/vendor/etc/media_profiles_parrot_v1.xml" \
       "${ANDROID_ROOT}/vendor/${VENDOR}/${DEVICE}/proprietary/vendor/etc/media_profiles_V1_0.xml"
fi

if [ -z "${SECTION}" ]; then
    for entry in \
        "vendor/lib64/hw/gf_fingerprint.default.so:d77d4cadcaa85941244dd337d3585ee1038692ec" \
        "vendor/lib64/libgf_hal.so:b02d27ca80dbbd8051901b0f4846aad898e0341e"; do
        rel="${entry%%:*}"
        expected="${entry##*:}"
        path="${ANDROID_ROOT}/vendor/${VENDOR}/${DEVICE}/proprietary/${rel}"
        if [ ! -f "${path}" ]; then
            echo "ERROR: Missing ABI-coupled Goodix blob: ${rel}" >&2
            exit 1
        fi
        actual="$(sha1sum "${path}" | awk '{print $1}')"
        if [ "${actual}" != "${expected}" ]; then
            echo "ERROR: SHA-1 mismatch for ${rel}: expected ${expected}, got ${actual}" >&2
            exit 1
        fi
    done
fi

"${MY_DIR}/setup-makefiles.sh"
