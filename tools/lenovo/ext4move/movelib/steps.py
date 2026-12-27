"""The moves: a partition out to a file, a volume in a file back in, the
second copy of its used blocks, and the boot block's state."""

import contextlib
import json
import os
import queue
import threading

from . import extfs, pack
from .durable import (
    Record,
    Stopped,
    disk_of,
    flush,
    flush_dir,
    forget,
    has_begun,
    open_uncached,
    read_at,
    replace,
    retire,
    write_at,
)
from .extfs import Refused
from .image import (
    PIECE,
    SECTOR,
    THIRD,
    Seal,
    digest,
    digest_all,
    free_of,
    gather,
    in_order,
    make_seal,
    pieces_of,
    span,
)

TOGETHER = 4  # pieces a file takes between two flushes
ROUNDS = 3  # times a piece that reads back wrong is sent again
SPARE = 1 << 30  # what a disk must keep free beside a copy
ROOT = "/nixos/root.ext2"  # the root image's name in the volume
# Recovery's e2fsck on that file of the volume, mounted read-only for it.
IMAGE_CHECK = """d={room}/image; umount $d 2>/dev/null
mkdir -p $d && mount -o ro UUID={uuid} $d || exit 64
s=0; [ ! -f $d{root} ] || {{ e2fsck -fn $d{root} 2>&1; s=$?; }}
umount $d || exit 65; exit $s"""
# The installed system's bootctl is systemd's, and ours is rach2-bootctl there.
BOOTCTL = "b=$(command -v rach2-bootctl || echo bootctl); $b "


def head_of(target, direction, **more):
    """The first line of a record: what it is of."""
    out = {name: target[name] for name in ("model", "serial", "part", "start", "sectors")}
    out.update({"guid": target["guid"], "uuid": target["uuid"], "piece": PIECE})
    out.update({"direction": direction, "pieces": pieces_of(target["bytes"])})
    out.update(more)
    return out


def need_room(path, count, what):
    """Refuse when the disk of path has no room for count bytes more."""
    with disk_of(path, what):
        fs = os.statvfs(os.path.dirname(os.path.abspath(path)))
    free = fs.f_bavail * fs.f_frsize
    if free < count + SPARE:
        raise Refused(
            f"{what}: {free >> 20} MiB free beside {path}, {(count + SPARE) >> 20} needed"
        )


class Keeper(threading.Thread):
    """Writes the pieces of a file, a few at a time: written, flushed, read
    back from the disk, and only then noted in the record."""

    def __init__(self, path, fd, size, record, progress):
        super().__init__(daemon=True)
        self.path, self.fd, self.size = path, fd, size
        self.record, self.progress = record, progress
        self.queue, self.error = queue.Queue(TOGETHER * 2), None
        self.start()

    def put(self, n, text, data):
        """Take piece n; raises what the thread met."""
        while self.error is None:
            try:
                self.queue.put((n, text, data), timeout=1)
                return
            except queue.Full:
                continue
        raise self.error

    def finish(self):
        """Wait until all that was put is noted."""
        self.put(None, None, None)
        self.join()
        if self.error is not None:
            raise self.error

    def run(self):
        last = False
        while not last and self.error is None:
            batch = [self.queue.get()]
            while len(batch) < TOGETHER and batch[-1][0] is not None:
                try:
                    batch.append(self.queue.get_nowait())
                except queue.Empty:
                    break
            if batch[-1][0] is None:
                last = True
                batch.pop()
            try:
                self._keep(batch)
            except (Stopped, Refused, OSError) as e:
                self.error = e

    def _keep(self, batch):
        if not batch:
            return
        with disk_of(self.path, f"piece {batch[0][0]}"):
            for n, _, data in batch:
                write_at(self.fd, n * PIECE, data)
            flush(self.fd)
            for n, text, _ in batch:
                at, length = span(n, self.size)
                forget(self.fd, at, length)
                if digest(read_at(self.fd, at, length)) != text:
                    raise Stopped(f"piece {n}: {self.path} gives back other bytes than were written")
        self.record.note({n: text for n, text, _ in batch})
        for n, _, _ in batch:
            self.progress.step(n)


