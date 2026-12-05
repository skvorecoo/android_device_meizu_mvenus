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
service=android.hardware.wifi-service
hidl_service=android.hardware.wifi@1.0-service
private_base=libbase-mvenus-wifi.so

install -m 0755 "$built/bin/hw/$service" "$dump/bin/hw/$service"
install -m 0644 "$built/lib64/libbase.so" "$dump/lib64/$private_base"
install -m 0644 \
    "$built/lib64/libwifi-hal.so" \
    "$built/lib64/android.hardware.wifi-V2-ndk.so" \
    "$built/lib64/android.hardware.wifi.common-V1-ndk.so" \
    "$dump/lib64/"

# Keep Flyme's VNDK 32 libbase for other services.
"$patchelf" --set-soname "$private_base" "$dump/lib64/$private_base"
"$patchelf" --replace-needed libbase.so "$private_base" "$dump/bin/hw/$service"

install -m 0644 "$built/etc/init/$service.rc" "$dump/etc/init/$hidl_service.rc"
install -m 0644 "$built/etc/vintf/manifest/$service.xml" "$dump/etc/vintf/manifest/$hidl_service.xml"
rm -f -- "$dump/bin/hw/$hidl_service"

cat <<EOF
Pass these additional options to build-vendor-from-files.py:
  --exclude /bin/hw/$hidl_service
  --metadata-from /bin/hw/$service /bin/hw/$hidl_service
  --metadata-from /lib64/android.hardware.wifi-V2-ndk.so /lib64/android.hardware.wifi@1.5.so
  --metadata-from /lib64/android.hardware.wifi.common-V1-ndk.so /lib64/android.hardware.wifi@1.5.so
  --metadata-from /lib64/$private_base /lib64/android.hardware.wifi@1.5.so
EOF
