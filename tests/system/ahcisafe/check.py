#!/usr/bin/env python3
"""check.py: run a case of the ahcisafe suite, the data a disk on QEMU's AHCI
controller keeps through faults that come while several writers have
commands queued.

A case boots Rach2 with a RAM root whose process 1 is load.c and, as its only
disk, an ext2 volume on an AHCI port, made here with a file for each writer
of BLOCKS blocks of 4 KiB whose sectors each hold a record: the writer, the
block, the sector, a sequence number and a CRC-32 (`record`). Eight writers
write their files at once, each its own blocks in the order `block_of` gives,
write S holding sequence S: the even ones through the page cache with an
fdatasync after every BATCH writes, the odd ones with O_DIRECT, whose write
on ext2 ends with an fdatasync and which read each block back at once. Each
says on the console the last of its writes that a sync covered, which is
then acknowledged. Once every writer has acknowledged ARM writes, which puts
the faults among a full queue, the host faults the disk:

* `abort`: QEMU's blkdebug fails, with EIO, writer ABORT_WRITER's write
  ABORT_AT as often as it is sent, which the disk then reports as an aborted
  command; the others stop after RETRY_WRITES writes.
* `retry`: blkdebug fails that write once, and writer RETRY_WRITER's write
  ABORT_AT RETRIES times, as often as the driver sends a command again; the
  writers stop after RETRY_WRITES writes.
* `stall`: blkdebug holds the next write the disk takes, past the request
  deadline the kernel's arguments set, DEADLINE seconds a period, until every
  writer has stopped; then the write goes on and the load reads back.
* `reset`: QEMU's system_reset, with commands in flight; the machine starts
  again and the next boot reads back.
* `cut`: QEMU killed the moment a buffered writer says its fdatasync has
  returned, the volume kept, as a power cut leaves a disk whose cache a flush
  emptied; QEMU's blklogwrites logs every write and flush of the run.

Every case then requires that no block reads back with another writer's,
block's or place's record, a torn record, or a sequence other than 0 or one
of a write to that block, and that every block holds a write at least as new
as the last that a sync acknowledged: read by the guest from the volume
mounted afresh, after the fault in the same boot or at the next boot, and
read here from the volume after QEMU has ended. `abort` requires too that
the write the disk failed was not acknowledged, that its writer was
answered EIO and that no other writer was answered an error; `retry` that the kernel logged each failure and no writer was
answered an error; `stall` that every writer stopped with an error, EIO for each
one the held write kept waiting, and that the held write was let go. `cut`
also cuts the log at the last flush before the host read each
acknowledgement, keeping every write before that flush and none after, and
requires each write that line acknowledged there: a flush answered before a
write it covers reached the disk loses that write at such a cut.

The hold and its release go through the disk's own BlockBackend, `qemu-io
-d hd`: qemu-io on a node name attaches a BlockBackend of its own, which
drains the node and so waits for the held write for ever. QEMU also cancels
a request synchronously when the guest resets the port, and the driver resets
one whose command has been out for 89 seconds (`ahci_late`). `stall` ends long
before that, four periods of DEADLINE after the last writer's request: a hold
past it would stop QEMU, since the host lets go only when every writer has
stopped.

Usage: python3 -I tests/system/ahcisafe/check.py --list
       python3 -I tests/system/ahcisafe/check.py [--keep] [--patient]
           [--kernel FILE] [--arch ARCH] [--shape KEY=VALUE] CASE ...

The cases run in order; `--list` names them. Each prints `ahcisafe: CASE:
pass` or `ahcisafe: CASE: fail: WHY`, and the status is 0 when all passed. A
failed case's directory is kept, with the console, the volume before and
after and, for `cut`, the log and `acks`, a line for each acknowledgement
the host read: the writer, the write and the log's size when it was read;
`--keep` keeps the others too. `--kernel`
boots another kernel than the build's. `--arch` boots i686 or x86_64, the
architecture ARCH names when it names one and x86_64 otherwise. `--shape`
changes one key of SHAPE, as `--shape cpus=2`. A machine that says nothing
for SILENCE seconds fails its case, unless `--patient` leaves the end of a
stuck machine to whoever runs the script.

It needs `make ARCH=x86_64 rach2 build/x86_64/images/ahcisafe-test.krffs`,
or the same for i686 under build/, qemu-system-x86_64 or qemu-system-i386,
mke2fs and debugfs, which it finds where ../../../tools/setup/
e2fsprogs_path.py looks. QEMU's accelerator is the one RACH2_QEMU_ACCEL
names, or else KVM when /dev/kvm is there and TCG when not. The script first
refuses io_uring to itself and its QEMU, as ext2cut's replay.py does.
"""