def sum_whole(machine, numbers, size, got, runs=None):
    """Have the machine sum pieces, whole or their runs, from its disk."""

    def ask(link, n):
        at, length = span(n, size)
        link.ask("sum", n, at, runs[n] if runs else [(0, length)])

    machine.each(numbers, ask, lambda n, text, _: got(n, text))


def same_file(image, fd, record, size, progress):
    """Read the noted pieces of a file back; those that differ are struck."""
    bad = []

    def one(n):
        at, length = span(n, size)
        with disk_of(image, f"piece {n}"):
            try:
                return digest(read_at(fd, at, length))
            except Stopped:
                return None

    noted = sorted(record.pieces)
    progress.begin("reading the noted pieces back", len(noted))
    for n, text in in_order(one, noted):
        if text != record.pieces[n]:
            progress.say(f"piece {n} of {image} is not as it was noted; it is asked for again")
            bad.append(n)
        progress.step(n)
    record.strike(bad)


def judge_super(machine, target):
    """Refuse a partition whose volume is not the one given, or not clean."""
    raw = machine.once(lambda link: link.call("read", extfs.MAGIC_AT, 1024))[3]
    sb = extfs.Super(raw, target["bytes"])
    if sb.uuid_text() != target["uuid"]:
        raise Refused(f"the partition holds the volume {sb.uuid_text()}, not {target['uuid']}")


def judge_image(machine, target):
    """Refuse a volume whose root image is not clean, which its own superblock
    does not show and `volmake root` would find only once all of it is out."""
    machine.drop()  # so that nothing else has the partition
    status, out = machine.run(
        IMAGE_CHECK.format(room=machine.room, uuid=target["uuid"], root=ROOT)
    )
    if status in (64, 65):
        raise Refused("recovery cannot mount the volume to look at its root image")
    if status != 0:
        raise Refused(
            f"the root image {ROOT} is not clean, e2fsck ends with {status}: {out.strip()[-600:]}\n"
            "start the installed system, restart it once, which checks the image, and begin again"
        )


def move_out(machine, target, image, notes, progress):
    """The whole partition to the file image."""
    for way in ("in", "back"):
        if has_begun(notes(f"{way}.record")):
            raise Refused(
                f"`{way}` has begun on this partition, so {image} stays as it came out; "
                "another move has notes and files of its own"
            )
    path, size = notes("out.record"), target["bytes"]
    judge_super(machine, target)
    record = Record(path, head_of(target, "out"))
    if "whole" not in record.marks:
        judge_image(machine, target)
    if "begun" not in record.marks and os.path.exists(image) and os.path.getsize(image):
        raise Refused(f"{image} is there already, and {path} is not its record")
    need_room(image, size - len(record.pieces) * PIECE, "the image")
    with disk_of(image, "the image"):
        fd = open_uncached(image, os.O_RDWR | os.O_CREAT)
    if "begun" not in record.marks:
        record.mark("begun")
    try:
        same_file(image, fd, record, size, progress)
        numbers = [n for n in range(pieces_of(size)) if n not in record.pieces]
        progress.begin("out", pieces_of(size), len(record.pieces))
        keeper = Keeper(image, fd, size, record, progress)
        machine.each(numbers, lambda link, n: link.ask("read", n, *span(n, size)), keeper.put)
        keeper.finish()
        differ = differing(machine, record, size, progress, "reading the partition again")
        if differ:
            record.strike(differ)
            raise Stopped(
                f"the partition changed while it was read, first in piece {differ[0]}; "
                f"{len(differ)} pieces are to be read again"
            )
        whole = digest_all([record.pieces[n] for n in sorted(record.pieces)])
        with disk_of(image, "the image"):
            record.mark("third", read_at(fd, *THIRD).hex())
        record.mark("whole", whole)
    finally:
        os.close(fd)
    progress.end()
    return whole


