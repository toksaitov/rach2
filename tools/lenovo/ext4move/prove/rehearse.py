#!/usr/bin/env python3
"""rehearse: the whole move, step by step, with a guest as the machine.

Usage: rehearse.py [-g GIB] [-f FILES] [-m MEAN] [-z ZEROS] [-b LARGE] [-r ROOT]
                   [-i KIB] [-l LEAST] [-4] GUEST DIRECTORY PHASE ...

DIRECTORY, in memory, keeps the state from one phase to the next:

  volume    the disk of a machine with a data partition of GIB GiB, which has
            one inode for KIB KiB, a small NixOS on Rach2 with a root image of
            ROOT GiB, and FILES made-up names with a mean size of MEAN bytes,
            those of ZEROS directories in a hundred of zeros, which take no
            memory, and LARGE GiB in large files of zeros. No kernel of ours has
            a part in it
  machine   the loader, both kernels, recovery and the fallback of this tree
            on that disk, and its system installed, started and proved
  out       steps 1 to 6: recovery the only start, the partition out, the
            second copy, the list, the root image, the new volume, and the
            start of both from their images
  in        step 7, Linux's judgement of the partition and, with -4, steps 8
            and 9 from it, the system's trial start and the normal one
  back      the way back, from recovery: the old volume's bytes, and steps 8
            and 9 from those
  stops     steps 1 to 7 again with 20 stops at chosen places
  upgrade   the system on the partition starts, by step 8 first if it is not
            the default yet, fetches another generation and starts that

`back` comes before `stops`, which finds the partition changed by the start of
its system, and after it unless -4 is given. With -4 our kernel is asked to read
ext4 too: it lists and starts the new volume before `in`, and starts it on the
partition after `in` and for `upgrade`. GUEST is the guest's directory, with our kernel's
beside it, GUEST-ours. Each step's seconds go to DIRECTORY/times.

Exits 1 at the first thing that is not as it should be, and 143 when the
computer has less than LEAST GiB of memory left, which other work may need.
"""

import argparse
import contextlib
import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.realpath(__file__))
TOP = os.path.dirname(HERE)
sys.path[:0] = [TOP, HERE, os.path.join(TOP, "../../../tests/system/generations")]
import check as generations  # noqa: E402
import machine  # noqa: E402
from movelib import guest  # noqa: E402
from movelib.image import PIECE, Seal, pieces_of  # noqa: E402

PART = 5
# What a person types in recovery after `in` and again after the trial start,
# with the partition's own number: Readme.md has both lines.
CHECK = f"e2fsck -fn /dev/disk0p{PART}"
CHECK_ROOT = (
    f"mkdir -p /tmp/v && mount -o ro /dev/disk0p{PART} /tmp/v && "
    "{ e2fsck -fn /tmp/v/nixos/root.ext2; s=$?; umount /tmp/v && (exit $s); }"
)
MAKES = ("list", "root", "new", "ours", "start")  # volmake's commands
PHASES = ("volume", "machine", "out", "in", "back", "stops", "upgrade")
generations.NAMES, generations.SERVED = ("g1", "g2"), ("g2",)


class Wrong(Exception):
    """The rehearsal shows a fault."""


class Installed(generations.Machine):
    """The machine with its console, whose disk is written in place."""

    def __init__(self, bench, gens, cache):  # pylint: disable=super-init-not-called
        self.gens, self.cache, self.text, self.seen = gens, cache, "", 0
        self.by_path = {path: name for name, path in gens.items()}
        self.started, self.heard, self.qemu = None, 0.0, None
        self.log = bench.at("console")
        self.plain = machine.Machine(bench.at("disk"), bench.top)

    def start(self):
        words = self.plain.words("4G")
        self.qemu = subprocess.Popen(
            words, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
        )
        self.heard = time.monotonic()
        threading.Thread(target=self.listen, args=(self.qemu,), daemon=True).start()

    def answers(self, asks="bootctl status"):
        """Wait until the system that runs answers over ssh; `asks` ends well
        in recovery alone, whose bootctl is ours."""
        self.plain.qemu = self.qemu
        self.plain.answers(asks=asks)

    def quiet(self, kind=None):
        """Fail when the kernel has complained of a file system or its cache,
        or has the data partition or the root image by another type than kind."""
        if wrong := guest.WRONG.search(self.do("dmesg -r")):
            raise Wrong(f"the system's kernel says: {wrong[0]}")
        said = self.do("findmnt -rno TARGET,FSTYPE /; findmnt -rno TARGET,FSTYPE /data")
        if kind and said.split() != ["/", kind, "/data", kind]:
            raise Wrong(f"the system has not both volumes as {kind}: {said}")


