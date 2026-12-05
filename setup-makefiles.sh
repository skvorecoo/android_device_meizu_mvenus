#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

device_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
vendor_dir="$device_dir/../../../vendor/meizu/mvenus"

install -Dm644 "$device_dir/tools/vendor/Android.bp.in" "$vendor_dir/Android.bp"
install -Dm644 "$device_dir/tools/vendor/mvenus-vendor.mk" "$vendor_dir/mvenus-vendor.mk"