def differing(machine, record, size, progress, what, patch=None):
    """The pieces of the partition that are not what the record of step 2 has.

    patch is the third sector as it was, when a move has begun and may have
    made it zeros already: the first piece is then judged with it in place.
    """
    bad, numbers = [], range(pieces_of(size))
    progress.begin(what, len(numbers))
    if patch is not None:
        piece = bytearray(machine.once(lambda link: link.call("read", *span(0, size)))[3])
        at, length = THIRD
        if piece[at : at + length] == bytes(length):
            piece[at : at + length] = patch
        if digest(piece) != record.pieces[0]:
            bad.append(0)
        numbers = range(1, len(numbers))
        progress.step(0)

    def got(n, text):
        if text != record.pieces[n]:
            bad.append(n)
        progress.step(n)

    sum_whole(machine, numbers, size, got)
    progress.end()
    return sorted(bad)


def bootctl(machine, words):
    """Run Rach2's bootctl there; its status and output."""
    return machine.run(BOOTCTL + words)


def boot_state(machine):
    """What the boot block says: the saved default, the entry armed for one
    boot, None when there is none, and what the machine runs."""
    status, out = bootctl(machine, "status")
    values = {}
    for line in out.splitlines():
        for name in ("saved_entry", "next_entry", "booted"):
            if line.startswith(f"bootctl: {name}: "):
                values[name] = line.split(": ", 2)[2]
    if status != 0 or len(values) != 3:
        raise Refused(f"bootctl status there ended with {status} and does not say what boots next")
    armed = values["next_entry"]
    armed = None if armed.startswith(("absent", "empty")) else armed
    return values["saved_entry"], armed, values["booted"]


def judge_starts(machine):
    """Refuse unless every start of the machine leads to recovery. Returns what
    it runs now."""
    saved, armed, booted = boot_state(machine)
    if saved != "recovery" or armed is not None:
        raise Refused(
            f"the machine would not start recovery: saved_entry is {saved}, next_entry {armed}"
        )
    return booted


def judge_boot(machine):
    """Refuse unless the machine runs recovery and every start leads there."""
    booted = judge_starts(machine)
    if not booted.startswith("recovery"):
        raise Refused(f"the machine runs {booted}, not recovery")


def judge_kernel(machine):
    """Refuse a recovery whose kernel does not read ext4: a system of the same
    release would not start from the new volume."""
    status, _ = machine.run("grep -q 'ext4$' /proc/filesystems")
    if status != 0:
        raise Refused("recovery's kernel does not read ext4: install a release that does first")


def boot_recovery(machine):
    """Have every start of the machine lead to recovery, whatever it runs now,
    which is what is returned."""
    for words in ("env saved_entry recovery", "cancel"):
        status, _ = bootctl(machine, words)
        if status != 0:
            raise Stopped(f"`bootctl {words}` there ended with status {status}")
    return judge_starts(machine)


def load_used(fd, image, seal, n):
    """The used bytes of piece n of image, judged by its seal."""
    at, length = span(n, seal.size)
    with disk_of(image, f"piece {n}"):
        data = gather(read_at(fd, at, length), seal.runs[n])
    if digest(data) != seal.used[n]:
        raise Refused(f"piece {n}: {image} is not what was sealed")
    return data


def judge_file(image, seal, progress):
    """Refuse image unless every used block is on its disk as it was sealed.
    A move that found that out on its way would leave the partition no volume."""
    with disk_of(image, "the volume"):
        fd = open_uncached(image, os.O_RDONLY)
    try:
        forget(fd, 0, 0)
        progress.begin(f"reading {image} before the first write", len(seal.used))
        for n, _ in in_order(lambda n: len(load_used(fd, image, seal, n)), sorted(seal.used)):
            progress.step(n)
    finally:
        os.close(fd)
    progress.end()


