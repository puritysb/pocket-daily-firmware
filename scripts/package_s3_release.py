#!/usr/bin/env python3
"""Package or verify a board-specific Pocket Daily OTA asset."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import struct

from stage_firmware import get_embedded_version

BOARD_TAGS = {
    "x4c": "x4c",
    "x4pro": "x4pro",
    "sticky": "sticky",
    "eego-a4": "eego_a4",
}
BOARD_TAG = rb"CROSSPOINT-BOARD-V1:([a-z0-9_]+);"
PARTITION = struct.Struct("<HBBII16sI")


def approved_hashes(annotation):
    hashes = {}
    for line in annotation.splitlines():
        if not line.startswith("Firmware-") or line.startswith("Firmware-SHA256:"):
            continue
        match = re.fullmatch(r"Firmware-([a-z0-9-]+)-SHA256: ([a-f0-9]{64})", line)
        if not match or match[1] not in BOARD_TAGS or match[1] in hashes:
            raise ValueError(f"invalid or repeated board approval: {line}")
        hashes[match[1]] = match[2]
    return hashes


def ota_slot_size(table):
    slots = {}
    for offset in range(0, len(table) - PARTITION.size + 1, PARTITION.size):
        magic, kind, subtype, address, size, _, _ = PARTITION.unpack_from(table, offset)
        if magic != 0x50AA:
            break
        if kind == 0 and subtype in (0x10, 0x11):
            if subtype in slots or size == 0 or address + size > 16 * 1024 * 1024:
                raise ValueError("invalid OTA slot in partition table")
            slots[subtype] = size
    if len(slots) != 2:
        raise ValueError("partition table must contain both OTA slots")
    return min(slots.values())


def validate_image(image, board, version):
    data = image.read_bytes()
    if len(data) < 24 or data[0] != 0xE9 or struct.unpack_from("<H", data, 12)[0] != 9:
        raise ValueError(f"{image}: expected an ESP32-S3 application image")
    tags = set(re.findall(BOARD_TAG, data))
    tag = BOARD_TAGS[board]
    if tags != {tag.encode("ascii")}:
        raise ValueError(f"{image}: expected board tag {tag}")
    if get_embedded_version(image) != version:
        raise ValueError(f"{image}: expected embedded version {version}")
    return len(data), hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("package", "verify"):
        mode = commands.add_parser(name)
        mode.add_argument("board", choices=BOARD_TAGS)
        mode.add_argument("version")
        mode.add_argument("image", type=Path)
        if name == "package":
            mode.add_argument("partitions", type=Path)
            mode.add_argument("output", type=Path)
        else:
            mode.add_argument("expected_sha256")
    approvals = commands.add_parser("approvals")
    approvals.add_argument("annotation", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "approvals":
            for board, digest in approved_hashes(args.annotation.read_text()).items():
                print(board, digest)
            return
        size, digest = validate_image(args.image, args.board, args.version)
        if args.command == "package":
            slot = ota_slot_size(args.partitions.read_bytes())
            if size > slot:
                raise ValueError(f"{args.image}: {size} bytes exceeds {slot}-byte OTA slot")
            args.output.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(args.image, args.output / f"firmware-{args.board}.bin")
            print(f"{args.board}: {size}/{slot} bytes, SHA-256 {digest}")
        elif digest != args.expected_sha256:
            raise ValueError(f"{args.image}: SHA-256 differs from the approved artifact")
    except ValueError as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
