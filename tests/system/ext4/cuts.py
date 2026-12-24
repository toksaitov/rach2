#!/usr/bin/env python3
"""cuts.py: cut the power at points of a logged run on ext3 or ext4, replay
the journal of what each cut leaves in three ways, and judge each replay.

A run directory, which check.py makes, is that of ../ext2cut/replay.py:
base.img, disk.img, log, notes and case. A cut keeps every write before the
last flush before it, and of the writes after that flush any part, in any
order: all of them, all but one, one alone, or a part drawn by the seed.

Each cut's volume is replayed by e2fsck -E journal_only, and by Rach2's own
replay, a program that --replay names, or without it by the model of
journal.py. The two volumes must then be equal, byte by byte, but for the
fields of the two superblocks that FREE names. e2fsck ends the volume's
orphans in the same run, so where there are some debugfs replays in its
place, by the same code of e2fsprogs. A sample of the cuts, one in SAMPLE, is
mounted by Linux too and unmounted.

What e2fsck left is judged by what the log says and by no replay's word:

* The metadata is that of the last transaction whose commit is on the disk,
  and of all before it, block by block (journal.py's History).
* e2fsck -f then finds nothing, but for the inodes on the volume's lists of
  orphans, which it ends: none other, and no other fault. The superblock's two
  totals of what is free may be behind, since Linux writes them at an unmount
  and goes by the groups' counts at a mount.
* What a sync answered for is there with its bytes, under the names it may
  have; each file holds its own bytes, old or new by the block, or none; and
  a block that a map names as written holds what was written to it.
* What the case itself asks (cases.py).

A cut inside a replay is judged in the same way: the writes of the model's
replay, or those the program says it made, are cut in turn, with the writes
since its last flush kept in part, and the next replay must end in the same
volume.

Usage: python3 -I cuts.py [--seed S] [--jobs N] [--cuts N] [--most M]
           [--replay PROGRAM] [--fault FAULT] [--linux KERNEL INITRD]
           [--patient] DIR

--fault makes the model's replay, or the disk, wrong in one way (journal.py's
FAULTS), so that the judge can be seen to find it. The last line is `cuts:
pass: ...` or `cuts: fail: ...`, and the status 0 or 1, or 3 for a case that
is void, whose log does not hold what it is there to force.
"""

import ctypes
import mmap
import multiprocessing
import os
import random
import re
import select
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(1, os.path.join(os.path.dirname(HERE), "ext2cut"))
import cases  # noqa: E402  pylint: disable=wrong-import-position
import journal  # noqa: E402  pylint: disable=wrong-import-position
import replay  # noqa: E402  pylint: disable=wrong-import-position
import volume  # noqa: E402  pylint: disable=wrong-import-position

# The cuts of a run when --cuts names no other number, and those one process
# judges before it ends.
CUTS = 2000
PART = 50
# One cut in SAMPLE is mounted by Linux, MOUNTS volumes to a guest; and in one
# in INSIDE, at most, the replay itself is cut, at INNER points.
SAMPLE = 50
MOUNTS = 8
INSIDE = 50
INNER = 24
# The seconds a guest may say nothing.
SILENCE = 300
PIECE = 1 << 20
# The fields of the volume's superblock and of the journal's that two replays
# may leave with different values, by name, as (offset, bytes). The mark of an
# orphan file in use, the third byte of s_feature_ro_compat, goes with e2fsck.
FREE = {"s_wtime": (48, 4), "orphan_present": (102, 1), "s_kbytes_written": (376, 8),
        "s_wtime_hi": (628, 1), "s_checksum": (1020, 4)}
FREE_JOURNAL = {"s_sequence": (24, 4), "s_start": (28, 4), "s_head": (88, 4),
                "s_checksum": (252, 4)}
# The fields of the volume's superblock that drivers and replays write beside
# the journal: those of FREE, the counts, which are the descriptors' to say,
# the state, the mounts, the mark of a journal to replay and that of the
# orphan file.
BESIDE = dict(FREE, s_free_blocks_count=(12, 4), s_free_inodes_count=(16, 4), s_mtime=(44, 4),
              s_mnt_count=(52, 2), s_state=(58, 2), s_feature_incompat=(96, 4),
              s_feature_ro_compat=(100, 4), s_last_mounted=(136, 64),
              s_free_blocks_hi=(344, 4), s_mtime_hi=(629, 1))
