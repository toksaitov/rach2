#!/usr/bin/env python3
"""ncqcheck.py: task 6703's checks of the AHCI driver's queued commands on a
live machine, run as root over ssh with this file on standard input:

    ssh root@MACHINE python3 - VERB DIR [ARG] < ncqcheck.py

DIR must lie under /data/trial, so that nothing else of /data is written.

  write DIR       ahcisafe's load (tests/system/ahcisafe/load.c) with no
                  fault: 8 writers each write 4000 times to their own file of
                  256 blocks of 4 KiB, every sector a record of its writer,
                  block, sector and write with a CRC-32; the even writers go
                  through the page cache and fdatasync every 8 writes, the odd
                  ones use O_DIRECT and read each block back at once
  verify DIR      read every block of the writers' files twice with O_DIRECT,
                  the first pass dropping what the buffer cache holds of them,
                  and check that each holds the last write to it, whole
  soak DIR [GIB]  4 processes write GIB GiB (4 unless given) between them,
                  every sector stamped with its file and place over random
                  bytes, fdatasync every 256 MiB, then read it all back twice
                  with O_DIRECT, checking the second pass byte for byte; the
                  files are removed on every exit path
  clean DIR       remove DIR

Each verb says the counters of /proc/disk it moved, `ncqcheck: disk: NAME
BEFORE AFTER`. A process of an account numbered 1000 that signs in, by
loginctl's sessions other than its user manager's, ends write and soak within
5 s with status 3, as the machine skill asks of a step on the owner's machine.
The status is 0 when the check passed, 1 when it failed, 2 for a wrong usage
and 3 when the owner signed in.
"""

import mmap
import os
import select
import signal
import struct
import subprocess
import sys
import time
import zlib

TOP = "/data/trial/"
BLOCK = 4096
SECTOR = 512
PER_BLOCK = BLOCK // SECTOR
MAGIC = 0x41485331  # load.c's: "1SHA" read as bytes
STRIDE = 37
WRITERS, BLOCKS, BATCH, WRITES = 8, 256, 8, 4000
SOAK_MAGIC = 0x4B414F53  # "SOAK" read as bytes
CHUNK = 1 << 20
SOAK_PROCS = 4
SOAK_SYNC = 256 << 20
OWNER_UID = "1000"
# The ramp a record's filler is cut from, as load.c's `record` computes it.
RAMP = bytes(range(256)) * 3
COUNTERS = ("disk-commands", "disk-flushes", "disk-queued", "disk-queued-beside",
            "disk-queued-most", "disk-queued-errors", "disk-quarantines", "disk-overlaps",
            "disk-drains")


class Owner(Exception):
    """The owner signed in."""


class Stop(Exception):
    """A signal ended the check."""


def say(text):
    """Write one line of the check's output, whole."""
    os.write(1, ("ncqcheck: %s\n" % text).encode())


def owner():
    """Return the owner's session as loginctl lists it, or None. A machine
    without loginctl, as recovery is, has no sessions to read."""
    try:
        out = subprocess.run(["loginctl", "list-sessions", "--no-legend"], capture_output=True,
                             text=True, timeout=20, check=False).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 6 and f[1] == OWNER_UID and "manager" not in f[5]:
            return line.strip()
    return None


def counters():
    """The counters of /proc/disk this check reports, by name; none on a
    kernel without that file."""
    have = {}
    try:
        with open("/proc/disk", encoding="ascii", errors="replace") as f:
            for line in f:
                f2 = line.split()
                if len(f2) == 2 and f2[0] in COUNTERS:
                    have[f2[0]] = int(f2[1])
    except FileNotFoundError:
        pass
    return have


def say_counters(before):
    """Say each counter before the check and now."""
    after = counters()
    for name in COUNTERS:
        if name in after:
            say("disk: %s %s %s" % (name, before.get(name, "-"), after[name]))
    return after


