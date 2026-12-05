#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

device_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
vendor_dir="$device_dir/../../../vendor/meizu/mvenus"
source_path=${1:-adb}

if [[ $# -gt 1 || $source_path == --help || $source_path == -h ]]; then
    echo "Usage: $0 [adb | extracted firmware directory | system_ext.img]"
    if [[ $# -gt 1 ]]; then exit 2; fi
    exit 0
fi

stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT

if [[ $source_path == adb ]]; then
    adb get-state >/dev/null
elif [[ -d $source_path ]]; then
    source_path=$(realpath -- "$source_path")
elif [[ -f $source_path ]]; then
    image=$(realpath -- "$source_path")
    if [[ $(od -An -tx1 -N4 "$image" | tr -d ' \n') == 3aff26ed ]]; then
        simg2img "$image" "$stage/system_ext.raw"
        image="$stage/system_ext.raw"
    fi
else
    echo "Source not found: $source_path" >&2
    exit 1
fi

extract_blob() {
    local path=$1 output=$2
    if [[ $source_path == adb ]]; then
        adb pull "/$path" "$output" >/dev/null 2>&1
    elif [[ -n ${image:-} ]]; then
        debugfs -R "dump /${path#system_ext/} \"$output\"" "$image" >/dev/null 2>&1
    else
        cp -- "$source_path/$path" "$output" 2>/dev/null
    fi
}

while IFS='|' read -r stock_path filename alternate_path; do
    [[ -z $stock_path || $stock_path == \#* ]] && continue
    output="$stage/$filename"
    if ! { extract_blob "$stock_path" "$output" && [[ -s $output ]]; }; then
        rm -f -- "$output"
        if [[ -z $alternate_path ]] ||
            ! { extract_blob "$alternate_path" "$output" && [[ -s $output ]]; }; then
            echo "Could not extract $stock_path from $source_path" >&2
            exit 1
        fi
    fi
done < "$device_dir/proprietary-files.txt"

# Install only after all inputs have been found successfully.
while IFS='|' read -r stock_path filename alternate_path; do
    [[ -z $stock_path || $stock_path == \#* ]] && continue
    install -Dm644 "$stage/$filename" "$vendor_dir/proprietary/$filename"
done < "$device_dir/proprietary-files.txt"

bash "$device_dir/setup-makefiles.sh"
echo "Telephony prebuilts extracted to vendor/meizu/mvenus"
