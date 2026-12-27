#!/usr/bin/env python3
"""cuts.py: volmove on a volume of 256 MiB, cut at every point.

The machine is volpeer on a file behind cutdisk.c, which loses its power at any
write or flush, and wire.py, which loses the network at any message. The new
volume goes in and the old one back with a cut at each event and a loss at each
message; each time volmove goes on, and the partition must end as it does with
no cut. At the cut itself the partition must be the old volume whole, the new
one whole, or none. Then come the other faults, each forced once.

Usage: cuts.py [-j JOBS] [-p PART/PARTS] [-s STEP] [-k WORD] DIRECTORY
DIRECTORY is made, in memory for speed, and removed; it takes 3 GiB. -p takes
one of a few parts, which may run side by side, -s every so many cuts only, -k
the cases whose name has WORD.
"""

import argparse
import contextlib
import concurrent.futures
import json
import multiprocessing
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import unittest.mock

HERE = os.path.dirname(os.path.realpath(__file__))
TOP = os.path.realpath(os.path.join(HERE, "../../../.."))
sys.path.insert(0, os.path.dirname(HERE))

from movelib import durable, extfs, image, pack  # noqa: E402
from movelib.durable import Record  # noqa: E402

SIZE = 256 << 20
UUID = "3b0a5f0e-95e4-4d0e-9a55-0123456789ab"
GUID = "1acef00d-95e4-4d0e-9a55-0123456789ab"
THIRD = slice(1024, 1536)
ZEROS = bytes(512)
WRITING = 180  # reads of the image after which a way writes its pieces
BOOTCTL = """#!/bin/sh
cd STATE || exit 1
case "$1 $2" in
"status ") for n in saved_entry next_entry booted; do echo "bootctl: $n: $(cat $n)"; done ;;
"env saved_entry") echo "$3" > saved_entry ;;
"cancel ") echo absent > next_entry ;;
*) exit 2 ;;
esac
"""


# The machine's mount, of a volume that has the case's root image, if any.
MOUNT = """#!/bin/sh
for where; do :; done
[ ! -e CASE/root.img ] || { mkdir -p "$where/nixos" && cp CASE/root.img "$where/nixos/root.ext2"; }
"""
UMOUNT = "#!/bin/sh\nrm -rf \"$1/nixos\"\n"
# Its grep, which finds in /proc/filesystems the types that STATE/types has.
GREP = """#!/bin/sh
[ "$3" != /proc/filesystems ] || set -- "$1" "$2" STATE/types
exec PROGRAM "$@"
"""
# Its cat, which has the case's disks in /proc/disk.
CAT = """#!/bin/sh
[ "$1" != /proc/disk ] || set -- CASE/proc-disk
exec PROGRAM "$@"
"""


def run(*argv, **more):
    """Run a program that must succeed."""
    return subprocess.run(argv, check=True, stdout=subprocess.PIPE, **more).stdout


def read(path):
    with open(path, "rb") as f:
        return f.read()


def write(path, data):
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else str(data).encode())


def fill(tree, seed, files):
    """Make a tree of small files, a few long ones, holes and links."""
    draw = random.Random(seed)
    for n in range(files):
        where = os.path.join(tree, f"d{n % 40}", f"e{n % 7}")
        os.makedirs(where, exist_ok=True)
        path = os.path.join(where, f"f{n}")
        write(path, draw.randbytes(draw.choice((100, 3000, 5000, 70000))))
        if n % 50 == 0:
            os.truncate(path, 900000)
        if n % 9 == 0:
            os.link(path, path + ".link")
        if n % 11 == 0:
            os.symlink("x" * draw.choice((20, 90)), path + ".sym")
    for n in range(3):
        write(os.path.join(tree, f"long{n}"), draw.randbytes(9 << 20))


