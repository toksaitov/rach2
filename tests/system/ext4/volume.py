"""volume.py: read a volume of ext3 or ext4 after a power cut, for cuts.py.

The reader is ../ext2cut/replay.py's, which knows the files of the loads, with
what ext4 adds: descriptors of 64 bytes, block numbers past 32 bits, extent
trees with unwritten extents, attributes inside the inode, and the two forms
of the list of orphans. A hashed directory is read as the plain one its
blocks also are. The reader writes nothing; `mended` has e2fsck end a volume's
orphans and says what else it had to mend, and `refused` asks the host's own.
"""

import os
import re
import struct
import subprocess

import replay

RECOVER = 0x4
EXTENTS = 0x40
WIDE = 0x80
HAS_JOURNAL = 0x4
ORPHAN_FILE = 0x1000
METADATA_CSUM = 0x400
ORPHAN_PRESENT = 0x10000
# The flag of an inode whose map is an extent tree, that tree's magic, and the
# length from which an extent counts as unwritten.
EXTENTS_FL = 0x80000
EXTENT_MAGIC = 0xF30A
EXTENT_MOST = 32768
ATTRIBUTES = 0xEA020000
ORPHAN_MAGIC = 0x0B10CA04
# The lines of e2fsck that say no fault, and those that end an orphan. The
# clock of a guest begins at a whole second and may be ahead of the host's by
# less than one, so that a mount just made lies in the future.
QUIET = re.compile(r"|e2fsck 1\..*|Pass \d.*|\S+: recovering journal|"
                   r"Superblock last (?:mount|write) time is in the future\.|"
                   r"\t\(by less than a day, .*\)|"
                   r"\S+: \d+/\d+ files \(.*\), \d+/\d+ blocks|"
                   r"\S+: \*+ FILE SYSTEM WAS MODIFIED \*+|\S+: clean, .*")
TOTALS = re.compile(r"^Free (?:blocks|inodes) count wrong \(\d+, counted=\d+\)\.\nFix\? yes\n",
                    re.M)
# e2fsck is the one that the images hold, since the hosts' has the faults that
# vendor/e2fsprogs/patches mends.
E2FSCK = os.path.join(os.path.abspath(__file__).rsplit(os.sep, 4)[0],
                      "build/x86_64/vendor/e2fsprogs/e2fsck")
ORPHAN = re.compile(r"(?:\S+: )?(?:Clearing|Truncating) orphaned inode (\d+) \(.*\)")


def tool(*argv):
    """Run a program of e2fsprogs; its status and output."""
    env = dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null")
    p = subprocess.run(argv, stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, check=False)
    return p.returncode, p.stdout.decode("latin-1")


def mended(path, orphans):
    """End the inodes `orphans` of the replayed volume in the file `path` by
    e2fsck -f; return the faults, each line in which it mends anything else but
    the superblock's two totals. Its status alone would not tell, and with -p
    it mends a bitmap without a word."""
    status, said = tool(E2FSCK, "-fy", "-E", "no_optimize_extents", path)
    faults = []
    for line in TOTALS.sub("", said).splitlines():
        m = ORPHAN.fullmatch(line)
        if not (m and int(m.group(1)) in orphans or QUIET.fullmatch(line)):
            faults.append("e2fsck: " + line)
    if status not in (0, 1):
        faults.append("e2fsck -fy exits %d" % status)
    return faults


def refused(path):
    """What the host's own e2fsck -f, which has none of the patches of
    vendor/e2fsprogs, finds wrong with the volume in the file `path`, whose
    orphans are ended. It changes nothing."""
    status, said = tool("e2fsck", "-fn", "-E", "no_optimize_extents", path)
    faults = ["the host's e2fsck: " + line for line in said.splitlines()
              if not QUIET.fullmatch(line)]
    if status != 0:
        faults.append("the host's e2fsck -fn exits %d" % status)
    return faults


def crc32c(crc, data):
    """The CRC-32C of `data` after `crc`, with no final inversion, as ext4
    stores it. It is slow, and meant for superblocks."""
    for byte in data:
        crc = crc >> 8 ^ CRC32C[(crc ^ byte) & 0xFF]
    return crc


def _table():
    out = []
    for n in range(256):
        for _ in range(8):
            n = n >> 1 ^ (0x82F63B78 if n & 1 else 0)
        out.append(n)
    return out


