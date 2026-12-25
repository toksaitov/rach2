"""Files that a cut leaves as they were said to be: the flush that reaches the
disk, the read that comes from it, and the record of what is done."""

import contextlib
import errno
import fcntl
import hashlib
import json
import os
import sys

from .extfs import Refused

F_FULLFSYNC = 51  # macOS: fsync alone leaves the bytes in the drive's cache
F_NOCACHE = 48  # macOS: this descriptor's reads and writes leave no copy

GONE = (errno.EIO, errno.ENXIO, errno.ENODEV, errno.ENOENT, errno.ESTALE, errno.EBADF)


class Stopped(Exception):
    """The work ended before its end; a new start goes on from the record."""


@contextlib.contextmanager
def disk_of(path, what):
    """Turn an error of the disk that holds path into Stopped, naming what."""
    try:
        yield
    except OSError as e:
        if e.errno in GONE:
            raise Stopped(f"{what}: the disk of {path} is gone or fails: {e.strerror}") from e
        if e.errno in (errno.ENOSPC, errno.EDQUOT):
            raise Stopped(f"{what}: the disk of {path} is full") from e
        raise Stopped(f"{what}: {path}: {e.strerror}") from e


def flush(fd):
    """Flush the file to its disk, past the drive's own cache."""
    if sys.platform == "darwin":
        try:
            fcntl.fcntl(fd, F_FULLFSYNC)
            return
        except OSError as e:
            if e.errno not in (errno.ENOTSUP, errno.EINVAL, errno.ENOTTY):
                raise
    os.fsync(fd)


def flush_dir(path):
    """Flush the names of the directory that has path."""
    fd = os.open(os.path.dirname(os.path.abspath(path)), os.O_RDONLY)
    try:
        flush(fd)
    finally:
        os.close(fd)


def open_uncached(path, flags):
    """Open path so that its bytes do not stay in memory, where macOS can."""
    fd = os.open(path, flags | os.O_CLOEXEC, 0o600)
    if sys.platform == "darwin":
        fcntl.fcntl(fd, F_NOCACHE, 1)
    return fd


def forget(fd, at, count):
    """Drop flushed bytes from Linux's memory, so that a read asks the disk.
    On macOS open_uncached has kept them out of it."""
    if hasattr(os, "posix_fadvise"):
        os.posix_fadvise(fd, at, count, os.POSIX_FADV_DONTNEED)


def read_at(fd, at, count):
    """Read count bytes at at; a file that ends before is Stopped."""
    parts = []
    while count:
        part = os.pread(fd, min(count, 1 << 20), at)
        if not part:
            raise Stopped(f"the file ends at byte {at}, before what is asked of it")
        parts.append(part)
        at, count = at + len(part), count - len(part)
    return b"".join(parts)


def write_at(fd, at, data):
    """Write all of data at at."""
    view = memoryview(data)
    while view:
        n = os.pwrite(fd, view[: 1 << 20], at)
        at, view = at + n, view[n:]


def replace(path, data):
    """Make path hold data, whole or not at all."""
    new = path + ".new"
    fd = os.open(new, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_CLOEXEC, 0o600)
    try:
        write_at(fd, 0, data)
        flush(fd)
    finally:
        os.close(fd)
    os.rename(new, path)
    flush_dir(path)


class Lines:
    """Lines that each carry the sum of all before them, so that a line that
    is missing, torn or changed is seen."""

    def __init__(self):
        self.sum = hashlib.sha256(b"volmove 1")

    def seal(self, text):
        """The line for text, with its sum and newline."""
        self.sum.update(text.encode())
        return f"{text} #{self.sum.hexdigest()[:16]}\n"

    def open(self, line):
        """The text of a line that seal made, or None for any other."""
        text, mark, check = line.rpartition(" #")
        if not mark:
            return None
        after = self.sum.copy()
        after.update(text.encode())
        if check != after.hexdigest()[:16]:
            return None
        self.sum = after
        return text