class Way:
    """A volume's way into the partition: in, the new one, or back, the old.

    The third sector, which has the magic, is made zeros before anything else
    is written, and comes last, so that between the two nothing takes the
    partition for a volume. The record says how far the move is before each
    step is taken.
    """

    def __init__(self, machine, target, image, seal, record, progress):
        self.machine, self.image, self.seal = machine, image, seal
        self.record, self.progress = record, progress
        self.size = target["bytes"]
        with disk_of(image, "the volume"):
            self.fd = open_uncached(image, os.O_RDONLY)

    def third(self):
        """The partition's third sector as it is."""
        return self.machine.once(lambda link: link.call("read", *THIRD))[3]

    def put_third(self, data):
        """Write the third sector, flush, and read it back from the disk."""
        at, length = THIRD

        def act(link):
            link.call("write", at, [(0, length)], data)
            link.call("flush", 0)
            return link.call("read", at, length)[3]

        if self.machine.once(act) != data:
            raise Stopped("the third sector reads back as other bytes than were written")

    def begin(self, judge):
        """Make the partition no volume, once judge(begun) lets the first write
        be. begun says that a cut may have come after that write."""
        marks, zeros = self.record.marks, bytes(SECTOR)
        if "zeroed" not in marks:
            judge("zeroing" in marks)
            self.record.mark("zeroing")
            self.put_third(zeros)
            self.record.mark("zeroed")
            return
        now = self.third()
        if now != zeros and not ("closing" in marks and now == self.seal.third):
            raise Refused("the third sector is not zeros, as this move left it: another wrote it")
        if now != zeros:
            self.put_third(zeros)

    def load(self, n):
        """The used bytes of piece n, judged by the seal."""
        return load_used(self.fd, self.image, self.seal, n)

    def judge_used(self, numbers, what):
        """Those of the pieces whose used bytes on the disk are not the seal's."""
        bad = []
        self.progress.begin(what, len(numbers))

        def got(n, text):
            if text != self.seal.used[n]:
                bad.append(n)
            self.progress.step(n)

        sum_whole(self.machine, numbers, self.size, got, self.seal.runs)
        return sorted(bad)

    def send(self):
        """Send every piece that is not noted. volpeer answers once the bytes
        are flushed and read back from the disk, and then the piece is noted."""
        used = sorted(self.seal.used)
        numbers = [n for n in used if n not in self.record.pieces]
        self.progress.begin("writing the volume", len(used), len(used) - len(numbers))
        loaded, held = in_order(self.load, numbers), {}

        def ask(link, n):
            while n not in held:
                ready, data = next(loaded)
                held[ready] = data
            link.ask("write", n, n * PIECE, self.seal.runs[n], held[n])

        def got(n, text, _):
            if text != self.seal.used[n]:
                raise Stopped(f"piece {n}: the machine wrote other bytes")
            self.record.note({n: text})
            del held[n]
            self.progress.step(n)

        self.machine.each(numbers, ask, got)

    def write_all(self, compare):
        """Every used block but the third sector, on the disk and read back.
        compare has every piece read first, to send only those that differ."""
        used = sorted(self.seal.used)
        look_at = used if compare else sorted(self.record.pieces)
        if look_at:
            bad = self.judge_used(look_at, "reading what is there already")
            self.record.strike([n for n in bad if n in self.record.pieces])
            right = set(look_at) - set(bad) - set(self.record.pieces)
            if right:
                self.record.note({n: self.seal.used[n] for n in right})
        for _ in range(ROUNDS):
            self.send()
            self.machine.once(lambda link: link.call("flush", 0))
            bad = self.judge_used(used, "reading all of it back")
            if not bad:
                return
            self.progress.say(f"{len(bad)} pieces read back wrong, first {bad[0]}; sent again")
            self.record.strike(bad)
        raise Stopped(f"piece {bad[0]} reads back wrong after {ROUNDS} times: the disk fails")

    def finish(self):
        """Give the partition its third sector: from here it is a volume."""
        self.record.mark("closing")
        self.put_third(self.seal.third)
        self.record.mark("whole", self.seal.sum)
        self.progress.end()

    def rest(self, out):
        """Write the free blocks too where they differ, so that the partition
        has the sum of step 2 again.

        The volume is whole before and after. A system that ran on it since
        has put files into those blocks, so it must still be as it was sent.
        """
        if self.third() != self.seal.third or self.judge_used(
            sorted(self.seal.used), "reading the volume before its free blocks"
        ):
            raise Refused("the volume has been written since it came back: its free blocks stay")
        bad = differing(self.machine, out, self.size, self.progress, "comparing the free blocks")
        self.progress.begin("writing the free blocks", len(bad))
        for n, (runs, data) in in_order(lambda n: self.load_free(n, out), bad):
            if runs:
                self.machine.once(
                    lambda link, at=n * PIECE, runs=runs, data=data: link.call(
                        "write", at, runs, data
                    )
                )
            self.progress.step(n)
        self.machine.once(lambda link: link.call("flush", 0))
        bad = differing(self.machine, out, self.size, self.progress, "reading the partition again")
        if bad:
            raise Stopped(f"piece {bad[0]} is not what came out; {len(bad)} pieces differ")
        self.record.mark("as-before", out.marks["whole"])

    def load_free(self, n, out):
        """The free runs of piece n and their bytes, judged by step 2's sum."""
        at, length = span(n, self.size)
        with disk_of(self.image, f"piece {n}"):
            piece = read_at(self.fd, at, length)
        if digest(piece) != out.pieces[n]:
            raise Refused(
                f"piece {n}: {self.image} is not what came out. The volume is whole on the "
                "partition; back -u ends without the free blocks, which a second copy lacks"
            )
        runs = self.seal.runs.get(n, [])
        if n == 0:
            runs = sorted([*runs, THIRD])
        runs = free_of(runs, length)
        return runs, gather(piece, runs)


