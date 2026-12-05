#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# != 3 ]]; then
    echo "Usage (from the LineageOS root): bash $0 OUT_DIR AOSP_SERVICE_CPP OUTPUT" >&2
    echo "Use AOSP frameworks/native cmds/service/service.cpp (android-13.0.0_r74)" >&2
    echo "or cmds/servicemanager/ (android-12.1.0_r27)." >&2
    exit 2
fi

intermediates=$1/soong/.intermediates
source_file=$2
output=$3
clang=prebuilts/clang/host/linux-x86/clang-r510928/bin
snapshot=prebuilts/vndk/v32/arm64
headers=$snapshot/include
libraries=$snapshot/arch-arm64-armv8-a/shared
variant=android_vendor_arm64_armv8-a
objects=()
trap 'if ((${#objects[@]})); then rm -f -- "${objects[@]}"; fi' EXIT
sources=("$source_file")
defines=(-DVENDORSERVICES -DXP_UNIX)
manager_libraries=()
if [[ -d "$source_file" ]]; then
    sources=("$source_file/"{main,Access,ServiceManager}.cpp)
    defines=(-DVENDORSERVICEMANAGER=1 -DANDROID_UTILS_REF_BASE_DISABLE_IMPLICIT_CONSTRUCTION)
    manager_libraries=("$libraries/vndk-sp/libbase.so" "$libraries/llndk-stub/"lib{log,selinux}.so)
fi

for source in "${sources[@]}"; do
object=$(mktemp "${output}.XXXXXX.o")
objects+=("$object")
"$clang/clang++" -target aarch64-linux-android32 -nostdlibinc -std=c++17 \
    -fPIE -O2 -fno-exceptions -fno-rtti \
    "${defines[@]}" -D__ANDROID_VNDK__ -D__ANDROID_VENDOR__ \
    -isystem "$headers/external/libcxx/include" \
    -isystem "$headers/generated-headers/bionic/libc/libc/android_vendor.32_arm64_armv8-a_shared/gen/include" \
    -isystem "$headers/bionic/libc/kernel/uapi/asm-arm64" \
    -isystem "$headers/bionic/libc/kernel/uapi" \
    -isystem "$headers/bionic/libc/kernel/android/uapi" \
    -I"$headers/frameworks/native/libs/binder/include" \
    -I"$headers/frameworks/native/libs/binder/ndk/include_cpp" \
    -I"$headers/generated-headers/frameworks/native/libs/binder/libbinder/android_vendor.32_arm64_armv8-a_shared/gen/aidl" \
    -I"$headers/system/core/libcutils/include" \
    -I"$headers/system/core/libcutils/include_outside_system" \
    -I"$headers/system/core/libutils/include" \
    -I"$headers/system/libbase/include" \
    -I"$headers/system/core/libsystem/include" \
    -I"$headers/system/logging/liblog/include_vndk" \
    -I"$headers/external/selinux/libselinux/include" \
    -c "$source" -o "$object"
done

"$clang/clang++" -target aarch64-linux-android32 -fuse-ld=lld -nostdlib -pie \
    -Wl,-dynamic-linker,/system/bin/linker64,-z,now,-z,relro,--no-undefined \
    -o "$output" \
    "$intermediates/bionic/libc/crtbegin_dynamic/$variant/crtbegin_dynamic.o" \
    "${objects[@]}" "$libraries/vndk-core/libbinder.so" \
    "$libraries/vndk-sp/libutils.so" "$libraries/vndk-sp/libcutils.so" \
    "${manager_libraries[@]}" \
    "$intermediates/external/libcxx/libc++/${variant}_shared/libc++.so" \
    "$intermediates/bionic/libc/libc/${variant}_shared/libc.so" \
    "$intermediates/bionic/libc/crtend_android/$variant/crtend_android.o"
"$clang/llvm-strip" --strip-all "$output"