def checked_dir(path):
    """Return `path` when it names a directory under TOP, or fail."""
    real = os.path.normpath(path)
    if not real.startswith(TOP) or real != path.rstrip("/") or len(real) <= len(TOP):
        raise SystemExit("ncqcheck: %s is not a directory under %s" % (path, TOP))
    return real


def aligned(size):
    """A buffer of `size` bytes at a page boundary, as O_DIRECT needs."""
    return mmap.mmap(-1, size)


def record(w, b, s, seq):
    """The 512 bytes load.c's `record` writes for writer w, block b, sector s
    and write seq."""
    head = struct.pack("<IIIIII", MAGIC, w, b, s, seq & 0xFFFFFFFF, seq >> 32)
    at = (w * 131 + b * 31 + s * 17 + seq * 7 + 24) & 0xFF
    body = head + RAMP[at:at + SECTOR - 4 - 24]
    return body + struct.pack("<I", zlib.crc32(body))


def fill(w, b, seq):
    """Block b of writer w as its write seq leaves it."""
    return b"".join(record(w, b, s, seq) for s in range(PER_BLOCK))


def block_of(w, seq):
    """The block writer w writes at its write seq, from 1, as load.c's."""
    return (seq * STRIDE + w * 11) % BLOCKS


def last_write(w, b, acked):
    """The last write of writer w to block b at or before write acked, or 0."""
    first = next(seq for seq in range(1, BLOCKS + 1) if block_of(w, seq) == b)
    if acked < first:
        return 0
    return first + (acked - first) // BLOCKS * BLOCKS


def judge(buf, w, b, want):
    """Return None when block b of writer w holds write `want` whole, or what
    it holds instead, sector by sector as load.c's `judge` says it."""
    if buf == fill(w, b, want):
        return None
    for s in range(PER_BLOCK):
        p = buf[s * SECTOR:(s + 1) * SECTOR]
        if p == record(w, b, s, want):
            continue
        magic, pw, pb, ps, lo, hi = struct.unpack_from("<IIIIII", p)
        if magic != MAGIC or struct.unpack_from("<I", p, SECTOR - 4)[0] != zlib.crc32(p[:-4]):
            return "w%d block %d sector %d is no whole record" % (w, b, s)
        if (pw, pb, ps) != (w, b, s):
            return "w%d block %d sector %d holds w%d block %d sector %d" % (w, b, s, pw, pb, ps)
        return "w%d block %d sector %d holds write %d, not the last, %d" % (
            w, b, s, lo | hi << 32, want)
    return "w%d block %d differs" % (w, b)


class Pump:
    """The lines the children write on one pipe, read as they come, with a
    look for the owner every 5 s."""

    def __init__(self, fd, on_line):
        self.fd = fd
        self.on_line = on_line
        self.rest = b""
        self.eof = False
        self.looked = time.monotonic()

    def turn(self):
        """Read what the pipe has within a second, hand each whole line on,
        and look for the owner when it is time; raise Owner when the owner
        has signed in."""
        ready, _, _ = select.select([self.fd], [], [], 1.0)
        if ready:
            got = os.read(self.fd, 65536)
            if not got:
                self.eof = True
            self.rest += got
            while b"\n" in self.rest:
                line, self.rest = self.rest.split(b"\n", 1)
                self.on_line(line.decode(errors="replace"))
        if time.monotonic() - self.looked >= 5:
            self.looked = time.monotonic()
            who = owner()
            if who:
                raise Owner(who)

    def until(self, done):
        """Turn until done() is true or every writer of the pipe has closed
        it; return done()."""
        while not done() and not self.eof:
            self.turn()
        return done()


def reap(pids):
    """Wait for each child of `pids`; returns their statuses by pid."""
    return {pid: os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) for pid in pids}


def end_children(pids):
    """Kill and reap every child of `pids` still running."""
    for pid in pids:
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    for pid in pids:
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass


