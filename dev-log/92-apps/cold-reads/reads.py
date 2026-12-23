#!/usr/bin/env python3
"""reads.py: say what the reads were that guest.sh recorded in a first start.

Usage: reads.py [-f N] [-l] DISKS DIR PROGRAM...

For each PROGRAM it reads DIR/PROGRAM.req, the requests that ssd.c recorded,
and DIR/PROGRAM.json, start.py's counts, and prints how many reads there were,
their size, how many the drive had at once, how long it was busy, how late the
testing host was with them, how long the program waited by its group's
pressure, and what the reads were for: a file's data, a block of a file's map,
inodes, a directory or the volume's own blocks.
For that it walks the ext2 volumes in the images of DISKS once, and keeps the
result in DISKS.map beside DIR.

-f N  the N files with the most reads of their data
-l    every read: when it came, how long it took, the requests beside it, its
      bytes and what it was for
"""

import argparse
import bisect
import json
import os
import pickle
import struct
import sys

IMAGES = ("base.disk", "g/disk.qcow2", "programs.ext2", "gnu.ext2", "disk.qcow2", "programs.qcow2", "gnu.qcow2")
ENTRY = struct.Struct("<QQQIBcH")
KINDS = ("data", "map", "inodes", "directory", "volume", "other")
LEAST, RATE = 73.0, 540.0  # ssd.c's time of a read by itself: us, and bytes in one


class Raw:
    """A raw image."""

    def __init__(self, path):
        self.fd = os.open(path, os.O_RDONLY)

    def read(self, at, count):
        """`count` bytes at the guest's byte `at`."""
        return os.pread(self.fd, count, at)