class Bench:
    """The volumes and what the partition must be with each."""

    def __init__(self, top):
        self.top = top
        self.so, self.peer = f"{top}/cutdisk.so", f"{top}/volpeer"
        shared = ("-shared", "-fPIC", "-ldl")
        run("cc", "-O2", "-o", self.so, f"{HERE}/cutdisk.c", *shared)
        # cutdisk.c stands for open and not for what a fortified one becomes.
        peer = ("cc", "-O2", "-U_FORTIFY_SOURCE", f"-I{TOP}/utils", "-o", self.peer)
        peer += (f"{HERE}/../volpeer.c", "-lpthread")
        fast = subprocess.run((*peer, f"{HERE}/sha_fast.c", "-lcrypto"), check=False)
        if fast.returncode != 0:
            run(*peer, f"{TOP}/utils/sha256.c")
        self.old_image, self.new_image = f"{top}/old.img", f"{top}/new.img"
        self.make("ext2", f"{top}/first.img", 1)
        self.make("ext4", self.new_image, 2)
        self.old = bytearray(read(f"{top}/first.img"))
        draw = random.Random(3)
        for at, count in self.gaps(self.old):
            self.old[at : at + count] = draw.randbytes(count)
        self.old = bytes(self.old)
        new = read(self.new_image)
        after = bytearray(self.old)
        for at, count in self.used(new):
            after[at : at + count] = new[at : at + count]
        self.new, self.new_third = bytes(after), new[THIRD]
        self.old_third = self.old[THIRD]
        write(f"{top}/after.img", self.new)
        run("e2fsck", "-fn", f"{top}/after.img", stderr=subprocess.DEVNULL)
        os.unlink(f"{top}/after.img")
        self.notes = f"{top}/notes"

    def make(self, kind, path, seed):
        tree = f"{self.top}/tree"
        fill(tree, seed, 2400)
        with open(path, "wb") as f:
            f.truncate(SIZE)
        run("mke2fs", "-q", "-t", kind, "-b", "4096", "-U", UUID, "-L", "made up", "-d", tree, path)
        shutil.rmtree(tree)

    @staticmethod
    def used(data):
        _, runs = extfs.used_runs(lambda at, count: data[at : at + count], len(data))
        return [(at * 4096, count * 4096) for at, count in runs]

    def gaps(self, data):
        at = 0
        for start, count in self.used(data):
            if start > at:
                yield at, start - at
            at = start + count
        if at < len(data):
            yield at, len(data) - at

    def prepare(self):
        """Steps 2 and 5: out, both seals and the second copy, compared."""
        case = Case(self, "prepare", self.old, notes=None)
        case.ok("out", self.old_image)
        assert read(self.old_image) == self.old
        case.ok("seal", "old", self.old_image)
        case.ok("seal", "new", self.new_image)
        case.ok("copy", self.old_image, f"{self.top}/copy")
        case.ok("uncopy", f"{self.top}/copy", f"{case.dir}/again.img")
        again = read(f"{case.dir}/again.img")
        assert all(again[a : a + n] == self.old[a : a + n] for a, n in self.used(self.old))
        shutil.copytree(case.notes, self.notes)
        case.end()


