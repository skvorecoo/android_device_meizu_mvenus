#!/bin/bash
set -euo pipefail

debugfs=$1
e2fsck=$2
stock_image=$3
policy_dir=$4
output=$5

mkdir -p "$(dirname "$output")"
work=$(mktemp -d "${output}.XXXXXX")
trap 'rm -r -- "$work"' EXIT

image="$work/odm.img"
cp -- "$stock_image" "$image"

# Stock ODM uses ext4 shared blocks. e2fsck returns 1 when it updates the image.
status=0
"$e2fsck" -fy -E unshare_blocks "$image" || status=$?
if (( status > 1 )); then
    exit "$status"
fi

# Drop Flyme's cached policy so init always compiles the split CIL with this rule.
"$debugfs" -w -f /dev/stdin "$image" <<EOF
rm /etc/selinux/precompiled_sepolicy
rm /etc/selinux/precompiled_sepolicy.plat_sepolicy_and_mapping.sha256
rm /etc/selinux/precompiled_sepolicy.product_sepolicy_and_mapping.sha256
rm /etc/selinux/precompiled_sepolicy.system_ext_sepolicy_and_mapping.sha256
EOF

install_policy_file() {
    local name=$1 type=$2
    local source="$policy_dir/$name" path="/etc/selinux/$name"
    local label="$work/$name.label"

    printf 'u:object_r:%s:s0\0' "$type" > "$label"
    "$debugfs" -w -f /dev/stdin "$image" <<EOF
write "$source" $path
set_inode_field $path uid 0
set_inode_field $path gid 0
set_inode_field $path mode 0100644
ea_set -f "$label" $path security.selinux
dump $path "$work/$name.installed"
ea_get -f "$work/$name.installed.label" $path security.selinux
EOF
    # debugfs may exit successfully after an individual command fails.
    cmp "$source" "$work/$name.installed"
    cmp "$label" "$work/$name.installed.label"
}

install_policy_file odm_sepolicy.cil sepolicy_file
install_policy_file odm_file_contexts file_contexts_file
install_policy_file odm_property_contexts property_contexts_file

if "$debugfs" -R 'ls -p /etc/selinux' "$image" | grep -q '/precompiled_sepolicy/'; then
    exit 1
fi
"$e2fsck" -fn "$image"
mv -f -- "$image" "$output"
