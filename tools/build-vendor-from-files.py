#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild the Flyme vendor filesystem from extracted files for bring-up."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def debugfs(image, commands):
    result = subprocess.run(
        ["debugfs", "-f", "/dev/stdin", str(image)],
        input="".join(command + "\n" for command in commands),
        text=True,
        capture_output=True,
        check=True,
    )
    errors = result.stderr.splitlines()[1:]  # debugfs prints its version on stderr.
    if errors:
        raise RuntimeError("\n".join(errors))
    for section in result.stdout.split("debugfs: ")[1:]:
        command, _, output = section.partition("\n")
        yield command, output


def filesystem_config(dump, reference, fs_config, file_contexts, inventory, *,
                      exclude=(), extra_metadata=None):
    extra_metadata = extra_metadata or {}
    directories = ["/"]
    for directory, subdirs, _ in os.walk(dump):
        relative = Path(directory).relative_to(dump)
        subdirs.sort()
        for name in subdirs:
            if not (Path(directory) / name).is_symlink():
                directories.append("/" + (relative / name).as_posix())
    paths = {}
    excluded = set()
    for command, output in debugfs(reference, [f"ls -p {path}" for path in directories]):
        parent = command.removeprefix("ls -p ").rstrip("/")
        for line in output.splitlines():
            if not line.startswith("/"):
                continue
            _, inode, mode, uid, gid, name, *_ = line.split("/")
            if inode == "0" or name == ".." or (name == "." and parent):
                continue
            path = "/" if name == "." else f"{parent}/{name}"
            if path in exclude:
                excluded.add(path)
            elif not os.path.lexists(dump / path.lstrip("/")):
                raise ValueError(f"Missing extracted vendor path: {path}")
            paths[path] = (mode, uid, gid)

    if excluded != set(exclude):
        raise ValueError(f"Unknown excluded vendor paths: {sorted(set(exclude) - excluded)}")

    extracted_paths = {"/"}
    for directory, subdirs, filenames in os.walk(dump):
        relative = Path(directory).relative_to(dump)
        extracted_paths.update("/" + (relative / name).as_posix() for name in subdirs + filenames)
    expected_paths = (paths.keys() - excluded) | extra_metadata.keys()
    if extra_metadata.keys() & paths.keys() or not set(extra_metadata.values()) <= paths.keys():
        raise ValueError("Added paths must be new and use metadata from an existing path")
    if extracted_paths != expected_paths:
        extra = sorted(extracted_paths - expected_paths)
        missing = sorted(expected_paths - extracted_paths)
        raise ValueError(f"Extracted vendor paths differ: extra={extra}, missing={missing}")

    labels = {}
    for command, output in debugfs(reference, [f"ea_get {path} security.selinux" for path in paths]):
        path = command.split()[1]
        label = re.search(r'security\.selinux \(\d+\) = "([^"\\]+)\\000"', output)
        if label is None:
            raise ValueError(f"Missing SELinux label: {path}")
        labels[path] = label[1]

    attributes = {
        command.removeprefix("ea_list "): output
        for command, output in debugfs(reference, [f"ea_list {path}" for path in sorted(paths)])
    }
    for path in sorted(expected_paths):
        source = extra_metadata.get(path, path)
        output = attributes[source]
        android_path = "/vendor" + ("" if path == "/" else path)
        mode, uid, gid = paths[source]
        file_contexts.write(f"{re.escape(android_path)} {labels[source]}\n")
        capabilities = re.search(r"security\.capability \(\d+\) = ([a-fA-F0-9 ]+)", output)
        capability_field = ""
        if capabilities:
            data = bytes.fromhex(capabilities[1])
            if len(data) != 20 or data[:4] != b"\x01\x00\x00\x02" or any(data[8:12] + data[16:20]):
                raise ValueError(f"Unsupported capability format: {path}")
            permitted = int.from_bytes(data[4:8] + data[12:16], "little")
            capability_field = f" capabilities={permitted:#x}"
        config_path = "/" if path == "/" else android_path[1:]
        fs_config.write(f"{config_path} {uid} {gid} {mode[-4:]}{capability_field}\n")
        inventory.write(f"{android_path}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vendor_dump", type=Path, help="extracted vendor directory")
    parser.add_argument("reference_image", type=Path, help="matching raw Flyme vendor.img")
    parser.add_argument("host_bin", type=Path, help="LineageOS host tool directory")
    parser.add_argument("output_image", type=Path)
    parser.add_argument(
        "--exclude", action="append", default=[], metavar="/PATH",
        help="allow a reference path to be absent from the staged vendor dump",
    )
    parser.add_argument(
        "--metadata-from", action="append", nargs=2, default=[],
        metavar=("/ADDED_PATH", "/REFERENCE_PATH"),
        help="reuse metadata from a reference file for an added staged file",
    )
    args = parser.parse_args()

    output = args.output_image.resolve()
    if output == args.reference_image.resolve() or output.is_relative_to(args.vendor_dump.resolve()):
        parser.error("output must be separate from the stock image and extracted files")
    if not shutil.which("debugfs") or not shutil.which("dumpe2fs"):
        parser.error("debugfs and dumpe2fs are required")
    host_bin = args.host_bin.resolve()
    avbtool = host_bin / "avbtool"
    info = subprocess.check_output(
        [avbtool, "info_image", "--image", args.reference_image], text=True
    )
    if not re.search(r"Partition Name:\s+vendor$", info, re.MULTILINE):
        parser.error("reference image must be the vendor partition")
    size = int(re.search(r"^Original image size:\s+(\d+)", info, re.MULTILINE)[1])
    partition_size = args.reference_image.stat().st_size
    filesystem = subprocess.check_output(
        ["dumpe2fs", "-h", args.reference_image], text=True, stderr=subprocess.DEVNULL
    )
    inode_count = re.search(r"^Inode count:\s+(\d+)", filesystem, re.MULTILINE)[1]
    features = re.search(r"^Filesystem features:\s+(.+)", filesystem, re.MULTILINE)[1].split()
    options = ["--inodes", inode_count]
    if "has_journal" not in features:
        options.extend(["--journal_size", "0"])
    if "shared_blocks" in features:
        options.append("--share_dup_blocks")
    environment = {**os.environ, "PATH": f"{host_bin}:{os.environ['PATH']}"}

    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        work = Path(temp)
        fs_config = work / "fs_config"
        file_contexts = work / "file_contexts"
        inventory = work / "vendor-files.txt"
        with fs_config.open("w") as config, file_contexts.open("w") as contexts, inventory.open("w") as files:
            filesystem_config(
                args.vendor_dump, args.reference_image, config, contexts, files,
                exclude=args.exclude, extra_metadata=dict(args.metadata_from),
            )
        image = work / "vendor.img"
        subprocess.run(
            [host_bin / "mkuserimg_mke2fs", *options, "--fs_config", fs_config,
             args.vendor_dump, image, "ext4", "/vendor", str(size), file_contexts],
            env=environment,
            check=True,
        )
        command = [
            avbtool, "add_hashtree_footer", "--image", image, "--partition_name", "vendor",
            "--partition_size", str(partition_size), "--hash_algorithm", "sha256",
        ]
        for name, value in dict(re.findall(r"Prop: (\S+) -> '([^']*)'", info)).items():
            command.extend(["--prop", f"{name}:{value}"])
        subprocess.run(command, env=environment, check=True)
        image.replace(output)
        inventory.replace(output.with_suffix(".files.txt"))


if __name__ == "__main__":
    main()