class Case:
    """One machine with its partition, and one directory of notes."""

    def __init__(self, bench, name, disk, notes=""):
        self.bench, self.dir = bench, f"{bench.top}/case.{name}"
        self.notes, self.said = f"{self.dir}/notes", ""
        os.makedirs(f"{self.dir}/room")
        write(f"{self.dir}/disk", disk)
        self.boots("recovery", "absent")
        self.proc()
        if notes is None:
            os.makedirs(self.notes)
        else:
            shutil.copytree(notes or bench.notes, self.notes)
        self.target()

    def target(self, **other):
        """Write the file `target`, with other values where they are given."""
        ssh = f"python3 {HERE}/wire.py {self.dir}"
        values = {"ssh": ssh, "model": "MADE UP SSD 1TB", "serial": "S 123", "part": 6}
        values.update({"start": 2048, "sectors": SIZE // 512, "guid": GUID, "uuid": UUID})
        values.update(other)
        write(f"{self.notes}/target", "".join(f"{k} = {v}\n" for k, v in values.items()))

    def proc(self, state="free", more=""):
        write(
            f"{self.dir}/proc-disk",
            "state present\ndriver ahci\nserial S 999\n"
            "disk 0 ahci 0 4000000 gpt MADE UP SSD 1TB\n"
            f"identity 0 512 fixed {state} S 123\n"
            "part 0 1 34 2014 1acef00d-0000-4d0e-9a55-0123456789ab BIOS boot\n"
            f"part 0 6 2048 {SIZE // 512} {GUID} Rach2 data\n{more}",
        )

    def boots(self, saved, armed, booted="recovery, from the recovery partition", types="ext4"):
        """Start the machine: recovery, or the installed system, where the name
        bootctl is systemd's program and Rach2's has another. Its kernel knows
        the file systems `types`."""
        state, bin_dir = f"{self.dir}/boot", f"{self.dir}/bin"
        for where in (state, bin_dir):
            shutil.rmtree(where, ignore_errors=True)
            os.mkdir(where)
        for name, value in (("saved_entry", saved), ("next_entry", armed), ("booted", booted)):
            write(f"{state}/{name}", value)
        write(f"{state}/types", f"nodev\tproc\n\t{types}\n")
        write(f"{bin_dir}/grep", GREP.replace("STATE", state).replace("PROGRAM", shutil.which("grep")))
        write(f"{bin_dir}/cat", CAT.replace("CASE", self.dir).replace("PROGRAM", shutil.which("cat")))
        ours = "bootctl" if booted.startswith("recovery") else "rach2-bootctl"
        write(f"{bin_dir}/bootctl", "#!/bin/sh\necho \"Unknown command verb '$1'.\" >&2\nexit 1\n")
        write(f"{bin_dir}/{ours}", BOOTCTL.replace("STATE", state))
        write(f"{bin_dir}/mount", MOUNT.replace("CASE", self.dir))
        write(f"{bin_dir}/umount", UMOUNT)
        for name in os.listdir(bin_dir):
            os.chmod(f"{bin_dir}/{name}", 0o755)

    def move(self, *argv, **env):
        """Run volmove; its exit status. What it said is in `said`."""
        # A volpeer that a lost network left hanging holds a pipe, not a file.
        with open(f"{self.dir}/said", "w+b") as said:
            done = subprocess.run(
                [
                    *(sys.executable, f"{HERE}/quick.py", "-n", self.notes, "-p", self.bench.peer),
                    *("-g", env.pop("patience", "20"), "-r", f"{self.dir}/room", *argv),
                ],
                env=dict(os.environ, CUTDISK_SO=self.bench.so, **env),
                stdout=said,
                stderr=subprocess.STDOUT,
                check=False,
                timeout=120,
            )
            said.seek(0)
            self.said = said.read().decode("utf-8", "replace")
        return done.returncode

    def expect(self, status, *argv, says="", **env):
        got = self.move(*argv, **env)
        if got != status or says not in self.said:
            raise AssertionError(f"{argv}: status {got}, not {status} with {says!r}:\n{self.said}")

    def ok(self, *argv, **env):
        self.expect(0, *argv, **env)

    def set(self, name, n):
        write(f"{self.dir}/{name}", n)

    def number(self, name):
        path = f"{self.dir}/{name}"
        return int(read(path)) if os.path.exists(path) else 0

    def disk(self):
        return read(f"{self.dir}/disk")

    def end(self):
        """Remove the case, and end a volpeer that hangs in its opening."""
        for pid in filter(str.isdigit, os.listdir("/proc")):
            with contextlib.suppress(OSError):
                if os.readlink(f"/proc/{pid}/exe") == f"{self.dir}/room/volpeer":
                    os.kill(int(pid), signal.SIGKILL)
        shutil.rmtree(self.dir)


def judge_cut(bench, disk, before, after, after_third, used):
    """What a cut may leave: the volume before, whole; the one after, whole in
    its used blocks; or a third sector of zeros, which no kernel mounts."""
    if disk[THIRD] == ZEROS:
        return
    if disk[THIRD] == before[THIRD]:
        assert disk == before, "the old third sector stands before changed blocks"
        return
    assert disk[THIRD] == after_third, "the third sector is neither, nor zeros"
    for at, count in used:
        assert disk[at : at + count] == after[at : at + count], "a volume that is not whole"


def way(bench, name):
    """The start, the end, and the command of a way."""
    if name == "in":
        return bench.old, bench.new, ("in", bench.new_image)
    return bench.new, bench.old, ("back", bench.old_image)


def cut(bench, name, at):
    """The power goes at event `at`; the same command then goes on."""
    before, after, command = way(bench, name)
    case = Case(bench, f"{name}-cut-{at}", before)
    case.set("cut", at)
    case.set("seed", at)
    case.expect(1, *command, patience="0")
    judge_cut(bench, case.disk(), before, after, after[THIRD], bench.used(after))
    case.set("cut", 0)
    case.ok(*command)
    assert case.disk() == after, "the end is another than without a cut"
    case.end()


def lose(bench, name, at):
    """The network goes at message `at`; the same volmove goes on."""
    before, after, command = way(bench, name)
    case = Case(bench, f"{name}-lose-{at}", before)
    case.set("lose", at)
    case.ok(*command)
    # After the last answer there is nothing left to lose.
    lost = "the connection is lost" in case.said
    assert lost or case.number("messages") == at, "no message was lost"
    assert case.disk() == after, "the end is another than without a loss"
    case.end()


def turn(bench, _, at):
    """A cut on the way in, and then the way back instead."""
    case = Case(bench, f"turn-{at}", bench.old)
    case.set("cut", at)
    case.set("seed", at)
    case.expect(1, "in", bench.new_image, patience="0")
    case.set("cut", 0)
    case.ok("back", bench.old_image)
    assert case.disk() == bench.old, "the way back does not end in step 2"
    case.expect(3, "back", bench.new_image, says="is not the volume")
    case.ok("in", bench.new_image)
    assert case.disk() == bench.new, "the way in after the way back"
    case.end()


def unplugged(bench, name, after):
    """The external disk goes after `after` reads or writes; then it is back."""
    command = {
        "out": ("out", "IMAGE"),
        "seal": ("seal", "old", "IMAGE"),
        "copy": ("copy", "IMAGE", "COPY"),
        "in": ("in", "IMAGE"),
        "back": ("back", "IMAGE"),
    }[name]
    case = Case(bench, f"unplugged-{name}-{after}", bench.new if name == "back" else bench.old)
    path = f"{case.dir}/image"
    if name == "out":
        os.unlink(f"{case.notes}/out.record")
    else:
        shutil.copyfile(bench.new_image if name == "in" else bench.old_image, path)
    if name == "seal":
        os.unlink(f"{case.notes}/old.seal")
    command = [{"IMAGE": path, "COPY": f"{case.dir}/copy"}.get(word, word) for word in command]
    case.expect(1, *command, says="is gone or fails", LOSE_DISK=f"{path}:{after}")
    assert re.search(r"piece \d+|the (volume|image)", case.said), case.said
    if name in ("in", "back"):
        assert (case.disk()[THIRD] == ZEROS) == (after == WRITING), "stopped at another place"
    case.ok(*command)
    if name in ("in", "back"):
        assert case.disk() == (bench.new if name == "in" else bench.old)
    elif name == "out":
        assert read(path) == bench.old
    elif name == "seal":
        assert read(f"{case.notes}/old.seal") == read(f"{bench.notes}/old.seal")
    else:
        assert read(f"{case.dir}/copy") == read(f"{bench.top}/copy")
    case.end()


def refusals(bench, _, __):
    """What volmove refuses before it writes a byte."""
    case = Case(bench, "refusals", bench.old)
    into = ("in", bench.new_image)

    def refuse(says, *argv):
        case.expect(3, *(argv or into), says=says)

    for name, value, says in (
        ("serial", "S 124", "no disk here has"),
        ("model", "MADE UP SSD 2TB", "no disk here has"),
        ("start", 4096, "partition 6 begins at sector 2048"),
        ("guid", UUID, "partition 6 has the GUID"),
        ("part", 5, "has no partition 5"),
        ("uuid", GUID, "the partition holds the volume"),
    ):
        case.target(**{name: value})
        refuse("is the record of another move")
        os.rename(f"{case.notes}/out.record", f"{case.notes}/kept")
        refuse(says, "out", f"{case.dir}/image")
        assert not os.path.exists(f"{case.notes}/out.record"), "a refused move left a record"
        os.rename(f"{case.notes}/kept", f"{case.notes}/out.record")
    case.target()
    case.proc(state="mounted")
    refuse("is mounted or in use")
    case.proc(more="disk 1 ahci 1 9 none MADE UP SSD 1TB\nidentity 1 512 fixed free S 123\n")
    refuse("two disks have")
    case.proc()
    for saved, armed in (("candidate", "absent"), ("recovery", "candidate")):
        case.boots(saved, armed)
        refuse("would not start recovery")
    case.boots("recovery", "empty (a trial was consumed)", "candidate")
    refuse("not recovery")
    case.boots("recovery", "absent", types="ext2")
    refuse("does not read ext4")
    case.boots("recovery", "empty (a trial was consumed)")
    refuse("is not the volume", "in", bench.old_image)
    assert case.disk() == bench.old and not case.number("events"), "something was written"
    changed = bytearray(bench.old)
    changed[200 << 20] ^= 1
    write(f"{case.dir}/disk", bytes(changed))
    refuse("is not what came out in step 2: piece 50 differs")
    refuse("piece 50 differs", "sum")
    write(f"{case.dir}/disk", bench.old[:1024] + ZEROS + bench.old[1536:])
    refuse("its record is not here")
    assert not case.number("events"), "something was written"
    case.end()


def first_step(bench, _, __):
    """Recovery is made the only start from the installed system, which still
    runs then, and `boot` after the restart finds it so."""
    case = Case(bench, "first-step", bench.old)
    whole = read(f"{case.notes}/target")
    write(f"{case.notes}/target", whole.splitlines()[0])
    case.ok("look", says="MADE UP SSD 1TB")
    case.expect(3, "boot", says="missing ['model', 'serial', 'part'")
    write(f"{case.notes}/target", whole)
    case.boots("candidate", "candidate", "candidate")
    case.expect(3, "boot", says="would not start recovery: saved_entry is candidate")
    case.ok("boot", "recovery", says="leads to recovery; it runs candidate")
    case.expect(3, "boot", says="the machine runs candidate, not recovery")
    case.expect(3, "in", bench.new_image, says="the machine runs candidate, not recovery")
    case.boots("recovery", "absent", types="ext2")
    case.expect(3, "boot", says="recovery's kernel does not read ext4")
    case.boots("recovery", "absent")
    case.ok("boot")
    assert case.disk() == bench.old and not case.number("events"), "something was written"
    case.end()


def root_image(bench, _, __):
    """`out` begins only when the root image inside the volume is clean: a
    block that nothing has, as a loss of power leaves, refuses it, and so it
    does an `out` that goes on."""
    case = Case(bench, "root-image", bench.old, notes=None)
    root, image = f"{case.dir}/root.img", f"{case.dir}/image"
    run("mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", root, "8M")
    run("debugfs", "-w", "-R", "setb 1999", root, stderr=subprocess.DEVNULL)
    case.expect(3, "out", image, says="is not clean, e2fsck ends with 4")
    assert not os.path.exists(image), "a refused move has begun"
    run("debugfs", "-w", "-R", "freeb 1999", root, stderr=subprocess.DEVNULL)
    case.expect(1, "out", image, says="is gone or fails", LOSE_DISK=f"{image}:90")
    run("debugfs", "-w", "-R", "setb 1999", root, stderr=subprocess.DEVNULL)
    case.expect(3, "out", image, says="is not clean, e2fsck ends with 4")
    run("debugfs", "-w", "-R", "freeb 1999", root, stderr=subprocess.DEVNULL)
    case.ok("out", image)
    assert read(image) == bench.old
    case.end()


def two_copies(bench, _, __):
    """`in` does not begin without the old volume whole in two files, and goes
    on without them once it has begun."""
    case = Case(bench, "two-copies", bench.old)
    into, copy = ("in", bench.new_image), f"{case.dir}/copy"
    seal, mark = f"{case.notes}/old.seal", f"{case.notes}/copy.mark"
    kept = read(seal)
    case.expect(1, "copy", bench.old_image, copy, says="is gone or fails", LOSE_DISK=f"{copy}:40")
    case.expect(3, *into, says="the second copy has not been made and compared")
    case.ok("copy", bench.old_image, copy)
    os.unlink(seal)
    case.expect(3, *into, says="seal the old image first")
    data = bytearray(bench.old)
    data[77 << 20] ^= 1
    write(f"{case.dir}/image", bytes(data))
    case.ok("seal", "old", f"{case.dir}/image")
    case.expect(3, *into, says="of another image than the one that step 2 made")
    write(seal, kept)
    marked = json.loads(read(f"{bench.notes}/copy.mark"))
    write(mark, json.dumps({**marked, "seal": "0" * 64}))
    case.expect(3, *into, says="is of another volume")
    write(mark, json.dumps(marked)[:-9])
    case.expect(3, *into, says="copy.mark is damaged")
    case.ok("copy", bench.old_image, copy)
    assert not os.path.exists(f"{case.notes}/in.record"), "a refused move left a record"
    assert case.disk() == bench.old and not case.number("events"), "something was written"
    case.set("cut", 30)
    case.expect(1, *into, patience="0")
    case.set("cut", 0)
    os.unlink(seal)
    os.unlink(mark)
    case.ok(*into)
    assert case.disk() == bench.new
    case.end()


def second_copy(bench, _, __):
    """The way back from the second copy alone, whose volume is made in more
    than one start, and over a file that is not a part of it."""
    case = Case(bench, "second-copy", bench.new)
    copy, again = f"{bench.top}/copy", f"{case.dir}/again.img"
    making = again + ".making"
    write(making, b"\7" * SIZE)
    for after, begun in ((60, False), (90, True)):
        case.expect(1, "uncopy", copy, again, says="is gone or fails", LOSE_DISK=f"{making}:{after}")
        assert ("was begun before" in case.said) == begun, case.said
        assert not os.path.exists(again), "a part of the volume has its name"
    data = bytearray(read(making))
    data[bench.used(bench.old)[1][0]] ^= 1  # a piece that was made, and fails
    write(making, bytes(data))
    case.ok("uncopy", copy, again, says="was begun before")
    want = bytearray(SIZE)
    for at, count in bench.used(bench.old):
        want[at : at + count] = bench.old[at : at + count]
    assert read(again) == want and not os.path.exists(making)
    case.expect(3, "uncopy", copy, again, says="is there already")
    case.expect(3, "back", again, says="back -u ends without the free blocks")
    case.ok("back", "-u", again)
    disk = case.disk()
    assert all(disk[a : a + n] == bench.old[a : a + n] for a, n in bench.used(bench.old))
    case.end()


def measured_copy(bench, _, __):
    """`copy` asks for the room of the blocks in use, or of the length given,
    and goes on after a disk that was full in the middle."""
    case = Case(bench, "measured-copy", bench.old)
    whole, copy = read(f"{bench.top}/copy"), f"{case.dir}/copy"
    free = len(whole) + (2 << 20)  # what quick.py has it keep free is 1 MiB
    old, length = (bench.old_image, copy), ("-s", str(len(whole)))
    case.expect(3, "copy", *old, says="free beside", FREE=str(free))
    case.expect(3, "copy", "-s", str(free), *old, says="free beside", FREE=str(free))
    assert not os.path.exists(copy), "a refused copy left a file"
    case.expect(1, "copy", *length, *old, says="is full", FREE=str(free), FULL_DISK=f"{copy}:3")
    there = os.path.getsize(copy)
    assert 0 < there < len(whole) and not os.path.exists(f"{case.notes}/copy.mark")
    case.ok("copy", *length, *old, FREE=str(free - there))
    assert read(copy) == whole
    again = f"{case.dir}/again.img"
    case.ok("uncopy", copy, again)
    made = read(again)
    assert all(made[a : a + n] == bench.old[a : a + n] for a, n in bench.used(bench.old))
    case.end()


def rotten_copy(bench, _, __):
    """A second copy that has a wrong byte when it is compared stops `copy`,
    and the same command then goes on from the frame that has it."""
    copy, judge = f"{bench.top}/rotten", pack.judge_copy
    seal, quiet = image.make_seal(bench.old_image, lambda _: None), unittest.mock.Mock()

    def rot(path, *rest):
        data = bytearray(read(path))
        data[len(data) // 2] ^= 1
        write(path, bytes(data))
        return judge(path, *rest)

    try:
        with unittest.mock.patch.object(pack, "judge_copy", rot):
            pack.make_copy(bench.old_image, seal, copy, quiet)
        raise AssertionError("a copy with a wrong byte is taken for whole")
    except durable.Stopped as e:
        assert "missing or wrong" in str(e), e
    except extfs.Refused as e:
        raise AssertionError(f"refused, though the same command goes on: {e}") from e
    pack.make_copy(bench.old_image, seal, copy, quiet)
    judge(copy, seal, quiet)
    os.unlink(copy)


def wrong_bytes(bench, _, __):
    """A wrong byte in the external disk's file once the move has begun, on the
    machine's disk while it is written, and there later; and a write that
    fails."""
    case = Case(bench, "wrong", bench.old)
    path = f"{case.dir}/image"
    data = bytearray(read(bench.new_image))
    at = next(at + count - 9 for at, count in bench.used(bytes(data)) if at > 100 << 20)
    data[at] ^= 4
    write(path, bytes(data))
    case.set("cut", 5)
    case.expect(1, "in", bench.new_image, patience="0")
    case.set("cut", 0)
    case.expect(3, "in", path, says="is not what was sealed")
    assert case.disk()[THIRD] == ZEROS, "a move that did not end has left a volume"
    case.end()
    case = Case(bench, "wrong", bench.old)
    for fault, says in (("rot", "gives back other bytes"), ("bad", "failed at byte")):
        case.set(fault, case.number("events") + 20)
        case.expect(1, "in", bench.new_image, says=says)
        case.set(fault, 0)
    disk = bytearray(case.disk())
    disk[5000] ^= 1
    write(f"{case.dir}/disk", bytes(disk))
    case.ok("in", bench.new_image)
    assert case.disk() == bench.new
    assert "nothing is written" not in case.said
    case.ok("in", bench.new_image, says="nothing is written")
    case.ok("back", "-u", bench.old_image)
    disk = bytearray(case.disk())
    disk[1100] ^= 1
    write(f"{case.dir}/disk", bytes(disk))
    case.expect(3, "back", bench.old_image, says="has been written since")
    case.end()


def spoiled(bench, path):
    """Write to path the old image with a wrong byte in its last used block."""
    data = bytearray(bench.old)
    at, count = bench.used(bench.old)[-1]
    data[at + count - 9] ^= 4
    write(path, bytes(data))


def image_first(bench, _, __):
    """A wrong byte in the image refuses `in` and `back` before they write, so
    that the partition keeps the volume it has."""
    case = Case(bench, "image-first", bench.old)
    path = f"{case.dir}/image"
    data = bytearray(read(bench.new_image))
    at, count = bench.used(bytes(data))[-1]
    data[at + count - 9] ^= 4
    write(path, bytes(data))
    case.expect(3, "in", path, says="is not what was sealed")
    assert case.disk() == bench.old and not case.number("events"), "something was written"
    case.ok("in", bench.new_image)
    before = case.number("events")
    spoiled(bench, path)
    case.expect(3, "back", path, says="is not what was sealed")
    assert case.disk() == bench.new and case.number("events") == before, "something was written"
    case.ok("in", bench.new_image, says="nothing is written")
    case.ok("back", bench.old_image)
    assert case.disk() == bench.old
    case.end()


def copies_read(bench, _, __):
    """`in` reads both files of the old volume before it writes: one that is
    gone or has a wrong byte refuses it."""
    case = Case(bench, "copies-read", bench.old)
    into, path, copy = ("in", bench.new_image), f"{case.dir}/image", f"{case.dir}/copy"
    write(path, bench.old)
    case.ok("copy", path, copy)
    whole = read(copy)
    os.unlink(copy)
    case.expect(3, *into, says=f"{copy} is not there")
    half = len(whole) // 2
    write(copy, whole[:half] + bytes(c ^ 255 for c in whole[half : half + 64]) + whole[half + 64 :])
    case.expect(3, *into, says=f"{copy} is not whole")
    case.ok("copy", path, copy)
    spoiled(bench, path)
    case.expect(3, *into, says=f"{path} is not what was sealed")
    os.unlink(path)
    case.expect(3, *into, says=f"{path} is not there")
    assert not os.path.exists(f"{case.notes}/in.record"), "a refused move left a record"
    assert case.disk() == bench.old and not case.number("events"), "something was written"
    write(path, bench.old)
    case.ok(*into)
    assert case.disk() == bench.new
    case.end()


def out_again(bench, _, __):
    """`out` is refused once a way into the partition has begun, though its
    image can be written: that is the old volume, and the partition is not. So
    it is when the way back has set the record of `in` aside and then stopped
    before its own first write."""
    case = Case(bench, "out-again", bench.old)
    path = f"{case.dir}/image"
    write(path, bench.old)

    def refused():
        said = [(case.move("out", path), case.said) for _ in range(2)]
        assert read(path) == bench.old, "the image of the old volume was written"
        assert all(status == 3 and "has begun" in text for status, text in said), said

    case.ok("in", bench.new_image)
    refused()
    case.set("lose", 3)
    case.expect(1, "back", bench.old_image, patience="0")
    case.set("lose", 0)
    assert os.path.exists(f"{case.notes}/in.record.1"), "the record of `in` was not set aside"
    assert "zeroing" not in Record.peek(f"{case.notes}/back.record"), "the way back has begun"
    refused()
    case.ok("back", bench.old_image)
    refused()
    case.end()


def struck(bench, _, __):
    """A partition that changed after `out` is not out whole any more, until
    `out` has read it again."""
    case = Case(bench, "struck", bench.old)
    path = f"{case.dir}/image"
    write(path, bench.old)
    changed = bytearray(bench.old)
    changed[200 << 20] ^= 1
    write(f"{case.dir}/disk", bytes(changed))
    case.expect(1, "out", path, says="changed while it was read, first in piece 50")
    for command in (("sum",), ("in", bench.new_image), ("back", bench.old_image)):
        case.expect(3, *command, says="the partition is not out whole")
    case.ok("out", path)
    assert read(path) == bytes(changed)
    case.ok("sum")
    case.end()


def torn_flush(bench, _, __):
    """A record of many pieces noted at once goes on after a cut in any of its
    flushes, whose first page the disk then lacks."""
    path, head, sizes = f"{bench.top}/torn.record", {"direction": "back"}, []
    flush = durable.flush

    def seen(fd):
        flush(fd)
        sizes.append(os.fstat(fd).st_size)

    with unittest.mock.patch.object(durable, "flush", seen):
        record = Record(path, head)
        record.mark("zeroed")
        record.note({n: f"{n:064x}" for n in range(500)})
        record.strike(range(500))
    record.close()
    raw = read(path)
    for before, end in zip(sizes, sizes[1:]):
        if end > before:
            write(path, raw[:before] + bytes(min(4096, end - before)) + raw[before + 4096 : end])
            try:
                Record(path, head).close()
            except extfs.Refused as e:
                raise AssertionError(f"a flush of {end - before} bytes: {e}") from e
            assert read(path) == raw[:before], "the record lost more than its last flush"
    os.unlink(path)


def records(bench, _, __):
    """A record cut short at each byte of its last lines goes on; one that is
    damaged before them is refused; so is a file that changed since."""
    case = Case(bench, "records", bench.old)
    path, record = f"{case.dir}/image", f"{case.notes}/out.record"
    whole = read(record)
    last = whole[: whole.rindex(b"piece 63")]
    shutil.copyfile(bench.old_image, path)
    for keep in range(len(last) - 100, len(last), 7):
        write(record, last[:keep] + bytes(40))
        case.ok("out", path)
        assert Record.peek(record)["whole"] == Record.peek(f"{bench.notes}/out.record")["whole"]
    write(record, whole[:200] + b"?" + whole[201:])
    case.expect(3, "out", path, says="the record is damaged")
    write(record, last)
    data = bytearray(bench.old)
    data[77 << 20] ^= 1
    write(path, bytes(data))
    case.ok("out", path, says="piece 19 of")
    assert read(path) == bench.old
    copy = read(f"{bench.top}/copy")
    for keep in (0, 9, 5000, len(copy) // 2, len(copy) - 1):
        write(f"{case.dir}/copy", copy[:keep])
        case.ok("copy", path, f"{case.dir}/copy")
        assert read(f"{case.dir}/copy") == copy
    write(f"{case.dir}/copy", copy[:99] + b"?" + copy[100:])
    case.expect(3, "copy", path, f"{case.dir}/copy", says="another volume")
    case.end()


def counts(bench, name):
    """How many events and messages a way has with nothing in its path."""
    before, after, command = way(bench, name)
    case = Case(bench, f"{name}-whole", before)
    case.set("lose", 1 << 40)
    case.ok(*command)
    assert case.disk() == after
    out = case.number("events"), case.number("messages")
    case.end()
    return out


BENCH = None


def one(job):
    """Run one case; its name, and what was wrong or None."""
    act, name, at = job
    label = f"{act.__name__} {name} {at}"
    try:
        act(BENCH, name, at)
        return label, None
    except (AssertionError, subprocess.SubprocessError, OSError) as e:
        return label, f"{type(e).__name__}: {e}"


def main():
    global BENCH  # the workers are forks, and take it with them
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("-j", type=int, default=3)
    parser.add_argument("-s", type=int, default=1)
    parser.add_argument("-k", default="")
    parser.add_argument("-p", default="1/1")
    parser.add_argument("directory")
    args = parser.parse_args()
    os.makedirs(args.directory)
    try:
        BENCH = Bench(os.path.realpath(args.directory))
        BENCH.prepare()
        jobs = [(refusals, "", 0), (wrong_bytes, "", 0), (records, "", 0)]
        jobs += [(first_step, "", 0), (root_image, "", 0)]
        jobs += [(two_copies, "", 0), (second_copy, "", 0), (image_first, "", 0)]
        jobs += [(unplugged, n, k) for n in ("out", "seal", "copy", "in", "back") for k in (3, 90)]
        jobs += [(copies_read, "", 0)]
        jobs += [(out_again, "", 0)]
        jobs += [(struck, "", 0)]
        jobs += [(rotten_copy, "", 0), (measured_copy, "", 0)]
        jobs += [(torn_flush, "", 0)]
        jobs += [(unplugged, n, WRITING) for n in ("in", "back")]
        for name in ("in", "back"):
            events, messages = counts(BENCH, name)
            print(f"cuts: {name}: {events} events, {messages} messages", flush=True)
            jobs += [(cut, name, at) for at in range(1, events + 1, args.s)]
            jobs += [(lose, name, at) for at in range(1, messages + 1, args.s)]
            if name == "in":
                jobs += [(turn, "", at) for at in range(1, events + 1, 9 * args.s)]
        jobs = [job for job in jobs if args.k in f"{job[0].__name__} {job[1]} {job[2]}"]
        part, parts = map(int, args.p.split("/"))
        jobs = jobs[part - 1 :: parts]
        failed, forked = 0, multiprocessing.get_context("fork")
        with concurrent.futures.ProcessPoolExecutor(args.j, forked) as pool:
            for n, (label, wrong) in enumerate(pool.map(one, jobs), 1):
                if wrong:
                    failed += 1
                    print(f"cuts: FAILED: {label}: {wrong}", flush=True)
                if n % 100 == 0:
                    print(f"cuts: {n} of {len(jobs)}, {failed} failed", flush=True)
        print(f"cuts: result: {len(jobs)} cases, {failed} failed")
        return 1 if failed else 0
    finally:
        shutil.rmtree(args.directory)


if __name__ == "__main__":
    sys.exit(main())