CRC32C = _table()


class Volume(replay.Volume):
    """The geometry of an ext2, ext3 or ext4 volume, and the fields of its
    superblock that a mount after a cut goes by."""

    def __init__(self, img):
        super().__init__(img)
        sb = img[1024:2048]
        self.compat, self.incompat, self.ro_compat = struct.unpack_from("<III", sb, 92)
        self.state = struct.unpack_from("<H", sb, 58)[0]
        self.journal, _, self.last_orphan = struct.unpack_from("<III", sb, 224)
        self.orphan_file = struct.unpack_from("<I", sb, 640)[0]
        wide = self.incompat & WIDE != 0
        self.dsize = struct.unpack_from("<H", sb, 254)[0] if wide else 32
        if wide:
            self.blocks |= struct.unpack_from("<I", sb, 336)[0] << 32
        self.groups = []
        for g in range((self.blocks - self.first + self.bpg - 1) // self.bpg):
            at = (self.first + 1) * self.bsize + self.dsize * g
            low = struct.unpack_from("<III", img, at)
            high = struct.unpack_from("<III", img, at + 32) if self.dsize >= 64 else (0, 0, 0)
            self.groups.append(tuple(l | h << 32 for l, h in zip(low, high)))

    @property
    def recover(self):
        """Whether the superblock says that the journal has to be replayed."""
        return self.incompat & RECOVER != 0


class Extents(tuple):
    """The 15 words of an inode's map that hold the root of an extent tree and
    not block pointers."""


class Reader(replay.Reader):
    """Reads the names and files of an ext3 or ext4 volume. A block that a
    file's map names as written and that holds nothing but zeros is a fault
    too: no load writes such a block, so its data did not come before its
    map.

    Linux leaves more than the rules allow in two ways, and only a volume it
    wrote may show them. With `linux`, bytes that a file never synced got at
    its end, in a block it had, may read as zeros below its new size: a commit
    waits for the data of new blocks alone (ext4_map_blocks). With `late`, a
    file never synced whose blocks are all unwritten yet counts as empty: a
    commit does not wait for the data of such blocks, though it has their
    size."""

    def __init__(self, img, vol, group=replay.GROUP, moved=frozenset(), linux=False, late=False,
                 zeroed=False):
        super().__init__(img, vol, group, moved)
        self.zeroed = zeroed
        self.linux = linux
        self.late = late

    def expect(self, path):
        want = super().expect(path)
        if self.linux and replay.CLOSED_LOG.fullmatch(path):
            want.append(want[0] + bytes(len(want[1]) - len(want[0])))
        return want

    def inode(self, ino):
        node = super().inode(ino)
        if node is None:
            return None
        mode, size, links, ptrs, blocks, acl = node
        at = self.place(ino)
        if struct.unpack_from("<I", self.img, at + 32)[0] & EXTENTS_FL:
            ptrs = Extents(ptrs)
        blocks |= struct.unpack_from("<H", self.img, at + 116)[0] << 32
        acl |= struct.unpack_from("<H", self.img, at + 118)[0] << 32
        if self.late and mode & 0xF000 == 0x8000 and isinstance(ptrs, Extents) and size != 0 and \
                ptrs[1] & 0xFFFF0000 == 0 and not self.mapped(ptrs, size) and \
                any(fresh and first * self.vol.bsize < size
                    for first, _, _, fresh in self.runs(ptrs)):
            size = 0
        return mode, size, links, ptrs, blocks, acl

    def place(self, ino):
        """Where inode `ino` begins on the volume, in bytes."""
        v = self.vol
        g, k = divmod(ino - 1, v.ipg)
        return v.groups[g][2] * v.bsize + k * v.isize

    def runs(self, ptrs, own=None):
        """The extents of the tree whose root is `ptrs`, in order, each (first
        block in the file, first on the volume, count, whether unwritten); the
        tree's own blocks go to the list `own`. Raise ValueError for a tree no
        driver writes."""
        out = []
        todo = [(struct.pack("<15I", *ptrs), None)]
        while todo:
            node, depth = todo.pop()
            magic, count, room, level = struct.unpack_from("<HHHH", node, 0)
            if magic != EXTENT_MAGIC or count > room or 12 + 12 * room > len(node) or level > 5:
                raise ValueError("an extent tree has a bad node")
            if depth is not None and level != depth - 1:
                raise ValueError("an extent tree has a node of depth %d below one of %d"
                                 % (level, depth))
            below = []
            for k in range(count):
                if level == 0:
                    first, length, high, low = struct.unpack_from("<IHHI", node, 12 + 12 * k)
                    fresh = length > EXTENT_MOST
                    out.append((first, high << 32 | low, length - EXTENT_MOST * fresh, fresh))
                else:
                    _, low, high = struct.unpack_from("<IIH", node, 12 + 12 * k)
                    below.append(high << 32 | low)
            if own is not None:
                own += below
            todo += [(self.block(b), level) for b in reversed(below)]
        end = 0
        for first, _, length, _ in out:
            if first < end or length == 0:
                raise ValueError("an extent tree has extents out of order")
            end = first + length
        return out

    def mapped(self, ptrs, size):
        if not isinstance(ptrs, Extents):
            return super().mapped(ptrs, size)
        need = (size + self.vol.bsize - 1) // self.vol.bsize
        out = {}
        for first, start, length, fresh in self.runs(ptrs):
            if not fresh:
                for n in range(first, min(first + length, need)):
                    out[n] = start + n - first
        return out

    def target(self, node):
        size, ptrs, blocks, acl = node[1], node[3], node[4], node[5]
        if blocks - (self.vol.bsize // 512 if acl else 0) == 0:
            return struct.pack("<15I", *ptrs)[:size]
        return self.data(ptrs, size)

    def attributes(self, acl):
        """The attributes of the block `acl`, or, when `acl` is a pair of the
        word inode and its number, of the room behind that inode's fields."""
        if not isinstance(acl, tuple):
            return super().attributes(acl)
        at = self.place(acl[1])
        extra = struct.unpack_from("<H", self.img, at + 128)[0] if self.vol.isize > 128 else 0
        room = self.img[at + 128 + extra:at + self.vol.isize]
        if self.vol.isize <= 128 or len(room) < 8 or \
                struct.unpack_from("<I", room, 0)[0] != ATTRIBUTES:
            return []
        room = room[4:]
        out = []
        at = 0
        while at + 16 <= len(room) and struct.unpack_from("<I", room, at)[0] != 0:
            n, index, offs, _, size = struct.unpack_from("<BBHII", room, at)
            if offs + size > len(room):
                raise ValueError("inode %d has an attribute's value past its end" % acl[1])
            name = room[at + 16:at + 16 + n].decode("latin-1")
            out.append(("%d:%s" % (index, name), room[offs:offs + size]))
            at += (16 + n + 3) & ~3
        return out

    def walk(self, ino=2, path=""):
        found = super().walk(ino, path)
        if ino != 2:
            return found
        for p, (child, size, _, _) in sorted(found.items()):
            last = replay.OPS_NAME.fullmatch(p.rsplit("/", 1)[1])
            own = last.group(1) if last and p.count("/") > 1 else None
            self.check_attributes(p, child, ("inode", child), own)
            node = self.inode(child)
            if node[0] & 0xF000 != 0x8000 or p in replay.LARGE_SIZES:
                continue
            for n, b in self.mapped(node[3], size).items():
                block = self.block(b)
                if not self.zeroed and block.count(0) == len(block):
                    self.faults.append("%s, inode %d: block %d of the volume, its block %d, holds "
                                       "zeros that nothing wrote" % (p, child, b, n))
        return found

    def orphans(self):
        """The inodes on the volume's list of orphans and in its orphan file.
        Raise ValueError for a list that does not end."""
        v = self.vol
        out = []
        ino = v.last_orphan
        while ino != 0:
            if ino in out or ino > v.inodes:
                raise ValueError("the list of orphans does not end: %s, %d" % (out[-8:], ino))
            out.append(ino)
            ino = struct.unpack_from("<I", self.img, self.place(ino) + 20)[0]
        if v.compat & ORPHAN_FILE and v.ro_compat & ORPHAN_PRESENT:
            _, size, _, ptrs, _, _ = self.inode(v.orphan_file)
            for b in self.mapped(ptrs, size).values():
                block = self.block(b)
                if struct.unpack_from("<I", block, v.bsize - 8)[0] != ORPHAN_MAGIC:
                    raise ValueError("block %d of the orphan file has no magic" % b)
                out += [n for n in struct.unpack_from("<%dI" % (v.bsize // 4 - 2), block) if n]
        return out
