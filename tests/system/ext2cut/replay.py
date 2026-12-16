#!/usr/bin/env python3
"""replay.py: cut the power at points of a logged run of the ext2cut load.

A run directory, which check.py makes, holds base.img, the volume as it was
before the run; disk.img, the volume after it; log, every write and flush the
guest sent the disk, in the format of Linux's dm-log-writes as QEMU's
blklogwrites driver writes it; load, the load's arguments; and notes, the
lines in which the guest said a file was synced or about to be removed or
moved, each with the size the log had when the host read the line.

A cut at entry C of the log keeps every write before the last flush F before
C, and of the writes between F and C each with a chance drawn for the cut, as
a disk with a volatile cache keeps them when its power is cut: what a flush
answered is on the medium, and of what came after it any part may be. The
cuts are taken at each flush, just before it and a few writes after it, and
at a random point between flushes, all from one seed, which is printed.

The volume each cut leaves is judged by e2fsck -fn and by reading it here:
e2fsck may find only what ext2.Readme.md allows after a stop, counts and
bitmaps above what is used and inodes no name reaches; every file the load
named reads back its own bytes or is empty; and every file synced before the
cut is there with its bytes. A file is synced before the cut when the entry
that held its flush is before C, which the size of the log at its note
bounds, and its removal had not begun, which the size at the note before the
removal bounds, since the guest waits for the host's answer there. A synced
file that moves must be there under its old name until its move begins, and
under its old name or its new one from then on.

The replay is checked first: with every write kept, the volume must equal
disk.img. The first failed cut is then made smaller, its kept writes one at a
time, and the writes it drops are tried one at a time back, to name the block
written too early and the block it needed first.

Usage: python3 -I replay.py [--seed S] [--jobs N] [--most M] DIR

The last line is `replay: pass: ...` or `replay: fail: ...`, and the status 0
or 1.
"""

import mmap
import multiprocessing
import os
import random
import re
import shutil
import struct
import subprocess
import sys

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
# The cuts of each kind between two flushes, and the most cuts of a run: a
# run with more flushes than that allows is cut between flushes drawn by the
# seed.
PER_FLUSH = 2
MOST_CUTS = 8000


