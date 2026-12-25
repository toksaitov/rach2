"""damage.py: the case ext4-damage of check.py: small volumes, each broken in
one place, with right checksums behind it, that Rach2 mounts, reads and writes.

A number on a removable disk may have been chosen to hurt, so each load of the
driver checks what it reads (dev-log/95-ext4/plan.md, "A disk nobody trusts").
BREAKS has a row for each of those checks: the change, and what must come of
it. A mount may refuse the volume or only read it, a file or a directory may
answer an error; every other file must be whole, on that mount and on the next
one, the blocks of the volume's own tables and of the whole files must be
neither written nor given back, and the kernel must live. The driver's host
tests have many more rows for each check; this case has the whole kernel.

The volumes are made by mke2fs and e2fsck, once with metadata_csum and once
without, and changed here, by their bytes. The guest's half is damage.c.
"""

import concurrent.futures
import errno
import os
import re
import struct
import subprocess

from trees import partitions
from volume import crc32c

MIB = 16
SIZE = MIB << 20
PARTS = 15          # the volumes of a disk, damage.c's
BLOCK = 1024
SUPER = 1024
FEATURES = "none,has_journal,ext_attr,filetype,sparse_super,large_file,dir_index,orphan_file," \
    "extent,64bit,flex_bg,huge_file,dir_nlink,extra_isize"
SEALED = ",metadata_csum,metadata_csum_seed"
JOURNAL, ROOT = 8, 2
MAGIC = 0xC03B3998  # a block of the journal
ORPHANS = 0x0B10CA04


def make_tree(top):
    """Make in the new directory `top` what each volume holds."""
    os.makedirs(os.path.join(top, "whole", "below"))
    os.mkdir(os.path.join(top, "names"))

    def put(name, size, step=0):
        with open(os.path.join(top, name), "wb") as f:
            for at in range(0, size, 4096):
                if not step or at // 4096 % step == 0:
                    f.seek(at)
                    f.write((name.encode() + b" %d." % at) .ljust(64, b"-")[:64] * 64)
            f.truncate(size)

    put("whole/one", 900)
    put("whole/large", 300000)
    put("whole/below/holes", 100000, 3)
    put("flat", 24576, 2)
    put("tree", 380 * 8192, 2)
    put("attrs", 9000)
    put("names/first", 100)
    for k in range(700):
        os.link(os.path.join(top, "names/first"),
                os.path.join(top, "names", ("name.%d." % k).ljust(200, "x")))


