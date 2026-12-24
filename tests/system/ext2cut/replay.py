#!/usr/bin/env python3
"""replay.py: cut the power at points of a logged run of the ext2cut load.

A run directory, which check.py makes, holds base.img, the volume as it was
before the run; disk.img, the volume after it; log, every write and flush the
guest sent the disk, in the format of Linux's dm-log-writes as QEMU's
blklogwrites driver writes it; and notes, the lines in which the guest said a
file or a symbolic link was synced, with its size and the digest of its bytes,
or was about to change, go or move to another name, or a directory was about
to move or to go, the last with its inode and generation, each with the size
the log had when the host read the line; and case, the case's words and
shape, from which the replay takes the tree's directories to a directory, by
its last `cut.group=`.

A cut at entry C of the log keeps every write before the last flush F before
C, and of the writes between F and C each with a chance drawn for the cut, as
a disk with a volatile cache keeps them when its power is cut: what a flush
answered is on the medium, and of what came after it any part may be. A write
of several blocks counts as one write of each, since a disk may keep a part of
it. The cuts are taken at each flush, just before it and a few writes after
it, and at a random point between flushes, all from one seed, which is
printed. With `--kills`, a cut after each write the guest sent also keeps
every write before it, as a stop of the kernel or a kill of QEMU leaves the
disk, and one inside a write of several blocks keeps the first of them, as
many as the seed says.

The volume each cut leaves is judged by e2fsck -fn and by reading it here:
e2fsck must finish and may find only what ext2.Readme.md allows after a stop,
counts and bitmaps above what is used and inodes no name reaches, but none
that a flush named unless its removal may have begun: for a directory, from
the guest's note before it on; for any other inode, when no later flush names
it. Every file the load named holds its own bytes or none, every symbolic link
its own target and every attribute its own value; and every file synced before
the cut is there with its bytes. A file is synced before the cut when the
entry that held its flush is before C, which the size of the log at its note
bounds, and its change had not begun, which the size at the note before the
change bounds, since the guest waits for the host's answer there. A synced
file that moves, by rename or by the removal of its other names, must be there
under its old name until its move begins, and from then on under that name or
the new one, until it changes. A rename of a directory that no later sync has
covered at the cut may be on the disk or not, in any order with the others, so
each such path may also be under another name of a directory above it, and the
directory itself under both its names. The tree's load, `moves`, `runtime` and `again` name a file
by its path; ops.c by the first part of its name, which each record of its
bytes, of its target and of its attributes repeats. A file of `saves`, synced
and then saved by renames over it, must be there from its first sync on and
hold one of its generations whole, and its name with `.new` none or one of
them. The file of maps.c must hold in each sector one number of the process
that stores there, or the first words of a number and the rest of the one
before, since a write-back may meet a store; no slot may hold a lower number
than the last whose msync, fsync or fdatasync had returned before the cut; and
the file must end where the load put its end since the last fsync that kept
it. A copy of `copies`, never synced, must hold its own bytes in every
block below its size, since it has no hole.

The replay is checked first: with every write kept, the volume must equal
disk.img. The first failed cut is then made smaller, its kept writes one at a
time, and the writes it drops are tried one at a time back, to name the block
written too early and the block it needed first.

With `--every`, the power goes after each write, and of the writes since the
last flush the cut keeps every one, every one but one, for each of them, the
last alone, and two parts drawn by the seed (`Run.every`). These are writes as
the guest sent them; of one of several blocks two cuts more keep some of the
blocks, with every write before it and alone. With `--mount`, each
volume that a cut leaves and that passes is then mounted writable by KERNEL,
with the root ROOT, in QEMU, so that the kernel's check repairs it, MOUNTS
volumes to a boot (`Mounter`), and judged again: e2fsck -fn may then find
what a stop may leave but no link count other than the names, and the mount
must be writable and end in an unmount. Each of these volumes is copied whole
over a file of DIR, which a disk would write every time, so DIR must then be
in MEMORY where the host has it: copy a directory that check.py kept there
first. A guest that says nothing for SILENCE seconds fails the cuts it mounts,
unless `--patient` leaves the end of a stuck guest to whoever runs the script.

Usage: python3 -I replay.py [--seed S] [--jobs N] [--most M] [--kills | --every]
           [--mount KERNEL ROOT QEMU] [--patient] DIR

The last line is `replay: pass: ...` or `replay: fail: ...`, and the status 0
or 1. The script first refuses io_uring to itself and to every program it
starts (refuse_uring), so that a QEMU of its own runs its main loop on epoll
in a run by hand as under etude.
"""

import bisect
import ctypes
import errno
import mmap
import multiprocessing
import os
import random
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

sys.dont_write_bytecode = True
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "tools/setup"))
import e2fsprogs_path  # noqa: E402  pylint: disable=wrong-import-position

e2fsprogs_path.add()
LOG_FLUSH = 1
LOG_FUA = 2
LOG_DISCARD = 4
LOG_MARK = 8
WRITE_LOG_MAGIC = 0x6A736677736872

# The bytes of a file the load writes, as load.c's `pattern` makes them.
FILE_BYTES = 2500
MIX_BYTES = b"mix\n"
# The directories to a directory, when the load's arguments name no other.
GROUP = 250
# The most bytes of a file of load.c's fill, whose name and line are fill.N.
FILL_BYTES = 1024 * 1024
FILL = re.compile(r"/fill\.(\d+)")
# The digest's chunk, load.c's CHUNK, and the record of ops.c's files.
CHUNK = 4096
RECORD = 32
# What ops.c names: its files, links, symbolic links and directories, a
# letter for the process, a dot and a number in hex, which is the name of
# its bytes, then suffixes.
OPS_NAME = re.compile(r"([a-h]\.[0-9a-f]+)(\.[a-z0-9]+)*")
# An area of ops.c and the directories of its load in it, nested.
OPS_DIRS = r"/(s[01]|p\d)(/[a-h]\.[0-9a-f]+(\.[a-z0-9]+)*)*"
OPS_RECORD = re.compile(rb"([a-h]\.[0-9a-f]{6}) [0-9a-f]{4} ([0-9a-f]{12}) *\n")
SHARED_VALUE = (b"shared " * 40)[:200]
# The access ACL of `turns` of ../ext4/forced.c on the disk: all rights for the
# owner, the group and the mask, none for user 1, and all or none for the
# others.
ACL_VALUES = tuple(struct.pack("<I2H2HI2H2H2H", 1, 1, 7, 2, 0, 1, 4, 7, 16, 7, 32, others)
                   for others in (7, 0))
# The cuts of each kind between two flushes, and the most cuts of a run: a
# run with more flushes than that allows is cut between flushes drawn by the
# seed.
PER_FLUSH = 2
MOST_CUTS = 8000
# The parts of the writes after a flush that `--every` keeps, drawn by the
# seed, at each write, beside the ones it takes whole.
SUBSETS = 2
# The volumes a guest mounts in one boot under `--mount`, each a disk: the
# kernel's DISK_MAX; and the seconds a guest may say nothing before the
# volumes it mounts fail, as check.py's machines do, or None under `--patient`.
MOUNTS = 8
SILENCE = 300
# The file system in the host's memory in which check.py works, on Linux.
MEMORY = "/dev/shm"


# The directories that `moves` of load.c makes, beside those of its things,
# and those of its `places`, which moves its files into PLACES of them.
MOVES_DIRS = r"/old|/new|/new/\d+(/a(/b)?)?|/old/\d+|/new/\d+/a/b/d|/stage|/place|/place/\d+"
PLACES = 40
# The directories that load.c's `runtime` makes, and its files: a synced one's
# old name, its name in the copy of its round, which links COPY_FILES of them,
# and its name outside; and those it makes in a copy and removes, and outside.
RUNTIME_DIRS = r"/base|/out|/run\.\d+(/lib(/d)?)?"
RUNTIME = re.compile(r"/(?:(?:base|out)/|run\.(\d+)/lib/a-file-of-the-runtime-with-a-long-name\.)"
                     r"(\d+)|/(?:run\.(\d+)/lib/n|out/w)\.(\d+)")
COPY_FILES = 120
# The directories and the files of load.c's `again`: a file's name outside the
# directory, the new file that takes an inode; its name in the directory, which
# a second file is given, and the link to file AGAIN_LAST that takes its place
# there; the name of a file renamed to it; and the same of a directory, with
# the file in it.
AGAIN_DIRS = r"/again(/d|/keep|/e(/a-\d{190})?)?"
AGAIN = re.compile(r"/again/(?:(keep/|w\.|t\.|u\.)(\d+)|[de]/([ah])-(\d{190})(/f)?)")
AGAIN_LAST = 999
# The files of load.c's `saves`, and the generations each is saved in after
# its first, SAVE_ROUNDS there.
SAVE = re.compile(r"/save/saved-by-rename\.(\d+)(\.new)?")
SAVE_ROUNDS = 3
# The copies of load.c's `copies`, beside which it saves the first files of
# `saves`; the empty files before them; and the directory it makes there.
COPY = re.compile(r"/save/copy\.(\d)")
COPY_DIRS = r"/save/d\.\d+(/e)?"


# The directories and the files of load.c's `closed`, each file by its number.
CLOSED_DIRS = r"/closed(/old|/to(/d\.\d+)?|/at\.\d+(/new\.\d+(/a(/b)?)?)?)?"
CLOSED = re.compile(r"/closed/(?:(?:old|to)/f\.(\d+)|to/d\.(\d+)/f|"
                    r"at\.\d+/new\.(\d+)(?:/a/b)?/f)")
# Its logs, which grow in the block they have from LOG_BYTES bytes.
CLOSED_LOG = re.compile(r"/closed/old/log\.(\d+)")
LOG_BYTES = 1000

# The repository of load.c's `commits` and all below it, which git judges
# (`Reader.repository`) once the disk has COMMITS_READY: the first commit was
# synced before it.
COMMITS = re.compile(r"/git(/.*)?")
COMMITS_READY = "/ready"


# The file of maps.c's load, whose every sector is a slot of one of its
# SLOT_WRITERS writers below SLOT_PAGES pages and of its ender past them, up to
# TAIL_PAGES pages more: SLOT_WORDS words, each its number in the high half
# and a check of the number and the word's place in the low half.
MAPPED = "/mapped"
SLOT_PAGES = 192
TAIL_PAGES = 16
SLOT_WRITERS = 8
SECTOR = 512
SLOT_WORDS = SECTOR // 4


def moved_from(i):
    """The path of the synced file of thing `i` of load.c's `moves` before
    its move."""
    return "/old/%d%s" % (i, "/f" if i % 6 == 5 else "")


