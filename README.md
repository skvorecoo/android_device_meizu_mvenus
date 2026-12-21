Copyright (C) 2024-2025 The LineageOS Project

Device configuration for Meizu Lucky 08
=======================================

The Meizu Lucky 08 (codenamed _"mvenus"_) is a mid-range smartphone from Meizu.

It was released in September 2024.

## Device specifications

Basic   | Spec Sheet
-------:|:-------------------------
Platform | Snapdragon® 7s Gen 2 (SM7435)
RAM & Storage | 8GB/256GB, 12GB/256GB, 12GB/512GB (LPDDR4X RAM, UFS 2.2 storage)
Shipped Android Version | 14
Battery | Non-removable, 6000 mAh
Display | 6.78″, 144Hz, 2780x1264 (450 ppi)
Rear camera | 108MP wide angle, 2MP macro
Front camera | 8MP in-display

## Reproducing the development build

Use **Flyme 11.0.6.4G** (build `1757673215`) for userspace blobs and the
`device/meizu/mvenus-kernel` prebuilts. Check the build number, since
the other slot of a stock device may still contain the previous release.

From the Android source root, in a fresh checkout with LineageOS 21
`tools/extract-utils` and `prebuilts/extract-tools` available:

```sh
device/meizu/mvenus/extract-files.sh /path/to/flyme-11.0.6.4G-dump
```

The dump root must contain `odm`, `product`, `system_ext` and `vendor`.
Install `sqlite3` for the radio database fixup. Missing files, reported
pin mismatches, failed device fixups and empty selections stop extraction
before makefile generation. A failed run can leave partial output. Use a
fresh vendor directory to verify the dump: extract-utils can reuse pinned
Goodix files. `mvenus-vendor.mk` already includes the ODM files.

For a partial refresh, `--section` matches section headings by substring
(case-insensitive). For example, `--section Fingerprint` selects the Goodix
fingerprint files, `--section 'Proprietary vendor files'` selects all vendor
sections, and `--section IMS` includes both vendor and product/system_ext IMS.

To build the OTA without reusing the normal `out` directory, choose an unused
absolute path before sourcing the build environment. LineageOS 21 only
prefixes the default `out` for `make -C ... headers_install`; a custom
relative path puts generated headers under the kernel source directory.

```sh
export OUT_DIR="$PWD/out-mvenus-clean"
source build/envsetup.sh
lunch lineage_mvenus-ap2a-userdebug
m -j10 bacon
```

`rootdir/etc` supplies `init.qcom.rc`, `init.qti.kernel.rc`, `init.target.rc`
and `init.vendor.sensors.rc` directly. When updating from Flyme, compare
the first three with `vendor/etc/init/hw/` and the last with `vendor/etc/init/`.
Keep the device fingerprint service and persist permissions, and omit the
CVP, SLPI boot and CAN commands for targets missing on mvenus.

The build generates `vendor_boot` from the ordered DTBs in `images/dtbs`,
early modules in `modules/ramdisk`, and the first-stage fstab and GSI public
keys in `rootdir`. The OTA partition list includes `vendor_boot` alongside
`boot`, `dtbo` and `vendor_dlkm`. Recovery remains separate. The OTA uses
an AVB test key with verification and hashtree disabled (`--flags 3`).
When testing individual images, keep `vendor` and `odm` from the same
build: the precompiled SELinux policy is installed in `odm`.

## Troubleshooting an eight-second sensor delay

If `sensors-hal` repeatedly times out in `wait_for_mandatory_sensors` on
`flip_wakeup` and `oem1_raise`, check `/mnt/vendor/persist/sensors/sensors_list.txt`.
Some devices have both stale entries alongside `flip` and `raise`. The cache
survives a data wipe. This is not a routine installation step.

On an affected userdebug device, use `adb root` and `adb pull` to back up
that file to the host. Verify the backup and the entries above, then remove
only `sensors_list.txt` and reboot. Leave the registry and calibration files
intact. SSC rebuilds the cache on the first boot (about seven seconds).
Reboot again and check `suid discovery time` in logcat (about one second)
and compare `dumpsys sensorservice` with the original sensor list.
