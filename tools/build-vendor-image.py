#!/usr/bin/env python3

import ast
import copy
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


host_bin, stock_image, bluetooth_policy, output = (Path(arg).resolve() for arg in sys.argv[1:])
output.parent.mkdir(parents=True, exist_ok=True)
os.environ["PATH"] = str(host_bin) + os.pathsep + os.environ["PATH"]

panel = "ili7838e_amoled_cmd_mode_dsi_panel_with_DSC"
calibration = f"/etc/display/qdcm_calib_data_{panel}.json"
goodix_library = "/lib64/hw/gf_fingerprint.default.so"

with tempfile.TemporaryDirectory(dir=output.parent) as temp:
    work = Path(temp)

    def run(tool, *args, **kwargs):
        return subprocess.run([host_bin / tool, *args], cwd=work, text=True, **kwargs)

    def install_file(target, contents, *, label_source=None):
        run("debugfs", "-R", f"ea_get -f original.label {label_source or target} security.selinux",
            image, check=True)
        (work / "patched").write_bytes(contents)
        remove = f"rm {target}\n" if label_source is None else ""
        run("debugfs", "-w", "-f", "/dev/stdin", image, check=True, input=f"""\
{remove}write patched {target}
set_inode_field {target} uid 0
set_inode_field {target} gid 0
set_inode_field {target} mode 0100644
ea_set -f original.label {target} security.selinux
dump {target} installed
ea_get -f installed.label {target} security.selinux
""")
        # debugfs can return success even when an individual command failed.
        if ((work / "installed").read_bytes() != contents or
                (work / "installed.label").read_bytes() != (work / "original.label").read_bytes()):
            raise ValueError(f"{target} or its SELinux label was not installed correctly")

    metadata = run("avbtool", "info_image", "--image", stock_image,
                   check=True, capture_output=True).stdout
    properties = []
    for line in metadata.splitlines():
        if line.strip().startswith("Prop: "):
            name, value = line.strip().removeprefix("Prop: ").split(" -> ", 1)
            properties.extend(["--prop", f"{name}:{ast.literal_eval(value)}"])

    image = work / "vendor.img"
    shutil.copyfile(stock_image, image)
    run("avbtool", "erase_footer", "--image", image, check=True)
    # Free space is needed to duplicate Flyme's shared ext4 blocks before writing.
    expanded_size_kib = image.stat().st_size // 1024 + 128 * 1024
    run("resize2fs", image, f"{expanded_size_kib}K", check=True)
    check = run("e2fsck", "-fy", "-E", "unshare_blocks", image)
    if check.returncode not in (0, 1):
        check.check_returncode()

    run("debugfs", "-R", f"dump {calibration} original.json", image, check=True)
    data = json.loads((work / "original.json").read_bytes())
    modes = data[panel]
    # QDCM 0 is Native; QDCM 1 maps to Android's COLORIMETRIC intent (0).
    # Keep Flyme's OEM intents for the profiles selected through Settings.
    for source, alias, expected_intent, standard_intent in (
        ("Native", "Android-Native", 265, 0),
        ("D65-sRGB", "Android-sRGB", 266, 1),
        ("D65-P3", "Android-P3", 266, 1),
    ):
        entry = copy.deepcopy(modes[source])
        applicability = entry["Applicability"]
        if applicability["RenderIntent"] != expected_intent or alias in modes:
            raise ValueError(f"Unexpected calibration entry: {source}")
        applicability.update(RenderIntent=standard_intent, RenderIntentName="Standard")
        modes[alias] = entry

    patched = json.dumps(data, ensure_ascii=False, separators=(",", ":")) + "\n"
    install_file(calibration, patched.encode("utf-8"))

    run("debugfs", "-R", f"dump {goodix_library} goodix.so", image, check=True)
    blob = bytearray((work / "goodix.so").read_bytes())
    if hashlib.sha256(blob).hexdigest() != (
            "466dbfd394847e2021bb614c6a037e7f3af436226477f7fad326d1c18f11a7db"):
        raise ValueError("Unsupported Flyme Goodix library; recheck get_force_path before patching")

    # get_force_path uses strncpy(dst, src, strlen(src)) both for "/dev/input"
    # and for the event filename. Pass strlen(src) + 1 in x2 so both copies
    # terminate, and remove the old spill/reload of the length. File offsets
    # are 0x1000 below the instruction addresses in this exact Flyme ELF.
    for spill, reload in ((0x15CAC, 0x15CB8), (0x15D78, 0x15D84)):
        blob[spill:spill + 4] = bytes.fromhex("02 04 00 91")  # add x2, x0, #1
        blob[reload:reload + 4] = bytes.fromhex("1f 20 03 d5")  # nop

    # Flyme drives local HBM outside its AIDL Session pointer callbacks.
    # The kernel's Lhbm sysfs handler parses decimal, but this library's
    # unused set-HBM helper writes eight-byte hexadecimal strings.
    blob[0xE9F1:0xE9F9] = b"1\n\0\0\0\0\0\0"
    blob[0xDACC:0xDAD4] = b"0\n\0\0\0\0\0\0"
    # Replace diagnostic logging with calls to the library's existing helper:
    # down after the enrollment/authentication check -> enable, then poll
    # for real panel readiness; up after forwarding the event -> disable
    # if lit; cancel -> clear the active flag and disable if lit.
    for offset, instructions in (
        (0x161C4, "20008052 37feff97 09000014"),
        (0x162E0, "7c710094 1f280071 eb000054 00008052 edfdff97 04000014"),
        (0x16BD8, "080100d0 1f3503b9 3c6f0094 1f280071 8b000054 00008052 adfbff97 01000014"),
    ):
        code = bytes.fromhex(instructions)
        blob[offset:offset + len(code)] = code
    install_file(goodix_library, blob)

    qcril_library = "/lib64/libqcrilNr.so"
    run("debugfs", "-R", f"dump {qcril_library} qcril.so", image, check=True)
    blob = bytearray((work / "qcril.so").read_bytes())
    if hashlib.sha256(blob).hexdigest() != (
            "1e73b955df5ab69e565b9b75fcdd9b3558c5d171baab97abf6d01ea5f01d12d7"):
        raise ValueError("Unsupported Flyme QCRIL library; recheck the NAS power optimization patch")

    # Flyme's NAS power optimization can leave incoming SMS queued when
    # Android does not send the proprietary ATEL UI status notification.
    return_zero = bytes.fromhex("00 00 80 52 c0 03 5f d6")  # mov w0, #0; ret
    offset = 0xAB18B4  # qcril_qmi_nas_is_feature_power_opt_enable
    blob[offset:offset + len(return_zero)] = return_zero
    install_file(qcril_library, blob)

    # Route media via the standard Bluetooth HAL, as on garnet. Leave SCO
    # and the other primary audio routes in the Flyme policy.
    include_ns = "http://www.w3.org/2001/XInclude"
    ET.register_namespace("xi", include_ns)
    a2dp_ports = {"BT A2DP Out", "BT A2DP Headphones", "BT A2DP Speaker"}
    for sku in ("parrot", "parrot_qssi"):
        target = f"/etc/audio/sku_{sku}/audio_policy_configuration.xml"
        filename = f"audio-policy-{sku}.xml"
        run("debugfs", "-R", f"dump {target} {filename}", image, check=True)
        parser = ET.XMLParser(target=ET.TreeBuilder(insert_comments=True))
        policy = ET.parse(work / filename, parser=parser)
        modules = policy.find("modules")
        for path, attribute in (
            ("module[@name='primary']/devicePorts", "tagName"),
            ("module[@name='primary']/routes", "sink"),
        ):
            parent = modules.find(path)
            for entry in list(parent):
                if entry.get(attribute) in a2dp_ports:
                    parent.remove(entry)

        qti = modules.find("module[@name='bluetooth_qti']")
        index = list(modules).index(qti)
        modules.remove(qti)
        modules.insert(index, ET.Element(f"{{{include_ns}}}include", {
            "href": "/vendor/etc/bluetooth_audio_policy_configuration.xml",
        }))
        ET.indent(policy)
        install_file(target, ET.tostring(policy.getroot(), encoding="utf-8", xml_declaration=True))

    # The standard policy is not present in the stock image under this name.
    # Use the stock A2DP policy inode as the source of the vendor config label.
    install_file("/etc/bluetooth_audio_policy_configuration.xml", bluetooth_policy.read_bytes(),
                 label_source="/etc/a2dp_audio_policy_configuration.xml")

    run("resize2fs", "-M", image, check=True)
    run("e2fsck", "-fn", image, check=True)
    run("avbtool", "add_hashtree_footer", "--image", image, "--partition_name", "vendor",
        "--hash_algorithm", "sha256", *properties, check=True)
    run("avbtool", "verify_image", "--image", image, check=True)
    image.replace(output)
