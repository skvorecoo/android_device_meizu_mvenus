#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import copy
import json
import sqlite3
from pathlib import Path

from extract_utils.fixups_blob import blob_fixup
from extract_utils.main import ExtractUtils, ExtractUtilsModule
from extract_utils.module import PinnedFileProcessResult, ProprietaryFileType


class MvenusModule(ExtractUtilsModule):
    def process_pinned_file(self, file, file_path, restored):
        result = super().process_pinned_file(file, file_path, restored)
        # Allow a stale backup to fall back to the source, but reject a bad source.
        if not restored and result != PinnedFileProcessResult.MATCH:
            raise SystemExit(f'Unexpected pinned blob: {file.dst}')
        return result


class MvenusExtractUtils(ExtractUtils):
    def process_modules(self, source):
        if not module.get_files(ProprietaryFileType.BLOBS):
            raise SystemExit('No matching files selected')
        if not super().process_modules(source):
            raise SystemExit('Incomplete extraction, skipping makefile generation')
        return True


def fix_qcril(ctx, file, path, **kwargs):
    # Disable the Flyme NAS optimization that delays incoming SMS.
    with sqlite3.connect(path) as db:
        db.execute(
            "UPDATE qcril_properties_table SET def_val='0', value='0' "
            "WHERE property='persist.vendor.radio.poweron_opt'"
        )


def fix_panel(ctx, file, path, **kwargs):
    # Supply the standard colorimetric modes requested by SurfaceFlinger.
    path = Path(path)
    data = json.loads(path.read_text(), strict=False)
    panel = data['ili7838e_amoled_cmd_mode_dsi_panel_with_DSC']
    for name in ('sRGB', 'P3'):
        if name not in panel:
            mode = copy.deepcopy(panel[f'D65-{name}'])
            mode['Applicability'].update(RenderIntent=1, RenderIntentName='Standard')
            panel[name] = mode
    path.write_text(json.dumps(data, separators=(',', ':')) + '\n')


blob_fixups = {
    # Match the final newline in the previously extracted vendor XML files.
    (
        'vendor/etc/permissions/android.software.verified_boot.xml',
        'vendor/etc/permissions/noRil/apq_excluded_telephony_features.xml',
        'vendor/etc/sixth_wrapper_cfg_default.xml',
    ): blob_fixup().regex_replace(r'(?<!\n)\Z', '\n'),
    # Flyme camera and display libraries use the Android 14 TinyXML2 ABI.
    (
        'vendor/bin/hw/vendor.qti.camera.provider@2.7-service_64',
        'vendor/lib64/camx.device@3.4-ext-impl.so',
        'vendor/lib64/camx.device@3.5-ext-impl.so',
        'vendor/lib64/camx.device@3.6-ext-impl.so',
        'vendor/lib64/camx.provider@2.4-external.so',
        'vendor/lib64/camx.provider@2.4-impl.so',
        'vendor/lib64/camx.provider@2.4-legacy.so',
        'vendor/lib64/camx.provider@2.5-external.so',
        'vendor/lib64/camx.provider@2.5-legacy.so',
        'vendor/lib64/camx.provider@2.6-legacy.so',
        'vendor/lib64/camx.provider@2.7-legacy.so',
        'vendor/lib64/libdpps.so',
        'vendor/lib64/libsnapdragoncolor-manager.so',
    ): blob_fixup().patchelf_version('0_17_2')
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),
    'vendor/bin/qguard': blob_fixup().patchelf_version('0_17_2')
        .add_needed('libbase_shim.so'),
    'vendor/lib64/vendor.libdpmframework.so': blob_fixup().patchelf_version('0_17_2')
        .add_needed('libhidlbase_shim.so'),
    (
        'vendor/bin/hw/android.hardware.security.keymint-service-qti',
        'vendor/lib64/libqtikeymint.so',
    ): blob_fixup().patchelf_version('0_17_2')
        .add_needed('android.hardware.security.rkp-V3-ndk.so'),
    'vendor/etc/public.libraries.txt': blob_fixup()
        .regex_replace(r'(?m)^libqti-perfd-client\.so\n?', ''),
    'vendor/etc/qcril_database/qcrilNr.db': blob_fixup().call(fix_qcril),
    'vendor/bin/init.kernel.post_boot.sh': blob_fixup()
        .regex_replace(r'(?ms)^[ \t]*#setup_smart_zram\n.*?^[ \t]*fi\n', ''),
    'vendor/bin/vendor_modprobe.sh': blob_fixup()
        .regex_replace(r'(?m)^exit 1$', 'setprop vendor.all.modules.ready 1\nexit 0'),
    'vendor/etc/vintf/manifest/c2_manifest_vendor.xml': blob_fixup()
        .regex_replace(r'(?m)^.*dolby.*\n?', ''),
    'vendor/etc/display/qdcm_calib_data_ili7838e_amoled_cmd_mode_dsi_panel_with_DSC.json':
        blob_fixup().call(fix_panel),
}

module = MvenusModule('mvenus', 'meizu', blob_fixups=blob_fixups)

if __name__ == '__main__':
    MvenusExtractUtils.device(module).run()