class Qcow2:
    """A qcow2 image without compressed clusters, above `below`."""

    def __init__(self, path, below):
        self.fd = os.open(path, os.O_RDONLY)
        self.below = below
        head = os.pread(self.fd, 104, 0)
        bits, = struct.unpack(">I", head[20:24])
        entries, = struct.unpack(">I", head[36:40])
        table, = struct.unpack(">Q", head[40:48])
        self.size = 1 << bits
        self.at = {}  # a cluster of the guest's: its byte in the file
        first = struct.unpack(">%dQ" % entries, os.pread(self.fd, 8 * entries, table))
        each = self.size // 8
        for i, entry in enumerate(first):
            entry &= 0x00fffffffffffe00
            if entry == 0:
                continue
            for j, cluster in enumerate(struct.unpack(">%dQ" % each, os.pread(self.fd, self.size, entry))):
                if cluster & 0x00fffffffffffe00:
                    self.at[i * each + j] = cluster & 0x00fffffffffffe00
        self.guest = {host: guest for guest, host in self.at.items()}

    def read(self, at, count):
        """`count` bytes at the guest's byte `at`."""
        out = []
        while count:
            part = min(count, self.size - at % self.size)
            host = self.at.get(at // self.size)
            if host is None:
                out.append(self.below.read(at, part))
            else:
                out.append(os.pread(self.fd, part, host + at % self.size))
            at += part
            count -= part
        return b"".join(out)


class Volume:
    """An ext2 volume at the byte `base` of `image`: which bytes hold what."""

    def __init__(self, image, base, label):
        self.image, self.base, self.label = image, base, label
        self.runs = []   # (byte, end, kind, inode, block of the file)
        self.names = {}  # inode: path
        sb = image.read(base + 1024, 1024)
        self.inodes, self.blocks = struct.unpack("<II", sb[:8])
        self.bytes = 1024 << struct.unpack("<I", sb[24:28])[0]
        first, = struct.unpack("<I", sb[20:24])
        per_group, = struct.unpack("<I", sb[32:36])
        self.per_group, = struct.unpack("<I", sb[40:44])
        self.inode_size, = struct.unpack("<H", sb[88:90])
        self.id = sb[104:120]
        groups = (self.blocks - first + per_group - 1) // per_group
        table = image.read(base + (first + 1) * self.bytes, 32 * groups)
        self.add(0, first + 1 + (32 * groups + self.bytes - 1) // self.bytes, "volume", 0, 0)
        directories = []
        for group in range(groups):
            maps, bits, inodes = struct.unpack("<III", table[32 * group:32 * group + 12])
            self.add(maps, 1, "volume", 0, 0)
            self.add(bits, 1, "volume", 0, 0)
            count = (self.per_group * self.inode_size + self.bytes - 1) // self.bytes
            self.add(inodes, count, "inodes", 0, 0)
            if struct.unpack("<H", table[32 * group + 14:32 * group + 16])[0] == self.per_group:
                continue
            block = image.read(base + inodes * self.bytes, count * self.bytes)
            for i in range(self.per_group):
                inode = block[i * self.inode_size:i * self.inode_size + 128]
                mode, = struct.unpack("<H", inode[:2])
                links, = struct.unpack("<H", inode[26:28])
                size, = struct.unpack("<I", inode[4:8])
                if links == 0 or mode & 0xf000 not in (0x8000, 0x4000, 0xa000):
                    continue
                if mode & 0xf000 == 0xa000 and size < 60:
                    continue
                number = group * self.per_group + i + 1
                kind = "directory" if mode & 0xf000 == 0x4000 else "data"
                self.file(number, kind, struct.unpack("<15I", inode[40:100]))
                if kind == "directory":
                    directories.append(number)
        self.runs.sort()
        self.starts = [run[0] for run in self.runs]
        self.name(directories)
        del self.image

    def add(self, block, count, kind, inode, logical):
        """Note `count` blocks from `block` on."""
        at = self.base + block * self.bytes
        if self.runs:
            last = self.runs[-1]
            if last[1] == at and last[2:4] == (kind, inode) and kind in ("data", "directory") \
                    and last[4] + (last[1] - last[0]) // self.bytes == logical:
                self.runs[-1] = (last[0], at + count * self.bytes, kind, inode, last[4])
                return
        self.runs.append((at, at + count * self.bytes, kind, inode, logical))

    def file(self, number, kind, blocks):
        """Note the blocks of a file and of its map."""
        for i in range(12):
            if blocks[i]:
                self.add(blocks[i], 1, kind, number, i)
        each = self.bytes // 4
        logical = 12
        for level in range(3):
            if blocks[12 + level]:
                self.tree(number, kind, blocks[12 + level], level, logical)
            logical += each ** (level + 1)

    def tree(self, number, kind, block, level, logical):
        """Note the map's `block`, `level` levels above the last, and what it names."""
        each = self.bytes // 4
        self.add(block, 1, "map", number, logical)
        for i, below in enumerate(struct.unpack("<%dI" % each, self.image.read(self.base + block * self.bytes, self.bytes))):
            if below and level:
                self.tree(number, kind, below, level - 1, logical + i * each ** level)
            elif below:
                self.add(below, 1, kind, number, logical + i)

    def name(self, directories):
        """Give each inode a path."""
        blocks = {}
        for run in self.runs:
            if run[2] == "directory":
                blocks.setdefault(run[3], []).append(run)
        parent = {2: (0, "")}
        for number in directories:
            for run in blocks.get(number, ()):
                data = self.image.read(run[0], run[1] - run[0])
                at = 0
                while at + 8 <= len(data):
                    inode, size, length = struct.unpack("<IHB", data[at:at + 7])
                    if size < 8:
                        break
                    text = data[at + 8:at + 8 + length].decode(errors="replace")
                    if inode and text not in (".", "..") and inode not in parent:
                        parent[inode] = (number, text)
                    at += size
        for inode in parent:
            path, at, depth = [], inode, 0
            while at in parent and at != 2 and depth < 64:
                path.append(parent[at][1])
                at = parent[at][0]
                depth += 1
            self.names[inode] = "/" + "/".join(reversed(path))

    def find(self, at):
        """What is at the image's byte `at`: kind, path, the file's block."""
        i = bisect.bisect_right(self.starts, at) - 1
        if i < 0 or at >= self.runs[i][1]:
            return None
        start, _, kind, inode, logical = self.runs[i]
        if kind in ("data", "directory"):
            logical += (at - start) // self.bytes
        return kind, self.names.get(inode, "inode %d" % inode if inode else ""), logical


def volumes(disks, kept):
    """The volumes of each image, from `kept` when it is there."""
    if os.path.exists(kept):
        with open(kept, "rb") as f:
            return pickle.load(f)
    disk = Qcow2(disks + "/g/disk.qcow2", Raw(disks + "/base.disk"))
    found = {"disk": [], "guest": (disk.size, disk.guest)}
    table = disk.read(1024, 128 * 128)
    for i in range(128):
        entry = table[128 * i:128 * i + 128]
        if entry[:16] == bytes(16):
            continue
        base = struct.unpack("<Q", entry[32:40])[0] * 512
        if disk.read(base + 1080, 2) == b"\x53\xef":
            print("reads: walking partition %d" % (i + 1), file=sys.stderr)
            found["disk"].append(Volume(disk, base, "p%d" % (i + 1)))
    for name in ("programs", "gnu"):
        print("reads: walking %s" % name, file=sys.stderr)
        found[name] = [Volume(Raw(disks + "/%s.ext2" % name), 0, name)]
    with open(kept, "wb") as f:
        pickle.dump(found, f, protocol=pickle.HIGHEST_PROTOCOL)
    return found


def meaning(found, image, at):
    """What a read of `image` at the byte `at` was for: kind, volume, path, block."""
    name = IMAGES[image]
    if name == "g/disk.qcow2":
        size, guest = found["guest"]
        cluster = guest.get(at - at % size)
        if cluster is None:
            return "other", name, "the image's tables", 0
        at = cluster * size + at % size
        name = "base.disk"
    if name == "base.disk":
        where = found["disk"]
    elif name in ("programs.ext2", "gnu.ext2"):
        where = found[name[:-5]]
    else:
        return "other", name, "written since the boot", 0
    for volume in where:
        what = volume.find(at)
        if what:
            return (what[0], volume.label) + what[1:]
    return "other", name, "byte %d" % at, 0


def load(path):
    """The reads of a record, in the order they came, while the drive was modelled."""
    with open(path, "rb") as f:
        data = f.read()
    rows = [ENTRY.unpack_from(data, i) for i in range(0, len(data) - ENTRY.size + 1, ENTRY.size)]
    return sorted((r for r in rows if r[5] == b"R"), key=lambda r: r[0]), sum(r[5] == b"W" for r in rows)


def at_once(rows):
    """How long the drive had each number of requests, in seconds."""
    steps = sorted([(r[0], 1) for r in rows] + [(r[1], -1) for r in rows])
    spent, now, last = {}, 0, 0
    for when, step in steps:
        if now:
            spent[now] = spent.get(now, 0) + (when - last) / 1e9
        now += step
        last = when
    return spent


def main():
    """Print each program's reads."""
    p = argparse.ArgumentParser(usage=__doc__.split("\n\n")[1][7:])
    p.add_argument("-f", type=int, default=0)
    p.add_argument("-l", action="store_true")
    p.add_argument("disks")
    p.add_argument("dir")
    p.add_argument("program", nargs="+")
    a = p.parse_args()
    found = volumes(a.disks, os.path.dirname(os.path.abspath(a.dir)) + "/" + os.path.basename(os.path.abspath(a.disks)) + ".map")
    for program in a.program:
        rows, writes = load("%s/%s.req" % (a.dir, program))
        with open("%s/%s.json" % (a.dir, program), encoding="utf-8") as f:
            record = json.load(f)
        psi = record["counts"]["psi"]
        total = sum(r[3] for r in rows)
        spent = at_once(rows)
        busy = sum(spent.values())
        print("%s: window %s s, drawn %s s, io some %.2f, io full %.2f s" % (
            program, record["window"], record["drawn"], psi["io some"], psi["io full"]))
        print("  %d reads, %.1f MiB, %.1f KiB each; %d writes" % (len(rows), total / 2 ** 20, total / 1024 / max(1, len(rows)), writes))
        print("  the drive was busy %.2f s, with %.2f at once; with one %.2f s, two %.2f, 3-4 %.2f, 5-8 %.2f, more %.2f" % (
            busy, sum(n * t for n, t in spent.items()) / max(busy, 1e-9), spent.get(1, 0), spent.get(2, 0),
            spent.get(3, 0) + spent.get(4, 0), sum(spent.get(n, 0) for n in range(5, 9)),
            sum(t for n, t in spent.items() if n > 8)))
        print("  a read took %.3f ms at the mean" % (sum(r[1] - r[0] for r in rows) / 1e6 / max(1, len(rows))))
        late = [(r[1] - r[0]) / 1e3 - LEAST - r[3] / RATE for r in rows if r[6] == 0]
        print("  the host was late by %.0f us at the mean with a read that came alone, %d times by more than 1 ms" % (
            sum(late) / max(1, len(late)), sum(us > 1000 for us in late)))
        sizes = {}
        for r in rows:
            sizes[r[3] // 1024] = sizes.get(r[3] // 1024, 0) + 1
        print("  KiB: " + ", ".join("%d: %d" % (k, n) for k, n in sorted(sizes.items(), key=lambda i: -i[1])[:12]))
        kinds, files = {}, {}
        for r in rows:
            what = meaning(found, r[4], r[2])
            k = kinds.setdefault((what[1], what[0]), [0, 0, 0, 0.0])
            k[0] += 1
            k[1] += r[3]
            k[2] += r[6] == 0
            k[3] += (r[1] - r[0]) / 1e9
            if what[0] in ("data", "other"):
                k = files.setdefault(what[1] + ":" + what[2], [0, 0])
                k[0] += 1
                k[1] += r[3]
            if a.l:
                print("%9.3f %7.3f %3d %7d %s %s:%s %d" % (
                    (r[0] - rows[0][0]) / 1e6, (r[1] - r[0]) / 1e6, r[6], r[3], what[0], what[1], what[2], what[3]))
        for key in sorted(kinds, key=lambda k: (k[0], KINDS.index(k[1]))):
            n, size, alone, took = kinds[key]
            print("  %-14s %-9s %6d reads, %7.1f MiB, %6.1f KiB each, %5d came to an idle drive, %.2f s in all" % (
                key[0], key[1], n, size / 2 ** 20, size / 1024 / n, alone, took))
        for name, (n, size) in sorted(files.items(), key=lambda i: -i[1][0])[:a.f]:
            print("  %6d %7.1f MiB %s" % (n, size / 2 ** 20, name))
    return 0


sys.exit(main())