def writer(d, w, out):
    """Writer w of `write`: its 4000 writes, then its result on `out`."""
    direct = w & 1
    path = os.path.join(d, "w%d" % w)
    acked = tried = err = 0
    fd = -1
    buf, back = aligned(BLOCK), aligned(BLOCK)
    try:
        fd = os.open(path, os.O_RDWR | (os.O_DIRECT if direct else 0))
        for seq in range(1, WRITES + 1):
            b = block_of(w, seq)
            tried = seq
            data = fill(w, b, seq)
            if direct:
                buf[:] = data
                if os.pwritev(fd, [buf], b * BLOCK) != BLOCK:
                    raise OSError(5, "short write")
                if os.preadv(fd, [back], b * BLOCK) != BLOCK:
                    raise OSError(5, "short read")
                if back[:] != data:
                    os.write(out, b"w%d block %d reads back other bytes at once after write %d\n"
                             % (w, b, seq))
                    err = -1
                    break
                acked = seq
            else:
                if os.pwrite(fd, data, b * BLOCK) != BLOCK:
                    raise OSError(5, "short write")
                if seq % BATCH == 0:
                    os.fdatasync(fd)
                    acked = seq
        if not err:
            os.fdatasync(fd)
            acked = tried
    except OSError as e:
        err = e.errno or 5
    if fd >= 0:
        os.close(fd)
    os.write(out, b"writer %d acked %d tried %d err %d\n" % (w, acked, tried, err))
    return 0 if not err and acked == WRITES else 1