def moved_to(i):
    """Its path after the move."""
    way = i % 6
    return "/new/%d%s%s" % (i, "" if way in (0, 2) else "/a/b", "/d/f" if way == 5 else "/f")


def aliases(paths, back, forth):
    """`paths` and each of them under the other names the directories above
    it may have on the disk: with each rename of `back`, from the newest to
    the oldest, undone, and then each of `forth`, from the oldest to the
    newest, made. A rename is the pair of a directory's paths before and
    after it. Two renames in two directories with no sync between reach the
    disk in either order, so a rename below a directory may land under the
    directory's old name, and a directory renamed after a file left it may
    take the file along while the file's own move is not on the disk. Each
    rename is used once on each path, so the set is finite."""
    out = set(paths)
    for old, new in reversed(back):
        out |= {old + p[len(new):] for p in out if p.startswith(new + "/")}
    for old, new in forth:
        out |= {new + p[len(old):] for p in out if p.startswith(old + "/")}
    return out


def ops_process(path):
    """The letter of the process of ops.c that named the thing at `path`,
    and every directory of ours above it, which that process alone renames
    and syncs, or None for a path of another load."""
    if not re.fullmatch(OPS_DIRS + "/" + OPS_NAME.pattern, path):
        return None
    return path.rsplit("/", 1)[1][0]


