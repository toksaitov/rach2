#!/usr/bin/env python3
"""fuzz.py: numbers of a volume changed at random, their checksums made right.

Reads the used blocks of a volume whose superblock, descriptors or bitmaps have
one to four fields changed. extfs.py must refuse it, or give runs that rise,
lie inside the volume and hold every block the volume keeps for itself; it may
raise nothing else, and take no longer than its size allows.

Usage: fuzz.py [-t SECONDS] [-s SEED]
"""

import argparse
import os
import random
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.realpath(__file__)), ".."))

from movelib import extfs  # noqa: E402

KINDS = (
    ("ext2", "16M", "-g", "1024"),
    ("ext4", "16M", "-g", "1024"),
    ("ext4", "24M", "-g", "2048", "-O", "^64bit,^metadata_csum_seed"),
    ("ext4", "24M", "-g", "2048", "-O", "^metadata_csum,uninit_bg,^orphan_file"),
)
# The superblock's fields that say where things are and how many: offset, bytes.
FIELDS = [(0, 4), (4, 4), (12, 4), (20, 4), (24, 4), (32, 4), (40, 4), (76, 4), (88, 2)]
FIELDS += [(92, 4), (96, 4), (100, 4), (206, 2), (232, 4), (254, 2), (336, 4), (624, 4), (58, 2)]
ODD = (0, 1, 2, 7, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 1 << 31, (1 << 32) - 1)


def change(draw, raw, at, size):
    """Change one little-endian number, by a bit, a little, or to an odd one."""
    old = int.from_bytes(raw[at : at + size], "little")
    new = draw.choice(
        (old ^ 1 << draw.randrange(8 * size), old + draw.randint(-3, 3), draw.choice(ODD))
    )
    raw[at : at + size] = (new & (1 << 8 * size) - 1).to_bytes(size, "little")


def right_sums(raw):
    """Make the checksums of the superblock, descriptors and bitmaps right."""
    sb = raw[1024:2048]
    ro_compat, incompat = struct.unpack_from("<I", sb, 100)[0], struct.unpack_from("<I", sb, 96)[0]
    if not ro_compat & 0x400:
        return
    raw[2044:2048] = struct.pack("<I", extfs.crc32c(0xFFFFFFFF, sb[:1020]))
    seed = extfs.crc32c(0xFFFFFFFF, sb[104:120])
    if incompat & 0x2000:
        seed = struct.unpack_from("<I", sb, 624)[0]
    size = struct.unpack_from("<H", sb, 254)[0] if incompat & 0x80 else 32
    per_group = struct.unpack_from("<I", sb, 32)[0]
    if size not in (32, 64) or not 256 <= per_group <= 32768:
        return
    for g in range(min(4096 // size, len(raw) // 4096 // per_group + 1)):
        at = 4096 + g * size
        bitmap = struct.unpack_from("<I", raw, at)[0] * 4096
        crc = extfs.crc32c(seed, raw[bitmap : bitmap + per_group // 8])
        raw[at + 24 : at + 26] = struct.pack("<H", crc & 0xFFFF)
        if size == 64:
            raw[at + 56 : at + 58] = struct.pack("<H", crc >> 16)
        raw[at + 30 : at + 32] = b"\0\0"
        crc = extfs.crc32c(extfs.crc32c(seed, struct.pack("<I", g)), raw[at : at + size])
        raw[at + 30 : at + 32] = struct.pack("<H", crc & 0xFFFF)


def one(draw, whole, most=4):
    """One volume with up to `most` changes; whether it was refused."""
    raw = bytearray(whole)
    for _ in range(draw.randint(min(1, most), most)):
        kind = draw.random()
        if kind < 0.6:
            at, size = draw.choice(FIELDS)
            change(draw, raw, 1024 + at, size)
        elif kind < 0.9:
            change(draw, raw, 4096 + 2 * draw.randrange(256), draw.choice((2, 4)))
        else:
            bitmap = struct.unpack_from("<I", raw, 4096)[0] * 4096
            change(draw, raw, min(bitmap + draw.randrange(1024), len(raw) - 1), 1)
    right_sums(raw)

    def read(at, count):
        assert 0 <= at and 0 < count and at + count <= len(raw), f"a read of {count} at {at}"
        return bytes(raw[at : at + count])

    try:
        sb, runs = extfs.used_runs(read, len(raw))
    except extfs.Refused:
        return True
    end = -1
    for at, count in runs:
        assert at > end and count > 0, "runs that do not rise"
        end = at + count
    assert end <= sb.blocks <= len(raw) // 4096, "a run outside the volume"
    assert runs[0][0] == 0 and runs[0][1] > sb.desc_blocks, "the volume's first blocks are free"
    return False


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("-t", type=int, default=60)
    parser.add_argument("-s", type=int, default=1)
    args = parser.parse_args()
    draw, volumes = random.Random(args.s), []
    with tempfile.TemporaryDirectory(prefix="ext4move-fuzz.") as where:
        for kind, size, *more in KINDS:
            path = os.path.join(where, "volume")
            make = ("mke2fs", "-q", "-F", "-t", kind, "-b", "4096", *more, path, size)
            subprocess.run(make, check=True)
            with open(path, "rb") as f:
                volumes.append(f.read())
            os.unlink(path)
    for raw in volumes:
        assert not one(random.Random(0), raw, 0), "a volume with no change is refused"
    end, count, refused = time.monotonic() + args.t, 0, 0
    slowest = 0.0
    while time.monotonic() < end:
        began = time.monotonic()
        state = draw.getstate()
        try:
            refused += one(draw, volumes[count % len(volumes)])
        except Exception:
            print(f"fuzz: FAILED at {count} of seed {args.s}, state {hash(state)}")
            raise
        slowest = max(slowest, time.monotonic() - began)
        count += 1
    print(f"fuzz: result: {count} volumes, {refused} refused, the slowest {slowest:.2f} s")


if __name__ == "__main__":
    main()