def pattern(kind, r, i):
    """The bytes of the load's file of `kind`, round `r` and number `i`."""
    line = ("%s %d %d\n" % (kind, r, i)).encode()
    return (line * (FILE_BYTES // len(line) + 1))[:FILE_BYTES]


# The directories `moves` of load.c moves: thing i, when i % 6 is 5.
MOVED_DIR = r"/old/\d+|/new/\d+/a/b/d"


def moved_from(i):
    """The path of the synced file of thing `i` of the load's `moves` before
    its move."""
    return "/old/%d%s" % (i, "/f" if i % 6 == 5 else "")


def moved_to(i):
    """Its path after the move."""
    way = i % 6
    return "/new/%d%s%s" % (i, "" if way in (0, 2) else "/a/b", "/d/f" if way == 5 else "/f")


# The sizes of load.c's `tails`, and what its files hold at each: cut to
# SIZE_CUT bytes and made longer, a file has zeros past the cut.
SIZE_BLOCK = 4096
SIZE_CUT = 100
SIZE_GROWN = 3000


def sized(i):
    """The contents file `i` of the load's `tails` may have: its first block,
    what the cut left, and that made longer by a truncate or by a write; or,
    while the inode on the disk has the first size still, the block as the
    cut or the write left it."""
    kept = b"A" * SIZE_CUT
    zeros = kept + bytes(SIZE_BLOCK - SIZE_CUT)
    written = zeros if i % 2 == 0 else \
        zeros[:SIZE_GROWN - 1] + b"B" + zeros[SIZE_GROWN:]
    return (b"A" * SIZE_BLOCK, kept, written[:SIZE_GROWN], zeros, written)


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


class Reader:
    """Reads the names and files of the volume `img`, a bytes-like image, as
    the load made them, and lists what is wrong with them."""

    def __init__(self, img, vol, group=GROUP):
        self.img = img
        self.vol = vol
        self.group = group
        self.faults = []
        self.seen = set()

    def inode(self, ino):
        """The mode, size, links and block pointers of inode `ino`."""
        v = self.vol
        if ino < 1 or ino > v.inodes:
            return None
        g, k = divmod(ino - 1, v.ipg)
        at = v.groups[g][2] * v.bsize + k * v.isize
        mode, _, size = struct.unpack_from("<HHI", self.img, at)
        links = struct.unpack_from("<H", self.img, at + 26)[0]
        ptrs = struct.unpack_from("<15I", self.img, at + 40)
        return mode, size, links, ptrs

    def block(self, b):
        """The bytes of block `b`, zeros for a hole."""
        bs = self.vol.bsize
        if b == 0:
            return bytes(bs)
        if b >= self.vol.blocks:
            raise ValueError("block %d is past the volume" % b)
        return self.img[b * bs:(b + 1) * bs]

    def data(self, ptrs, size):
        """The first `size` bytes of a file with pointers `ptrs`, through its
        direct and single indirect blocks."""
        bs = self.vol.bsize
        need = (size + bs - 1) // bs
        blocks = list(ptrs[:12])
        if need > 12:
            ind = self.block(ptrs[12])
            blocks += list(struct.unpack_from("<%dI" % (bs // 4), ind, 0))
        if need > len(blocks):
            raise ValueError("a file of %d bytes needs a double indirect block" % size)
        return b"".join(self.block(b) for b in blocks[:need])[:size]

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

    def expect(self, path):
        """The contents the load gives the file at `path`, those of the file
        it names synced first, or None when the load makes no file there; for
        a file of the fill, the most it writes, of which the file holds the
        first."""
        m = re.fullmatch(r"/t(\d+)/(\d+)/(\d+)/f", path)
        if m and int(m.group(3)) // self.group == int(m.group(2)):
            return (pattern("t", int(m.group(1)), int(m.group(3))),)
        m = re.fullmatch(r"/keep/(\d+)\.(\d+)", path)
        if m:
            return (pattern("k", int(m.group(1)), int(m.group(2))),)
        if path == "/mix/x.tmp":
            return (MIX_BYTES,)
        m = re.fullmatch(r"/size/([fp])\.(\d+)", path)
        if m and m.group(1) == "f":
            return sized(int(m.group(2)))
        if m:
            whole = pattern("p", 0, int(m.group(2)))
            return (whole, whole[:-1])
        if re.fullmatch(r"/size/between\.\d+", path):
            return (b"",)
        m = FILL.fullmatch(path)
        if m:
            line = ("fill %s\n" % m.group(1)).encode()
            return ((line * (FILL_BYTES // len(line) + 1))[:FILL_BYTES],)
        m = re.match(r"/(?:old|new)/(x\.)?(\d+)", path)
        if m:
            i = int(m.group(2))
            if path == "/old/x.%d" % i and i % 6 == 4:
                return (pattern("x", 0, i),)
            if path == moved_from(i):
                return (pattern("m", 0, i),) + ((pattern("x", 0, i),) if i % 6 == 4 else ())
            if path == moved_to(i):
                return (pattern("m", 0, i),)
        return None

    def walk(self, ino=2, path=""):
        """Check every file below directory `ino`: each the load named holds
        its own bytes or none, and each directory is one the load makes.
        Return the files found, by path, with their inode."""
        found = {}
        for name, child in self.entries(ino):
            p = path + "/" + name
            node = self.inode(child)
            if node is None:
                self.faults.append("%s names inode %d, past the volume's" % (p, child))
                continue
            mode, size, links, ptrs = node
            kind = mode & 0xF000
            if mode == 0 or links == 0:
                # e2fsck says so in its own words.
                continue
            if kind == 0x4000:
                if not re.fullmatch(r"/lost\+found|/keep|/mix|/size|/t\d+(/\d+(/\d+)?)?|/old|/new|"
                                    r"/new/\d+(/a(/b)?)?|" + MOVED_DIR, p):
                    self.faults.append("%s is a directory the load makes nowhere" % p)
                    continue
                if child in self.seen:
                    if re.fullmatch(MOVED_DIR, p):
                        # Both names stay until the old one goes, which
                        # e2fsck reports.
                        continue
                    self.faults.append("%s names directory %d, named before" % (p, child))
                    continue
                self.seen.add(child)
                found.update(self.walk(child, p))
            elif kind == 0x8000 and re.fullmatch(r"/size/big\.[ab]", p):
                # Sparse and past 2 GiB: e2fsck says whether the superblock
                # has `large_file`.
                found[p] = (child, size, True)
            elif kind == 0x8000:
                want = self.expect(p)
                if want is None:
                    self.faults.append("%s is a file the load makes nowhere" % p)
                    continue
                got = self.data(ptrs, size)
                if FILL.fullmatch(p):
                    want = (want[0][:size],)
                if size != 0 and got not in want:
                    self.faults.append("%s, inode %d, holds %d bytes that are not its own: %r"
                                       % (p, child, size, got[:24]))
                found[p] = (child, size, got == want[0])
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


def freed_only(text):
    """Whether a bitmap's differences, `text`, are only numbers it marks used
    that nothing uses, each -N or -(N--M)."""
    return re.fullmatch(r"(\s*-(\d+|\(\d+--\d+\)))+\s*", text) is not None


def judge_fsck(output):
    """The lines of e2fsck -fn's `output` that a stop may not leave. A
    directory no name reaches, which pass 3 calls unconnected, is an rmdir
    whose free the stop kept from the disk, which the kernel's check gives a
    count of 0, as ext2.Readme.md's check says. Its `..` may name a removed
    inode, since the free of a directory and of its parent go back with no
    order between them; and e2fsck counts its `..` as a name of a live
    parent, whose count the rmdir lowered, so the parent's count may be below
    e2fsck's by as many such directories. A directory renamed into another may
    have both names and a `..` naming the parent it left, as ext2.Readme.md
    lets a stop leave: e2fsck then counts the second name of the directory,
    and the `..` as a name of the parent it left, whose count the rename may
    have lowered."""
    bad = []
    unconnected = {int(n) for n in
                   re.findall(r"^Unconnected directory inode (\d+) \(", output, re.M)}
    orphans = {}
    for n, parent in re.findall(r"^'\.\.' in .* \((\d+)\) is .* \((\d+)\), should be "
                                r"<The NULL inode> \(0\)\.", output, re.M):
        if int(n) in unconnected:
            orphans[int(parent)] = orphans.get(int(parent), 0) + 1
    for p, parent in re.findall(r"^'\.\.' in (.*) \(\d+\) is .* \((\d+)\), should be "
                                r".* \(\d+\)\.", output, re.M):
        if re.fullmatch(MOVED_DIR, p) and int(parent) != 0:
            orphans[int(parent)] = orphans.get(int(parent), 0) + 1
    for p, n in re.findall(r"^Entry '.*' in .* \(\d+\) is a link to directory (.*) "
                           r"\((\d+)\)\.", output, re.M):
        if re.fullmatch(MOVED_DIR, p):
            orphans[int(n)] = orphans.get(int(n), 0) + 1
    for line in output.splitlines():
        line = line.rstrip()
        if line == "" or line.startswith(FIXED) or SUMMARY.match(line):
            continue
        m = re.fullmatch(r"Deleted inode (\d+) has zero dtime\.  Fix\? no", line)
        if m:
            continue
        m = re.fullmatch(r"Unattached (zero-length )?inode (\d+)(\.  Clear\? no)?", line)
        if m:
            continue
        m = re.fullmatch(r"Inode (\d+) ref count is (\d+), should be (\d+)\.  Fix\? no", line)
        if m and int(m.group(2)) + orphans.get(int(m.group(1)), 0) >= int(m.group(3)):
            continue
        m = re.fullmatch(r"Inode (\d+), i_(size|blocks) is (\d+), should be (\d+)\.  Fix\? no", line)
        if m and int(m.group(3)) < int(m.group(4)):
            continue
        m = re.fullmatch(r"Unconnected directory inode (\d+) \(.*\)", line)
        if m:
            continue
        m = re.fullmatch(r"Entry '\.\.' in .* \((\d+)\) has (deleted/unused inode \d+\.  "
                         r"Clear\? no|an incorrect filetype \(was \d+, should be \d+\)\.)", line)
        if m and int(m.group(1)) in unconnected:
            continue
        m = re.fullmatch(r"'\.\.' in .* \((\d+)\) is .* \(\d+\), should be "
                         r"<The NULL inode> \(0\)\.(\s*Fix\? no)?", line)
        if m and int(m.group(1)) in unconnected:
            continue
        m = re.fullmatch(r"'\.\.' in (.*) \(\d+\) is .* \((\d+)\), should be .* \(\d+\)\."
                         r"(\s*Fix\? no)?", line)
        if m and re.fullmatch(MOVED_DIR, m.group(1)) and int(m.group(2)) != 0:
            continue
        m = re.fullmatch(r"Entry '.*' in .* \(\d+\) is a link to directory (.*) \(\d+\)\."
                         r"(\s*Clear\? no)?", line)
        if m and re.fullmatch(MOVED_DIR, m.group(1)):
            continue
        m = re.fullmatch(r"(Block|Inode) bitmap differences: (.*)", line)
        if m and freed_only(m.group(2)):
            continue
        bad.append(line)
    return bad


class Run:
    """A logged run and its cuts, shared by the processes that judge them."""

    def __init__(self, work, seed):
        self.work = work
        self.seed = seed
        self.entries, self.log = parse(os.path.join(work, "log"))
        with open(os.path.join(work, "load")) as f:
            m = re.search(r"\bcut\.group=(\d+)", f.read())
        self.group = int(m.group(1)) if m else GROUP
        self.notes = []
        with open(os.path.join(work, "notes")) as f:
            for line in f:
                what, kind, r, i, size = line.split()
                self.notes.append((what, kind, int(r), int(i), int(size)))
        self.synced = self.windows()

    def windows(self):
        """Each synced file's paths and the cuts C, from `need` to `until`,
        at which it must be there under one of them with its bytes: until its
        move begins its old path alone, and then that or the new one."""
        removed = {}
        for what, kind, r, i, size in self.notes:
            if what != "synced":
                removed[(kind, r, i)] = prefix(self.entries, size)
        out = []
        for what, kind, r, i, size in self.notes:
            if what != "synced":
                continue
            if kind == "m":
                path = moved_from(i)
            elif kind == "t":
                path = "/t%d/%d/%d/f" % (r, i // self.group, i)
            else:
                path = "/keep/%d.%d" % (r, i)
            need = prefix(self.entries, size)
            until = removed.get((kind, r, i), len(self.entries))
            out.append(((path,), need, until))
            if kind == "m" and (kind, r, i) in removed:
                out.append(((path, moved_to(i)), until + 1, len(self.entries)))
        return out

    def cuts(self):
        """The cuts, each (C, F, kept): the entry C before which the power
        goes, the last flush F before it, -1 when there is none, and the
        entries after F that the disk kept, each with a chance drawn for the
        cut. Between two flushes come PER_FLUSH cuts at the later flush,
        PER_FLUSH a few writes after the earlier one, and PER_FLUSH at a
        random write between."""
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
        out.sort(key=lambda cut: (cut[1], cut[0]))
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

    def judge(self, kept, cut):
        """The faults of the image with `kept` on it at cut `cut`; it is
        left as it was."""
        undo = [(k, self.write(k)) for k in kept]
        try:
            faults, synced = judge_image(self.path, self.map, self.run.synced, cut)
            self.synced += synced
            return faults
        finally:
            for k, old in reversed(undo):
                os.pwrite(self.fd, old, self.run.entries[k].disk)

    def close(self):
        self.map.close()
        os.close(self.fd)
        os.unlink(self.path)


def judge_image(path, img, synced, cut):
    """The faults of the volume at `path`, `img` its bytes, at cut `cut`:
    e2fsck's lines a stop may not leave, the files that hold other bytes, and
    the synced files not there with their bytes; and how many synced files
    the cut had to keep."""
    env = dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null")
    p = subprocess.run(["e2fsck", "-fn", path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, check=False)
    output = p.stdout.decode("latin-1")
    faults = ["e2fsck: " + line for line in judge_fsck(output)]
    if p.returncode not in (0, 4):
        faults.append("e2fsck -fn exits %d" % p.returncode)
    try:
        reader = Reader(img, Volume(img), RUN.group)
        found = reader.walk()
        faults += reader.faults
    except (ValueError, struct.error, IndexError) as why:
        faults.append("the volume cannot be read: %s" % why)
        found = {}
    kept = 0
    for names, need, until in synced:
        if need <= cut <= until:
            kept += 1
            there = [name for name in names if name in found]
            if not there:
                faults.append("%s, synced, is not there" % " or ".join(names))
            elif not any(found[name][2] for name in there):
                faults.append("%s, synced, holds %d bytes not its own"
                              % (there[0], found[there[0]][1]))
    return faults, kept


# The run the processes of the pool judge, which they inherit at the fork.
RUN = None


def work_on(job):
    """Judge the cuts of one process, `job` being (index, cuts, most), and
    return the first `most` that fail, with their faults."""
    index, cuts, most = job
    run = RUN
    image = Image(run, os.path.join(run.work, "cut.%d.img" % index))
    failed = []
    try:
        for c, f, kept in cuts:
            image.advance(f)
            faults = image.judge(kept, c)
            if faults:
                failed.append((c, f, kept, faults))
                if len(failed) >= most:
                    break
    finally:
        image.close()
    return failed, image.synced


def key(fault):
    """`fault` without what a smaller cut may change beside it: the numbers
    a bitmap marks used that nothing uses."""
    return re.sub(r"\s*-(\d+|\(\d+--\d+\))", "", fault)


def narrow(run, c, f, kept, first):
    """Make the failed cut (`c`, `f`, `kept`) smaller: drop each kept write
    that its fault `first` does not need, then put back each dropped write
    in turn to find one that ends the fault. Return the kept writes, the
    write the fault needed on the disk first or None, and the faults."""
    image = Image(run, os.path.join(run.work, "narrow.img"))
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


def describe(run, k):
    """Entry `k` as the blocks of the volume it writes and what they hold."""
    e = run.entries[k]
    with open(os.path.join(run.work, "base.img"), "rb") as f:
        vol = Volume(f.read(8192))
    first = e.disk // vol.bsize
    last = (e.disk + e.length - 1) // vol.bsize
    blocks = "block %d" % first if first == last else "blocks %d-%d" % (first, last)
    return "entry %d, %s, %s" % (k, blocks, vol.role(first))


def main(argv):
    seed = 6315
    jobs = 4
    most = 3
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--seed":
            seed = int(args.pop(0))
        elif opt == "--jobs":
            jobs = int(args.pop(0))
        elif opt == "--most":
            most = int(args.pop(0))
        else:
            args = []
    if len(args) != 1:
        print("usage: replay.py [--seed S] [--jobs N] [--most M] DIR", file=sys.stderr)
        return 2
    run = Run(args[0], seed)
    entries = run.entries
    writes = sum(1 for e in entries if not e.flush)
    flushes = len(entries) - writes
    print("replay: seed %d: %d writes, %d flushes, %d synced files"
          % (seed, writes, flushes, len(run.synced)), flush=True)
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
    cuts = run.cuts()
    share = (len(cuts) + jobs - 1) // jobs
    parts = [(n, cuts[n * share:(n + 1) * share], most) for n in range(jobs)]
    global RUN  # pylint: disable=global-statement
    RUN = run
    with multiprocessing.get_context("fork").Pool(jobs) as pool:
        done = pool.map(work_on, parts)
    failed = [x for part, _ in done for x in part]
    synced = sum(n for _, n in done)
    print("replay: %d cuts between %d of the %d flushes, %d synced files kept in them"
          % (len(cuts), run.spans, flushes, synced))
    if not failed:
        print("replay: pass: %d cuts, seed %d" % (len(cuts), seed))
        return 0
    failed.sort()
    for c, f, kept, faults in failed[:most]:
        print("replay: cut at entry %d, flush at %d, kept %s" % (c, f, kept))
        for line in faults[:12]:
            print("replay:   %s" % line)
    c, f, kept, faults = failed[0]
    first = faults[0]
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
    sys.exit(main(sys.argv[1:]))