# The lines of e2fsck that say no fault, and those that end an orphan.
QUIET = re.compile(r"|e2fsck 1\..*|Pass \d.*|\S+: recovering journal|"
                   r"\S+: \d+/\d+ files \(.*\), \d+/\d+ blocks|"
                   r"\S+: \*+ FILE SYSTEM WAS MODIFIED \*+|\S+: clean, .*")
TOTALS = re.compile(r"^Free (?:blocks|inodes) count wrong \(\d+, counted=\d+\)\.\nFix\? yes\n",
                    re.M)
ORPHAN = re.compile(r"(?:\S+: )?(?:Clearing|Truncating) orphaned inode (\d+) \(.*\)")
MEMCMP = ctypes.CDLL(None).memcmp
MEMCMP.argtypes = (ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t)


class Run(replay.Run):
    """A logged run on a volume with a journal, its transactions and its
    cuts."""

    def __init__(self, work, seed, fault=None):
        super().__init__(work, seed)
        with open(os.path.join(work, "base.img"), "rb") as f:
            self.base = f.read()
        self.vol = volume.Volume(self.base)
        self.history = journal.History(self.base, self.vol, self.entries, self.log)
        with open(os.path.join(work, "case")) as f:
            self.words = f.read()
        self.check = cases.find(self)
        if fault in ("flush1", "flush2"):
            self.drop_flushes(fault)

    def named_nodes(self):
        """Nothing: a journaled volume keeps every inode's name whole, which
        e2fsck -f says, so no inode may be without one."""
        return {}

    def drop_flushes(self, fault):
        """Have the disk lose each flush before (`flush1`) or behind
        (`flush2`) a write that moves the journal's tail, as a checkpoint
        without it would leave the disk: turn it into a write of nothing."""
        flushes = [k for k, e in enumerate(self.entries) if e.flush]
        for k, _, _ in self.history.tails[1:]:
            near = [f for f in flushes if (f < k) == (fault == "flush1")]
            if near:
                at = near[-1] if fault == "flush1" else near[0]
                self.entries[at] = replay.Entry(False, 0, 0, 0, self.entries[at].end)

    def points(self, most):
        """At most `most` cuts, each (C, F, kept) as in replay.py: after each
        write W since the last flush F every write since F; then, in turns,
        every one but one, W alone, and parts of them drawn by the seed. With
        more writes than `most` the writes are drawn too. A cut comes once."""
        rng = random.Random(self.seed)
        spans = []
        last = -1
        for k, e in enumerate(self.entries):
            if e.flush:
                last = k
            elif e.length:
                spans.append((k, last))
        writes = [k for k, _ in spans]
        self.writes = len(spans)
        if len(spans) > most:
            spans = sorted(rng.sample(spans, most))
        out, seen = [], set()

        def add(k, f, kept):
            name = (f, tuple(kept))
            if name not in seen:
                seen.add(name)
                out.append((k + 1, f, kept))

        first = {}
        for n, k in enumerate(writes):
            first[k] = n
        since = {}
        for k, f in spans:
            low = first[k]
            while low > 0 and writes[low - 1] > f:
                low -= 1
            since[k] = writes[low:first[k] + 1]
            add(k, f, since[k])
        for turn in range(64):
            before = len(out)
            for k, f in spans:
                if len(out) >= most:
                    break
                all_ = since[k]
                if turn == 0:
                    add(k, f, [k])
                elif turn == 1:
                    add(k, f, [])
                elif len(all_) > 1 and turn % 2 == 0:
                    lost = rng.choice(all_[:-1])
                    add(k, f, [x for x in all_ if x != lost])
                elif len(all_) > 1:
                    part = rng.random()
                    add(k, f, [x for x in all_ if rng.random() < part])
            if len(out) >= most or turn > 1 and len(out) == before:
                break
        out.sort(key=lambda cut: (cut[1], cut[0]))
        return out


def differ(a, b, size):
    """The numbers of the pieces of 4096 bytes in which the first `size`
    bytes of the maps `a` and `b` differ."""
    at_a = ctypes.addressof(ctypes.c_char.from_buffer(a))
    at_b = ctypes.addressof(ctypes.c_char.from_buffer(b))
    out = []
    for off in range(0, size, PIECE):
        n = min(PIECE, size - off)
        if MEMCMP(at_a + off, at_b + off, n) != 0:
            out += [p // 4096 for p in range(off, off + n, 4096)
                    if MEMCMP(at_a + p, at_b + p, 4096) != 0]
    return out