def load_out(target, path):
    """The record of step 2, finished."""
    if not os.path.exists(path):
        raise Refused(f"{path} is not there: nothing has come out of this partition")
    record = Record(path, head_of(target, "out"))
    if "whole" not in record.marks:
        raise Refused(f"{path}: the partition is not out whole")
    return record


def seal_image(image, path, progress):
    """Read image from its disk, note what it is, and let nobody write it."""
    if os.path.exists(path):
        raise Refused(f"{path} is there already; its volume is {Seal.load(path, image).head['uuid']}")
    with disk_of(image, "the volume"):
        progress.begin("sealing", pieces_of(os.path.getsize(image)))
    seal = make_seal(image, progress.step)
    seal.save(path)
    with disk_of(image, "the volume"):
        os.chmod(image, 0o400)
    progress.end()
    return seal


def copy_old(image, copy, notes, progress, size=None):
    """The second copy of step 2's volume, or the rest of it, and then the mark
    that it has been compared: the sum of the seal it was compared with, and
    where the two files are. The disk must have room for size bytes, or for the
    blocks in use when the copy's length was not measured before."""
    seal, mark = Seal.load(notes("old.seal"), image), notes("copy.mark")
    with contextlib.suppress(FileNotFoundError):
        os.unlink(mark)
        flush_dir(mark)
    there = os.path.getsize(copy) if os.path.exists(copy) else 0
    if size is None:
        size = seal.head["used"] * 4096
    need_room(copy, max(size - there, 0), "the second copy")
    length = pack.make_copy(image, seal, copy, progress)
    paths = {"image": os.path.abspath(image), "copy": os.path.abspath(copy)}
    replace(mark, (json.dumps({"seal": seal.sum, **paths}) + "\n").encode())
    return length


def load_mark(mark):
    """What copy_old left: the sum of the seal, the image and its copy."""
    try:
        with open(mark, encoding="ascii") as f:
            values = json.load(f)
        return values["seal"], values["image"], values["copy"]
    except FileNotFoundError:
        raise Refused(
            f"{mark} is not there: the second copy has not been made and compared"
        ) from None
    except (ValueError, KeyError, TypeError):
        raise Refused(f"{mark} is damaged: give `copy` again, which compares the copy") from None


