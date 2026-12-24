"""A whole disk made of files, each a partition, for a start in QEMU: a GUID
table before and after them, and a VMDK descriptor that names the extents. The
files are only read; what the guest writes goes to QEMU's throw-away layer."""

import binascii
import os
import struct
import uuid

SECTOR = 512
ENTRIES, ENTRY = 128, 128
TABLE = 1 + ENTRIES * ENTRY // SECTOR  # a header and its entries, in sectors
FIRST = 2048
LINUX = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")


def _header(at, other, last, guid, entries, where):
    """One of the two headers, at sector `at`, of a table whose entries begin
    at sector `where`."""
    head = struct.pack(
        "<8sIIIIQQQQ16sQIII",
        *(b"EFI PART", 0x00010000, 92, 0, 0, at, other, TABLE + 1, last - TABLE),
        *(guid.bytes_le, where, ENTRIES, ENTRY, binascii.crc32(entries)),
    )
    head = head[:16] + struct.pack("<I", binascii.crc32(head)) + head[20:]
    return head.ljust(SECTOR, b"\0")


def compose(directory, name, guid, parts, total=0):
    """Write name.vmdk and the files it needs beside the parts into directory
    and return the descriptor's path. `parts` are (number, first sector, file,
    GUID). `total` is the disk's size in sectors, the least that holds them
    when it is less."""
    parts, guid = sorted(parts, key=lambda p: p[1]), uuid.UUID(guid)
    base = os.path.join(os.path.abspath(directory), name)
    entries, extents, at, gap = bytearray(ENTRIES * ENTRY), [], FIRST, 0

    def zeros(count):
        # QEMU passes over an extent of the type ZERO without a word.
        extents.append(f'RW {count} FLAT "{base}.gap" 0')
        return max(gap, count)

    for number, start, path, own in parts:
        size = os.path.getsize(path)
        sectors = -(-size // SECTOR)
        if start < at or size % SECTOR:
            raise ValueError(f"{path} does not fit at sector {start}")
        if start > at:
            gap = zeros(start - at)
        extents.append(f'RW {sectors} FLAT "{os.path.abspath(path)}" 0')
        at = start + sectors
        entry = LINUX.bytes_le + uuid.UUID(own).bytes_le + struct.pack("<QQQ", start, at - 1, 0)
        entries[(number - 1) * ENTRY : (number - 1) * ENTRY + len(entry)] = entry
    last = max(total, at + TABLE) - 1
    if last + 1 - TABLE > at:
        gap = zeros(last + 1 - TABLE - at)
    protect = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xEE, b"\xff" * 3, 1, min(last, 0xFFFFFFFF))
    first = b"\0" * 446 + protect + bytes(48) + b"\x55\xaa"
    first += _header(1, last, last, guid, entries, 2) + entries
    tail = bytes(entries) + _header(last, 1, last, guid, entries, last + 1 - TABLE)
    with open(base + ".gap", "wb") as f:
        f.truncate(gap * SECTOR)
    for suffix, data in ((".head", first.ljust(FIRST * SECTOR, b"\0")), (".tail", tail)):
        with open(base + suffix, "wb") as f:
            f.write(data)
    lines = [
        *("# Disk DescriptorFile", "version=1", "CID=fffffffe", "parentCID=ffffffff"),
        *('createType="twoGbMaxExtentFlat"', f'RW {FIRST} FLAT "{base}.head" 0', *extents),
        *(f'RW {TABLE} FLAT "{base}.tail" 0', 'ddb.virtualHWVersion = "4"'),
        *('ddb.geometry.heads = "16"', 'ddb.geometry.sectors = "63"'),
        *('ddb.adapterType = "ide"', f'ddb.geometry.cylinders = "{min(last // 1008, 16383)}"'),
    ]
    with open(base + ".vmdk", "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    return base + ".vmdk"