class Image:
    """The bytes of a volume, with what is needed to find a place in it and to
    make the checksums right again."""

    def __init__(self, data):
        self.b = bytearray(data)
        self.sealed = self.u32(SUPER + 100) & 0x400 != 0
        self.dsize = self.u16(SUPER + 254)
        self.per_group = self.u32(SUPER + 32)
        self.groups = (self.u32(SUPER + 4) - 1 + self.per_group - 1) // self.per_group
        self.seed = self.u32(SUPER + 0x270) if self.sealed else 0
        self.orphans = self.u32(SUPER + 0x280)

    def u16(self, at):
        return struct.unpack_from("<H", self.b, at)[0]

    def u32(self, at):
        return struct.unpack_from("<I", self.b, at)[0]

    def put(self, at, form, *values):
        struct.pack_into(form, self.b, at, *values)

    # The superblock, a descriptor, an inode.

    def super(self, at, form, value):
        """Set a field of the superblock."""
        self.put(SUPER + at, form, value)
        self.seal_super()

    def seal_super(self):
        if self.sealed:
            self.put(SUPER + 1020, "<I", crc32c(0xFFFFFFFF, self.b[SUPER:SUPER + 1020]))

    def desc(self, g):
        return 2 * BLOCK + g * self.dsize

    def group(self, g, at, form, value):
        """Set a field of the descriptor of group `g`."""
        d = self.desc(g)
        self.put(d + at, form, value)
        if self.sealed:
            self.put(d + 30, "<H", 0)
            self.put(d + 30, "<H", crc32c(crc32c(self.seed, struct.pack("<I", g)),
                                          self.b[d:d + self.dsize]) & 0xFFFF)

    def slot(self, ino):
        g, k = divmod(ino - 1, self.u32(SUPER + 40))
        return self.u32(self.desc(g) + 8) * BLOCK + k * self.u16(SUPER + 88)

    def seed_of(self, ino):
        return crc32c(crc32c(self.seed, struct.pack("<I", ino)),
                      self.b[self.slot(ino) + 100:self.slot(ino) + 104])

    def inode(self, ino, at, form, *values):
        """Set a field of inode `ino`."""
        s = self.slot(ino)
        self.put(s + at, form, *values)
        if self.sealed:
            self.put(s + 124, "<H", 0)
            self.put(s + 130, "<H", 0)
            crc = crc32c(self.seed_of(ino), self.b[s:s + self.u16(SUPER + 88)])
            self.put(s + 124, "<H", crc & 0xFFFF)
            self.put(s + 130, "<H", crc >> 16)

    # The extent tree of an inode: its nodes, and its runs of blocks.

    def nodes(self, ino):
        """The nodes of the tree, each its place and its depth, from the root on."""
        out = [(self.slot(ino) + 40, self.u16(self.slot(ino) + 46))]
        for at, depth in out:
            if depth:
                out += [(self.u32(at + 16 + 12 * k) * BLOCK, depth - 1)
                        for k in range(self.u16(at + 2))]
        return out

    def runs(self, ino):
        """The runs of the inode: the first block in the file, how many, the
        first on the volume."""
        out = []
        for at, depth in self.nodes(ino):
            for k in range(0 if depth else self.u16(at + 2)):
                first, count, _, low = struct.unpack_from("<IHHI", self.b, at + 12 + 12 * k)
                out.append((first, count & 0x7FFF, low))
        return out

    def block(self, ino, n):
        """The place of block `n` of the inode."""
        return next((start + n - first) * BLOCK for first, count, start in self.runs(ino)
                    if first <= n < first + count)

    def node(self, ino, k, at, form, *values):
        """Set a field of node `k` of the tree of the inode, the root being
        node 0."""
        place = self.nodes(ino)[k][0]
        room = self.u16(place + 4)
        if k == 0:
            self.inode(ino, 40 + at, form, *values)
            return
        self.put(place + at, form, *values)
        if self.sealed:
            tail = 12 + 12 * room
            self.put(place + tail, "<I",
                     crc32c(self.seed_of(ino), self.b[place:place + tail]))

    # A directory with an index, and a block of attributes.

    def index(self, ino, n, at, form, value):
        """Set a field of block `n` of the directory, which is one of its index."""
        place = self.block(ino, n)
        head = 32 if n == 0 else 8
        room = self.u16(place + head)
        self.put(place + at, form, value)
        if self.sealed:
            tail = place + head + 8 * room
            crc = crc32c(self.seed_of(ino),
                         self.b[place:place + head + 8 * min(self.u16(place + head + 2), room)])
            self.put(tail + 4, "<I", crc32c(crc, self.b[tail:tail + 4] + bytes(4)))

    def value(self, ino, at, form, value):
        """Set a field of the attributes inside the inode, or, with `at` less
        than none, of its block of them."""
        if at >= 0:
            self.inode(ino, 128 + self.u16(self.slot(ino) + 128) + at, form, value)
            return
        block = self.u32(self.slot(ino) + 104)
        self.put(block * BLOCK - at, form, value)
        if self.sealed:
            self.put(block * BLOCK + 16, "<I", 0)
            self.put(block * BLOCK + 16, "<I",
                     crc32c(crc32c(self.seed, struct.pack("<Q", block)),
                            self.b[block * BLOCK:(block + 1) * BLOCK]))

    def orphan(self, k, at, form, value):
        """Set a field of block `k` of the orphan file, its place from the end
        of the block when it is less than none."""
        place = self.block(self.orphans, k)
        self.put(place + at + (BLOCK if at < 0 else 0), form, value)
        if self.sealed:
            self.put(place + BLOCK - 4, "<I",
                     crc32c(crc32c(self.seed_of(self.orphans), struct.pack("<Q", place // BLOCK)),
                            self.b[place:place + BLOCK - 8]))

    # The journal: its superblock, and one transaction to replay.

    def journal(self, at, form, *values):
        """Set a field of the journal's superblock."""
        place = self.block(JOURNAL, 0)
        self.put(place + at, form, *values)
        if struct.unpack_from(">I", self.b, place + 40)[0] & 0x18:
            self.put(place + 252, ">I", 0)
            self.put(place + 252, ">I", crc32c(0xFFFFFFFF, self.b[place:place + 1024]))

    def replay(self, target, data, revokes=(), counted=None, flags=8, more=0):
        """Leave in the journal one transaction that writes `data` to block
        `target`, by a tag with `flags`, 8 for the last one, and revokes
        `revokes`, whose block says that it is `counted` bytes long; `more`
        blocks of the log follow the data's before the commit. With checksums
        when the volume has them."""
        first = self.block(JOURNAL, 0)
        uuid = self.b[first + 48:first + 64]
        seed = crc32c(0xFFFFFFFF, uuid)
        self.journal(36, ">III", 0, 0x13 if self.sealed else 0x3, 0)
        self.journal(80, ">B", 4 if self.sealed else 0)
        self.journal(24, ">II", 1, 1)

        def head(kind):
            return bytearray(struct.pack(">III", MAGIC, kind, 1).ljust(BLOCK, b"\0"))

        def seal(block, at):
            if self.sealed:
                struct.pack_into(">I", block, at, crc32c(seed, block))
            return bytes(block)

        blocks = []
        if revokes:
            block = head(5)
            struct.pack_into(">I%dQ" % len(revokes), block, 12, counted or 16 + 8 * len(revokes),
                             *revokes)
            blocks.append(seal(block, BLOCK - 4))
        block = head(1)
        crc = crc32c(crc32c(seed, struct.pack(">I", 1)), data) if self.sealed else 0
        if self.sealed:
            struct.pack_into(">IIII", block, 12, target & 0xFFFFFFFF, flags, target >> 32, crc)
        else:
            struct.pack_into(">IHHI", block, 12, target & 0xFFFFFFFF, 0, flags, target >> 32)
        at = 12 + (16 if self.sealed else 12)
        block[at:at + 16] = uuid
        blocks += [seal(block, BLOCK - 4)] + [bytes(data)] * (1 + more) + [seal(head(2), 16)]
        for k, block in enumerate(blocks):
            at = self.block(JOURNAL, 1 + k)
            self.b[at:at + BLOCK] = block
        self.super(96, "<I", self.u32(SUPER + 96) | 4)

    def own(self):
        """The blocks of the volume's own: superblocks, descriptors, bitmaps,
        inode tables, the journal and the orphan file."""
        out = set()
        table = -(-self.u32(SUPER + 40) * self.u16(SUPER + 88) // BLOCK)
        for g in range(self.groups):
            if g < 2 or any(g == b ** k for b in (3, 5, 7) for k in range(1, 9)):
                first = 1 + g * self.per_group
                out.update(range(first, first + 1 + -(-self.groups * self.dsize // BLOCK)))
            d = self.desc(g)
            out.update((self.u32(d), self.u32(d + 4)))
            out.update(range(self.u32(d + 8), self.u32(d + 8) + table))
        for ino in (JOURNAL, self.orphans):
            out.update(self.blocks_of(ino))
        return out

    def blocks_of(self, ino):
        """The blocks of an inode, those of its tree's nodes too."""
        out = {at // BLOCK for at, _ in self.nodes(ino)[1:]}
        for _, count, start in self.runs(ino):
            out.update(range(start, start + count))
        return out

    def used(self):
        """The blocks that the bitmaps mark as in use."""
        out = set()
        for g in range(self.groups):
            if self.u16(self.desc(g) + 18) & 2:
                continue
            at = self.u32(self.desc(g)) * BLOCK
            out.update(1 + g * self.per_group + k for k in range(self.per_group)
                       if self.b[at + k // 8] >> k % 8 & 1)
        return out


def _extent(v, name, k, *values):
    """Give extent `k` of the root of the file `name` other values: its first
    block in the file, its length, and its first block on the volume."""
    v.inode(v.ino[name], 40 + 12 + 12 * k, "<IHHI", values[0], values[1], 0, values[2])


def _on(place):
    """A row that has the second extent of /flat start at the block `place`
    gives."""
    return lambda v: _extent(v, "/flat", 1, 8, 4, place(v))


def _journal_run(first=0, count=None, start=None, unwritten=False):
    """A row that changes the first extent of the journal."""
    def change(v):
        run = v.runs(JOURNAL)[0]
        length = run[1] if count is None else count
        v.inode(JOURNAL, 52, "<IHHI", first, length + (0x8000 if unwritten else 0), 0,
                run[2] if start is None else start(v))
    return change


def _twice(v):
    """Give the journal two extents over the same blocks."""
    _, count, start = v.runs(JOURNAL)[0]
    v.inode(JOURNAL, 42, "<H", 2)
    v.inode(JOURNAL, 52, "<IHHIIHHI", 0, count // 2, 0, start, count // 2, count - count // 2, 0,
            start)


def _cycle(v):
    """Have two files name each other in the list of orphans."""
    a, b = v.ino["/flat"], v.ino["/tree"]
    v.inode(a, 20, "<I", b)
    v.inode(b, 20, "<I", a)
    v.super(232, "<I", a)


def _long_orphans(v):
    """Make the orphan file 513 blocks long, all in one run that is free."""
    used = v.used()
    start = next(b for b in range(1, SIZE // BLOCK) if used.isdisjoint(range(b, b + 513)))
    v.inode(v.orphans, 4, "<I", 513 * BLOCK)
    v.inode(v.orphans, 52, "<IHHI", 0, 513, 0, start)


def _first(v, name):
    return v.runs(v.ino[name])[0][2]


NAMES = "/names"
REFUSED, READ_ONLY = "refused", "read-only"
# Words of the driver on several rows.
OUT = "has a block out of range"
INSIDE = "the attributes inside it are malformed"

# The rows: a name, the change of the volume, what comes of it, and words of
# the driver. What comes is REFUSED for the mount, READ_ONLY for a volume that
# is only read, a path that answers an error while all others are whole, or a
# path behind a `~`, which reads whole and may refuse a change; or nothing. It
# is a pair when it differs without checksums and with them, and so are the
# words.
BREAKS = [
    ("nothing", lambda v: None, "", ""),
    # The volume's own blocks, and the sizes.
    ("descriptors of 2,048 bytes", lambda v: v.super(254, "<H", 2048), REFUSED, "descriptor size"),
    ("descriptors of 48 bytes", lambda v: v.super(254, "<H", 48), REFUSED, "descriptor size"),
    ("2^64 blocks", lambda v: v.super(336, "<I", 0xFFFFFFFF), REFUSED, "block count"),
    ("2^63 groups in a flexible one", lambda v: v.super(372, "<B", 63), "", ""),
    ("a block bitmap in another group's inodes",
     lambda v: v.group(3, 0, "<I", v.u32(v.desc(1) + 8) + 1), REFUSED, "two tables"),
    ("an inode table in the journal", lambda v: v.group(3, 8, "<I", v.runs(JOURNAL)[0][2] + 9),
     READ_ONLY, "a journal whose map cannot be read"),
    ("an inode bitmap past the end", lambda v: v.group(3, 4, "<I", SIZE // BLOCK), REFUSED,
     "group 3"),
    ("a file on the superblock", _on(lambda v: 1), "/flat", OUT),
    ("a file on a backup's descriptors", _on(lambda v: 1 + v.per_group + 1), "/flat", OUT),
    ("a file on another group's bitmap", _on(lambda v: v.u32(v.desc(2))), "/flat", OUT),
    ("a file on an inode table", _on(lambda v: v.u32(v.desc(2) + 8)), "/flat", OUT),
    ("a file in the journal", _on(lambda v: v.runs(JOURNAL)[0][2] + 5), "/flat", OUT),
    ("a file in the orphan file", _on(lambda v: v.runs(v.orphans)[0][2]), "/flat", OUT),
    ("a file past the volume", _on(lambda v: SIZE // BLOCK - 1), "/flat", OUT),
    ("a directory on an inode table",
     lambda v: _extent(v, NAMES, 0, 0, v.runs(v.ino[NAMES])[0][1], v.u32(v.desc(2) + 8)), NAMES,
     OUT),
    ("attributes on a bitmap", lambda v: v.inode(v.ino["/attrs"], 104, "<I", v.u32(v.desc(2))),
     "/attrs", "is out of range"),
    # The journal, without which a volume is only read.
    ("the journal is a user's file", lambda v: v.super(224, "<I", v.ino["/whole/large"]),
     READ_ONLY + " /whole/large", "a wrong length"),
    ("the journal is a directory", lambda v: v.super(224, "<I", v.ino["/whole/below"]),
     READ_ONLY + " /whole/below", "no regular file"),
    ("the journal has no name", lambda v: v.inode(JOURNAL, 26, "<H", 0), READ_ONLY,
     "a removed file"),
    ("the journal has a hole", _journal_run(first=1), READ_ONLY, "with a hole"),
    ("the journal is unwritten", _journal_run(unwritten=True), READ_ONLY, "an unwritten block"),
    ("the journal is on a table", _journal_run(start=lambda v: v.u32(v.desc(2) + 8)), READ_ONLY,
     "a journal whose map cannot be read"),
    ("the journal has blocks twice", _twice, READ_ONLY, "a block twice"),
    ("a journal of other blocks", lambda v: v.journal(12, ">I", 4096), READ_ONLY,
     "another block size"),
    ("a journal of 512 blocks", lambda v: v.journal(16, ">I", 512), READ_ONLY, "a wrong length"),
    ("a journal longer than its file", lambda v: v.journal(16, ">I", 1 << 30), READ_ONLY,
     "a wrong length"),
    ("a journal that begins at 0", lambda v: v.journal(20, ">I", 0), READ_ONLY, "a wrong length"),
    ("a log that begins past the journal", lambda v: v.journal(28, ">I", 1 << 20), READ_ONLY,
     "starts outside itself"),
    ("a journal of two users", lambda v: v.journal(64, ">I", 2), READ_ONLY,
     "more than one volume"),
    ("a journal of an unknown feature", lambda v: v.journal(40, ">I", 0x8000), READ_ONLY,
     "unknown features"),
    ("a journal of two kinds of checksum", lambda v: v.journal(40, ">I", 0x18), READ_ONLY,
     "two kinds of checksum"),
    # The replay, whose first transaction counts when its commit is there.
    ("a replay",
     lambda v: v.replay(_first(v, "/whole"), v.b[_first(v, "/whole") * BLOCK:][:BLOCK]), "",
     "replayed: 1 transactions, 1 blocks"),
    ("a replay past the volume", lambda v: v.replay(SIZE // BLOCK, bytes(BLOCK)), REFUSED,
     "writes outside its volume"),
    ("a replay past 2^32", lambda v: v.replay(1 << 32 | 700, bytes(BLOCK)), REFUSED,
     "writes outside its volume"),
    ("a replay into the journal", lambda v: v.replay(v.runs(JOURNAL)[0][2], bytes(BLOCK)), REFUSED,
     "writes over itself"),
    ("a list of tags with no end", lambda v: v.replay(700, bytes(BLOCK), flags=0), "",
     "replayed: 0 transactions"),
    ("tags to the end of their block",
     lambda v: v.replay(700, bytes(BLOCK), flags=0, more=31 if v.sealed else 35), REFUSED,
     "writes outside its volume"),
    ("revokes past their block",
     lambda v: v.replay(_first(v, "/whole"), bytes(BLOCK), (9,), 1 << 20), REFUSED,
     "a revoke block with a wrong count"),
    # The orphans.
    ("orphans in a circle", _cycle, "", "cut to their size"),
    ("an orphan past the inodes", lambda v: v.super(232, "<I", 1 << 30), "",
     "not a file's number"),
    ("an orphan file of 513 blocks", _long_orphans, REFUSED, "is not one"),
    ("an orphan file with no mark", lambda v: v.orphan(1, -8, "<I", 7), REFUSED, "bad magic"),
    ("an orphan file that names the root",
     lambda v: (v.orphan(0, 0, "<I", ROOT), v.super(100, "<I", v.u32(SUPER + 100) | 0x10000)), "",
     "not a file's number"),
    # The trees.
    ("a tree of 6 levels", lambda v: v.node(v.ino["/tree"], 0, 6, "<H", 6), "/tree",
     "too many levels"),
    ("a level that does not fall", lambda v: v.node(v.ino["/tree"], 1, 6, "<H", 2), "/tree",
     "not its parent's less one"),
    ("more entries than a node has room", lambda v: v.node(v.ino["/tree"], 0, 2, "<H", 5), "/tree",
     "more entries than room"),
    ("a node with more room than its block", lambda v: v.inode(v.ino["/flat"], 44, "<H", 340),
     "/flat", "a room that is not its own"),
    ("a node with nothing in it", lambda v: v.node(v.ino["/tree"], 1, 2, "<H", 0), "/tree",
     "has no child"),
    ("extents out of order", lambda v: _extent(v, "/flat", 1, 30, 4, _first(v, "/flat") + 4),
     "/flat", "out of order"),
    ("extents over each other", lambda v: _extent(v, "/flat", 0, 0, 9, _first(v, "/flat")),
     "/flat", "out of order"),
    ("an extent past block 2^32 of its file",
     lambda v: _extent(v, "/flat", 2, 0xFFFFFFFE, 4, _first(v, "/flat")), "/flat",
     "past a file's end"),
    ("a node that begins before its parent says",
     lambda v: v.node(v.ino["/tree"], 0, 12, "<I", 3), "/tree", "not its parent's"),
    ("an extent of no blocks", lambda v: _extent(v, "/flat", 1, 8, 0, _first(v, "/flat") + 4),
     "/flat", "an extent of no block"),
    ("a tree with no magic", lambda v: v.node(v.ino["/tree"], 1, 0, "<H", 0xF30B), "/tree",
     "no magic number"),
    # The index of a directory, without which its names are still found, and
    # with checksums none is added, as Linux's `ext4_add_entry` has it. An index
    # block's checksum is over the entries it counts, behind the room it says.
    ("an index of 3 levels", lambda v: v.index(v.ino[NAMES], 0, 30, "<B", 3), ("", "~" + NAMES),
     "of an unknown kind"),
    ("an index of an unknown hash", lambda v: v.index(v.ino[NAMES], 0, 28, "<B", 9), ("", "~" + NAMES),
     "of an unknown kind"),
    ("an index with more entries than room", lambda v: v.index(v.ino[NAMES], 0, 34, "<H", 200),
     ("", NAMES), ("a wrong count", "no place for a checksum")),
    ("an index of another room", lambda v: v.index(v.ino[NAMES], 0, 32, "<H", 100), ("", NAMES),
     ("a wrong count", "bad checksum")),
    ("an index that names itself", lambda v: v.index(v.ino[NAMES], 0, 36, "<I", 0), ("", "~" + NAMES),
     "past its end"),
    ("an index block below itself",
     lambda v: v.index(v.ino[NAMES], v.lower(NAMES), 20, "<I", v.lower(NAMES)), "~" + NAMES,
     "is below itself"),
    ("a short '..' before an index", lambda v: v.index(v.ino[NAMES], 0, 16, "<H", 12), NAMES,
     ("does not begin with '.' and '..'", "no place for a checksum")),
    # The attributes inside the inode, and in their block.
    ("a value past the inode", lambda v: v.value(v.ino["/attrs"], 4 + 2, "<H", 900), "/attrs",
     INSIDE),
    ("a name past the inode", lambda v: v.value(v.ino["/attrs"], 4, "<B", 255), "/attrs", INSIDE),
    ("a value of 4 GiB", lambda v: v.value(v.ino["/attrs"], 4 + 8, "<I", 0xFFFFFFF0), "/attrs",
     INSIDE),
    ("two values over each other",
     lambda v: v.value(v.ino["/attrs"], 4 + 2, "<H", v.second("/attrs")), "/attrs", INSIDE),
    ("a value past its block", lambda v: v.value(v.ino["/attrs"], -(32 + 2), "<H", 1020), "/attrs",
     "is malformed"),
]


class Named(Image):
    """An image whose files have names: `ino` is the inode of each path."""

    def __init__(self, data, ino):
        super().__init__(data)
        self.ino = ino

    def lower(self, name):
        """The block of the directory that the first entry of its index names."""
        return self.u32(self.block(self.ino[name], 0) + 36)

    def second(self, name):
        """Where the value of the second attribute inside the inode is."""
        at = self.slot(self.ino[name]) + 128 + self.u16(self.slot(self.ino[name]) + 128) + 4
        return self.u16(at + (16 + self.b[at] + 3 & ~3) + 2)


def make_base(run, work, sealed, uuid):
    """Make the whole volume that the rows break, with checksums or without."""
    top, path = os.path.join(work, "tree"), os.path.join(work, "base%d" % sealed)
    if not os.path.isdir(top):
        make_tree(top)
    run(["mke2fs", "-q", "-F", "-t", "ext4", "-O", FEATURES + (SEALED if sealed else ""), "-b",
         str(BLOCK), "-I", "256", "-N", "512", "-g", "2048", "-G", "4", "-J", "size=1", "-U", uuid,
         "-E", "nodiscard,root_owner=0:0,lazy_itable_init=0,hash_seed=" + uuid, "-d", top, path,
         "%dM" % MIB])
    large = os.path.join(work, "large")
    with open(large, "wb") as f:
        f.write(b"value." * 100)
    run(["debugfs", "-w", "-R", "ea_set /attrs user.small little", path])
    run(["debugfs", "-w", "-R", "ea_set /attrs user.other another", path])
    run(["debugfs", "-w", "-R", "ea_set -f %s /attrs user.large" % large, path])
    said = subprocess.run(["e2fsck", "-fyD", path], stdout=subprocess.PIPE, check=False,
                          stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL="C"))
    if said.returncode > 1:
        raise ValueError(said.stdout.decode("latin-1"))
    run(["e2fsck", "-fn", path])
    ino = {}
    for name in ("/whole", "/whole/one", "/whole/large", "/whole/below", "/whole/below/holes",
                 "/flat", "/tree", "/attrs", NAMES):
        said = run(["debugfs", "-R", "stat " + name, path])
        ino[name] = int(re.search(r"Inode: (\d+)", said)[1])
    with open(path, "rb") as f:
        v = Named(f.read(), ino)
    if v.nodes(ino["/tree"])[0][1] != 2 or v.b[v.block(ino[NAMES], 0) + 30] != 1:
        raise ValueError("the tree or the index has not the levels the rows break")
    return v


def room():
    """The most MiB the directory of the case takes: a volume, most of whose
    blocks are holes, for each row twice, and the disks of the lines."""
    return len(BREAKS) * 2 * MIB // 2


class Row:
    """One volume: its row of BREAKS, what it was, and what the guest saw."""

    def __init__(self, row, base):
        self.name, change = row[:2]
        comes, self.words = (x if isinstance(x, str) else x[base.sealed] for x in row[2:])
        comes = comes.split()
        self.wants = comes[0] if comes and comes[0] in (REFUSED, READ_ONLY) else "writable"
        paths = [word for word in comes if word not in (REFUSED, READ_ONLY)]
        # The path that answers errors, and the one that may refuse a change.
        self.bad = next((path for path in paths if path[0] == "/"), None)
        self.stiff = next((path[1:] for path in paths if path[0] == "~"), self.bad)
        self.title = "%s, %s checksums" % (self.name, "with" if base.sealed else "without")
        self.base, self.now = base, Named(bytes(base.b), base.ino)
        change(self.now)
        self.lines = {"first": {}, "second": {}, "work": {}}
        self.said = ""

    def seen(self, when, path, what):
        """The outcome of `what` on `path`, or None."""
        return self.lines[when].get((path, what))

    def files(self, when):
        """What a look saw of each path: {path: {what: outcome}}, without the
        mount and its end."""
        out = {}
        for (path, what), end in self.lines[when].items():
            if not path.startswith("/dev/"):
                out.setdefault(path[len("/v"):] or "/", {})[what] = end
        return out

    def state(self, when):
        """The mount's outcome: refused, read-only, writable."""
        return next((end for (path, what), end in self.lines[when].items() if what == "is"),
                    REFUSED)

    def below(self, path):
        """Whether `path` is the one that answers errors, or below it."""
        return self.bad is not None and (path + "/").startswith(self.bad + "/")

    def judge(self, whole, after):
        """The faults of the row: `whole` is the row nothing was broken in, and
        `after` the bytes of the volume that the guest left."""
        state, usual = self.state("first"), whole.state("first")
        want = usual if self.wants == "writable" else self.wants
        if state != want:
            return ["the mount is %s and not %s: %s" % (state, want, self.said.strip()[-300:])]
        faults = []
        # A volume that the driver only reads for its features has other words.
        if usual == "writable" and self.words not in self.said:
            faults.append("the driver does not say %r: %s"
                          % (self.words, self.said.strip()[-300:]))
        if state != REFUSED:
            faults += self.files_wrong(whole) + self.work_wrong(state)
        return faults + self.bytes_wrong(state, after)

    def files_wrong(self, whole):
        """The faults in what the two looks saw, held against `whole`'s."""
        faults = []
        good, seen, again = whole.files("first"), self.files("first"), self.files("second")
        if self.bad and not any(re.match("E[A-Z]", end)
                                for end in seen.get(self.bad, {}).values()):
            faults.append("%s answers no error: %s" % (self.bad, seen.get(self.bad)))
        for path in sorted(good.keys() | seen.keys()):
            one, two = seen.get(path), good.get(path)
            if self.bad and path == (os.path.dirname(self.bad) or "/") and \
                    "stat" in seen.get(self.bad, {}):
                # Its directory has the name, which cannot be looked up.
                one, two = one["names"].split(",")[:2], [two["names"].split(",")[0], "1"]
            if one != two and not self.below(path):
                faults.append("%s is %s and not %s" % (path, one, two))
        for path in good:
            if path.startswith("/whole") and again.get(path) != seen.get(path):
                faults.append("%s is %s after the work and was %s"
                              % (path, again.get(path), seen.get(path)))
        return faults

    def work_wrong(self, state):
        """The faults in what the work was answered, and the ends of the mounts."""
        faults = ["the %s mount has no end" % when for when in ("first", "second")
                  if self.seen(when, self.dev, "unmount") != "ok"]
        # A sync has nothing to do on a volume that is only read.
        right = ("ok",) if state == "writable" else ("ok", "EROFS", "ENOENT")
        for path, answers in self.files("work").items():
            wrong = {what: end for what, end in answers.items() if end not in right}
            if wrong and path != self.stiff and not self.below(path):
                faults.append("%s answers the work with %s" % (path, wrong))
        return faults

    def bytes_wrong(self, state, after):
        """The faults in the bytes `after` that the guest left."""
        base, faults = self.base, []
        end = Named(after, base.ino)
        if state in (REFUSED, READ_ONLY):
            other = [k for k in range(2, SIZE // BLOCK)
                     if after[k * BLOCK:(k + 1) * BLOCK] != self.now.b[k * BLOCK:(k + 1) * BLOCK]]
            if "journal: replayed" in self.said:
                # The journal's superblock says that it is empty.
                other = [k for k in other if k * BLOCK != self.now.block(JOURNAL, 0)]
            if other:
                faults.append("%s, and blocks were written: %s" % (state, other[:8]))
            return faults
        files = set()
        for name in ("/whole", "/whole/one", "/whole/large", "/whole/below/holes"):
            files |= base.blocks_of(base.ino[name])
        lost = (files | base.own()) - end.used()
        if lost and self.now.used() >= files | base.own():
            faults.append("blocks in use were given back: %s" % sorted(lost)[:8])
        other = [k for k in sorted(files)
                 if after[k * BLOCK:(k + 1) * BLOCK] != base.b[k * BLOCK:(k + 1) * BLOCK]]
        if other:
            faults.append("blocks of whole files were written: %s" % other[:8])
        return faults


def boot_rows(rows, work, how, boot, run):
    """Boot Rach2 for the volumes `rows`, and give each what was seen of it and
    the bytes the guest left."""
    disks = []
    for at in range(0, len(rows), PARTS):
        disks.append(os.path.join(work, "disk%d" % (at // PARTS)))
        with open(disks[-1], "wb") as f:
            f.truncate((2 + PARTS * MIB) << 20)
        partitions(disks[-1], PARTS, MIB)
        with open(disks[-1], "r+b") as f:
            for k, row in enumerate(rows[at:at + PARTS]):
                row.dev = "/dev/disk%dp%d" % (at // PARTS, k + 1)
                for block in range(0, SIZE, 4096):
                    if any(row.now.b[block:block + 4096]):
                        f.seek(((1 + k * MIB) << 20) + block)
                        f.write(row.now.b[block:block + 4096])
    paper = os.path.join(work, "paper")
    with open(paper, "wb") as f:
        f.truncate(16 << 20)
    run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-O", "none", "-N", "16", paper])
    boot(work, how, "rach2", "cut.load=damage cut.fs=ext4 cut.volumes=%d%s"
         % (len(rows), how["words"]), disks + [paper])
    with open(os.path.join(work, "console"), encoding="latin-1") as f:
        said = f.read().replace("\r", "")
    text = run(["debugfs", "-R", "cat look", paper])
    if not text.endswith("\nend\n"):
        raise ValueError("the guest did not end its look")
    for part, console in zip(re.split(r"^volume ", text, flags=re.M)[1:],
                             re.split(r"ext2cut: volume ", said)[1:]):
        lines = part.split("\n")
        row = rows[int(lines[0])]
        row.said = "\n".join(console.split("\n")[1:])
        for line in lines[1:-1]:
            word = line.split(" ", 3)
            if len(word) == 4:
                row.lines[word[0]][(word[1], word[2])] = \
                    word[3] if word[2] in ("file", "names", "is") else \
                    errno.errorcode[int(word[3])] if word[3] != "0" else "ok"
    after = []
    for k in range(len(rows)):
        with open(disks[k // PARTS], "rb") as f:
            f.seek((1 + k % PARTS * MIB) << 20)
            after.append(f.read(SIZE))
    return after


def run_damage(work, how, boot, run, failed, uuid):
    """Run the case in the directory `work`, with the arguments of
    `trees.run_trees`."""
    rows = []
    for sealed in (0, 1):
        base = make_base(run, work, sealed, uuid)
        rows += [Row(row, base) for row in BREAKS
                 if not how["only"] or row[0] in ("nothing",) + tuple(how["only"].split(","))]
    parts = [rows[k:k + 2 * PARTS] for k in range(0, len(rows), 2 * PARTS)]
    faults, after = [], {}
    with concurrent.futures.ThreadPoolExecutor(max(1, how["jobs"])) as pool:
        ends = []
        for k, part in enumerate(parts):
            own = os.path.join(work, "guest%d" % k)
            os.mkdir(own)
            ends.append(pool.submit(boot_rows, part, own, how, boot, run))
        for part, end in zip(parts, ends):
            try:
                after.update(zip((r.title for r in part), end.result()))
            except (failed, ValueError) as why:
                faults.append("%s to %s: %s" % (part[0].title, part[-1].title, why))
    for row in rows:
        whole = next(r for r in rows if r.name == "nothing" and r.base is row.base)
        if row.title in after:
            found = row.judge(whole, after[row.title])
            faults += ["%s: %s" % (row.title, why) for why in found]
            print("  ext4: %s: %s%s" % (row.title, row.state("first"),
                                       ", wrong" if found else ""), flush=True)
    for fault in faults:
        print("  ext4: fault: " + fault[:600], flush=True)
    if faults:
        raise failed("%d faults, the first: %s" % (len(faults), faults[0][:300]))