def judge_copies(out, notes, progress):
    """Refuse unless the old volume is whole in two files, both read from their
    disks: its image, sealed with the sum of step 2, and the second copy."""
    path, mark = notes("old.seal"), notes("copy.mark")
    if not os.path.exists(path):
        raise Refused(f"{path} is not there: seal the old image first")
    with open(path, "rb") as f:
        seal = Seal.parse(f.read(), path)
    if digest_all(seal.whole) != out.marks["whole"]:
        raise Refused(f"{path} is of another image than the one that step 2 made")
    was, image, copy = load_mark(mark)
    if was != seal.sum:
        raise Refused(f"{mark}: the second copy is of another volume than {path}")
    for file in (image, copy):
        if not os.path.exists(file):
            raise Refused(
                f"{file} is not there, and the old volume must be whole in two files; "
                "where one has another place now, give `copy` again with both"
            )
    judge_file(image, Seal.load(path, image), progress)
    pack.judge_copy(copy, seal, progress)


def load_volume(target, path, image):
    """The seal of image, which must be the partition's size and have the UUID
    that the target names."""
    seal = Seal.load(path, image)
    if seal.size != target["bytes"]:
        raise Refused(f"{image} has {seal.size} bytes, the partition {target['bytes']}")
    if seal.head["uuid"] != target["uuid"]:
        raise Refused(f"{image} is the volume {seal.head['uuid']}, not {target['uuid']}")
    return seal


def move_in(machine, target, image, notes, progress):
    """Step 7: the new volume into the partition."""
    out = load_out(target, notes("out.record"))
    seal = load_volume(target, notes("new.seal"), image)
    returned = Record.peek(notes("back.record"))
    if returned is not None and "whole" not in returned:
        raise Refused("the way back has begun and is not at its end: end it first")
    begun = "zeroing" in (Record.peek(notes("in.record")) or {})
    judge_boot(machine)
    if not begun:
        judge_kernel(machine)
        judge_copies(out, notes, progress)
        judge_file(image, seal, progress)
    head = head_of(target, "in", volume=seal.sum, before=out.marks["whole"])
    record = Record(notes("in.record"), head)
    if "whole" in record.marks:
        progress.say("in: this move has ended; nothing is written")
        return
    retire(notes("back.record"))
    machine.writing = True
    way = Way(machine, target, image, seal, record, progress)

    def judge(begun):
        patch = bytes.fromhex(out.marks["third"]) if begun else None
        bad = differing(
            machine, out, target["bytes"], progress, "reading the partition before", patch
        )
        if bad and not begun and way.third() == bytes(SECTOR):
            raise Refused("a move has begun on this partition, and its record is not here")
        if bad:
            raise Refused(
                f"the partition is not what came out in step 2: piece {bad[0]} differs, "
                f"{len(bad)} in all"
            )

    way.begin(judge)
    way.write_all(compare=False)
    way.finish()


def move_back(machine, target, image, notes, progress, used_only):
    """The way back: step 2's image into the partition again."""
    out = load_out(target, notes("out.record"))
    seal = load_volume(target, notes("old.seal"), image)
    if digest_all(seal.whole) != out.marks["whole"]:
        raise Refused(f"{image} is not the image that step 2 made")
    judge_boot(machine)
    if "zeroing" not in (Record.peek(notes("back.record")) or {}):
        judge_file(image, seal, progress)
    head = head_of(target, "back", volume=seal.sum, before=out.marks["whole"])
    record = Record(notes("back.record"), head)
    retire(notes("in.record"))
    machine.writing = True
    way = Way(machine, target, image, seal, record, progress)

    def judge(_):
        raw = machine.once(lambda link: link.call("read", extfs.MAGIC_AT, 1024))[3]
        uuid = seal.head["uuid"].replace("-", "")
        if raw[:SECTOR] != bytes(SECTOR) and raw[104:120].hex() != uuid:
            raise Refused("the partition has another volume than the one that came out of it")

    if "whole" not in record.marks:
        way.begin(judge)
        way.write_all(compare=True)
        way.finish()
    if not used_only and "as-before" not in record.marks:
        way.rest(out)


def judge_again(machine, target, notes, progress):
    """Whether the partition still has the sum of step 2."""
    out = load_out(target, notes("out.record"))
    bad = differing(machine, out, target["bytes"], progress, "reading the partition again")
    if bad:
        raise Refused(f"piece {bad[0]} differs from step 2; {len(bad)} pieces in all")
    return out.marks["whole"]