import errno
import json
import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "tests/system/ext2cut"))
sys.path.insert(1, os.path.join(REPO, "tools/setup"))
import e2fsprogs_path  # noqa: E402  pylint: disable=wrong-import-position
import replay  # noqa: E402  pylint: disable=wrong-import-position

e2fsprogs_path.add()
# Each architecture's build directory and QEMU.
ARCHES = {"i686": ("build", "qemu-system-i386"), "x86_64": ("build/x86_64", "qemu-system-x86_64")}
SILENCE = 300
VOLUME_MIB = 32
BLOCK = 4096
SECTOR = 512
# load.c's MAGIC and STRIDE.
MAGIC = 0x41485331
STRIDE = 37

# The machine and the load: the guest's memory in MiB and its processors,
# the writers, the blocks of each one's file, the writes between an even
# writer's syncs, and the writes after which a writer stops when no fault
# has come.
SHAPE = {"memory": 256, "cpus": 4, "writers": 8, "blocks": 256, "batch": 8, "writes": 4000}
CASES = ("abort", "retry", "stall", "reset", "cut")
# The writes each writer has acknowledged before the host faults the disk.
ARM = 32
# The writer and the write whose write the disk fails in `abort`: an odd
# writer's, whose O_DIRECT write must answer EIO itself.
ABORT_WRITER = 1
ABORT_AT = 64
# The other writer whose write the disk fails in `retry`, how often, which is
# AHCI_TRIES of rach2/sys/block/ahci.c, and the writes of every writer.
RETRY_WRITER = 3
RETRIES = 5
RETRY_WRITES = 400
# The request deadline's period in `stall`, in seconds, of the four after
# which the kernel gives a request up.
DEADLINE = 2


class Failed(Exception):
    """A case's failure, with its reason."""


def accel():
    """QEMU's accelerator for this host."""
    named = os.environ.get("RACH2_QEMU_ACCEL")
    if named:
        return named
    return "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


def record(w, b, s, seq):
    """The 512 bytes of sector `s` of block `b` of writer `w` at its write
    `seq`, as load.c's `record` makes them."""
    head = struct.pack("<IIIIQ", MAGIC, w, b, s, seq)
    fill = bytes((w * 131 + b * 31 + s * 17 + (seq & 0xFFFFFFFF) * 7 + i) & 0xFF
                 for i in range(24, SECTOR - 4))
    body = head + fill
    return body + struct.pack("<I", zlib.crc32(body))


def block_of(w, seq, blocks):
    """The block writer `w` writes at its write `seq`, as load.c's."""
    return (seq * STRIDE + w * 11) % blocks


def last_write(w, b, acked, blocks):
    """The last write of writer `w` to block `b` at or before its write
    `acked`, or 0 when none was."""
    first = next(s for s in range(1, blocks + 1) if block_of(w, s, blocks) == b)
    if acked < first:
        return 0
    return first + (acked - first) // blocks * blocks


