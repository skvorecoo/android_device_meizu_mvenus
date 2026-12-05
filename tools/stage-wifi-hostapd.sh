#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# != 3 ]]; then
    echo "Usage: bash $0 STAGED_VENDOR_DUMP BUILT_VENDOR_DIR PATCHELF" >&2
    exit 2
fi

dump=$1
built=$2
patchelf=$3
hostapd=$dump/bin/hw/hostapd
interface=android.hardware.wifi.hostapd-V2-ndk.so

# The AIDL HAL and supplicant stages supply the private runtime libraries.
for library in libbase-mvenus-wifi libcrypto-mvenus-wpa libssl-mvenus-wpa; do
    test -f "$dump/lib64/$library.so"
done

install -m 0755 "$built/bin/hw/hostapd" "$hostapd"
install -m 0644 "$built/etc/init/hostapd.android.rc" "$dump/etc/init/"
install -m 0644 "$built/etc/vintf/manifest/android.hardware.wifi.hostapd.xml" "$dump/etc/vintf/manifest/"
install -m 0644 "$built/lib64/$interface" "$dump/lib64/"

"$patchelf" --replace-needed libcrypto.so libcrypto-mvenus-wpa.so "$hostapd"
"$patchelf" --replace-needed libssl.so libssl-mvenus-wpa.so "$hostapd"
"$patchelf" --replace-needed libbase.so libbase-mvenus-wifi.so "$hostapd"

echo "Append this option to the Wi-Fi HAL and supplicant options for build-vendor-from-files.py:"
printf '  --metadata-from /lib64/%s /lib64/android.hardware.wifi@1.5.so\n' "$interface"