def dig(path):
    """Make holes of a file's zeros, which else take the memory of bytes: QEMU
    leaves out only a whole request of them."""
    machine.run("fallocate", "--dig-holes", path)


def end(process):
    """End a command and what it started, if it still runs."""
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def sum_of(path):
    """The SHA-256 of a file."""
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def flip(path, at):
    """Change a byte of a file, as a disk that forgets does."""
    mode = os.stat(path).st_mode
    os.chmod(path, 0o600)
    with open(path, "r+b") as f:
        f.seek(at)
        was = f.read(1)[0]
        f.seek(at)
        f.write(bytes([was ^ 1]))
    os.chmod(path, mode)


class Bench:
    def __init__(self, args):
        self.args, self.top = args, os.path.abspath(args.directory)
        self.guest = os.path.abspath(args.guest)
        self.notes = self.at("notes")
        os.makedirs(self.notes, exist_ok=True)
        self.old, self.root, self.new, self.copy = map(self.at, ("old.img", "root.img", "new.img", "copy"))
        self.made, self.stopped = None, 0
        if os.path.exists(self.at("made.json")):
            with open(self.at("made.json"), encoding="ascii") as f:
                self.made = json.load(f)

    def at(self, name):
        return os.path.join(self.top, name)

    def timed(self, what, act):
        """Do a step and note its seconds."""
        begun = time.monotonic()
        out = act()
        seconds = time.monotonic() - begun
        with open(self.at("times"), "a", encoding="ascii") as f:
            print(f"{seconds:8.1f} {what}", file=f)
        print(f"rehearse: ok: {what}, {seconds:.1f} s", flush=True)
        return out

    def words(self, command):
        """volmove's or volmake's command line, with the notes and the guest."""
        quick = [sys.executable, HERE + "/quick.py", "-n", self.notes]
        if command[0] in MAKES:
            sparse = {}
            if command[0] in ("root", "new"):
                sparse[command[0]] = machine.holes(command[-1] + ".making")
            extra = ("--extra", json.dumps(sparse))
            return [*quick, "-g", self.guest, *extra, *command]
        return [*quick, "-g", "300", *command]

    def popen(self, command, **env):
        program = "volmake" if command[0] in MAKES else "volmove"
        with open(self.at("said"), "wb") as said:
            return subprocess.Popen(
                self.words(command),
                env={**os.environ, "SPARSE": "1", "PROGRAM": program, **env},
                stdout=said,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )

    def said(self):
        with open(self.at("said"), encoding="utf-8", errors="replace") as f:
            return f.read()

    def do(self, *command, status=0, says="", **env):
        """Run one command, which must end with this status."""
        with self.popen(command, **env) as process:
            try:
                got = process.wait()
            finally:
                end(process)
        if got != status or says not in self.said():
            raise Wrong(f"{' '.join(command)}: exit {got}, not {status} {says}: {self.said()[-1500:]}")

    def step(self, *command):
        self.timed(" ".join(os.path.basename(word) for word in command), lambda: self.do(*command))

    # The machine.

    def make_volume(self):
        """Stage the small system on a disk and make the files up beside it."""
        gens = generations.build_generations(self.top)
        public, missing = generations.build_cache(self.top, gens)
        made = {"generations": gens, "public": public, "missing": missing}
        made["init"] = sum_of(generations.NIX_INIT)
        with open(self.at("mke2fs.conf"), "w", encoding="ascii") as f:
            print(f"[defaults]\ninode_ratio = {self.args.kib * 1024}\n[fs_types]\next2 = {{\n}}", file=f)
        os.environ["MKE2FS_CONFIG"] = self.at("mke2fs.conf")
        size, root = self.args.gib * 1024, f"{self.args.root}G"
        disk = generations.build_disk(self.top, gens, size=size, root=root)
        os.replace(disk, self.at("disk"))
        job = {"job": "madeup", "program": "madeup", "files": self.args.files}
        job.update(mean=self.args.mean, zeros=self.args.zeros, large=self.args.large)
        guest.start(
            *(self.guest, self.top, {**job, "far_mib": 5120}, [("old", self.at("disk"), True)]),
            extra={"old": self.partition()},
            programs=(HERE + "/madeup.py",),
        )
        dig(self.at("disk"))
        self.made = made
        with open(self.at("made.json"), "w", encoding="ascii") as f:
            json.dump(self.made, f)

    def renew(self):
        """Put what this tree starts a machine with on the disk: every
        partition but the data's, as the installer's disk has it."""
        base = self.at("base.disk")
        shutil.copyfile(generations.BASE_DISK, base)
        generations.put_e2fsck(base)
        mine, there = machine.partitions(base), machine.partitions(self.at("disk"))
        with open(base, "rb") as f, open(self.at("disk"), "r+b") as disk:
            for number, (start, sectors, guid) in mine.items():
                if there.get(number) != (start, sectors, guid):
                    raise Wrong(f"partition {number} is not where this tree puts it")
                f.seek(start * 512)
                disk.seek(start * 512)
                disk.write(f.read(sectors * 512))
        os.unlink(base)

    def make_machine(self):
        """Install the volume's system with this tree's kernels."""
        gens = generations.build_generations(self.top)
        if self.made is None:
            raise Wrong("there is no volume: the phase `volume` comes first")
        if gens != self.made["generations"] or sum_of(generations.NIX_INIT) != self.made["init"]:
            raise Wrong("this tree's system is not the volume's: make the volume anew")
        self.renew()
        cache = generations.Cache(self.top, self.made, self.top)
        cache.start()
        m = Installed(self, gens, cache)
        try:
            m.install()
            m.off()
        finally:
            m.cut()
            cache.stop()
        self.write_target()

    def partition(self):
        """The data partition as QEMU takes it for a disk of its own."""
        start, sectors, _ = machine.partitions(self.at("disk"))[PART]
        return {**machine.holes(self.at("disk")), "offset": start * 512, "size": sectors * 512}

    def write_target(self):
        """The file `target`, as a person writes it from /proc/disk."""
        start, sectors, guid = machine.partitions(self.at("disk"))[PART]
        with open(self.at("disk"), "rb") as f:
            f.seek(start * 512 + 1024 + 104)
            raw = f.read(16).hex()
        uuid = "-".join((raw[:8], raw[8:12], raw[12:16], raw[16:20], raw[20:]))
        values = {"model": machine.MODEL, "serial": machine.SERIAL, "part": PART, "start": start}
        values.update(sectors=sectors, guid=guid, uuid=uuid)
        with open(self.notes + "/target", "w", encoding="ascii") as f:
            f.writelines(f"{name} = {value}\n" for name, value in values.items())
        shutil.copy(os.path.join(machine.REPO, "build/tmp/volpeer"), self.notes)

    def aim(self, plain):
        """Name this start's port in `target`."""
        path = self.notes + "/target"
        with open(path, encoding="ascii") as f:
            lines = [line for line in f if not line.startswith("ssh ")]
        with open(path, "w", encoding="ascii") as f:
            f.writelines([f"ssh = {plain.ssh()}\n", *lines])

    def booted(self):
        """The machine started, in recovery."""
        m = machine.Machine(self.at("disk"), self.top)
        self.aim(m)
        m.start()
        m.answers()
        return m

    def installed(self):
        """The machine started, with the installed system up and proved."""
        cache = generations.Cache(self.top, self.made, self.top)
        cache.start()
        m = Installed(self, self.made["generations"], cache)
        m.start()
        try:
            m.up()
            m.login()
            m.checked()
        except BaseException:
            m.cut()
            cache.stop()
            raise
        return m

    # The steps.

    def order_recovery(self, m):
        """The procedure's first line, on the installed system over ssh."""
        self.aim(m.plain)
        m.answers("true")
        self.do("boot", "recovery", says="it runs candidate")

    def to_recovery(self):
        """Step 1, from the installed system."""
        if machine.saved_entry(self.at("disk")) == "recovery":
            return
        m = self.installed()
        try:
            self.order_recovery(m)
            m.type("systemctl reboot")
            m.answers()
            m.plain.run("sync")
        finally:
            m.cut()
            m.cache.stop()

    def mend(self):
        """After a loss of power: the start repairs the volume, or recovery
        does on its way, and the restart has recovery check the root image,
        which it does only while the system is the saved default."""
        m = self.installed()
        try:
            m.reboot()
            m.up()
            m.login()
            m.checked()
            m.off()
        finally:
            m.cut()
            m.cache.stop()

    def linux_list(self, name):
        """What Linux finds on the partition: clean, and the list."""
        job = {"job": "partition", "program": "partition", "list": name}
        guest.start(
            *(self.guest, self.notes + "/lists", job, [("old", self.at("disk"), False)]),
            extra={"old": self.partition()},
            programs=(HERE + "/partition.py",),
        )

    def out(self):
        self.timed("1: recovery is the only start", self.to_recovery)
        m = self.booted()
        try:
            self.step("boot")
            self.step("out", self.old)
            dig(self.old)
            self.step("seal", "old", self.old)
            self.step("copy", self.old, self.copy)
        finally:
            m.cut()
        self.make_new()

    def make_new(self):
        self.step("list", self.old)
        self.step("root", self.old, self.root)
        self.step("new", self.old, self.root, self.new)
        dig(self.new)
        self.step("seal", "new", self.new)
        self.step("start", self.old)
        if self.args.ext4:
            self.step("ours", self.new, self.notes + "/lists/new.list")
            self.step("start", self.new)

    def move_in(self):
        m = self.booted()
        try:
            self.step("in", self.new)
            self.clean(m, "e2fsck -fn in recovery", CHECK)
        finally:
            m.cut()
        self.timed("Linux judges the partition", lambda: self.linux_list("new.list"))
        if self.args.ext4:
            self.starts("ext4")

    def clean(self, m, what, command):
        """One of the whole checks in recovery, which must find nothing."""
        said = self.timed(what, lambda: m.run(command))
        print(f"rehearse: {said.strip().splitlines()[-1]}", flush=True)

    def starts(self, kind):
        """Steps 8 and 9 with volumes of this type, and that Linux finds the
        volume clean after them."""
        self.tried(kind)
        self.timed("9: the installed system starts", lambda: self.start_and_end(kind))
        self.timed("Linux judges it after its system has run", lambda: self.linux_list(None))

    def back(self):
        self.timed("recovery is the only start", self.to_recovery)
        m = self.booted()
        try:
            self.step("back", self.old)
        finally:
            m.cut()
        self.timed("Linux judges the partition", lambda: self.linux_list("old.list"))
        self.starts("ext2")

    def tried(self, kind=None):
        """Step 8 and what step 9 does in recovery: both volumes are clean now
        that our kernel has written them, and the system is the default."""
        self.timed("8: a trial start of the system, and recovery again", lambda: self.trial(kind))
        m = self.booted()
        try:
            self.clean(m, "9: e2fsck -fn in recovery again", CHECK)
            self.clean(m, "9: e2fsck -fn of the root image", CHECK_ROOT)
            self.normal(m)
        finally:
            m.cut()

    def trial(self, kind):
        """Step 8: the system starts once, with recovery the saved default
        still, and a restart leads there."""
        m = self.booted()
        try:
            m.run("bootctl trial candidate && sync")
        finally:
            m.cut()
        m = self.installed()
        try:
            m.quiet(kind)
            m.type("systemctl reboot")
            m.answers()
            m.plain.run("sync")
        finally:
            m.cut()
            m.cache.stop()

    def start_and_end(self, kind):
        """Step 9."""
        m = self.installed()
        try:
            m.quiet(kind)
            m.off()
        finally:
            m.cut()
            m.cache.stop()

    def normal(self, m):
        """Make the system the saved default again, from recovery."""
        m.run("bootctl env saved_entry candidate && sync")

    # The second walk, and what stops it.

    def stop(self, what):
        """Name a stop that has been, and gone on from."""
        self.stopped += 1
        print(f"rehearse: ok: stop {self.stopped}: {what}", flush=True)

    def held(self, process):
        """Wait until a command holds at the next place that HOLD names."""
        _, status = os.waitpid(process.pid, os.WUNTRACED)
        if not os.WIFSTOPPED(status):
            process.returncode = os.waitstatus_to_exitcode(status)
            raise Wrong(f"ended before it was stopped: {self.said()[-1500:]}")

    def heard(self, process, text):
        """Wait until a command has said something."""
        while text not in self.said():
            if process.poll() is not None:
                raise Wrong(f"ended before it said {text!r}: {self.said()[-1500:]}")
            time.sleep(0.05)

    def ends(self, process, says=""):
        """Have a held command go on to its end, which must be a good one."""
        os.kill(process.pid, signal.SIGCONT)
        if process.wait() or says not in self.said():
            raise Wrong(f"exit {process.returncode} {says}: {self.said()[-1500:]}")

    def power(self, m, process, spoil=None):
        """The machine loses its power while a command is held, and comes back
        by itself in recovery. The command goes on meanwhile."""
        m.cut()
        if spoil is not None:
            flip(m.disk, spoil)
        os.kill(process.pid, signal.SIGCONT)
        m.start()
        m.answers()

    def broken_start(self):
        """Step 1, and the power goes before the system has ended."""
        m = self.installed()
        try:
            self.order_recovery(m)
        finally:
            m.cut()
            m.cache.stop()

    def stops(self):
        self.timed("1: recovery is the only start", self.broken_start)
        m = self.booted()
        try:
            self.do("boot")
            self.stop("the power goes at the end of step 1, under the running system")
            self.do("in", self.new, status=3, says="is not what came out in step 2")
            self.stop("the partition has changed since step 2")
            shutil.rmtree(self.at("notes.1"), ignore_errors=True)
            os.rename(self.notes, self.at("notes.1"))
            os.mkdir(self.notes)
            for name in ("target", "volpeer"):
                shutil.copy(os.path.join(self.at("notes.1"), name), self.notes)
            for path in (self.old, self.copy, self.root, self.new):
                with contextlib.suppress(FileNotFoundError):
                    os.unlink(path)
            self.do("out", self.old, status=3, says=", clean")
            self.normal(m)
            m.cut()
            self.timed("the system starts and is restarted once", self.mend)
            self.timed("1: again, from the system", self.to_recovery)
            m = self.booted()
            self.stop("the volume is not clean")
            self.timed("out with stops", lambda: self.stop_out(m))
        finally:
            m.cut()
        self.timed("steps 3 to 5 with stops", self.stop_new)
        m = self.booted()
        try:
            self.timed("in with stops", lambda: self.stop_in(m))
        finally:
            m.cut()
        self.timed("Linux judges the partition", lambda: self.linux_list("new.list"))
        if self.stopped != 20:
            raise Wrong(f"{self.stopped} stops and not 20")

    def stop_out(self, m):
        count = pieces_of(machine.partitions(self.at("disk"))[PART][1] * 512)
        out = ("out", self.old)
        with self.popen(out, HOLD=f"begun,{count // 4}") as process:
            try:
                self.held(process)
                self.power(m, process)
                self.held(process)
                self.stop("the power goes before the first piece comes out")
            finally:
                end(process)
        self.stop(f"volmove is killed at piece {count // 4} of {count}")
        reads = count // 4 * 16 + 1000  # the noted pieces, and some more
        self.do(*out, status=1, says="is gone or fails", LOSE_DISK=f"{self.old}:{reads}")
        self.stop("the external disk goes while the partition comes out")
        with self.popen(out, HOLD=f"{count // 2},{count}") as process:
            try:
                self.held(process)
                machine.run("pkill", "-P", str(process.pid), "-x", "ssh")
                os.kill(process.pid, signal.SIGCONT)
                self.held(process)
                self.stop(f"the network goes at piece {count // 2}")
                self.power(m, process)
                self.ends(process, "the connection is lost")
                self.stop("the power goes at the last piece")
            finally:
                end(process)
        dig(self.old)

    def killed(self, command, text):
        """Kill a command once it has said something."""
        with self.popen(command) as process:
            try:
                self.heard(process, text)
            finally:
                end(process)
        self.stop(f"{command[0]} is killed at `{text}`")

    def stop_new(self):
        self.killed(("seal", "old", self.old), "sealing: ")
        self.do("seal", "old", self.old)
        copy = ("copy", self.old, self.copy)
        self.do(*copy, status=1, says="is gone or fails", LOSE_DISK=f"{self.copy}:40")
        self.stop("the external disk goes during the second copy")
        self.do(*copy)
        self.killed(("list", self.old), "voljob: ")
        self.do("list", self.old)
        self.do("root", self.old, self.root)
        self.killed(("new", self.old, self.root, self.new), "copied: ")
        self.do("new", self.old, self.root, self.new)
        dig(self.new)
        self.do("seal", "new", self.new)

    def stop_in(self, m):
        seal = Seal.load(self.notes + "/new.seal", self.new)
        used, into = sorted(seal.used), ("in", self.new)
        first, late = (n * PIECE + seal.runs[n][0][0] + 99 for n in (used[0], used[len(used) * 3 // 8]))
        with self.popen(into, HOLD=f"zeroing,1,{len(used) // 4}") as process:
            try:
                self.heard(process, "reading the partition before")
                self.power(m, process)
                self.held(process)
                self.stop("the power goes before anything is written")
                self.power(m, process)
                self.held(process)
                self.stop("the power goes as the third sector is to be zeros")
                self.power(m, process)
                self.held(process)
                self.stop("the power goes at the first piece")
            finally:
                end(process)
        self.stop(f"volmove is killed at piece {len(used) // 4} of {len(used)}")
        flip(self.new, late)
        self.do(*into, status=3, says="is not what was sealed")
        flip(self.new, late)
        self.stop("a byte of the new volume's file is wrong")
        reads = pieces_of(seal.size) // 8 + len(used) * 2  # the bitmaps, and some pieces
        self.do(*into, status=1, says="is gone or fails", LOSE_DISK=f"{self.new}:{reads}")
        self.stop("the external disk goes while the new volume goes in")
        with self.popen(into, HOLD=f"{len(used)},closing") as process:
            try:
                self.held(process)
                self.power(m, process, machine.partitions(m.disk)[PART][0] * 512 + first)
                self.held(process)
                if "sent again" not in self.said():
                    raise Wrong(f"a wrong byte on the partition was not seen: {self.said()[-1500:]}")
                self.stop("the power goes at the last piece, and a byte of the first changes")
                self.power(m, process)
                self.ends(process)
                self.stop("the power goes as the third sector is to be written")
            finally:
                end(process)
        self.do(*into, says="nothing is written")

    def upgrade(self):
        """The system on the partition fetches g2, starts it and keeps it."""
        if machine.saved_entry(self.at("disk")) == "recovery":
            self.tried()
        self.timed("9: the installed system starts, takes an upgrade and starts that", self.upgraded)
        self.timed("Linux judges the partition", lambda: self.linux_list(None))

    def upgraded(self):
        m = self.installed()
        try:
            m.do(f"sed -i 's,10.0.2.2:[0-9]*,10.0.2.2:{m.cache.port},' /etc/nix/cache.conf")
            m.switch("g2")
            m.reboot()
            if m.up() != "g2":
                raise Wrong("the upgrade did not start")
            m.login()
            m.checked()
            m.status(running="g2", candidate="none", fallback="g1")
            m.whole()
            m.quiet()
            m.off()
        finally:
            m.cut()
            m.cache.stop()


def watch_memory(least):
    """End the rehearsal when the computer has less than `least` GiB left."""
    while True:
        with open("/proc/meminfo", encoding="ascii") as f:
            free = next(int(line.split()[1]) for line in f if line.startswith("MemAvailable"))
        if free < least << 20:
            print(f"rehearse: FAILED: only {free >> 20} GiB of memory left", file=sys.stderr)
            os.kill(os.getpid(), signal.SIGTERM)
            return
        time.sleep(1)


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("-g", dest="gib", type=int, default=137)
    parser.add_argument("-f", dest="files", type=int, default=1_260_000)
    parser.add_argument("-m", dest="mean", type=int, default=6800)
    parser.add_argument("-z", dest="zeros", type=int, default=0)
    parser.add_argument("-b", dest="large", type=int, default=0)
    parser.add_argument("-r", dest="root", type=int, default=1)
    parser.add_argument("-i", dest="kib", type=int, default=16)
    parser.add_argument("-l", dest="least", type=int, default=0)
    parser.add_argument("-4", dest="ext4", action="store_true")
    parser.add_argument("guest")
    parser.add_argument("directory")
    parser.add_argument("phase", nargs="+", choices=PHASES)
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))  # so that all is ended
    threading.Thread(target=watch_memory, args=(args.least,), daemon=True).start()
    bench = Bench(args)
    acts = (bench.make_volume, bench.make_machine, bench.out, bench.move_in, bench.back)
    phases = dict(zip(PHASES, (*acts, bench.stops, bench.upgrade)))
    try:
        for phase in args.phase:
            if phase in ("volume", "machine"):
                bench.timed(f"the {phase}", phases[phase])
            else:
                phases[phase]()
    except (Wrong, generations.Failed, guest.Stopped, guest.Refused, RuntimeError) as e:
        print(f"rehearse: FAILED: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