def do_write(d):
    """ahcisafe's load with no fault, in d/safe; returns the status."""
    os.makedirs(d, exist_ok=True)
    zero = [b"".join(fill(w, b, 0) for b in range(BLOCKS)) for w in range(WRITERS)]
    for w in range(WRITERS):
        fd = os.open(os.path.join(d, "w%d" % w), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
        os.write(fd, zero[w])
        os.fsync(fd)
        os.close(fd)
    fsync_dir(d)
    before = counters()
    say("load %d writers of %d blocks, %d writes each" % (WRITERS, BLOCKS, WRITES))
    begun = time.monotonic()
    r, wfd = os.pipe()
    pids = []
    acked = [0] * WRITERS
    try:
        for w in range(WRITERS):
            pid = os.fork()
            if pid == 0:
                os.close(r)
                code = 1
                try:
                    code = writer(d, w, wfd)
                finally:
                    os._exit(code)
            pids.append(pid)
        os.close(wfd)
        wfd = -1

        def line(text):
            say(text)
            f = text.split()
            if len(f) == 8 and f[0] == "writer":
                acked[int(f[1])] = int(f[3])

        Pump(r, line).until(lambda: False)
        status = reap(pids)
        pids = []
    finally:
        end_children(pids)
        os.close(r)
        if wfd >= 0:
            os.close(wfd)
    took = time.monotonic() - begun
    with open(os.path.join(d, "acked.new"), "w", encoding="ascii") as f:
        f.write("%s\n" % " ".join(str(a) for a in acked))
        f.flush()
        os.fsync(f.fileno())
    os.rename(os.path.join(d, "acked.new"), os.path.join(d, "acked"))
    fsync_dir(d)
    say_counters(before)
    bad = [pid for pid, code in status.items() if code != 0]
    say("%d writes in %.1f s, %d writers failed" % (WRITERS * WRITES, took, len(bad)))
    return 1 if bad else 0


def do_verify(d):
    """Check every block of d's writers' files; returns the status."""
    with open(os.path.join(d, "acked"), encoding="ascii") as f:
        acked = [int(a) for a in f.read().split()]
    if len(acked) != WRITERS:
        say("fail: %s/acked names %d writers" % (d, len(acked)))
        return 1
    before = counters()
    buf = aligned(BLOCK * 16)
    bad = 0
    for n in (1, 2):
        for w in range(WRITERS):
            fd = os.open(os.path.join(d, "w%d" % w), os.O_RDONLY | os.O_DIRECT)
            try:
                for b0 in range(0, BLOCKS, 16):
                    got = os.preadv(fd, [buf], b0 * BLOCK)
                    if got != len(buf):
                        say("fail: pass %d: w%d at block %d read %d bytes" % (n, w, b0, got))
                        bad += 1
                        continue
                    for k in range(16):
                        b = b0 + k
                        why = judge(buf[k * BLOCK:(k + 1) * BLOCK], w, b,
                                    last_write(w, b, acked[w]))
                        if why:
                            say("fail: pass %d: %s" % (n, why))
                            bad += 1
            finally:
                os.close(fd)
    say_counters(before)
    if bad:
        say("fail: %d blocks did not read back as written" % bad)
        return 1
    say("verified %d blocks twice, each the last write to it" % (WRITERS * BLOCKS))
    return 0


def soak_chunk(template, run, proc, index):
    """Chunk `index` of process proc's file: the template with each sector's
    first 24 bytes its magic, run, process and sector number."""
    chunk = bytearray(template)
    first = index * (CHUNK // SECTOR)
    for s in range(CHUNK // SECTOR):
        struct.pack_into("<IIIIQ", chunk, s * SECTOR, SOAK_MAGIC, run, proc, 0, first + s)
    return chunk


def soak_where(buf, want, run, proc):
    """Say where the chunk read, `buf`, first differs from `want`."""
    for s in range(CHUNK // SECTOR):
        a, b = buf[s * SECTOR:(s + 1) * SECTOR], want[s * SECTOR:(s + 1) * SECTOR]
        if a == b:
            continue
        magic, prun, pproc, _, sector = struct.unpack_from("<IIIIQ", a)
        _, _, _, _, place = struct.unpack_from("<IIIIQ", b)
        if magic != SOAK_MAGIC:
            return "sector %d holds no stamp" % place
        if (prun, pproc, sector) != (run, proc, place):
            return "sector %d holds sector %d of process %d of run %08x" % (place, sector, pproc,
                                                                          prun)
        return "sector %d has its stamp and other bytes" % place
    return "the chunk differs"


def soaker(path, size, proc, run, cmd, out):
    """Process proc of `soak`: write its file, then read it twice, each phase
    begun at a byte from `cmd` and ended with the line `PHASE PROC` on `out`,
    each fault a line `fail: ...`. Returns its status."""
    template = os.urandom(CHUNK)
    chunks = size // CHUNK
    bad = 0

    def go():
        if os.read(cmd, 1) != b"g":
            os._exit(1)

    def tell(text):
        os.write(out, (text + "\n").encode())

    try:
        go()
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        for i in range(chunks):
            if os.write(fd, soak_chunk(template, run, proc, i)) != CHUNK:
                raise OSError(5, "short write")
            if (i + 1) * CHUNK % SOAK_SYNC == 0:
                os.fdatasync(fd)
        os.fdatasync(fd)
        os.close(fd)
        tell("write %d" % proc)
        buf = aligned(CHUNK)
        for n in (1, 2):
            go()
            fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
            for i in range(chunks):
                got = os.preadv(fd, [buf], i * CHUNK)
                if got != CHUNK:
                    tell("fail: process %d pass %d chunk %d read %d bytes" % (proc, n, i, got))
                    bad += 1
                elif n == 2:
                    want = soak_chunk(template, run, proc, i)
                    if buf[:] != want:
                        tell("fail: process %d: %s" % (proc, soak_where(buf[:], want, run, proc)))
                        bad += 1
            os.close(fd)
            tell("read%d %d" % (n, proc))
    except OSError as e:
        tell("fail: process %d: %s" % (proc, e))
        return 1
    return 1 if bad else 0


def do_soak(d, gib):
    """Write gib GiB in d and read it back; returns the status. The files go
    on every exit path."""
    size = gib * (1 << 30) // SOAK_PROCS // CHUNK * CHUNK
    os.makedirs(d, exist_ok=True)
    st = os.statvfs(d)
    free = st.f_bavail * st.f_frsize
    if free < 2 * gib * (1 << 30) + (4 << 30):
        say("fail: %s has %d MiB free; the soak needs twice its %d GiB and 4 GiB more"
            % (d, free >> 20, gib))
        return 1
    run = int.from_bytes(os.urandom(4), "little")
    paths = [os.path.join(d, "soak%d" % p) for p in range(SOAK_PROCS)]
    pids, cmds = [], []
    r, wfd = os.pipe()
    before = counters()
    say("soak %d GiB in %d files of %d MiB, run %08x" % (gib, SOAK_PROCS, size >> 20, run))
    try:
        for p in range(SOAK_PROCS):
            cr, cw = os.pipe()
            pid = os.fork()
            if pid == 0:
                code = 1
                try:
                    os.close(r)
                    os.close(cw)
                    for c in cmds:
                        os.close(c)
                    code = soaker(paths[p], size, p, run, cr, wfd)
                finally:
                    os._exit(code)
            os.close(cr)
            pids.append(pid)
            cmds.append(cw)
        os.close(wfd)
        wfd = -1
        done = {"write": 0, "read1": 0, "read2": 0}
        bad = [0]

        def line(text):
            f = text.split()
            if len(f) == 2 and f[0] in done:
                done[f[0]] += 1
            else:
                say(text)
                bad[0] += 1

        pump = Pump(r, line)
        mib = size * SOAK_PROCS >> 20
        for phase, what in (("write", "write and fdatasync"), ("read1", "read, first pass"),
                            ("read2", "read and check, second pass")):
            begun = time.monotonic()
            for c in cmds:
                os.write(c, b"g")
            if not pump.until(lambda: done[phase] == SOAK_PROCS):
                say("fail: the soak's processes ended before the phase %s did" % phase)
                return 1
            took = time.monotonic() - begun
            say("%s: %d MiB in %.1f s, %.0f MiB/s" % (what, mib, took, mib / took))
        pump.until(lambda: False)
        status = reap(pids)
        pids = []
        say_counters(before)
        if bad[0] or any(code != 0 for code in status.values()):
            say("fail: %d faults in the soak" % bad[0])
            return 1
        say("soak passed: %d MiB read back twice, the second pass checked byte for byte" % mib)
        return 0
    finally:
        end_children(pids)
        for c in cmds:
            os.close(c)
        os.close(r)
        if wfd >= 0:
            os.close(wfd)
        for path in paths:
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
        fsync_dir(d)
        say("soak files removed")


def fsync_dir(d):
    """Flush directory d's entries to the disk."""
    fd = os.open(d, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def do_clean(d):
    """Remove d and what it holds."""
    if os.path.isdir(d):
        subprocess.run(["rm", "-rf", "--", d], check=True)
        fsync_dir(os.path.dirname(d))
    say("removed %s" % d)
    return 0


def stopped(signo, _frame):
    """End the check by a signal, through its cleanup."""
    raise Stop(signo)


def main(args):
    """Run the verb `args` names; returns the status."""
    for signo in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(signo, stopped)
    if len(args) < 2 or args[0] not in ("write", "verify", "soak", "clean"):
        print("usage: ncqcheck.py write|verify|clean DIR | soak DIR [GIB]", file=sys.stderr)
        return 2
    d = checked_dir(args[1])
    try:
        if args[0] == "write":
            who = owner()
            if who:
                raise Owner(who)
            return do_write(os.path.join(d, "safe"))
        if args[0] == "verify":
            return do_verify(os.path.join(d, "safe"))
        if args[0] == "soak":
            who = owner()
            if who:
                raise Owner(who)
            return do_soak(os.path.join(d, "soak"), int(args[2]) if len(args) > 2 else 4)
        return do_clean(d)
    except Owner as e:
        say("a session of the owner's is open, so the check stops here: %s" % e)
        return 3
    except Stop as e:
        say("stopped by signal %d" % e.args[0])
        return 1
    except OSError as e:
        say("fail: %s" % e)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
