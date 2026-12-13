#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a GPT disk image from raw partition images (no root, no loop mounts)."""
import argparse
import shutil
import struct
import sys
import uuid
import zlib

SECTOR = 512
ALIGN = 2048  # 1 MiB in sectors

TYPE_ESP = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
TYPE_HFSPLUS = "48465300-0000-11AA-AA11-00306543ECAC"
TYPE_MS_DATA = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"


def _guid(s):
    return uuid.UUID(s).bytes_le


def _ceil(a, b):
    return (a + b - 1) // b


def build_gpt(out, parts, total_sectors=None, disk_guid=None):
    """parts: list of (type_guid, name, image_path or None, size_bytes or None).

    A partition with an image takes its size from the image; otherwise
    size_bytes sets an empty partition.  Returns list of (first, last) LBAs.
    """
    entries = []
    lba = ALIGN
    for tguid, name, path, size in parts:
        if path:
            with open(path, "rb") as f:
                f.seek(0, 2)
                size = f.tell()
        nsec = _ceil(size, SECTOR)
        entries.append((tguid, name, path, lba, lba + nsec - 1))
        lba = _ceil(lba + nsec, ALIGN) * ALIGN
    need = lba + 33 + 1
    total = max(total_sectors or 0, need)
    dguid = _guid(disk_guid or "6B1B0000-0000-4B1D-8000-000000000001")
    arr = bytearray(128 * 128)
    for i, (tguid, name, _p, first, last) in enumerate(entries):
        pguid = uuid.uuid5(uuid.UUID(disk_guid or "6B1B0000-0000-4B1D-8000-000000000001"),
                           "%d-%s" % (i, name)).bytes_le
        nm = name.encode("utf-16-le")[:72].ljust(72, b"\0")
        arr[i * 128:(i + 1) * 128] = (_guid(tguid) + pguid
                                      + struct.pack("<QQQ", first, last, 0) + nm)
    arr_crc = zlib.crc32(bytes(arr)) & 0xffffffff

    def header(my, other, entries_lba):
        h = bytearray(92)
        struct.pack_into("<8sIIIIQQQQ16sQIII", h, 0, b"EFI PART", 0x10000, 92, 0, 0,
                         my, other, 34, total - 34, dguid, entries_lba, 128, 128, arr_crc)
        struct.pack_into("<I", h, 16, zlib.crc32(bytes(h)) & 0xffffffff)
        return bytes(h).ljust(SECTOR, b"\0")

    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xff, 0xff, 0xff, 1,
                               min(total - 1, 0xffffffff))
    mbr[510:512] = b"\x55\xaa"
    with open(out, "wb") as f:
        f.truncate(total * SECTOR)
        f.write(bytes(mbr))
        f.write(header(1, total - 1, 2))
        f.write(bytes(arr))
        for tguid, name, path, first, last in entries:
            if path:
                f.seek(first * SECTOR)
                with open(path, "rb") as src:
                    shutil.copyfileobj(src, f, 16 << 20)
        f.seek((total - 33) * SECTOR)
        f.write(bytes(arr))
        f.write(header(total - 1, 1, total - 33))
    return [(e[3], e[4]) for e in entries]


TYPES = {"esp": TYPE_ESP, "hfs": TYPE_HFSPLUS, "data": TYPE_MS_DATA}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("part", nargs="+", help="type:name:image  (type esp|hfs|data)")
    a = ap.parse_args()
    parts = []
    for p in a.part:
        t, n, img = p.split(":", 2)
        parts.append((TYPES[t], n, img, None))
    print(build_gpt(a.output, parts))


if __name__ == "__main__":
    sys.exit(main())
