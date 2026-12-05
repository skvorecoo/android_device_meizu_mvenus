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
supplicant=$dump/bin/hw/wpa_supplicant
install -m 0755 "$built/bin/hw/wpa_supplicant" "$supplicant"
install -m 0644 "$built/etc/init/android.hardware.wifi.supplicant-service.rc" "$dump/etc/init/"
install -m 0644 "$built/etc/vintf/manifest/android.hardware.wifi.supplicant.xml" "$dump/etc/vintf/manifest/"

# The dedicated AIDL init file now owns this service.
qcom_init=$dump/etc/init/hw/init.qcom.rc
temp_init=$(mktemp "$qcom_init.XXXXXX")
trap 'rm -f -- "$temp_init"' EXIT
awk '
    /^service wpa_supplicant[[:space:]]/ { skip = 1; next }
    /^[^[:space:]#]/ { skip = 0 }
    !skip { print }
' "$qcom_init" > "$temp_init"
cat "$temp_init" > "$qcom_init"

interfaces=(
    android.hardware.wifi.supplicant-V3-ndk
    android.system.keystore2-V1-ndk
    android.hardware.security.keymint-V1-ndk
    android.hardware.security.secureclock-V1-ndk
)
crypto_libraries=(crypto ssl keystore-engine-wifi-hidl)
for library in "${interfaces[@]}"; do
    install -m 0644 "$built/lib64/$library.so" "$dump/lib64/"
done

# Use one matching BoringSSL build throughout supplicant and its keystore engine.
for library in "${crypto_libraries[@]}"; do
    private="lib$library-mvenus-wpa.so"
    install -m 0644 "$built/lib64/lib$library.so" "$dump/lib64/$private"
    "$patchelf" --set-soname "$private" "$dump/lib64/$private"
    "$patchelf" --replace-needed "lib$library.so" "$private" "$supplicant"
done

for library in ssl keystore-engine-wifi-hidl; do
    "$patchelf" --replace-needed libcrypto.so libcrypto-mvenus-wpa.so \
        "$dump/lib64/lib$library-mvenus-wpa.so"
done
"$patchelf" --replace-needed libbase.so libbase-mvenus-wifi.so \
    "$dump/lib64/libkeystore-engine-wifi-hidl-mvenus-wpa.so"

echo "Append these options to the Wi-Fi HAL options for build-vendor-from-files.py:"
for library in "${interfaces[@]}"; do
    printf '  --metadata-from /lib64/%s.so /lib64/android.hardware.wifi@1.5.so\n' "$library"
done
for library in "${crypto_libraries[@]}"; do
    printf '  --metadata-from /lib64/lib%s-mvenus-wpa.so /lib64/android.hardware.wifi@1.5.so\n' "$library"
done