class Record:
    """What a move has done, on the disk before the next thing is begun.

    The first line says what the record is of. Each flush ends before the next
    lines are written and has TAIL bytes at most, so a cut can damage the last
    few lines alone: what follows the last good line is dropped when it is that
    short, and any other damage refuses the record.
    """

    TAIL = 4096  # bytes of one flush, at most

    def __init__(self, path, head):
        self.path, self.lines, self.pieces, self.marks = path, Lines(), {}, {}
        new = not os.path.exists(path)
        self.fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as e:
            raise Refused(f"another volmove has {path}") from e
        end = self._load(head)
        os.ftruncate(self.fd, end)
        os.lseek(self.fd, end, os.SEEK_SET)
        if end == 0:
            self._add(json.dumps(head, sort_keys=True))
        if new:
            flush_dir(path)

    def _load(self, head):
        """Read what is there; returns the length of its whole lines."""
        raw = read_at(self.fd, 0, os.fstat(self.fd).st_size)
        end = 0
        for n, line in enumerate(raw.split(b"\n")[:-1]):
            text = self.lines.open(line.decode("ascii", "replace"))
            if text is None and len(raw) - end <= self.TAIL:
                break
            if text is None:
                raise Refused(f"{self.path}, line {n + 1}: the record is damaged")
            if n == 0:
                self._judge(json.loads(text), head)
            else:
                self._take(text)
            end += len(line) + 1
        return end

    def _judge(self, was, head):
        """Refuse a record of anything but what head says."""
        for key in sorted(set(was) | set(head)):
            if was.get(key) != head.get(key):
                raise Refused(
                    f"{self.path} is the record of another move: its {key} is "
                    f"{was.get(key)}, not {head.get(key)}"
                )

    def _take(self, text):
        word, _, rest = text.partition(" ")
        if word == "piece":
            n, digest = rest.split()
            self.pieces[int(n)] = digest
        elif word == "again":
            self.pieces.pop(int(rest), None)
            self.marks.pop("whole", None)
        else:
            self.marks[word] = rest

    def _add(self, *texts):
        data = b""
        for line in (self.lines.seal(text).encode() for text in texts):
            if len(data) + len(line) > self.TAIL:
                self._write(data)
                data = b""
            data += line
        self._write(data)

    def _write(self, data):
        """Append data and flush it."""
        with disk_of(self.path, "the record"):
            while data:
                data = data[os.write(self.fd, data) :]
            flush(self.fd)

    def note(self, pieces):
        """Note pieces, a dict of sums by number, as done."""
        self.pieces.update(pieces)
        self._add(*(f"piece {n} {digest}" for n, digest in sorted(pieces.items())))

    def strike(self, pieces):
        """Note that pieces are to be done again, which takes back the mark
        that all are done."""
        for n in pieces:
            self.pieces.pop(n, None)
        if pieces:
            self.marks.pop("whole", None)
            self._add(*(f"again {n}" for n in sorted(pieces)))

    def mark(self, word, rest=""):
        """Note that a step has begun or ended."""
        self.marks[word] = rest
        self._add(f"{word} {rest}".rstrip())

    def close(self):
        os.close(self.fd)

    @staticmethod
    def peek(path):
        """The marks of the record in path, None when there is none."""
        try:
            with open(path, encoding="ascii", errors="replace") as f:
                raw = f.read().split("\n")
        except FileNotFoundError:
            return None
        lines, marks = Lines(), {}
        for line in raw[:-1]:
            text = lines.open(line)
            if text is None:
                break
            word, _, rest = text.partition(" ")
            if word == "again":
                marks.pop("whole", None)
            marks[word] = rest
        return marks


def retire(path):
    """Set a record aside that no longer holds, under the next free number."""
    if os.path.exists(path):
        n = 1
        while os.path.exists(f"{path}.{n}"):
            n += 1
        os.rename(path, f"{path}.{n}")
        flush_dir(path)


def has_begun(path):
    """Whether a way has written the partition: the record in path says so, or
    one that `retire` set aside, whose way was another's to undo."""
    names = [path]
    while os.path.exists(f"{path}.{len(names)}"):
        names.append(f"{path}.{len(names)}")
    return any("zeroing" in (Record.peek(name) or {}) for name in names)