def pattern(kind, r, i):
    """The bytes of the load's file of `kind`, round `r` and number `i`."""
    line = ("%s %d %d\n" % (kind, r, i)).encode()
    return (line * (FILE_BYTES // len(line) + 1))[:FILE_BYTES]


# The sizes of load.c's `tails`, and what its files hold at each: cut to
# SIZE_CUT bytes and made longer, a file has zeros past the cut.
SIZE_BLOCK = 4096
SIZE_CUT = 100
SIZE_GROWN = 3000
# The sizes the load's `large` gives its two files, by name: none yet, the
# first's before and after its append, and the second's truncate.
SIZE_LARGE = 1 << 31
LARGE_SIZES = {"/size/big.a": (0, SIZE_LARGE - SIZE_BLOCK, SIZE_LARGE),
               "/size/big.b": (0, SIZE_LARGE + SIZE_LARGE // 2)}


def copy_block(c, k):
    """Block `k` of copy `c` of load.c's `copies`: its record, "copyC K\\n"
    with K in nine hex digits, repeated."""
    return (b"copy%d %09x\n" % (c, k)) * (SIZE_BLOCK // 16)


def sized(i):
    """The list of contents file `i` of the load's `tails` may have: its
    first block, what the cut left, and that made longer by a truncate or by
    a write; or, while the inode on the disk has the first size still, the
    block as the cut or the write left it."""
    kept = b"A" * SIZE_CUT
    zeros = kept + bytes(SIZE_BLOCK - SIZE_CUT)
    written = zeros if i % 2 == 0 else \
        zeros[:SIZE_GROWN - 1] + b"B" + zeros[SIZE_GROWN:]
    return [b"A" * SIZE_BLOCK, kept, written[:SIZE_GROWN], zeros, written]


def slot_word(p, page, j, n):
    """Word `j` of the sector of process `p` of maps.c in page `page` that
    holds number `n`, as its `word_of` makes it."""
    if n == 0:
        return 0
    h = (n * 0x9E3779B1 + page * 0x85EBCA77 + (p * SLOT_WORDS + j) * 0xC2B2AE3D) & 0xFFFFFFFF
    h = (h ^ h >> 15) * 0x2C1B3C6D & 0xFFFFFFFF
    return n << 16 | (h ^ h >> 16) & 0xFFFF


def slot_numbers(p, page, data):
    """The numbers of the first and the last word of the sector `data` of
    process `p` in page `page`, or None when it is not whole. Its words are
    stored from the first on, and a write-back takes the page's write access
    before it copies the page, so a sector holds one number, or some first
    words of a later one than the rest; each word carries its own check."""
    words = struct.unpack("<%dI" % SLOT_WORDS, data)
    first, last = words[0] >> 16, words[-1] >> 16
    n = first
    for j, w in enumerate(words):
        if w >> 16 != n:
            if n == last:
                return None
            n = last
        if w != slot_word(p, page, j, n):
            return None
    return (first, last) if first >= last else None


# What `slot_numbers` said of the sectors of each page a process has read, by
# the page and its bytes: most pages are the same from one cut to the next.
PAGES_READ = {}


class Entry:
    """One entry of the log: a write of `length` bytes at `disk` whose data is
    at `data` in the log, zeros when `data` is None, or a flush."""

    __slots__ = ("flush", "disk", "length", "data", "end")

    def __init__(self, flush, disk, length, data, end):
        self.flush = flush
        self.disk = disk
        self.length = length
        self.data = data
        self.end = end


def parse(path):
    """The entries of the log at `path`, in order, and its sector size."""
    with open(path, "rb") as f:
        log = f.read()
    if len(log) < 32:
        raise ValueError("the log is empty")
    magic, version, _, sector = struct.unpack_from("<QQQI", log, 0)
    if magic != WRITE_LOG_MAGIC or version != 1:
        raise ValueError("the log has no superblock of dm-log-writes")
    entries = []
    at = sector
    while at + 32 <= len(log):
        disk, sectors, flags, _ = struct.unpack_from("<QQQQ", log, at)
        if flags & ~(LOG_FLUSH | LOG_FUA | LOG_DISCARD | LOG_MARK):
            raise ValueError("log entry %d at byte %d has flags 0x%x" % (len(entries), at, flags))
        if flags & LOG_MARK:
            raise ValueError("log entry %d is a mark, which QEMU does not write" % len(entries))
        data = at + sector
        length = sectors * sector
        if flags & LOG_DISCARD:
            # QEMU drops a discard on a volume opened without unmap, so a
            # discard here would be a change of what the guest sees.
            raise ValueError("log entry %d is a discard" % len(entries))
        end = data + length
        if end > len(log):
            raise ValueError("log entry %d runs past the end of the log" % len(entries))
        if flags & LOG_FLUSH:
            if sectors != 0:
                raise ValueError("log entry %d is a flush with data" % len(entries))
            entries.append(Entry(True, 0, 0, None, end))
        elif length != 0:
            entries.append(Entry(False, disk * sector, length, data, end))
        else:
            raise ValueError("log entry %d writes nothing" % len(entries))
        at = end
    return entries, log


def parted(entries, bsize):
    """`entries` with each write of several blocks of `bsize` bytes as one
    write of each block, since a disk that loses its power may keep some of
    them alone. Each part ends in the log where the write ended."""
    out = []
    for e in entries:
        at, end = e.disk, e.disk + e.length
        while at < end:
            n = min(end, (at // bsize + 1) * bsize) - at
            data = None if e.data is None else e.data + at - e.disk
            out.append(Entry(False, at, n, data, e.end))
            at += n
        if e.flush:
            out.append(e)
    return out


def prefix(entries, size):
    """The number of entries that end within the first `size` bytes of the
    log: every entry logged before the host read that size, and maybe more
    that were in flight, ends there."""
    lo, hi = 0, len(entries)
    while lo < hi:
        mid = (lo + hi) // 2
        if entries[mid].end <= size:
            lo = mid + 1
        else:
            hi = mid
    return lo


class Volume:
    """The geometry of an ext2 volume with 4 KiB blocks, read from its
    superblock and descriptors, enough to read the load's files."""

    def __init__(self, img):
        sb = img[1024:2048]
        (self.inodes, self.blocks) = struct.unpack_from("<II", sb, 0)
        self.first = struct.unpack_from("<I", sb, 20)[0]
        self.bsize = 1024 << struct.unpack_from("<I", sb, 24)[0]
        self.bpg = struct.unpack_from("<I", sb, 32)[0]
        self.ipg = struct.unpack_from("<I", sb, 40)[0]
        rev = struct.unpack_from("<I", sb, 76)[0]
        self.isize = struct.unpack_from("<H", sb, 88)[0] if rev >= 1 else 128
        groups = (self.blocks - self.first + self.bpg - 1) // self.bpg
        gdt = (self.first + 1) * self.bsize
        self.groups = [struct.unpack_from("<III", img, gdt + 32 * g) for g in range(groups)]

    def role(self, block):
        """What block `block` of the volume holds, by the volume's layout."""
        if block <= self.first:
            return "the superblock"
        for g, (bb, ib, it) in enumerate(self.groups):
            if block == bb:
                return "the block bitmap of group %d" % g
            if block == ib:
                return "the inode bitmap of group %d" % g
            per = self.bsize // self.isize
            if it <= block < it + (self.ipg + per - 1) // per:
                low = g * self.ipg + (block - it) * per + 1
                return "inode table of group %d, inodes %d-%d" % (g, low, low + per - 1)
        if block <= self.first + 1 + (len(self.groups) * 32 + self.bsize - 1) // self.bsize:
            return "the group descriptors"
        return "a directory, file or reserved block"


def digest_of(chunks, size):
    """The digest load.c's `digest` makes of a file of `size` bytes whose
    chunks, by number, are `chunks`: the CRC-32 over each chunk below the
    size that holds a byte other than zero, its number as 8 bytes
    little-endian and then its bytes up to the size."""
    crc = 0
    for c in sorted(chunks):
        at = c * CHUNK
        if at >= size:
            continue
        data = chunks[c][:min(CHUNK, size - at)]
        if data.count(0) == len(data):
            continue
        crc = zlib.crc32(struct.pack("<Q", c), crc)
        crc = zlib.crc32(data, crc)
    return crc


def ops_value(name, size):
    """The value ops.c gives an attribute of the file whose bytes are named
    `name`, `size` bytes long."""
    unit = ("own %s.%06x " % (name[0], int(name[2:], 16))).encode()
    return (unit * (size // len(unit) + 1))[:size]


def ops_target(name, size):
    """The target ops.c gives the symbolic link `name`, `size` bytes."""
    unit = (name + ":").encode()
    return (unit * (size // len(unit) + 1))[:size]


class Reader:
    """Reads the names and files of the volume `img`, a bytes-like image, as
    the loads made them, and lists what is wrong with them."""

    # The directories the loads make.
    DIRECTORIES = re.compile(
        r"/lost\+found|/keep|/mix|/save|/size|/t\d+(/\d+(/\d+)?)?|/x|" + OPS_DIRS + "|" + MOVES_DIRS +
        "|" + RUNTIME_DIRS + "|" + COPY_DIRS + "|" + CLOSED_DIRS + "|" + AGAIN_DIRS + "|" +
        COMMITS.pattern)

    def __init__(self, img, vol, group=GROUP, moved=frozenset()):
        self.img = img
        self.vol = vol
        self.group = group
        self.moved = moved
        self.faults = []
        self.seen = set()
        self.slots = None
        if vol.bsize != CHUNK:
            raise ValueError("the volume's block is %d bytes, not %d" % (vol.bsize, CHUNK))

    def inode(self, ino):
        """The mode, size, links, block pointers, i_blocks and attribute
        block of inode `ino`, or None past the volume's."""
        v = self.vol
        if ino < 1 or ino > v.inodes:
            return None
        g, k = divmod(ino - 1, v.ipg)
        at = v.groups[g][2] * v.bsize + k * v.isize
        mode, _, size = struct.unpack_from("<HHI", self.img, at)
        links = struct.unpack_from("<H", self.img, at + 26)[0]
        blocks = struct.unpack_from("<I", self.img, at + 28)[0]
        ptrs = struct.unpack_from("<15I", self.img, at + 40)
        acl = struct.unpack_from("<I", self.img, at + 104)[0]
        high = struct.unpack_from("<I", self.img, at + 108)[0]
        if mode & 0xF000 == 0x8000:
            size |= high << 32
        return mode, size, links, ptrs, blocks, acl

    def generation(self, ino):
        """The generation of inode `ino`, which each new inode of that number
        draws afresh."""
        v = self.vol
        g, k = divmod(ino - 1, v.ipg)
        return struct.unpack_from("<I", self.img,
                                  v.groups[g][2] * v.bsize + k * v.isize + 100)[0]

    def block(self, b):
        """The bytes of block `b`, zeros for a hole."""
        bs = self.vol.bsize
        if b == 0:
            return bytes(bs)
        if b >= self.vol.blocks:
            raise ValueError("block %d is past the volume" % b)
        return self.img[b * bs:(b + 1) * bs]

    def mapped(self, ptrs, size):
        """The blocks a file with pointers `ptrs` names below `size` bytes,
        through every level of pointer blocks, by number in the file."""
        per = self.vol.bsize // 4
        need = (size + self.vol.bsize - 1) // self.vol.bsize
        out = {}
        # A stack, not a nested function that calls itself: such a function
        # is a reference cycle, which would hold the image until the cyclic
        # collector runs.
        todo = [(ptrs[n], 0, n) for n in range(12)]
        todo += [(ptrs[12], 1, 12), (ptrs[13], 2, 12 + per), (ptrs[14], 3, 12 + per + per * per)]
        while todo:
            b, level, first = todo.pop()
            if b == 0 or first >= need:
                continue
            if level == 0:
                out[first] = b
                continue
            span = per ** (level - 1)
            for n, child in enumerate(struct.unpack_from("<%dI" % per, self.block(b), 0)):
                todo.append((child, level - 1, first + n * span))
        return dict(sorted(out.items()))

    def data(self, ptrs, size):
        """The first `size` bytes of a file of few blocks with pointers
        `ptrs`, zeros for its holes."""
        bs = self.vol.bsize
        blocks = self.mapped(ptrs, size)
        need = (size + bs - 1) // bs
        if need > 4096:
            raise ValueError("a file of %d bytes is read whole" % size)
        return b"".join(self.block(blocks.get(n, 0)) for n in range(need))[:size]

    def chunks(self, ptrs, size):
        """The blocks a file names below its size, by number, with their
        bytes."""
        return {n: self.block(b) for n, b in self.mapped(ptrs, size).items()}

    def entries(self, ino):
        """The names of directory `ino`, as (name, inode) pairs."""
        node = self.inode(ino)
        if node is None or node[0] & 0xF000 != 0x4000:
            raise ValueError("inode %d is no directory" % ino)
        text = self.data(node[3], node[1])
        out = []
        bs = self.vol.bsize
        for base in range(0, len(text), bs):
            at = base
            while at < base + bs:
                child, rec, n = struct.unpack_from("<IHB", text, at)
                if rec < 8 or at + rec > base + bs or 8 + n > rec:
                    raise ValueError("directory %d has a bad record at byte %d" % (ino, at))
                name = text[at + 8:at + 8 + n].decode("latin-1")
                if child != 0 and name not in (".", ".."):
                    out.append((name, child))
                at += rec
        return out

    def target(self, node):
        """The target of the symbolic link whose inode is `node`."""
        mode, size, links, ptrs, blocks, acl = node
        if blocks - (self.vol.bsize // 512 if acl else 0) == 0:
            return struct.pack("<15I", *ptrs)[:size]
        return self.block(ptrs[0])[:size]

    def attributes(self, acl):
        """The attributes of the block `acl`, as (name, value) pairs."""
        b = self.block(acl)
        if struct.unpack_from("<I", b, 0)[0] != 0xEA020000:
            raise ValueError("attribute block %d has no header" % acl)
        out = []
        at = 32
        while at + 16 <= len(b) and struct.unpack_from("<I", b, at)[0] != 0:
            n, index, offs, _, size = struct.unpack_from("<BBHII", b, at)
            name = b[at + 16:at + 16 + n].decode("latin-1")
            if offs + size > len(b):
                raise ValueError("attribute block %d has a value past its end" % acl)
            out.append(("%d:%s" % (index, name), b[offs:offs + size]))
            at += (16 + n + 3) & ~3
        return out

    def expect(self, path):
        """The bytes the load of tree.c writes to the file at `path`, b""
        for a file empty by design, None when the load makes no file there,
        "ops" with the name of the bytes for a file of ops.c, for a file of
        the fill the most it writes, of which the file holds the first, and
        a list of the bytes it may hold for a file that two contents name."""
        m = re.fullmatch(r"/t(\d+)/(\d+)/(\d+)/f", path)
        if m and int(m.group(3)) // self.group == int(m.group(2)):
            return pattern("t", int(m.group(1)), int(m.group(3)))
        m = re.fullmatch(r"/t(\d+)/(\d+)/(\d+)(\.lock)?", path)
        if m and int(m.group(3)) // self.group == int(m.group(2)):
            return b"" if m.group(4) else pattern("l", int(m.group(1)), int(m.group(3)))
        m = re.fullmatch(r"/keep/(\d+)\.(\d+)", path)
        if m:
            return pattern("k", int(m.group(1)), int(m.group(2)))
        if path == "/mix/x.tmp":
            return MIX_BYTES
        m = re.fullmatch(r"/size/([fp])\.(\d+)", path)
        if m and m.group(1) == "f":
            return sized(int(m.group(2)))
        if m:
            whole = pattern("p", 0, int(m.group(2)))
            return [whole, whole[:-1]]
        if re.fullmatch(r"/size/between\.\d+|/save/pad\.\d+|/closed/pad\.\d+\.\d+|"
                        r"/closed/at\.\d+/new\.\d+/a/b/e", path):
            return b""
        m = COPY.fullmatch(path)
        if m:
            return ("copy", int(m.group(1)))
        m = SAVE.fullmatch(path)
        if m:
            i = int(m.group(1))
            if m.group(2):
                return [b""] + [pattern("s", g, i) for g in range(1, SAVE_ROUNDS + 1)]
            return [pattern("s", g, i) for g in range(SAVE_ROUNDS + 1)]
        m = re.fullmatch(r"/(?:old|new)/(x\.)?(\d+)\b.*", path)
        if m:
            i = int(m.group(2))
            if path == "/old/x.%d" % i and i % 6 == 4:
                return pattern("x", 0, i)
            if path == moved_from(i) and i % 6 == 4:
                # Another file is renamed over its first name.
                return [pattern("m", 0, i), pattern("x", 0, i)]
            if path in (moved_from(i), moved_to(i)):
                return pattern("m", 0, i)
        m = re.fullmatch(r"/stage/(\d+)|/place/(\d+)/(\d+)", path)
        if m and (m.group(1) or int(m.group(3)) % PLACES == int(m.group(2))):
            return pattern("u", 0, int(m.group(1) or m.group(3)))
        m = CLOSED.fullmatch(path)
        if m:
            return pattern("c", 0, int(m.group(1) or m.group(2) or m.group(3)))
        m = CLOSED_LOG.fullmatch(path)
        if m:
            whole = pattern("g", 0, int(m.group(1)))
            return [whole[:LOG_BYTES], whole]
        m = RUNTIME.fullmatch(path)
        if m:
            r, i = m.group(1) or m.group(3), int(m.group(2) or m.group(4))
            if r is None or i // COPY_FILES == int(r):
                return pattern("b" if m.group(2) else "n" if r else "w", 0, i)
        m = AGAIN.fullmatch(path)
        if m:
            i = int(m.group(2) or m.group(4))
            if m.group(3) == "a":
                return [pattern("a", 0, i), pattern("a", 1, i)]
            if m.group(3) == "h":
                return pattern("w", 0, AGAIN_LAST)
            return pattern("w" if m.group(1) == "w." else "a", int(m.group(1) in ("t.", "u.")), i)
        if re.fullmatch(r"/fill|/s[01]/fill\.\d{4}|/x/x\.[0-9a-f]+|/trap", path):
            return b""
        if path == "/ballast":
            return "ballast"
        m = re.fullmatch(OPS_DIRS + "/" + OPS_NAME.pattern, path)
        if m:
            return ("ops", OPS_NAME.fullmatch(path.rsplit("/", 1)[1]).group(1))
        m = FILL.fullmatch(path)
        if m:
            line = ("fill %s\n" % m.group(1)).encode()
            return (line * (FILL_BYTES // len(line) + 1))[:FILL_BYTES]
        return None

    def foreign(self, path, name, chunks, size):
        """The first record of the file of ops.c at `path`, whose bytes are
        named `name`, that is neither zeros nor its own, or None."""
        for n in sorted(chunks):
            data = chunks[n]
            for k in range(0, min(len(data), size - n * CHUNK) - RECORD + 1, RECORD):
                rec = data[k:k + RECORD]
                if rec.count(0) == RECORD:
                    continue
                m = OPS_RECORD.fullmatch(rec)
                if (not m or m.group(1).decode() != "%s.%06x" % (name[0], int(name[2:], 16))
                        or int(m.group(2), 16) != n * CHUNK + k):
                    return "%s holds at byte %d bytes not its own: %r" % (path, n * CHUNK + k, rec)
        return None

    def copied(self, path, child, c, ptrs, size):
        """What is wrong with copy `c` of load.c's `copies` at `path`, inode
        `child`, or None: below its size, each block must be there with its
        own bytes, since the copy has no hole and each pointer and size goes
        to the disk after the blocks it names."""
        bs = self.vol.bsize
        blocks = self.mapped(ptrs, size)
        for k in range((size + bs - 1) // bs):
            n = min(bs, size - k * bs)
            if k not in blocks:
                return "%s, inode %d of %d bytes, has no block %d" % (path, child, size, k)
            got = self.block(blocks[k])[:n]
            if got != copy_block(c, k)[:n]:
                return ("%s, inode %d of %d bytes, holds in its block %d, block %d of the volume, "
                        "bytes that are not its own: %r" % (path, child, size, k, blocks[k], got[:24]))
        return None

    def read_slots(self, path, child, ptrs, size):
        """Read the sectors of the file of maps.c's load at `path`, inode
        `child`, into `slots`: its size, and the number in the last word of
        each writer's slot, by writer and page. A sector of a writer that is not whole is a fault,
        and so is one of the tail that holds bytes the ender never stored. A
        writer's sector holds its number, or the first words of one and the
        rest of the number before."""
        blocks = self.mapped(ptrs, size)
        slots = {}
        for page in range((size + CHUNK - 1) // CHUNK):
            data = self.block(blocks.get(page, 0))
            tail = page >= SLOT_PAGES
            known = PAGES_READ.get((page, data))
            if known is None:
                known = [slot_numbers(SLOT_WRITERS if tail else s, page,
                                      data[s * SECTOR:(s + 1) * SECTOR])
                         for s in range(CHUNK // SECTOR)]
                PAGES_READ[(page, data)] = known
            for s, got in enumerate(known):
                if page * CHUNK + s * SECTOR >= size:
                    break
                if got is None or not tail and got[0] - got[1] > 1:
                    at = s * SECTOR
                    self.faults.append("%s, inode %d: sector %d of page %d, block %d, is not whole: "
                                       "%r" % (path, child, s, page, blocks.get(page, 0),
                                               data[at:at + 16]))
                elif not tail:
                    slots[(s, page)] = got[1]
        self.slots = (size, slots)

    def check_attributes(self, path, child, acl, name):
        """List the attributes of `path`, inode `child`, in block `acl`, that
        hold another file's value."""
        try:
            pairs = self.attributes(acl)
        except ValueError as why:
            self.faults.append("%s, inode %d: %s" % (path, child, why))
            return
        for key, value in pairs:
            if key == "1:s" and value == SHARED_VALUE or key == "2:" and value in ACL_VALUES:
                continue
            if name is not None and value == ops_value(name, len(value)):
                continue
            self.faults.append("%s, inode %d, has the attribute %s of a value not its own: %r"
                               % (path, child, key, value[:24]))

    def export(self, ino, path):
        """Copy what directory `ino` holds into the host's directory `path`."""
        for name, child in self.entries(ino):
            node = self.inode(child)
            if node is None or node[0] == 0 or node[2] == 0:
                continue
            p = os.path.join(path, name)
            if node[0] & 0xF000 == 0x4000:
                os.mkdir(p)
                self.export(child, p)
            else:
                with open(p, "wb") as f:
                    f.write(self.data(node[3], node[1]))

    def repository(self, tmp):
        """What is wrong with the repository of load.c's `commits`, copied to
        a directory in `tmp`: the branch must name a commit, the last or an
        older one, whose every commit, tree and file is there, and so must
        the index, which `git fsck` reads too. The log of the branch is not
        asked, since git appends to it and orders nothing by it, nor the lock
        files that a git the cut ended leaves. `commits` is how many the
        branch then leads to."""
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": tmp, "LC_ALL": "C",
               "GIT_CONFIG_NOSYSTEM": "1"}
        with tempfile.TemporaryDirectory(dir=tmp) as top:
            self.export(dict(self.entries(dict(self.entries(2))["git"]))[".git"], top)
            for where, _, names in os.walk(top):
                for name in names:
                    if name.endswith(".lock"):
                        os.unlink(os.path.join(where, name))
            git = ["git", "--git-dir=" + top]
            p = subprocess.run(git + ["fsck", "--full", "--no-reflogs", "--no-dangling",
                                      "--no-progress"], stdin=subprocess.DEVNULL, env=env,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
            faults = ["git fsck: " + line for line in
                      p.stdout.decode("latin-1").replace(top, ".git").splitlines()]
            if p.returncode != 0:
                return faults or ["git fsck exits %d" % p.returncode]
            p = subprocess.run(git + ["log", "--format=%s", "main"], stdin=subprocess.DEVNULL,
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               check=False)
        said = p.stdout.decode("latin-1").split()
        if p.returncode != 0 or not said or said != [str(n) for n in range(len(said), 0, -1)]:
            return ["git log exits %d and names the commits %s" % (p.returncode, " ".join(said))]
        self.commits = len(said)
        return []

    def walk(self, ino=2, path=""):
        """Check every file below directory `ino`: each the load named holds
        its own bytes or none, each symbolic link its own target and each
        directory is one the load makes. Return the files and links found,
        by path, with their inode, size, digest and whether they hold their
        own bytes."""
        found = {}
        for name, child in self.entries(ino):
            p = path + "/" + name
            node = self.inode(child)
            if node is None:
                self.faults.append("%s names inode %d, past the volume's" % (p, child))
                continue
            mode, size, links, ptrs, blocks, acl = node
            kind = mode & 0xF000
            if mode == 0 or links == 0:
                # e2fsck says so in its own words.
                continue
            if p in found:
                self.faults.append("%s stands twice in its directory, for the inodes %d and %d"
                                   % (p, found[p][0], child))
                continue
            if kind == 0x4000:
                if not self.DIRECTORIES.fullmatch(p):
                    self.faults.append("%s is a directory the load makes nowhere" % p)
                    continue
                if child in self.seen:
                    if p in self.moved:
                        # A rename between directories keeps both names
                        # until the old one goes, which e2fsck reports.
                        continue
                    self.faults.append("%s names directory %d, named before" % (p, child))
                    continue
                self.seen.add(child)
                found.update(self.walk(child, p))
            elif kind == 0x8000 and (p == COMMITS_READY or COMMITS.fullmatch(p)):
                found[p] = (child, size, None, True)
            elif kind == 0x8000 and p == MAPPED:
                self.read_slots(p, child, ptrs, size)
                found[p] = (child, size, None, True)
            elif kind == 0x8000 and p in LARGE_SIZES:
                # Sparse and past 2 GiB: e2fsck says whether the superblock
                # has `large_file`.
                if size not in LARGE_SIZES[p]:
                    self.faults.append("%s, inode %d, is %d bytes, a size the load never gives it"
                                       % (p, child, size))
                found[p] = (child, size, None, size in LARGE_SIZES[p])
            elif kind == 0x8000:
                want = self.expect(p)
                if want is None:
                    self.faults.append("%s is a file the load makes nowhere" % p)
                    continue
                if want == "ballast":
                    continue
                shared = re.fullmatch(r"/x/(x\.[0-9a-f]+)", p)
                if isinstance(want, tuple) and want[0] == "copy":
                    fault = self.copied(p, child, want[1], ptrs, size)
                    if fault:
                        self.faults.append(fault)
                    found[p] = (child, size, None, fault is None)
                    continue
                if isinstance(want, tuple):
                    chunks = self.chunks(ptrs, size)
                    fault = self.foreign(p, want[1], chunks, size)
                    if fault:
                        self.faults.append("%s, inode %d: %s" % (p, child, fault))
                    if acl:
                        self.check_attributes(p, child, acl, want[1])
                    found[p] = (child, size, digest_of(chunks, size), fault is None)
                    continue
                got = self.data(ptrs, size)
                if FILL.fullmatch(p):
                    want = want[:size]
                if isinstance(want, list):
                    want = got if got in want else want[0]
                if size != 0 and got != want:
                    self.faults.append("%s, inode %d, holds %d bytes that are not its own: %r"
                                       % (p, child, size, got[:24]))
                if acl:
                    self.check_attributes(p, child, acl, shared.group(1) if shared else None)
                found[p] = (child, size, digest_of({0: got}, size) if size <= CHUNK else None,
                            got == want)
            elif kind == 0xA000:
                m = re.fullmatch(OPS_DIRS + "/" + OPS_NAME.pattern, p)
                if not m:
                    self.faults.append("%s is a symbolic link the load makes nowhere" % p)
                    continue
                own = OPS_NAME.fullmatch(p.rsplit("/", 1)[1]).group(1)
                got = self.target(node)
                ok = got == ops_target(own, len(got)) and len(got) == size
                if not ok:
                    self.faults.append("%s, inode %d, links to %d bytes not its own: %r"
                                       % (p, child, size, got[:24]))
                found[p] = (child, size, zlib.crc32(got), ok)
            else:
                self.faults.append("%s is inode %d of mode 0%o" % (p, child, mode))
        return found


# The lines of e2fsck -fn that a stop may leave, as ext2.Readme.md says, and
# the line with which e2fsck reports each. A line not matched is a fault. A
# group's free counts and its count of directories may be found on either
# side of its bitmaps: an allocation's counts go in the descriptor block that
# a free marked to follow the inode table, and the bitmaps decide.
FIXED = ("Pass ", "Free blocks count wrong", "Free inodes count wrong",
         "Directories count wrong for group #", "Fix? no", "Connect to /lost+found? no",
         "e2fsck ", "Clear? no", "Padding at end of inode bitmap is not set.")
SUMMARY = re.compile(r"\S+: (\*+ WARNING: Filesystem still has errors \*+|"
                     r"\d+/\d+ files \(.*\), \d+/\d+ blocks)$")


def unfinished(status, output):
    """Why e2fsck -fn, which exited with `status` and wrote `output`, did
    not finish its check, or None: it ends with 0, or 4 for errors it left,
    once its pass 5 has begun. A checker killed or stopped earlier may have
    reported no fault yet."""
    if status not in (0, 4):
        return "e2fsck -fn exits %d" % status
    if not re.search(r"^Pass 5: ", output, re.M):
        return "e2fsck -fn exits %d before its pass 5" % status
    return None


def freed_only(text):
    """Whether a bitmap's differences, `text`, are only numbers it marks used
    that nothing uses, each -N or -(N--M)."""
    return re.fullmatch(r"(\s*-(\d+|\(\d+--\d+\)))+\s*", text) is not None


def moved_dir(p, moved):
    """Whether `p`, e2fsck's path of a directory, in which it writes ??? for
    each name it could not find, is one of the paths in `moved`."""
    if p in moved:
        return True
    if "???" not in p:
        return False
    pattern = re.compile("/".join("[^/]+" if part == "???" else re.escape(part)
                                  for part in p.split("/")))
    return any(pattern.fullmatch(m) for m in moved)


def judge_fsck(output, moved=frozenset(), lost=None, may_lose=None):
    """The lines of e2fsck -fn's `output` that a stop may not leave. A
    directory no name reaches, which pass 3 calls unconnected, is an rmdir
    whose free the stop kept from the disk, which the kernel's check gives a
    count of 0, as ext2.Readme.md's check says, or a new directory whose
    name the medium lacks. Its `..` may name a removed inode, since the free
    of a directory and of its parent go back with no order between them; and
    e2fsck counts its `..` as a name of a live parent, whose count the rmdir
    lowered, so the parent's count may be below e2fsck's by as many such
    directories. An inode no entry names, which pass 4 calls unattached, is
    a file removed or new in the same way. A name that a flush put on the
    medium goes only by the removal of the inode it names: `may_lose(n, d)`
    says whether inode n, a directory when d, may have no name at the cut. A
    file's size may be behind its blocks, and its i_blocks on either side of
    them, as the check of ext2.Readme.md keeps such a file. A directory
    whose rename is live at the cut, by any of the paths in `moved`, may
    have both names and a `..` naming the parent it left, as ext2.Readme.md
    lets a stop leave: e2fsck then counts the second name of the directory,
    and the `..` as a name of the parent it left, whose count the rename may
    have lowered. e2fsck may write ??? in such a path for a new directory
    whose name the medium lacks, so such a directory must also be reached
    from the root by one of its names, unless no flush before the stop had
    named it; `lost(n)` says whether directory n lost every name a flush
    gave it. An attribute block's count may be above the inodes that name
    it, never below."""
    bad = []
    unconnected = {int(n) for n in
                   re.findall(r"^Unconnected directory inode (\d+) \(", output, re.M)}
    orphans = {}
    for n, parent in re.findall(r"^'\.\.' in .* \((\d+)\) is .* \((\d+)\), should be "
                                r"<The NULL inode> \(0\)\.", output, re.M):
        if int(n) in unconnected:
            orphans[int(parent)] = orphans.get(int(parent), 0) + 1

    def allowed(p, n):
        return moved_dir(p, moved) and not (lost and lost(int(n)))

    last = {m.rsplit("/", 1)[1] for m in moved}

    def second(name):
        # The second entry of a renamed directory: a name of ops.c's, or the
        # last of one of the paths its renames gave it.
        return OPS_NAME.fullmatch(name) is not None or name in last

    for p, n, parent in re.findall(r"^'\.\.' in (.*) \((\d+)\) is .* \((\d+)\), should be "
                                   r".* \(\d+\)\.", output, re.M):
        if allowed(p, n) and int(parent) != 0:
            orphans[int(parent)] = orphans.get(int(parent), 0) + 1
    for name, p, n in re.findall(r"^Entry '(.*)' in .* \(\d+\) is a link to directory (.*) "
                                 r"\((\d+)\)\.", output, re.M):
        if allowed(p, n) and second(name):
            orphans[int(n)] = orphans.get(int(n), 0) + 1
    for line in output.splitlines():
        line = line.rstrip()
        if line == "" or line.startswith(FIXED) or SUMMARY.match(line):
            continue
        m = re.fullmatch(r"Deleted inode (\d+) has zero dtime\.  Fix\? no", line)
        if m:
            continue
        m = re.fullmatch(r"Unattached (zero-length )?inode (\d+)(\.  Clear\? no)?", line)
        if m and (may_lose is None or may_lose(int(m.group(2)), False)):
            continue
        m = re.fullmatch(r"Inode (\d+) ref count is (\d+), should be (\d+)\.  Fix\? no", line)
        if m and int(m.group(2)) + orphans.get(int(m.group(1)), 0) >= int(m.group(3)):
            continue
        m = re.fullmatch(r"Inode (\d+), i_(size|blocks) is (\d+), should be (\d+)\.  Fix\? no", line)
        if m and (m.group(2) == "blocks" or int(m.group(3)) < int(m.group(4))):
            # A truncate's cleared pointer block goes before its inode, so
            # i_blocks may be on either side of the pointers.
            continue
        m = re.fullmatch(r"Unconnected directory inode (\d+) \(.*\)", line)
        if m and (may_lose is None or may_lose(int(m.group(1)), True)):
            continue
        m = re.fullmatch(r"Entry '\.\.' in .* \((\d+)\) has (deleted/unused inode \d+\.  "
                         r"Clear\? no|an incorrect filetype \(was \d+, should be \d+\)\.)", line)
        if m and int(m.group(1)) in unconnected:
            continue
        m = re.fullmatch(r"'\.\.' in .* \((\d+)\) is .* \(\d+\), should be "
                         r"<The NULL inode> \(0\)\.(\s*Fix\? no)?", line)
        if m and int(m.group(1)) in unconnected:
            continue
        m = re.fullmatch(r"'\.\.' in (.*) \((\d+)\) is .* \((\d+)\), should be .* \(\d+\)\."
                         r"(\s*Fix\? no)?", line)
        if m and allowed(m.group(1), m.group(2)) and int(m.group(3)) != 0:
            continue
        m = re.fullmatch(r"Entry '(.*)' in .* \(\d+\) is a link to directory (.*) \((\d+)\)\."
                         r"(\s*Clear\? no)?", line)
        if m and allowed(m.group(2), m.group(3)) and second(m.group(1)):
            continue
        m = re.fullmatch(r"Extended attribute block (\d+) has reference count (\d+), "
                         r"should be (\d+)\.  Fix\? no", line)
        if m and int(m.group(2)) > int(m.group(3)):
            continue
        m = re.fullmatch(r"(Block|Inode) bitmap differences: (.*)", line)
        if m and freed_only(m.group(2)):
            continue
        bad.append(line)
    return bad


def unmended(output, parent_ok):
    """The lines of e2fsck -fn's `output`, after the kernel's check, that
    show a link count other than the names, or a directory no name reaches
    whose `..` the check did not set. The check keeps such a directory when
    it holds entries, with its count two plus its subdirectories and its
    `..` naming the root or a directory no path from the root reaches, which
    `parent_ok(n)` tells, and sets every other count to the names, but for
    a file no name reaches, which it keeps as it is. e2fsck -n, which does
    not connect the directory, counts no name for it, and its `..` as a name
    of the directory that `..` names: so where e2fsck finds no fault in such
    a directory's count, the check did not set it."""
    unattached = {int(n) for n in
                  re.findall(r"^Unattached (?:zero-length )?inode (\d+)", output, re.M)}
    unconnected = {int(n) for n in
                   re.findall(r"^Unconnected directory inode (\d+) \(", output, re.M)}
    bad = [line for line, n in
           re.findall(r"^(Entry '\.\.' in .* \((\d+)\) has deleted/unused inode \d+\.)",
                      output, re.M) if int(n) in unconnected]
    orphans = {}
    for line, n, parent in re.findall(r"^('\.\.' in .* \((\d+)\) is .* \((\d+)\), should be "
                                      r"<The NULL inode> \(0\)\.)", output, re.M):
        if int(n) not in unconnected:
            continue
        if parent_ok(int(parent)):
            orphans[int(parent)] = orphans.get(int(parent), 0) + 1
        else:
            bad.append(line)
    counts = {int(n): (int(was), int(want), line) for line, n, was, want in
              re.findall(r"^(Inode (\d+) ref count is (\d+), should be (\d+)\.)", output, re.M)}
    for n in sorted((set(counts) | set(orphans) | unconnected) - unattached):
        was, want, line = counts.get(n, (0, 0, None))
        if want - was != orphans.get(n, 0) - (n in unconnected):
            bad.append(line or "Inode %d ref count counts as names the `..` of directories no name "
                       "reaches, %d of them" % (n, orphans.get(n, 0)))
    return bad


class Stored:
    """What the notes of maps.c's load say of its file: from which cut on each
    slot must hold at least which number, since the msync, fsync or fdatasync
    that covered it had returned; and the ends the ender gave the file, each
    from the cut at which it may be there, with the cuts from which an fsync
    keeps them."""

    def __init__(self, notes, entries):
        self.slots = {}
        self.ends = []
        self.ended = []
        for note in notes:
            at = prefix(entries, int(note[-1]))
            if note[0] == "held":
                for pair in note[2:-1]:
                    page, number = pair.split(":")
                    needs, numbers = self.slots.setdefault((int(note[1]), int(page)), ([], []))
                    needs.append(at)
                    numbers.append(int(number))
            elif note[0] == "ending":
                if int(note[1]) != len(self.ends):
                    raise ValueError("the end %s comes after %d" % (note[1], len(self.ends)))
                self.ends.append((at, int(note[2])))
            elif note[0] == "ended":
                self.ended.append((at, int(note[1])))

    def faults(self, read, cut):
        """What is wrong at cut `cut` with the file, of which `Reader.read_slots`
        read `read`, None for no file; and how many slots it had to keep."""
        if not self.ended or self.ended[0][0] > cut:
            return [], 0
        if read is None:
            return ["%s, synced, is not there" % MAPPED], 0
        size, slots = read
        bad = []
        kept = 0
        first = self.ended[bisect.bisect_right(self.ended, (cut, len(self.ends))) - 1][1]
        ends = [end for at, end in self.ends[first:] if at <= cut]
        if size not in ends:
            bad.append("%s ends at %d, and since the end the last fsync kept, step %d, the load "
                       "put it only at %s" % (MAPPED, size, first, ends[:8]))
        for (p, page), (needs, numbers) in sorted(self.slots.items()):
            n = bisect.bisect_right(needs, cut)
            if n == 0:
                continue
            kept += 1
            got = slots.get((p, page))
            if got is not None and got < numbers[n - 1] or got is None and page * CHUNK >= size:
                bad.append("%s: the slot of process %d in page %d holds number %s, and a sync had "
                           "kept %d" % (MAPPED, p, page, got, numbers[n - 1]))
        return bad, kept


class Run:
    """A logged run and its cuts, shared by the processes that judge them."""

    def __init__(self, work, seed):
        self.work = work
        self.seed = seed
        self.entries, self.log = self.logged()
        self.group = GROUP
        if os.path.exists(os.path.join(work, "case")):
            # The last counts, as the guest takes it (load.c's `opt`).
            with open(os.path.join(work, "case")) as f:
                m = re.findall(r"\bcut\.group=(\d+)", f.read())
            self.group = int(m[-1]) if m else GROUP
        with open(os.path.join(work, "notes")) as f:
            self.notes = [tuple(line.split()) for line in f]
        self.synced = self.windows()
        self.saved = self.saved_from()
        self.renames = self.dir_renames()
        self.begins = [r[3] for r in self.renames]
        self.covers = sorted({r[4] for r in self.renames})
        self.moved_cache = {}
        self.removed = self.dir_removals()
        self.named = self.named_nodes()
        self.stored = Stored(self.notes, self.entries)

    def logged(self):
        """The entries of the run's log, each write as one of each block
        (`parted`), and the log's bytes."""
        entries, log = parse(os.path.join(self.work, "log"))
        with open(os.path.join(self.work, "base.img"), "rb") as f:
            return parted(entries, Volume(f.read(8192)).bsize), log

    def windows(self):
        """Each synced file's kind, paths, the note from which it had each,
        size and digest, and the cuts C, from `need` to `until`, at which it
        must be there so under one of the paths: the path it was synced at
        until it changes or moves, and from the start of a move the paths it
        had since and the new one, or one of the others the renames of the
        directories above them may give them at C (`names_at`)."""
        out = []
        open_ = {}
        for i, note in enumerate(self.notes):
            if note[0] == "synced":
                _, kind, path, size, crc, at = note
                open_.setdefault(path, []).append(len(out))
                out.append([kind, (path,), (i,), int(size), int(crc, 16),
                            prefix(self.entries, int(at)), len(self.entries)])
            elif note[0] == "change":
                _, path, at = note
                for n in open_.pop(path, []):
                    out[n][6] = prefix(self.entries, int(at))
            elif note[0] == "move":
                _, path, to, at = note
                at = prefix(self.entries, int(at))
                for n in open_.pop(path, []):
                    out[n][6] = at
                    open_.setdefault(to, []).append(len(out))
                    names, times = out[n][1], out[n][2]
                    if to not in names:
                        names, times = names + (to,), times + (i,)
                    out.append([out[n][0], names, times, out[n][3], out[n][4], at + 1,
                                len(self.entries)])
        return [tuple(w) for w in out]

    def saved_from(self):
        """For each file of `saves`, by path, the first cut at which it must
        be there with one of its generations: that of its first sync."""
        out = {}
        for note in self.notes:
            if note[0] == "synced":
                m = SAVE.fullmatch(note[2])
                if m and not m.group(2):
                    out.setdefault(note[2], prefix(self.entries, int(note[5])))
        return out

    def dir_renames(self):
        """Each directory's rename, in order, as (I, old, new, B, S): the
        index I of its note, the directory's paths before and after it, the
        first cut B at which it may be on the disk, the entry its note was
        read at, and the first cut S at which a sync covers it. The sync is
        that of the first file the same process of ops.c names synced after
        it, whose directories' fsync or whose sync wrote the whole device once
        the rename was done (ext2.Readme.md); from S on the rename is on the
        disk whole. A rename of another load is covered by none."""
        out = []
        waiting = {}
        for i, note in enumerate(self.notes):
            if note[0] == "dirmove":
                _, old, new, at = note
                waiting.setdefault(ops_process(new), []).append(len(out))
                out.append([i, old, new, prefix(self.entries, int(at)), len(self.entries) + 1])
            elif note[0] == "synced" and ops_process(note[2]):
                for n in waiting.pop(ops_process(note[2]), []):
                    out[n][4] = prefix(self.entries, int(note[5]))
        return [tuple(r) for r in out]

    def dir_removals(self):
        """The first cut at which each directory the load removes, by an
        rmdir or a rename over it, may have lost its name, by its inode and
        generation: the entry its note was read at, since the guest waits for
        the host's answer before the removal begins."""
        out = {}
        for note in self.notes:
            if note[0] == "rmdir":
                _, _, ino, gen, at = note
                out.setdefault((int(ino), int(gen, 16)), prefix(self.entries, int(at)))
        return out

    def live(self, cut):
        """The renames that may be on the disk or not at cut `cut`: begun
        before it, and covered by no sync before it."""
        return [r for r in self.renames if r[3] <= cut < r[4]]

    def names_at(self, names, times, cut):
        """The paths a synced file may have at cut `cut` whose paths were
        `names`, each from the note `times` gives on: each under the names
        the directories above it may have by the renames live at the cut
        (`aliases`), those before its note undone and those after it made."""
        live = self.live(cut)
        out = set()
        for name, t in zip(names, times):
            out |= aliases({name}, [(r[1], r[2]) for r in live if r[0] < t],
                           [(r[1], r[2]) for r in live if r[0] > t])
        return out

    def named_nodes(self):
        """The inodes that a walk from the root reached at a flush, as a map
        from inode and generation to the entries of the first and the last
        such flush, -1 for the volume before the log and the number of
        entries for the volume after it: from the first on, a stop may take
        every name from the inode only once its removal has begun, which for
        a file is after the last."""
        with open(os.path.join(self.work, "base.img"), "rb") as f:
            img = bytearray(f.read())
        seen_at = {}

        def walk(at):
            try:
                reader = Reader(img, Volume(img))
                todo, seen = [2], {2}
                while todo:
                    for _, child in reader.entries(todo.pop()):
                        node = reader.inode(child)
                        if child in seen or node is None or node[0] == 0 or node[2] == 0:
                            continue
                        seen.add(child)
                        if node[0] & 0xF000 == 0x4000:
                            todo.append(child)
                        span = seen_at.setdefault((child, reader.generation(child)), [at, at])
                        span[1] = at
            except (ValueError, struct.error, IndexError):
                pass

        walk(-1)
        for k, e in enumerate(self.entries):
            if e.flush:
                walk(k)
            else:
                img[e.disk:e.disk + e.length] = self.log[e.data:e.data + e.length]
        walk(len(self.entries))
        return seen_at

    def moved_at(self, cut):
        """The paths the directories whose rename is live at cut `cut` may
        have: both names of each such rename, under the names the directories
        above it may have by the other live renames (`aliases`)."""
        key = (bisect.bisect_right(self.begins, cut), bisect.bisect_right(self.covers, cut))
        moved = self.moved_cache.get(key)
        if moved is None:
            live = self.live(cut)
            names = set()
            for r in live:
                names |= aliases({r[1], r[2]}, [(q[1], q[2]) for q in live if q[0] < r[0]],
                                 [(q[1], q[2]) for q in live if q[0] > r[0]])
            moved = self.moved_cache[key] = frozenset(names)
        return moved

    def sent(self):
        """Each write as the guest sent it, as the range of its parts among
        the entries: they end in the log where the write does (`parted`)."""
        out = []
        for k, e in enumerate(self.entries):
            if e.flush:
                continue
            if out and self.entries[k - 1].end == e.end:
                out[-1] = range(out[-1].start, k + 1)
            else:
                out.append(range(k, k + 1))
        return out

    def cuts(self, kills=False):
        """The cuts, each (C, F, kept): the entry C before which the power
        goes, the last flush F before it, -1 when there is none, and the
        entries after F that the disk kept, each with a chance drawn for the
        cut. Between two flushes come PER_FLUSH cuts at the later flush,
        PER_FLUSH a few blocks after the earlier one, and PER_FLUSH at a
        random block between. With `kills`, a cut after each write keeps
        every write before it too, as a stop of the kernel or a kill of QEMU
        leaves the disk, and for a write of several blocks so does one after
        a number of its blocks drawn by the seed."""
        rng = random.Random(self.seed)
        flushes = [k for k, e in enumerate(self.entries) if e.flush]
        ends = flushes + [len(self.entries)]
        spans = [(ends[n - 1] if n else -1, f) for n, f in enumerate(ends)]
        spans = [(last, f) for last, f in spans if f > last + 1]
        if len(spans) * 3 * PER_FLUSH > MOST_CUTS:
            spans = sorted(rng.sample(spans, MOST_CUTS // (3 * PER_FLUSH)))
        self.spans = len(spans)
        out = []
        for last, f in spans:
            writes = list(range(last + 1, f))
            for _ in range(PER_FLUSH):
                for j in (len(writes) - 1, min(len(writes), rng.randint(1, 3)) - 1,
                          rng.randrange(len(writes))):
                    p = rng.random()
                    out.append((writes[j] + 1 if j < len(writes) - 1 else f, last,
                                [k for k in writes[:j + 1] if rng.random() < p]))
        self.kills = 0
        for w in self.sent() if kills else []:
            n = bisect.bisect_left(flushes, w.start)
            last = flushes[n - 1] if n else -1
            for c in {w.stop, rng.randint(w.start + 1, w.stop)} if len(w) > 1 else {w.stop}:
                out.append((c, last, range(last + 1, c)))
                self.kills += 1
        out.sort(key=lambda cut: (cut[1], cut[0]))
        return out

    def every(self):
        """The cuts at every write, each (C, F, kept) as in `cuts`: for each
        write W after the last flush F, the power goes after W with every
        write since F kept, with each one of them but W lost, with W alone
        kept, and with SUBSETS parts of them drawn by the seed; for a W of
        several blocks, with some of its blocks drawn by the seed, once
        with every write before it and once alone; and once after each flush
        with none of the writes after it kept. Two writes after F so reach
        the medium in either order, one kept and the other lost, at every
        point at which both were sent. A write lost whose bytes later kept
        ones cover whole changes nothing, and is not cut again."""
        rng = random.Random(self.seed)
        cover = self.covered()
        out = []
        last = -1
        before = []
        self.spans = self.kills = 0
        for w in self.sent():
            if w.start and self.entries[w.start - 1].flush:
                last = w.start - 1
                before = []
            writes = list(range(last + 1, w.stop))
            earlier = writes[:-len(w)]
            if not before:
                out.append((w.start, last, []))
                self.spans += 1
            kept = [writes]
            kept += [[x for x in writes if x not in j] for j in before
                     if max(cover[x] for x in j) >= w.stop]
            kept.append(list(w))
            if len(w) > 1:
                p = rng.random()
                some = [x for x in w if rng.random() < p]
                kept += [earlier + some, some]
            for _ in range(SUBSETS if len(before) > 1 else 0):
                p = rng.random()
                kept.append([x for x in writes if rng.random() < p])
            seen = set()
            for some in kept:
                if tuple(some) not in seen:
                    seen.add(tuple(some))
                    out.append((w.stop, last, some))
            before.append(w)
            self.kills += 1
        out.sort(key=lambda cut: (cut[1], cut[0]))
        return out

    def covered(self):
        """For each write, the first later write before the next flush that
        covers its bytes whole, or the number of entries when none does."""
        end = len(self.entries)
        out = [end] * end
        open_ = []
        for k, e in enumerate(self.entries):
            if e.flush:
                open_ = []
                continue
            left = []
            for j in open_:
                w = self.entries[j]
                if e.disk <= w.disk and w.disk + w.length <= e.disk + e.length:
                    out[j] = k
                else:
                    left.append(j)
            open_ = left + [k]
        return out


class Image:
    """A copy of the volume, at the writes before a flush, onto which a cut's
    kept writes go and are taken back."""

    def __init__(self, run, path):
        self.run = run
        shutil.copyfile(os.path.join(run.work, "base.img"), path)
        self.path = path
        self.fd = os.open(path, os.O_RDWR)
        self.map = mmap.mmap(self.fd, 0)
        self.at = 0
        self.synced = 0

    def write(self, k):
        """Put entry `k`'s write on the image and return what it covered."""
        e = self.run.entries[k]
        old = os.pread(self.fd, e.length, e.disk)
        data = self.run.log[e.data:e.data + e.length]
        os.pwrite(self.fd, data, e.disk)
        return old

    def advance(self, f):
        """Put every write before entry `f` on the image."""
        for k in range(self.at, max(f, 0)):
            if not self.run.entries[k].flush:
                self.write(k)
        self.at = max(self.at, f)

    def judge(self, kept, cut, copy=None):
        """The faults of the image with `kept` on it at cut `cut`, which is
        copied to the file `copy` when one is given; it is left as it was."""
        undo = [(k, self.write(k)) for k in kept]
        try:
            faults, synced = judge_image(self.path, self.map, self.run.synced,
                                         self.run.moved_at(cut), cut, self.run.named,
                                         self.at, self.run.group, self.run.saved,
                                         self.run.names_at, self.run.removed,
                                         stored=self.run.stored)
            self.synced += synced
            if copy is not None and not faults:
                shutil.copyfile(self.path, copy)
            return faults
        finally:
            for k, old in reversed(undo):
                os.pwrite(self.fd, old, self.run.entries[k].disk)

    def close(self):
        self.map.close()
        os.close(self.fd)
        os.unlink(self.path)


def accel():
    """QEMU's accelerator for this host, as check.py chooses it."""
    named = os.environ.get("RACH2_QEMU_ACCEL")
    if named:
        return named
    return "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


class Mounter:
    """The mount's own repair after cuts: up to MOUNTS volumes that cuts
    left, copied into slots, and one guest that mounts each writable in turn,
    as the installed system mounts its volumes at boot, so that the kernel's
    check repairs it first (load.c's `check_mounts`); then each volume judged
    again as after its cut, and also for a mount left read-only or refused,
    which the check gives a fault of the volume, and for a link count the
    check did not set to the names. A slot holds the label `mNNN.S` of its
    process and its number, by which the guest names it."""

    def __init__(self, run, index, how):
        self.run = run
        self.kernel, self.root, self.qemu = how
        self.index = index
        self.slots = [os.path.join(run.work, "mount.%d.%d.img" % (index, n))
                      for n in range(MOUNTS)]
        self.waiting = []
        self.mounted = 0

    def slot(self):
        """The file the next cut's volume goes to."""
        return self.slots[len(self.waiting)]

    def add(self, c, f, kept, at):
        """Take the volume of the cut (c, f, kept), its image holding every
        write before entry `at`, just copied to `slot()`; mount the waiting
        ones once MOUNTS wait. Return the cuts that failed, as `work_on`
        lists them."""
        with open(self.slot(), "r+b") as v:
            v.seek(1024 + 120)
            v.write(self.label(len(self.waiting)).encode().ljust(16, b"\0"))
        self.waiting.append((c, f, kept, at))
        return self.mount() if len(self.waiting) == MOUNTS else []

    def label(self, n):
        return "m%03d.%d" % (self.index, n)

    def boot(self, argv):
        """Run the guest `argv` to its end and return what it said. QEMU 10.2
        may lose the wake-up of a power off and run on; the guest is ended
        once, its volumes unmounted, it says that it asks again, or once it
        says nothing for SILENCE seconds."""
        said = bytearray()
        with subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as p:
            try:
                while b"did not power off yet; asking again" not in said:
                    ready, _, _ = select.select([p.stdout], [], [], SILENCE)
                    if not ready:
                        said += b"\nthe guest said nothing for %d s" % SILENCE
                        break
                    chunk = os.read(p.stdout.fileno(), 65536)
                    if not chunk:
                        break
                    said += chunk
            finally:
                if p.poll() is None:
                    p.kill()
        return said.decode("latin-1")

    def mount(self):
        """Mount the waiting volumes in one guest, judge each and return the
        cuts that failed."""
        if not self.waiting:
            return []
        argv = [self.qemu, "-accel", accel(), "-cpu", "max", "-m", "256", "-smp", "2",
                "-nodefaults", "-display", "none", "-no-reboot", "-serial", "stdio",
                "-monitor", "none", "-kernel", self.kernel, "-initrd", self.root, "-append",
                "console=ttyS0 panic=-1 cut.check cut.disks=%d" % len(self.waiting)]
        for n in range(len(self.waiting)):
            argv += ["-blockdev", "driver=file,filename=%s,node-name=m%d" % (self.slots[n], n),
                     "-device", "virtio-blk-pci,drive=m%d" % n]
        text = self.boot(argv)
        failed = []
        run = self.run
        for n, (c, f, kept, at) in enumerate(self.waiting):
            said = re.findall(r"^ext2cut: disk \d+ %s: (.*?)\s*$" % re.escape(self.label(n)),
                              text, re.M)
            faults = []
            if "mounted writable" not in said:
                why = said[0] if said else "the guest said nothing of it: %s" % text.strip()[-200:]
                checks = re.findall(r"ext2: check: .*", text)
                faults.append("the mount %s%s" % (why, "; " + "; ".join(checks[:3])
                                                  if checks else ""))
            elif "unmounted" not in said:
                faults.append("the guest mounted it and did not unmount it: %s"
                              % text.strip()[-200:])
            with open(self.slots[n], "rb") as v:
                img = v.read()
            more, _ = judge_image(self.slots[n], img, run.synced, run.moved_at(c), c, run.named,
                                  at, run.group, run.saved, run.names_at, run.removed,
                                  mended=True, stored=run.stored)
            faults += more
            if faults:
                failed.append((c, f, kept, ["after the mount's repair: " + x for x in faults]))
        self.mounted += len(self.waiting)
        self.waiting = []
        return failed

    def close(self):
        for path in self.slots:
            if os.path.exists(path):
                os.unlink(path)


def judge_image(path, img, synced, moved, cut, named=None, flush=-1, group=GROUP, saved=None,
                names_at=None, removed=None, mended=False, stored=None):
    """The faults of the volume at `path`, `img` its bytes, at cut `cut`,
    `moved` the paths of the directories whose rename is live at it:
    e2fsck's lines a stop may not leave, the files that hold other bytes, the
    synced files not there with their bytes, and the files of `saves` not
    there whole from the cut `saved` gives each on; and how many synced files
    the cut had to keep. `named` maps the inodes a flush named, by inode and
    generation, to the first and the last such flush, and the image holds
    every write before entry `flush`; `removed` maps the directories the
    load removes, in the same way, to the first cut at which each may have
    lost its name. The tree's load has `group` directories to a directory.
    `names_at(names, times, cut)` gives the other paths a synced file may
    have at the cut, which are looked for only when it is not found whole
    under its own. With `mended`, after the mount's repair, a link count
    that differs from the names of an inode an entry names is a fault too
    (`unmended`). `stored` is what the notes say of the file of maps.c, whose
    slots kept count as synced files."""
    env = dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null")
    p = subprocess.run(["e2fsck", "-fn", path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, check=False)
    output = p.stdout.decode("latin-1")
    reader = None
    try:
        reader = Reader(img, Volume(img), group, moved=moved)
        found = reader.walk()
        read = reader.faults
        if COMMITS_READY in found:
            read += reader.repository(os.path.dirname(path))
    except (ValueError, struct.error, IndexError, KeyError) as why:
        read = ["the volume cannot be read: %s" % why]
        found = {}

    def lost(n):
        # Whether directory `n`, which no walk from the root reached, had a
        # name on the medium at a flush before the image's.
        if reader is not None and n in reader.seen:
            return False
        if reader is None or named is None:
            return True
        try:
            return named.get((n, reader.generation(n)), (flush + 1,))[0] <= flush
        except (struct.error, IndexError):
            return True

    def may_lose(n, directory):
        # Whether inode `n`, a directory when `directory`, may have no name
        # at the cut: one a flush in the image named only once its removal
        # began, which for a directory its note bounds, and for a file no
        # later flush names.
        if reader is None or named is None:
            return True
        try:
            key = (n, reader.generation(n))
        except (struct.error, IndexError):
            return True
        first, last = named.get(key, (flush + 1, None))
        if first > flush:
            return True
        if directory:
            return (removed or {}).get(key, cut) < cut
        return last < cut

    faults = ["e2fsck: " + line for line in judge_fsck(output, moved, lost, may_lose)]

    def parent_ok(n):
        # Whether inode `n` may be the `..` of a directory the check kept
        # with no name: the root, or a live directory no walk from the root
        # reached.
        if n == 2:
            return True
        if reader is None or n in reader.seen:
            return False
        try:
            node = reader.inode(n)
        except (struct.error, IndexError):
            return False
        return node is not None and node[2] != 0 and node[0] & 0xF000 == 0x4000

    if mended:
        faults += ["e2fsck: the check did not set: " + line
                   for line in unmended(output, parent_ok)]
    why = unfinished(p.returncode, output)
    if why:
        faults.append(why)
    faults += read
    bad, kept = judge_synced(found, synced, cut, names_at)
    faults += bad
    if stored is not None:
        bad, slots = stored.faults(reader.slots if reader else None, cut)
        faults += bad
        kept += slots
    return faults + judge_saved(found, saved, cut), kept


def judge_synced(found, synced, cut, names_at=None):
    """What is wrong at cut `cut` with the synced files, `synced` as
    `Run.windows` gives them, of a volume whose files are `found`, as
    `Reader.walk` gives them; and how many of them the cut had to keep.
    `names_at` is as for `judge_image`."""
    faults = []
    kept = 0
    for _, names, times, size, crc, need, until in synced:
        if need <= cut <= until:
            kept += 1
            there = [name for name in names if name in found]
            if names_at and not any(found[name][1:] == (size, crc, True) for name in there):
                there += sorted(name for name in names_at(names, times, cut) - set(names)
                                if name in found)
            if not there:
                faults.append("%s, synced, is not there" % " or ".join(names))
                continue
            if any(found[name][1:] == (size, crc, True) for name in there):
                continue
            _, got, _, own = found[there[0]]
            faults.append("%s, synced with %d bytes, holds %d bytes %s"
                          % (there[0], size, got, "of another digest" if own else "not its own"))
    return faults, kept


def judge_saved(found, saved, cut):
    """The files of `saves` that are not whole at cut `cut` on a volume whose
    files are `found`, from the cut on that `saved` gives each."""
    return ["%s, saved by a rename over it, %s"
            % (name, "holds no generation whole" if name in found else "is not there")
            for name, need in (saved or {}).items()
            if need <= cut and not (name in found and found[name][3])]


# The run the processes of the pool judge, which they inherit at the fork.
RUN = None

# The cuts one process of the pool judges before it ends, so that a run gives
# back the memory of each part it has judged.
PER_PROCESS = 96


def work_on(job):
    """Judge the cuts of one process, `job` being (index, cuts, most, how),
    and return the first `most` that fail, with their faults, the synced
    files the cuts kept and the volumes mounted. With `how`, the kernel, the
    root and QEMU, each volume that passes is judged again after the mount's
    own repair (`Mounter`)."""
    index, cuts, most, how = job
    run = RUN
    image = Image(run, os.path.join(run.work, "cut.%d.img" % index))
    mounter = Mounter(run, index, how) if how else None
    failed = []
    try:
        for c, f, kept in cuts:
            if len(failed) >= most:
                break
            image.advance(f)
            faults = image.judge(kept, c, mounter.slot() if mounter else None)
            if faults:
                failed.append((c, f, kept, faults))
            elif mounter:
                failed += mounter.add(c, f, kept, image.at)
        if mounter and len(failed) < most:
            failed += mounter.mount()
    finally:
        image.close()
        if mounter:
            mounter.close()
    return failed, image.synced, mounter.mounted if mounter else 0


def key(fault):
    """`fault` without what a smaller cut may change beside it: the numbers
    a bitmap marks used that nothing uses."""
    return re.sub(r"\s*-(\d+|\(\d+--\d+\))", "", fault)


def kind(fault):
    """`fault` with its numbers and names left out, so that the faults of one
    kind read alike, and with the numbers a bitmap marks used that nothing
    uses left out too."""
    head, _, text = key(fault).rpartition("e2fsck: ")
    text = re.sub(r"(?<!\w)\d+", "N", re.sub(r"'[^']*'|(?<![\w])/[^ ,]*", "X", text))
    return head + ("e2fsck: " if _ else "") + text


def narrow(run, c, f, kept, first, image_of=Image):
    """Make the failed cut (`c`, `f`, `kept`) smaller: drop each kept write
    that its fault `first` does not need, then put back each dropped write
    in turn to find one that ends the fault. Return the kept writes, the
    write the fault needed on the disk first or None, and the faults. The
    cuts are judged by an object `image_of` makes, as `Image` is."""
    image = image_of(run, os.path.join(run.work, "narrow.img"))
    want = key(first)
    try:
        image.advance(f)
        keep = list(kept)
        for k in reversed(kept):
            trial = [x for x in keep if x != k]
            if want in map(key, image.judge(trial, c)):
                keep = trial
        needed = None
        for k in range(f + 1, c):
            if k in keep or run.entries[k].flush:
                continue
            if want not in map(key, image.judge(sorted(keep + [k]), c)):
                needed = k
                break
        faults = image.judge(keep, c)
    finally:
        image.close()
    return keep, needed, faults


def keep_cut(run, c, f, kept, path):
    """Write to `path` the volume of the cut (c, f, kept), as it was before
    any check."""
    image = Image(run, path + ".tmp")
    try:
        image.advance(f)
        for k in kept:
            image.write(k)
        shutil.copyfile(image.path, path)
    finally:
        image.close()


def describe(run, k):
    """Entry `k` as the blocks of the volume it writes and what they hold,
    each kind once, since one request may write blocks of several kinds."""
    e = run.entries[k]
    if e.flush or e.length == 0:
        return "entry %d, a flush" % k if e.flush else "entry %d, no bytes" % k
    with open(os.path.join(run.work, "base.img"), "rb") as f:
        vol = Volume(f.read(8192))
    first = e.disk // vol.bsize
    last = (e.disk + e.length - 1) // vol.bsize
    blocks = "block %d" % first if first == last else "blocks %d-%d" % (first, last)
    roles = []
    for b in range(first, last + 1):
        if vol.role(b) not in roles:
            roles.append(vol.role(b))
    return "entry %d, %s, %s" % (k, blocks, " and ".join(roles))


class SockFilter(ctypes.Structure):
    """Linux's struct sock_filter, one instruction of a classic BPF program."""
    _fields_ = [("code", ctypes.c_uint16), ("jt", ctypes.c_uint8), ("jf", ctypes.c_uint8),
                ("k", ctypes.c_uint32)]


class SockFprog(ctypes.Structure):
    """Linux's struct sock_fprog, a program of `len` instructions."""
    _fields_ = [("len", ctypes.c_ushort), ("filter", ctypes.POINTER(SockFilter))]


def refuse_uring():
    """Refuse io_uring_setup(2) to this process and every program it starts,
    with EPERM, as etude does to the cases it runs (posix_refuse_uring), so
    that each QEMU started here runs its main loop on epoll: on io_uring the
    loop of QEMU 10.2.1 can lose the wake-up of a guest's power off, and the
    machine runs on (dev-log/92-apps/upstream.md). It sets no_new_privs, under
    which a set-user-ID program runs as its caller. Do nothing on a system
    other than Linux; raise OSError when Linux takes no filter."""
    if not sys.platform.startswith("linux"):
        return
    libc = ctypes.CDLL(None, use_errno=True)
    # Load the call's number; io_uring_setup is 425 on i686 and x86-64 alike.
    code = (SockFilter * 4)(SockFilter(0x20, 0, 0, 0),
                            SockFilter(0x15, 0, 1, 425),
                            SockFilter(0x06, 0, 0, 0x00050000 | errno.EPERM),
                            SockFilter(0x06, 0, 0, 0x7fff0000))
    prog = SockFprog(len(code), code)
    one, zero = ctypes.c_ulong(1), ctypes.c_ulong(0)
    # PR_SET_NO_NEW_PRIVS is 38; PR_SET_SECCOMP 22 with SECCOMP_MODE_FILTER 2.
    if (libc.prctl(38, one, zero, zero, zero) != 0 or
            libc.prctl(22, ctypes.c_ulong(2), ctypes.byref(prog), zero, zero) != 0):
        e = ctypes.get_errno()
        raise OSError(e, "cannot refuse io_uring: %s" % os.strerror(e))


def main(argv):
    global RUN, SILENCE  # pylint: disable=global-statement
    seed = 6315
    jobs = 4
    most = 3
    kills = False
    how = None
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--seed":
            seed = int(args.pop(0))
        elif opt == "--jobs":
            jobs = int(args.pop(0))
        elif opt == "--most":
            most = int(args.pop(0))
        elif opt == "--kills":
            kills = True
        elif opt == "--every":
            kills = "every"
        elif opt == "--patient":
            SILENCE = None
        elif opt == "--mount" and len(args) >= 3:
            how = tuple(os.path.abspath(a) if n < 2 else a for n, a in enumerate(args[:3]))
            del args[:3]
        else:
            args = []
    if len(args) != 1:
        print("usage: replay.py [--seed S] [--jobs N] [--most M] [--kills | --every]\n"
              "                 [--mount KERNEL ROOT QEMU] [--patient] DIR", file=sys.stderr)
        return 2
    if (how and os.path.isdir(MEMORY) and
            os.stat(args[0]).st_dev != os.stat(MEMORY).st_dev):
        print("replay: fail: --mount writes a volume for each cut: copy %s to %s first"
              % (args[0], MEMORY))
        return 1
    run = Run(args[0], seed)
    entries = run.entries
    blocks = sum(1 for e in entries if not e.flush)
    flushes = len(entries) - blocks
    print("replay: seed %d: %d writes of %d blocks, %d flushes, %d synced files"
          % (seed, len(run.sent()), blocks, flushes, len(run.synced)), flush=True)
    whole = Image(run, os.path.join(run.work, "whole.img"))
    try:
        whole.advance(len(entries))
        with open(os.path.join(run.work, "disk.img"), "rb") as f:
            same = f.read() == whole.map[:]
    finally:
        whole.close()
    if not same:
        print("replay: fail: with every write kept, the volume differs from the disk")
        return 1
    cuts = run.every() if kills == "every" else run.cuts(kills)
    parts = [(n, cuts[at:at + PER_PROCESS], most, how)
             for n, at in enumerate(range(0, len(cuts), PER_PROCESS))]
    RUN = run
    with multiprocessing.get_context("fork").Pool(jobs, maxtasksperchild=1) as pool:
        done = pool.map(work_on, parts, chunksize=1)
    failed = [x for part, _, _ in done for x in part]
    synced = sum(n for _, n, _ in done)
    mounted = sum(n for _, _, n in done)
    if kills == "every":
        print("replay: %d cuts at each of the %d writes, after %d flushes, %d synced files "
              "kept in them" % (len(cuts), run.kills, run.spans, synced))
    else:
        print("replay: %d cuts between %d of the %d flushes, %d of them after each write, "
              "%d synced files kept in them" % (len(cuts), run.spans, flushes, run.kills, synced))
    if how:
        print("replay: %d of the cuts mounted after e2fsck -fn passed them, and judged again"
              % mounted)
    if not failed:
        print("replay: pass: %d cuts, seed %d" % (len(cuts), seed))
        return 0
    failed.sort(key=lambda cut: cut[:2])
    kinds = {}
    for c, f, kept, faults in failed:
        for name in set(map(kind, faults)):
            if name not in kinds:
                kinds[name] = [0, c]
            kinds[name][0] += 1
    for name, (n, c) in sorted(kinds.items(), key=lambda item: item[1][1])[:12]:
        print("replay: kind, in %d of the cuts that failed, first at entry %d: %s" % (n, c, name))
    for c, f, kept, faults in failed[:most]:
        print("replay: cut at entry %d, flush at %d, kept %s" % (c, f, kept))
        for line in faults[:12]:
            print("replay:   %s" % line)
    c, f, kept, faults = failed[0]
    first = faults[0]
    keep_cut(run, c, f, kept, os.path.join(run.work, "cut-%d.img" % c))
    print("replay: the first failed cut's volume is kept beside its log: cut-%d.img" % c)
    if first.startswith("after the mount's repair: "):
        print("replay: fail: %s%d of %d cuts, the first at entry %d: %s"
              % ("at least " if len(failed) >= most else "", len(failed), len(cuts), c, first))
        return 1
    keep, needed, faults = narrow(run, c, f, kept, first)
    print("replay: the first cut narrowed to its fault, seed %d, cut at entry %d, flush at %d: %s"
          % (seed, c, f, first))
    for k in keep:
        print("replay:   on the disk: %s" % describe(run, k))
    if needed is not None:
        print("replay:   not on the disk, and needed first: %s" % describe(run, needed))
    for line in faults[:12]:
        print("replay:   %s" % line)
    print("replay: fail: %s%d of %d cuts, the first at entry %d: %s"
          % ("at least " if len(failed) >= most else "", len(failed), len(cuts), c, first))
    return 1


if __name__ == "__main__":
    refuse_uring()
    sys.exit(main(sys.argv[1:]))
