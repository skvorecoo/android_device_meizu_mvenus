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

HELPER="${EXTRACT_UTILS_SH:-${ANDROID_ROOT}/tools/extract-utils/extract_utils.sh}"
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
if [[ "${SRC}" != adb && ! -d "${SRC}" && ! ( -f "${SRC}" && "${SRC}" == *.zip ) ]]; then
    echo "ERROR: Expected a dump directory or OTA zip: ${SRC}" >&2
    exit 1
fi

function blob_fixup() {
    case "${1}" in
        # Flyme allocates TinyXML2 objects using the Android 14 class layout.
        vendor/bin/poweropt-service|vendor/bin/hw/vendor.qti.camera.provider@2.7-service_64|\
        vendor/lib*/camx.device@*.so|vendor/lib*/camx.provider@*.so|\
        vendor/lib*/libapengine.so|vendor/lib*/libdpps.so|vendor/lib*/libgamepoweroptfeature.so|\
        vendor/lib*/liblearningmodule.so|vendor/lib*/libpowercallback.so|vendor/lib*/libpowercore.so|\
        vendor/lib*/libpsmoptfeature.so|vendor/lib*/libsnapdragoncolor-manager.so|\
        vendor/lib*/libstandbyfeature.so|\
        vendor/lib*/libvendorscenariopoweroptfeature.so|vendor/lib*/libvideooptfeature.so)
            if grep -aqF 'libtinyxml2.so' "${2}"; then
                "${PATCHELF_0_17_2}" --replace-needed libtinyxml2.so libtinyxml2-v34.so "${2}"
            fi
            ;;
        vendor/bin/qguard)
            grep -aqF 'libbase_shim.so' "${2}" || "${PATCHELF_0_17_2}" --add-needed libbase_shim.so "${2}"
            ;;
        vendor/lib64/vendor.libdpmframework.so)
            grep -aqF 'libhidlbase_shim.so' "${2}" || "${PATCHELF_0_17_2}" --add-needed libhidlbase_shim.so "${2}"
            ;;
        vendor/bin/hw/android.hardware.security.keymint-service-qti|vendor/lib/libqtikeymint.so|vendor/lib64/libqtikeymint.so)
            grep -q "android.hardware.security.rkp-V3-ndk.so" "${2}" || "${PATCHELF_0_17_2}" --add-needed "android.hardware.security.rkp-V3-ndk.so" "${2}"
            ;;
        vendor/etc/qcril_database/qcrilNr.db)
            sqlite3 "${2}" "UPDATE qcril_properties_table SET def_val='0', value='0' WHERE property='persist.vendor.radio.poweron_opt';"
            ;;
        vendor/bin/init.kernel.post_boot.sh)
            # Always configure the standard GKI zram device, even after a Flyme upgrade.
            sed -i '/^[[:space:]]*#setup_smart_zram$/,/^[[:space:]]*fi$/d' "${2}"
            ;;
        vendor/bin/vendor_modprobe.sh)
            sed -i 's/^exit 1$/setprop vendor.all.modules.ready 1\nexit 0/' "${2}"
            ;;
        vendor/etc/vintf/manifest/c2_manifest_vendor.xml)
            sed -ni '/dolby/!p' "${2}"
            ;;
        vendor/etc/display/qdcm_calib_data_ili7838e_amoled_cmd_mode_dsi_panel_with_DSC.json)
            # Add standard RenderIntent 1 (COLORIMETRIC) sRGB/P3 modes so SDM/HWC
            # does not spam errors when SurfaceFlinger selects default sRGB intent 0.
            python3 - "${2}" <<'EOF'
import copy, json, sys
path = sys.argv[1]
with open(path, 'r', encoding='utf-8') as f:
    data = json.loads(f.read(), strict=False)
panel = data['ili7838e_amoled_cmd_mode_dsi_panel_with_DSC']
changed = False
for std_name, src_name in (('sRGB', 'D65-sRGB'), ('P3', 'D65-P3')):
    if std_name not in panel and src_name in panel:
        entry = copy.deepcopy(panel[src_name])
        entry['Applicability']['RenderIntent'] = 1
        entry['Applicability']['RenderIntentName'] = 'Standard'
        panel[std_name] = entry
        changed = True
if changed:
    with open(path, 'w', encoding='utf-8') as f:
        json.dump(data, f, separators=(',', ':'))
        f.write('\n')
EOF
            ;;
    esac || {
        echo "ERROR: Fixup failed for ${1}" >&2
        exit 1
    }
}

# LineageOS 21 extract-utils reports missing files and pin mismatches in
# red but returns success. An old destination can still exist with -n/-s.
EXTRACT_FAILED=false
function colored_echo() {
    if [ "$1" = red ]; then
        EXTRACT_FAILED=true
        printf '%s\n' "$2" >&2
        return
    fi
    shift
    printf '%s\n' "$*"
}

# Initialize the helper
setup_vendor "${DEVICE}" "${VENDOR}" "${ANDROID_ROOT}" false "${CLEAN_VENDOR}"

extract "${MY_DIR}/proprietary-files.txt" "${SRC}" "${KANG}" --section "${SECTION}"

if (( ${#PRODUCT_COPY_FILES_DEST[@]} + ${#PRODUCT_PACKAGES_DEST[@]} == 0 )); then
    echo "ERROR: No files selected for extraction: ${SECTION}" >&2
    exit 1
fi
if [ "${EXTRACT_FAILED}" = true ]; then
    echo "ERROR: Incomplete extraction; skipping makefile generation." >&2
    exit 1
fi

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