def judge(data, w, b, acked, blocks):
    """What is wrong with block `b` of writer `w` read as `data`, the
    writer's syncs having covered its writes up to `acked`, as load.c's
    `judge` decides it, or None."""
    least = last_write(w, b, acked, blocks)
    for s in range(BLOCK // SECTOR):
        p = data[s * SECTOR:(s + 1) * SECTOR]
        magic, rw, rb, rs, seq = struct.unpack_from("<IIIIQ", p, 0)
        if magic != MAGIC or struct.unpack_from("<I", p, SECTOR - 4)[0] != zlib.crc32(p[:-4]):
            return "w%d block %d sector %d is no whole record" % (w, b, s)
        if (rw, rb, rs) != (w, b, s):
            return "w%d block %d sector %d holds w%d block %d sector %d" % (w, b, s, rw, rb, rs)
        if seq != 0 and block_of(w, seq, blocks) != b:
            return "w%d block %d sector %d holds write %d, of block %d" % (
                w, b, s, seq, block_of(w, seq, blocks))
        if seq < least:
            return "w%d block %d sector %d holds write %d, older than %d acked" % (
                w, b, s, seq, least)
    return None


def run(argv):
    """Run a tool of e2fsprogs; return its output, or raise Failed when it
    fails."""
    env = dict(os.environ, E2FSPROGS_FAKE_TIME="1700000000", LC_ALL="C")
    p = subprocess.run(argv, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, check=False)
    if p.returncode != 0:
        raise Failed("%s exits %d: %s" % (argv[0], p.returncode,
                                           p.stdout.decode("latin-1").strip()[-300:]))
    return p.stdout.decode("latin-1")


def make_volume(work, path, shape):
    """Make at `path` the volume of `shape`, each writer's file holding its
    records of sequence 0, and return the volume's block of each block of
    each file."""
    files = os.path.join(work, "files")
    os.mkdir(files)
    for w in range(shape["writers"]):
        with open(os.path.join(files, "w%d" % w), "wb") as f:
            for b in range(shape["blocks"]):
                f.write(b"".join(record(w, b, s, 0) for s in range(BLOCK // SECTOR)))
    run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", str(BLOCK), "-O",
         "none,filetype,sparse_super,large_file", "-d", files, path, "%dM" % VOLUME_MIB])
    shutil.rmtree(files)
    where = {}
    for w in range(shape["writers"]):
        # debugfs names each run of the file's blocks, `(0-11):521-532`, and
        # each pointer block, `(IND):533`, which holds no data.
        listed = run(["debugfs", "-R", "stat /w%d" % w, path])
        where[w] = [0] * shape["blocks"]
        for first, last, at in re.findall(r"\((\d+)(?:-(\d+))?\):(\d+)", listed):
            for k in range(int(first), int(last or first) + 1):
                where[w][k] = int(at) + k - int(first)
        if 0 in where[w]:
            raise Failed("debugfs does not place every block of /w%d" % w)
    return where


def judge_volume(img, where, acked, shape, what):
    """Raise Failed when a block of the volume `img`, bytes, is wrong for the
    acknowledged writes `acked`; `what` names the volume."""
    for w in range(shape["writers"]):
        for b, at in enumerate(where[w]):
            bad = judge(img[at * BLOCK:(at + 1) * BLOCK], w, b, acked.get(w, 0), shape["blocks"])
            if bad:
                raise Failed("%s: %s" % (what, bad))


class Qmp:
    """QEMU's machine protocol over the two named pipes of `-chardev pipe`."""

    def __init__(self, base):
        self.base = base
        os.mkfifo(base + ".in")
        os.mkfifo(base + ".out")
        self.w = self.r = None
        self.pending = b""

    def argv(self):
        """QEMU's arguments for the monitor."""
        return ["-chardev", "pipe,id=qmp,path=%s" % self.base, "-mon", "chardev=qmp,mode=control"]

    def line(self):
        """The next line QEMU writes, as JSON; raise Failed after SILENCE
        seconds without one."""
        while b"\n" not in self.pending:
            ready, _, _ = select.select([self.r], [], [], SILENCE)
            if not ready:
                raise Failed("QEMU's monitor said nothing for %d s" % SILENCE)
            chunk = os.read(self.r, 65536)
            if not chunk:
                raise Failed("QEMU's monitor closed")
            self.pending += chunk
        raw, self.pending = self.pending.split(b"\n", 1)
        return json.loads(raw)

    def start(self):
        """Open the pipes, which QEMU holds open for reading and writing,
        and leave the protocol's greeting."""
        self.w = os.open(self.base + ".in", os.O_RDWR)
        self.r = os.open(self.base + ".out", os.O_RDWR)
        if "QMP" not in self.line():
            raise Failed("QEMU's monitor did not greet")
        self.command("qmp_capabilities")

    def command(self, name, **arguments):
        """Run the command `name` and return its answer; raise Failed on an
        error."""
        os.write(self.w, json.dumps({"execute": name, "arguments": arguments}).encode() + b"\n")
        while True:
            m = self.line()
            if "error" in m:
                raise Failed("QEMU's %s: %s" % (name, m["error"].get("desc")))
            if "return" in m:
                return m["return"]

    def hmp(self, line):
        """Run a command of the human monitor."""
        return self.command("human-monitor-command", **{"command-line": line})

    def close(self):
        """Close the pipes."""
        for fd in (self.w, self.r):
            if fd is not None:
                os.close(fd)
        self.w = self.r = None


def drive(work, case, shape):
    """QEMU's arguments for the disk of `case`, `plain` for none of the
    faults, whose top node, `disk`, the AHCI disk stands on."""
    disk = os.path.join(work, "disk.img")
    image = "driver=file,filename=%s,node-name=image,cache.no-flush=on" % disk
    if case == "cut":
        log = os.path.join(work, "log")
        open(log, "wb").close()
        return ["-blockdev", image,
                "-blockdev", "driver=file,filename=%s,node-name=log,cache.no-flush=on" % log,
                "-blockdev", "driver=blklogwrites,file=image,log=log,log-sector-size=512,"
                             "node-name=disk"]
    rules = ""
    failing = {"abort": [ABORT_WRITER], "retry": [ABORT_WRITER] + [RETRY_WRITER] * RETRIES}
    for i, w in enumerate(failing.get(case, ())):
        sector = shape["where"][w][block_of(w, ABORT_AT, shape["blocks"])] * 8
        rule = ",inject-error.%d." % i
        rules += rule + rule.join(("event=write_aio", "iotype=write", "sector=%d" % sector,
                                   "once=%s" % ("on" if case == "retry" else "off"),
                                   "errno=%d" % errno.EIO))
    return ["-blockdev", image,
            "-blockdev", "driver=blkdebug,image=image,node-name=fails" + rules,
            "-blockdev", "driver=raw,file=fails,node-name=disk"]


# The kernel's line for each command that the disk ended with an error.
FAILURE = "a command failed: "
# The lines of QEMU's and the kernel's that a case reads beside the guest's:
# a release of a held write that found none, the start of a boot and of its
# init, and a failed command.
MARKS = ("Could not resume", "boot: Rach2 Booting", "boot: starting /sbin/init",
         FAILURE)


class Machine:
    """A boot of the load, read line by line from its console."""

    def __init__(self, work, kernel, case, shape, patient, arch, name):
        build, program = ARCHES[arch]
        root = os.path.join(REPO, build, "images/ahcisafe-test.krffs")
        words = ("console=ttyS0 panic=-1 safe.writers=%d safe.blocks=%d safe.batch=%d "
                 "safe.writes=%d" % (shape["writers"], shape["blocks"], shape["batch"],
                                     shape["writes"]))
        if case == "stall":
            words += " rach2.blockdeadline=%d" % DEADLINE
        self.qmp = Qmp(os.path.join(work, name))
        disk = drive(work, case, shape)
        argv = [program, "-accel", accel(), "-cpu", "max", "-m", str(shape["memory"]),
                "-smp", str(shape["cpus"]), "-nodefaults", "-display", "none", "-no-reboot",
                "-serial", "stdio", "-kernel", kernel, "-initrd", root, "-append", words]
        argv += disk + ["-device", "ahci,id=ahci",
                        "-device", "ide-hd,id=hd,drive=disk,bus=ahci.0,werror=report,rerror=report"]
        argv += self.qmp.argv()
        self.patient = patient
        self.console = open(os.path.join(work, "console"), "ab")
        self.qemu = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        self.qmp.start()
        self.pending = b""
        self.lines = []

    def read(self):
        """The guest's next lines, from `ahcisafe: ` on, with the kernel's
        lines that start a boot and its init, or None when QEMU has
        ended."""
        while True:
            ready, _, _ = select.select([self.qemu.stdout], [], [],
                                        None if self.patient else SILENCE)
            if not ready:
                raise Failed("the machine said nothing for %d s" % SILENCE)
            chunk = os.read(self.qemu.stdout.fileno(), 65536)
            if not chunk:
                return None
            self.console.write(chunk)
            self.pending += chunk
            *lines, self.pending = self.pending.split(b"\n")
            said = []
            for raw in lines:
                line = raw.decode("latin-1").strip()
                for mark in MARKS:
                    if mark in line:
                        said.append(line[line.find(mark):])
                at = line.find("ahcisafe: ")
                if at >= 0:
                    said.append(line[at:])
            if said:
                self.lines += said
                return said

    def send(self, line):
        """Type `line` at the guest's console."""
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def kill(self):
        """End QEMU at once, as a power cut would."""
        self.qemu.send_signal(signal.SIGKILL)

    def close(self):
        """End QEMU if it runs, and wait for it."""
        if self.qemu.poll() is None:
            self.qemu.kill()
        self.qemu.wait()
        self.qmp.close()
        self.console.close()


def verify_boot(work, kernel, shape, patient, arch, acked):
    """Boot the load again on the volume a reset or a cut left, with no fault,
    and have it check the volume against `acked`."""
    m = Machine(work, kernel, "plain", shape, patient, arch, "qmp-again")
    try:
        while True:
            said = m.read()
            if said is None:
                break
            for line in said:
                if line == "ahcisafe: verify":
                    m.send("acked " + " ".join(str(acked.get(w, 0))
                                                for w in range(shape["writers"])))
    finally:
        m.close()
    end(m.lines, "the boot after the fault")


def end(lines, what):
    """Raise Failed unless `lines` show the guest's check passed."""
    for line in lines:
        if line.startswith("ahcisafe: fail"):
            raise Failed("%s: %s" % (what, line[len("ahcisafe: "):]))
    if not any(line.startswith("ahcisafe: verified") for line in lines) or \
            "ahcisafe: unmounted" not in lines:
        raise Failed("%s: the guest did not check the volume and unmount it" % what)


def parse_log(path):
    """The entries of the log at `path`, as replay.parse reads them, up to
    the first that QEMU's end cut short or never wrote, and the log."""
    with open(path, "rb") as f:
        log = f.read()
    if len(log) < 32:
        raise Failed("the log is empty")
    magic, version, _, sector = struct.unpack_from("<QQQI", log, 0)
    if magic != replay.WRITE_LOG_MAGIC or version != 1:
        raise Failed("the log has no superblock of dm-log-writes")
    entries = []
    at = sector
    while at + 32 <= len(log):
        disk, sectors, flags, _ = struct.unpack_from("<QQQQ", log, at)
        end_at = at + sector + sectors * sector
        if end_at > len(log) or flags & ~(replay.LOG_FLUSH | replay.LOG_FUA):
            break
        if flags & replay.LOG_FLUSH:
            entries.append(replay.Entry(True, 0, 0, None, end_at))
        elif sectors:
            entries.append(replay.Entry(False, disk * sector, sectors * sector, at + sector,
                                        end_at))
        else:
            break
        at = end_at
    return entries, log


def judge_cuts(work, where, shape, acks):
    """Cut the log of `work` at the last flush before the host read each line
    of `acks`, (writer, write, log size), keeping every write before that
    flush, and raise Failed when a write the line acknowledged is not there.
    Return the cuts judged."""
    entries, log = parse_log(os.path.join(work, "log"))
    with open(os.path.join(work, "base.img"), "rb") as f:
        vol = bytearray(f.read())
    applied = 0
    acked = {}
    judged = 0
    for w, seq, size in acks:
        n = replay.prefix(entries, size)
        flush = max((i for i in range(applied, n) if entries[i].flush), default=None)
        if flush is not None:
            for e in entries[applied:flush]:
                if not e.flush:
                    vol[e.disk:e.disk + e.length] = log[e.data:e.data + e.length]
            applied = flush
        since = acked.get(w, 0)
        acked[w] = max(since, seq)
        for s in range(since + 1, acked[w] + 1):
            b = block_of(w, s, shape["blocks"])
            at = where[w][b]
            bad = judge(vol[at * BLOCK:(at + 1) * BLOCK], w, b, acked[w], shape["blocks"])
            if bad:
                raise Failed("the log cut at entry %d, the last flush before w%d acked write "
                             "%d: %s" % (applied, w, seq, bad))
        judged += 1
    judge_volume(bytes(vol), where, acked, shape, "the log cut at entry %d" % applied)
    return judged


def run_case(case, work, kernel, shape, patient, arch):
    """Run `case` in the directory `work`; raise Failed on a fault."""
    base = os.path.join(work, "base.img")
    where = make_volume(work, base, shape)
    shape = dict(shape, where=where)
    if case in ("abort", "retry"):
        shape["writes"] = min(shape["writes"], RETRY_WRITES)
    disk = os.path.join(work, "disk.img")
    shutil.copyfile(base, disk)
    acked = {}
    acks = []
    final = {}
    armed = cut = False
    boots = 0
    m = Machine(work, kernel, case, shape, patient, arch, "qmp")
    try:
        while True:
            said = m.read()
            if said is None:
                break
            for line in said:
                word = line.split()
                if line.startswith("Could not resume"):
                    raise Failed("no write was held: %s" % line)
                if line.startswith("boot: Rach2 Booting"):
                    boots += 1
                    if boots > 2:
                        raise Failed("the machine started a third time")
                    continue
                if line.startswith("boot: starting /sbin/init"):
                    if boots == 2:
                        # The reset is over, and the firmware's own reset
                        # after it: a later reset of the guest ends QEMU.
                        m.qmp.command("set-action", reboot="shutdown")
                    continue
                if word[1] == "acked" and len(word) == 4:
                    w, seq = int(word[2]), int(word[3])
                    acked[w] = max(acked.get(w, 0), seq)
                    if case == "cut":
                        acks.append((w, seq, os.path.getsize(os.path.join(work, "log"))))
                    if case == "cut" and armed and not cut and w % 2 == 0:
                        m.kill()
                        cut = True
                elif word[1] == "writer" and len(word) == 11:
                    final[int(word[2])] = {"acked": int(word[4]), "tried": int(word[6]),
                                           "err": int(word[8]), "synced": int(word[10])}
                elif line.startswith("ahcisafe: disk: "):
                    print("ahcisafe: %s: %s" % (case, line[len("ahcisafe: "):]), flush=True)
                elif line == "ahcisafe: stopped":
                    if case in ("reset", "cut"):
                        raise Failed("the writers stopped before the fault: %s" % final)
                    if case == "stall":
                        m.qmp.hmp('qemu-io -d hd "resume stall"')
                    m.send("g")
                elif line == "ahcisafe: verify":
                    if case != "reset" or not armed:
                        raise Failed("the guest found the volume of a boot before")
                    m.send("acked " + " ".join(str(acked.get(w, 0))
                                                for w in range(shape["writers"])))
                if (not armed and case in ("stall", "reset", "cut") and
                        len(acked) == shape["writers"] and min(acked.values()) >= ARM):
                    armed = True
                    if case == "stall":
                        m.qmp.hmp('qemu-io -d hd "break write_aio stall"')
                    elif case == "reset":
                        # SeaBIOS resets the machine once more as it starts,
                        # so the reset action stays until the next init.
                        m.qmp.command("set-action", reboot="reset")
                        m.qmp.command("system_reset")
    finally:
        m.close()
    print("ahcisafe: %s: acknowledged %s" % (
        case, " ".join("w%d=%d" % (w, acked.get(w, 0)) for w in range(shape["writers"]))),
        flush=True)
    for w in sorted(final):
        print("ahcisafe: %s: writer %d: %s" % (case, w, final[w]), flush=True)
    if case == "cut":
        if not cut:
            raise Failed("the machine ended before the cut")
    else:
        end(m.lines, "the guest")
    if case in ("abort", "retry", "stall") and len(final) != shape["writers"]:
        raise Failed("%d of %d writers said how they ended" % (len(final), shape["writers"]))
    if case == "abort":
        r = final[ABORT_WRITER]
        if r["tried"] < ABORT_AT or no_eio(r):
            raise Failed("w%d's write %d, which the disk failed, was not answered EIO: %s"
                         % (ABORT_WRITER, ABORT_AT, r))
        if r["acked"] >= ABORT_AT:
            raise Failed("w%d's write %d, which the disk failed, was acknowledged"
                         % (ABORT_WRITER, ABORT_AT))
        for w, r in final.items():
            if w != ABORT_WRITER and (r["err"] or r["synced"] or r["acked"] != shape["writes"]):
                raise Failed("w%d paid for w%d's failed write: %s" % (w, ABORT_WRITER, r))
    if case == "retry":
        failures = sum(line.startswith(FAILURE) for line in m.lines)
        if failures != 1 + RETRIES:
            raise Failed("the kernel logged %d failed commands and not %d" % (failures, 1 + RETRIES))
        for w, r in final.items():
            if r["err"] or r["synced"] or r["acked"] != shape["writes"]:
                raise Failed("w%d did not acknowledge its %d writes: %s" % (w, shape["writes"], r))
    if case == "stall":
        if not armed:
            raise Failed("the writers never all acknowledged %d writes" % ARM)
        if any(r["err"] == 0 for r in final.values()):
            raise Failed("a writer ended with no error while the disk held a write: %s" % final)
        if any(r["err"] not in (errno.EIO, errno.EROFS) for r in final.values()) or \
                all(no_eio(r) for r in final.values()):
            raise Failed("the writers were not answered EIO: %s" % final)
    if case == "reset" and not armed:
        raise Failed("the writers never all acknowledged %d writes" % ARM)
    with open(disk, "rb") as f:
        img = f.read()
    judge_volume(img, where, acked, shape, "the volume QEMU left")
    if case == "cut":
        with open(os.path.join(work, "acks"), "w") as f:
            f.write("".join("%d %d %d\n" % a for a in acks))
        judged = judge_cuts(work, where, shape, acks)
        print("ahcisafe: cut: %d cuts of the log judged" % judged, flush=True)
        verify_boot(work, kernel, shape, patient, arch, acked)


def no_eio(r):
    """Whether a writer's end `r` has no EIO, from its call or its sync."""
    return errno.EIO not in (r["err"], r["synced"])


def main(argv):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    keep = patient = False
    kernel = None
    arch = os.environ.get("ARCH", "") if os.environ.get("ARCH", "") in ARCHES else "x86_64"
    shape = dict(SHAPE)
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--list":
            print("\n".join(CASES))
            return 0
        if opt == "--keep":
            keep = True
        elif opt == "--patient":
            patient = True
        elif opt == "--kernel" and args:
            kernel = os.path.abspath(args.pop(0))
        elif opt == "--arch" and args and args[0] in ARCHES:
            arch = args.pop(0)
        elif opt == "--shape" and args and args[0].partition("=")[0] in SHAPE:
            key, _, value = args.pop(0).partition("=")
            shape[key] = int(value)
        else:
            args = []
            break
    if not args or any(a not in CASES for a in args):
        print("usage: check.py [--keep] [--patient] [--kernel FILE] [--arch ARCH]\n"
              "           [--shape KEY=VALUE] CASE ...", file=sys.stderr)
        return 2
    build = ARCHES[arch][0]
    kernel = kernel or os.path.join(REPO, build, "rach2/kernel")
    for path in (kernel, os.path.join(REPO, build, "images/ahcisafe-test.krffs")):
        if not os.path.isfile(path):
            print("ahcisafe: %s: fail: %s is not built" % (args[0], path))
            return 1
    scratch = os.environ.get("TMPDIR") or os.path.join(REPO, "build/tmp")
    os.makedirs(scratch, exist_ok=True)
    status = 0
    for name in args:
        work = tempfile.mkdtemp(prefix="rach2-ahcisafe-%s." % name, dir=scratch)
        try:
            print("ahcisafe: %s: %s, %s" % (name, arch, ", ".join(
                "%s=%s" % kv for kv in sorted(shape.items()))), flush=True)
            run_case(name, work, kernel, shape, patient, arch)
        except (Failed, OSError, subprocess.CalledProcessError) as why:
            print("ahcisafe: %s: kept %s" % (name, work))
            print("ahcisafe: %s: fail: %s" % (name, why), flush=True)
            status = 1
            continue
        except BaseException:
            print("ahcisafe: %s: kept %s" % (name, work), flush=True)
            raise
        if keep:
            print("ahcisafe: %s: kept %s" % (name, work))
        else:
            shutil.rmtree(work)
        print("ahcisafe: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    replay.refuse_uring()
    sys.exit(main(sys.argv[1:]))