def unequal(a, b, free):
    """The bytes at which the superblocks `a` and `b` differ, but for the
    fields of `free`."""
    a, b = bytearray(a), bytearray(b)
    for at, n in free.values():
        a[at:at + n] = b[at:at + n] = bytes(n)
    return [n for n in range(len(a)) if a[n] != b[n]]


class File:
    """A file of a volume's size that is mapped, and goes with `close`."""

    def __init__(self, path, size):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
        os.ftruncate(self.fd, size)
        self.map = mmap.mmap(self.fd, size)
        self.size = size

    def take(self, fd):
        """Become a copy of the file open as `fd`."""
        at = 0
        while at < self.size:
            os.lseek(self.fd, at, os.SEEK_SET)
            n = os.sendfile(self.fd, fd, at, self.size - at)
            if n == 0:
                raise OSError("a volume is shorter than its size")
            at += n

    def close(self):
        # A pointer that ctypes made may hold the map until it is collected.
        try:
            self.map.close()
        except BufferError:
            pass
        os.close(self.fd)
        os.unlink(self.path)


def tool(*argv):
    """Run a program of e2fsprogs; its status and output."""
    env = dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null")
    p = subprocess.run(argv, stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, check=False)
    return p.returncode, p.stdout.decode("latin-1")


class Judge:
    """What one process of the pool needs to judge cuts: the image that the
    cuts go onto, and a file for each replay."""

    def __init__(self, run, path, how):
        self.run = run
        self.how = how
        self.image = replay.Image(run, path + ".cut")
        self.size = len(run.base)
        self.files = [File(path + "." + name, self.size) for name in ("e2fsck", "own", "next")]
        self.synced = 0
        self.inner = 0

    def advance(self, f):
        self.image.advance(f)

    def close(self):
        self.image.close()
        for f in self.files:
            f.close()

    def judge(self, kept, cut, deep=False, copy=None):
        """The faults of the volume at cut `cut` with the writes `kept` after
        the image's; with `deep` its replay is cut too. `copy` is given the
        volume's file, before any replay, and the files that were found."""
        undo = [(k, self.image.write(k)) for k in kept]
        try:
            return self.replays(kept, cut, deep, copy)
        finally:
            for k, old in reversed(undo):
                os.pwrite(self.image.fd, old, self.run.entries[k].disk)

    def replays(self, kept, cut, deep, copy):
        run = self.run
        theirs, own, _ = self.files
        try:
            writes = self.own_replay(self.image.fd, self.image.map)
            orphans = volume.Reader(own.map, volume.Volume(own.map)).orphans()
        except (ValueError, struct.error, IndexError) as why:
            return ["%s replay fails: %s" % (self.how.name, why)]
        faults = self.their_replay(theirs, bool(orphans))
        faults += self.compare(theirs.map, own.map, "e2fsprogs' replay and %s" % self.how.name)
        want = run.history.last(self.image.at, kept)
        faults += self.metadata(theirs.map, want)
        if deep and not faults and any(w is not None for w in writes):
            faults += self.inside(writes, cut)
        found, bad = self.files_of(theirs, cut, want)
        faults += bad
        if copy is not None and not faults:
            copy(self.image.fd, found)
        return faults

    def their_replay(self, file, orphans):
        """Replay the image onto `file` by e2fsprogs, with its `orphans` left
        as they are; return the faults."""
        file.take(self.image.fd)
        if orphans:
            # -n, since it reads the bitmaps before the replay has mended them.
            status, said = tool("debugfs", "-n", "-w", "-R", "journal_run", file.path)
            lines = said.splitlines()[1:]
        else:
            status, said = tool("e2fsck", "-y", "-E", "journal_only", file.path)
            lines = [line for line in said.splitlines() if not QUIET.fullmatch(line)]
        faults = ["e2fsprogs' replay: " + line for line in lines]
        if status not in (0, 1):
            faults.append("e2fsprogs' replay exits %d" % status)
        return faults

    def own_replay(self, fd, image):
        """Replay the volume of the file `fd`, whose map is `image`, onto the
        second file by the program or the model; return the writes and
        flushes made, as journal.Replay lists them."""
        own = self.files[1]
        own.take(fd)
        if self.how.program:
            log = own.path + ".log"
            p = subprocess.run((self.how.program, own.path, log), stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
            if p.returncode != 0:
                raise ValueError("%s exits %d: %s" % (os.path.basename(self.how.program),
                                                       p.returncode,
                                                       p.stdout.decode("latin-1").strip()[-200:]))
            entries, data = replay.parse(log)
            bs = self.run.vol.bsize
            return [None if e.flush else (e.disk // bs, data[e.data:e.data + e.length])
                    for e in entries]
        vol = volume.Volume(image)
        writes = journal.Replay(image, vol, self.run.history.map, self.how.fault).writes
        for w in writes:
            if w is not None:
                os.pwrite(own.fd, w[1], w[0] * vol.bsize)
        return writes

    def compare(self, a, b, what):
        """The faults of two replays of one volume, `a` and `b`, that differ
        in more than the fields a replay may choose."""
        run = self.run
        bs = run.vol.bsize
        sup, head = 1024, run.history.map[0] * bs
        blocks = []
        out = []
        for piece in differ(a, b, self.size):
            for at in range(piece * 4096, piece * 4096 + 4096, 1024):
                if a[at:at + 1024] == b[at:at + 1024]:
                    continue
                if at == sup:
                    bad = unequal(a[at:at + 1024], b[at:at + 1024], FREE)
                    if bad:
                        out.append("%s differ in the superblock at bytes %s" % (what, bad[:8]))
                elif at == head:
                    bad = unequal(a[at:at + 1024], b[at:at + 1024], FREE_JOURNAL)
                    if bad:
                        out.append("%s differ in the journal's superblock at bytes %s"
                                   % (what, bad[:8]))
                elif at // bs not in blocks:
                    blocks.append(at // bs)
        if blocks:
            out.append("%s differ in %d blocks, the first %d, %s"
                       % (what, len(blocks), blocks[0], self.role(blocks[0])))
        return out

    def role(self, b):
        """What block `b` of the volume holds, as the log knows it."""
        slot = self.run.history.slot_of.get(b)
        if slot is not None:
            return "block %d of the journal" % slot
        if b in self.run.history.versions:
            seqs = [self.run.history.txs[n].seq for n, _ in self.run.history.versions[b]]
            return "%s, in the transactions %s" % (self.run.vol.role(b), seqs[:8])
        return "never in the journal"

    def metadata(self, img, want):
        """The faults of the replayed volume `img` whose metadata is not that
        of transaction `want`, by its place in the history."""
        bs = self.run.vol.bsize
        home = 1024 // bs
        bad = []
        for b, data in self.run.history.metadata(want).items():
            got = img[b * bs:(b + 1) * bs]
            if got == data:
                continue
            if b == home:
                at = 1024 % bs
                wrong = unequal(got[at:at + 1024], data[at:at + 1024], BESIDE)
                if not wrong and got[:at] == data[:at] and got[at + 1024:] == data[at + 1024:]:
                    continue
            bad.append(b)
        if not bad:
            return []
        txs = self.run.history.txs
        return ["the metadata is not that of transaction %d: %d blocks differ, the first %d, %s"
                % (txs[want].seq, len(bad), bad[0], self.role(bad[0]))]

    def files_of(self, file, cut, want):
        """End the orphans of the replayed volume `file` by e2fsck -f and read
        its files; return them, by path, and the faults."""
        run = self.run
        reader = run.check.reader(file.map)
        faults = []
        try:
            orphans = reader.orphans()
        except (ValueError, struct.error, IndexError) as why:
            orphans = []
            faults.append("the orphans cannot be read: %s" % why)
        faults += run.check.before(reader, cut, want, orphans)
        status, said = tool("e2fsck", "-fy", "-E", "no_optimize_extents", file.path)
        for line in TOTALS.sub("", said).splitlines():
            m = ORPHAN.fullmatch(line)
            if m and int(m.group(1)) in orphans or QUIET.fullmatch(line):
                continue
            faults.append("e2fsck: " + line)
        if status not in (0, 1):
            faults.append("e2fsck -fy exits %d" % status)
        reader = run.check.reader(file.map)
        found = {}
        try:
            found = reader.walk()
            if replay.COMMITS_READY in found:
                faults += reader.repository(run.work)
        except (ValueError, struct.error, IndexError, KeyError) as why:
            faults.append("the volume cannot be read: %s" % why)
        faults += reader.faults
        bad, kept = replay.judge_synced(found, run.synced, cut, run.names_at)
        self.synced += kept
        faults += bad + replay.judge_saved(found, run.saved, cut)
        if run.stored is not None:
            bad, slots = run.stored.faults(reader.slots, cut)
            faults += bad
            self.synced += slots
        faults += run.check.after(reader, found, cut, want)
        return found, faults

    def inside(self, writes, cut):
        """The faults of cuts at points of a replay whose writes are `writes`:
        the next replay must end in the same volume. The cuts are at each
        write behind the first flush, and at INNER drawn before it."""
        rng = random.Random(self.run.seed * 1000003 + cut)
        own, after = self.files[1], self.files[2]
        end = writes.index(None) if None in writes else len(writes)
        points = list(range(end + 1, len(writes)))
        points += rng.sample(range(end), min(end, INNER))
        out = []
        bs = self.run.vol.bsize
        final = File(after.path + ".end", self.size)
        try:
            final.take(own.fd)
            for at in sorted(points):
                if writes[at] is None:
                    continue
                last = max([n for n in range(at) if writes[n] is None], default=-1)
                part = rng.random()
                kept = [n for n in range(last + 1, at + 1) if n == at or rng.random() < part]
                after.take(self.image.fd)
                for n in list(range(last + 1)) + kept:
                    if writes[n] is not None:
                        os.pwrite(after.fd, writes[n][1], writes[n][0] * bs)
                self.inner += 1
                self.own_replay(after.fd, after.map)
                bad = self.compare(own.map, final.map, "a replay cut at its write %d of %d and "
                                   "the next, and one that was not cut," % (at, len(writes)))
                if bad:
                    out += bad
                    break
        finally:
            own.take(final.fd)
            final.close()
        return out


class How:
    """How the volumes are replayed: Rach2's program, or None for the model
    with its fault; and the kernel and the initrd of the Linux that mounts the
    sample, or None."""

    def __init__(self, program, fault, linux):
        self.program = program
        self.fault = fault if fault in ("revoke", "commit") else None
        self.linux = linux
        self.name = "Rach2's" if program else "the model's"


class Linux:
    """The mounts of a sample of the cuts by Linux: up to MOUNTS volumes wait
    in files, and one guest mounts each writable in turn, which replays its
    journal and ends its orphans, and unmounts it. e2fsck -fn must then find
    each clean, with the files, sizes and bytes that e2fsck's replay left and
    each inode's fields but for those a mount sets."""

    def __init__(self, run, path, how):
        self.run = run
        self.path = path
        self.how = how
        self.waiting = []
        self.mounted = 0

    def add(self, cut, fd, found):
        """Take the volume of the file `fd` of `cut`, whose files are
        `found`."""
        path = "%s.linux.%d" % (self.path, len(self.waiting))
        size = len(self.run.base)
        with open(path, "wb") as f:
            f.truncate(size)
            for at in range(0, size, PIECE):
                data = os.pread(fd, PIECE, at)
                if data.count(0) != len(data):
                    f.seek(at)
                    f.write(data)
        self.waiting.append((cut, path, found))

    def full(self):
        return len(self.waiting) == MOUNTS

    def mount(self):
        """Mount the waiting volumes and judge them; return the cuts that
        fail, each with its faults."""
        if not self.waiting:
            return []
        kernel, initrd = self.how.linux
        fs = re.search(r"\bcut\.fs=(\S+)", self.run.words)
        argv = ["qemu-system-x86_64", "-accel", replay.accel(), "-cpu", "max", "-m", "256",
                "-smp", "1", "-nodefaults", "-display", "none", "-no-reboot", "-serial", "stdio",
                "-monitor", "none", "-kernel", kernel, "-initrd", initrd, "-append",
                "console=ttyS0 quiet panic=-1 cut.linux cut.check cut.disks=%d cut.fs=%s"
                % (len(self.waiting), fs.group(1) if fs else "ext4")]
        for n, (_, path, _) in enumerate(self.waiting):
            argv += ["-blockdev", "driver=file,filename=%s,node-name=m%d" % (path, n),
                     "-device", "virtio-blk-pci,drive=m%d" % n]
        said = bytearray()
        with subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as p:
            try:
                while True:
                    if not select.select([p.stdout], [], [], SILENCE)[0]:
                        said += b"\nthe guest said nothing for %d s" % SILENCE
                        break
                    chunk = os.read(p.stdout.fileno(), 65536)
                    if not chunk:
                        break
                    said += chunk
            finally:
                if p.poll() is None:
                    p.kill()
        text = said.decode("latin-1")
        failed = []
        for n, (cut, path, found) in enumerate(self.waiting):
            lines = re.findall(r"^ext2cut: disk %d .*?: (.*?)\s*$" % n, text, re.M)
            if lines != ["mounted writable", "unmounted"]:
                faults = ["Linux: %s: %s" % (lines or "said nothing of it", text.strip()[-300:])]
            else:
                faults = ["after Linux's mount: " + x for x in self.judge(path, found)]
            if faults:
                failed.append((cut, faults))
            os.unlink(path)
        self.mounted += len(self.waiting)
        self.waiting = []
        return failed

    def judge(self, path, found):
        status, said = tool("e2fsck", "-fn", path)
        faults = ["e2fsck: " + line for line in said.splitlines() if not QUIET.fullmatch(line)]
        if status != 0:
            faults.append("e2fsck -fn exits %d" % status)
        with open(path, "rb") as f:
            img = f.read()
        reader = self.run.check.reader(img)
        try:
            there = reader.walk()
        except (ValueError, struct.error, IndexError) as why:
            return faults + ["the volume cannot be read: %s" % why]
        for p in sorted(set(there) | set(found)):
            if there.get(p) != found.get(p):
                faults.append("%s is %s, and %s after e2fsck's replay"
                              % (p, there.get(p), found.get(p)))
        return faults


# The run the processes of the pool judge, which they inherit at the fork.
RUN = None


def work_on(job):
    """Judge the cuts of one part, `job` being (index, cuts, most, how), each
    cut with its number; return the first `most` that fail, the synced files
    kept, the volumes Linux mounted and the cuts inside replays."""
    index, cuts, most, how = job
    run = RUN
    path = os.path.join(run.work, "part.%d" % index)
    judge = Judge(run, path, how)
    linux = Linux(run, path, how) if how.linux else None
    failed = []

    def mount():
        for cut, faults in linux.mount():
            failed.append(cut + (faults,))

    try:
        for n, (c, f, kept) in cuts:
            if len(failed) >= most:
                break
            judge.advance(f)
            copy = None
            if linux and n % SAMPLE == 0:
                cut = (c, f, kept)
                copy = lambda fd, found, cut=cut: linux.add(cut, fd, found)  # noqa: E731
            faults = judge.judge(kept, c, n % INSIDE == INSIDE // 2, copy)
            if faults:
                failed.append((c, f, kept, faults))
            if linux and linux.full():
                mount()
        if linux and len(failed) < most:
            mount()
    finally:
        judge.close()
    return failed, judge.synced, linux.mounted if linux else 0, judge.inner


def describe(run, k):
    """Entry `k` as what it writes."""
    e = run.entries[k]
    if e.flush or e.length == 0:
        return "entry %d, a flush" % k
    bs = run.vol.bsize
    first, last = e.disk // bs, (e.disk + e.length - 1) // bs
    history = run.history
    for tx in history.txs:
        if tx.commit == k:
            return "entry %d, the commit of transaction %d" % (k, tx.seq)
        if k in tx.writes:
            return "entry %d, blocks %d-%d of the journal, of transaction %d" \
                % (k, history.slot_of[first], history.slot_of[last], tx.seq)
    where = "block %d" % first if first == last else "blocks %d-%d" % (first, last)
    if first in history.slot_of:
        return "entry %d, block %d of the journal" % (k, history.slot_of[first])
    roles = []
    for b in range(first, last + 1):
        role = run.vol.role(b) if b in history.versions else "data"
        if role not in roles:
            roles.append(role)
    return "entry %d, %s, %s" % (k, where, " and ".join(roles))


def main(argv):
    global RUN, SILENCE  # pylint: disable=global-statement
    seed, jobs, most, budget = 6315, 4, 3, CUTS
    program = fault = linux = None
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--seed":
            seed = int(args.pop(0))
        elif opt == "--jobs":
            jobs = int(args.pop(0))
        elif opt == "--cuts":
            budget = int(args.pop(0))
        elif opt == "--most":
            most = int(args.pop(0))
        elif opt == "--replay":
            program = os.path.abspath(args.pop(0))
        elif opt == "--fault" and args and args[0] in journal.FAULTS:
            fault = args.pop(0)
        elif opt == "--linux" and len(args) >= 2:
            linux = tuple(os.path.abspath(a) for a in args[:2])
            del args[:2]
        elif opt == "--patient":
            SILENCE = None
        else:
            args = []
    if len(args) != 1:
        print("usage: cuts.py [--seed S] [--jobs N] [--cuts N] [--most M] [--replay PROGRAM]\n"
              "               [--fault FAULT] [--linux KERNEL INITRD] [--patient] DIR",
              file=sys.stderr)
        return 2
    began = time.monotonic()
    how = How(program, fault, linux)
    run = Run(args[0], seed, fault)
    history = run.history
    flushes = sum(1 for e in run.entries if e.flush)
    print("cuts: seed %d: %d writes, %d flushes, %d transactions of up to %d blocks, %d synced "
          "files" % (seed, len(run.entries) - flushes, flushes, len(history.txs),
                     max((len(tx.blocks) for tx in history.txs), default=0), len(run.synced)),
          flush=True)
    whole = replay.Image(run, os.path.join(run.work, "whole.img"))
    try:
        whole.advance(len(run.entries))
        with open(os.path.join(run.work, "disk.img"), "rb") as f:
            same = f.read() == whole.map[:]
    finally:
        whole.close()
    if not same:
        print("cuts: fail: with every write kept, the volume differs from the disk")
        return 1
    void = run.check.void()
    if void:
        print("cuts: void: %s" % void)
        return 3
    cuts = list(enumerate(run.points(budget)))
    # Neighbours share the image's writes, and each part has its own.
    parts = [(n, cuts[at:at + PART], most, how) for n, at in enumerate(range(0, len(cuts), PART))]
    RUN = run
    with multiprocessing.get_context("fork").Pool(jobs, maxtasksperchild=1) as pool:
        done = pool.map(work_on, parts, chunksize=1)
    failed = sorted((x for part, _, _, _ in done for x in part), key=lambda x: x[:2])
    print("cuts: %d cuts at %d writes, %d synced files kept in them, %d mounted by Linux, %d more "
          "inside replays; %.0f s"
          % (len(cuts), run.writes, sum(d[1] for d in done), sum(d[2] for d in done),
             sum(d[3] for d in done), time.monotonic() - began))
    void = run.check.void_after(cuts)
    if void:
        print("cuts: void: %s" % void)
        return 3
    if not failed:
        print("cuts: pass: %d cuts, seed %d" % (len(cuts), seed))
        return 0
    for c, f, kept, faults in failed[:most]:
        print("cuts: cut at entry %d, flush at %d, kept %d of %d: %s"
              % (c, f, len(kept), c - f - 1, kept if len(kept) < 12 else "..."))
        for line in faults[:12]:
            print("cuts:   %s" % line)
    c, f, kept, faults = failed[0]
    replay.keep_cut(run, c, f, kept, os.path.join(run.work, "cut-%d.img" % c))
    print("cuts: the first failed cut's volume is kept beside its log: cut-%d.img" % c)
    if not faults[0].startswith(("after Linux's mount", "Linux: ")):
        keep, needed, _ = replay.narrow(run, c, f, kept, faults[0],
                                        lambda r, path: Judge(r, path, how))
        for k in keep[:12]:
            print("cuts:   on the disk: %s" % describe(run, k))
        if needed is not None:
            print("cuts:   not on the disk, and needed first: %s" % describe(run, needed))
    print("cuts: fail: %s%d of %d cuts, the first at entry %d: %s"
          % ("at least " if len(failed) >= most else "", len(failed), len(cuts), c, faults[0]))
    return 1


if __name__ == "__main__":
    replay.refuse_uring()
    sys.exit(main(sys.argv[1:]))
