"""The second copy: a volume's used blocks, compressed, in one file.

The file is a line with the length of the volume's seal, the seal, a frame for
each piece that has used blocks, and a line that ends it. A frame is a line with the piece's
number, the length of what follows and the sum of the used bytes, and then
those bytes, compressed. The frames are the record too: a start that goes on
reads each of them back and cuts off what is not whole.
"""

import os
import zlib

from .durable import Stopped, disk_of, flush, flush_dir, forget, open_uncached, read_at, write_at
from .extfs import Refused
from .image import PIECE, THIRD, Seal, digest, gather, in_order, span

LINE = 256  # more than a frame's line has
TOGETHER = 8  # frames between two flushes


def _head(seal):
    return f"volmove copy {len(seal.text)}\n".encode() + seal.text


def _line(fd, at, end):
    """The words of the line at at, and where its bytes begin."""
    raw = read_at(fd, at, min(LINE, end - at))
    line, newline, _ = raw.partition(b"\n")
    if not newline:
        return [], at
    return line.decode("ascii", "replace").split(), at + len(line) + 1


def _frame(fd, at, end):
    """The frame at at: its piece, its sum, its bytes' place and length; None
    when no whole frame is there."""
    if at >= end:
        return None
    words, start = _line(fd, at, end)
    if len(words) != 4 or words[0] != "piece" or not (words[1] + words[2]).isdigit():
        return None
    n, length = int(words[1]), int(words[2])
    if length > 2 * PIECE or start + length > end:
        return None
    return n, words[3], start, length


def _open_frame(fd, frame):
    """The used bytes in a frame, None when they are not what its sum says."""
    _, want, start, length = frame
    raw = read_at(fd, start, length)
    forget(fd, start, length)
    unpacker = zlib.decompressobj()
    try:
        data = unpacker.decompress(raw, PIECE + 1)
    except zlib.error:
        return None
    return data if digest(data) == want else None


def _frames(fd, seal, end, progress):
    """Read the frames from their disk; how many are whole and right, and
    where the last of them ends."""
    numbers, frames, at = sorted(seal.used), [], len(_head(seal))
    for n in numbers:
        frame = _frame(fd, at, end)
        if frame is None or frame[0] != n or frame[1] != seal.used[n]:
            break
        frames.append(frame)
        at = frame[2] + frame[3]
    for i, data in in_order(lambda i: _open_frame(fd, frames[i]), range(len(frames))):
        if data is None:
            return i, frames[i - 1][2] + frames[i - 1][3] if i else len(_head(seal))
        progress.step(frames[i][0])
    return len(frames), at


def _is_ended(fd, seal, at, end):
    words, start = _line(fd, at, end) if at < end else ([], at)
    return words == ["end", seal.sum] and start == end


def make_copy(image, seal, copy, progress):
    """Write the used blocks of image to copy, or go on with it, and compare. A
    copy that its disk gives back wrong is Stopped, since a new start writes it
    anew from the frame that is wrong."""
    fresh = not os.path.exists(copy)
    with disk_of(copy, "the copy"):
        out = open_uncached(copy, os.O_RDWR | os.O_CREAT)
        source = open_uncached(image, os.O_RDONLY)
        end, head = os.fstat(out).st_size, _head(seal)
        there = read_at(out, 0, min(end, len(head)))
        if len(there) < len(head) and head.startswith(there):
            write_at(out, 0, head)
            flush(out)
            end = len(head)
            if fresh:
                flush_dir(copy)
        elif there != head:
            raise Refused(f"{copy} is the copy of another volume")
    numbers = sorted(seal.used)
    with disk_of(copy, "the copy"):
        progress.begin("reading the copy's frames back", len(numbers))
        done, at = _frames(out, seal, end, progress)
        if done == len(numbers) and _is_ended(out, seal, at, end):
            progress.end()
            return at
        os.ftruncate(out, at)

    def squeeze(n):
        where, length = span(n, seal.size)
        with disk_of(image, f"piece {n}"):
            data = gather(read_at(source, where, length), seal.runs[n])
            forget(source, where, length)
        if digest(data) != seal.used[n]:
            raise Refused(f"piece {n}: {image} is not what was sealed")
        return zlib.compress(data, 1)

    progress.begin("the second copy", len(numbers), done)
    for i, (n, data) in enumerate(in_order(squeeze, numbers[done:])):
        with disk_of(copy, f"piece {n}"):
            frame = f"piece {n} {len(data)} {seal.used[n]}\n".encode() + data
            write_at(out, at, frame)
            at += len(frame)
            if i % TOGETHER == TOGETHER - 1:
                flush(out)
        progress.step(n)
    with disk_of(copy, "the copy"):
        write_at(out, at, f"end {seal.sum}\n".encode())
        flush(out)
    os.close(out)
    os.close(source)
    try:
        return judge_copy(copy, seal, progress)
    except Refused as e:
        raise Stopped(str(e)) from e


def judge_copy(copy, seal, progress):
    """Open copy anew, read all of it from its disk and compare it with the
    seal; returns its length."""
    with disk_of(copy, "the copy"):
        fd = open_uncached(copy, os.O_RDONLY)
        try:
            end = os.fstat(fd).st_size
            forget(fd, 0, 0)
            if read_at(fd, 0, min(end, len(_head(seal)))) != _head(seal):
                raise Refused(f"{copy} is the copy of another volume")
            progress.begin("comparing the copy", len(seal.used))
            done, at = _frames(fd, seal, end, progress)
            if done != len(seal.used) or not _is_ended(fd, seal, at, end):
                raise Refused(
                    f"{copy} is not whole: its frame {done} is missing or wrong; "
                    "`copy` writes it anew from there"
                )
        finally:
            os.close(fd)
    progress.end()
    return end


def _seal_in(copy):
    """The seal that copy begins with."""
    with disk_of(copy, "the copy"), open(copy, "rb") as f:
        words = f.readline(LINE).split()
        if len(words) != 3 or words[:2] != [b"volmove", b"copy"] or not words[2].isdigit():
            raise Refused(f"{copy} is no copy that volmove made")
        return Seal.parse(f.read(int(words[2])), copy)


def _open_making(making, seal):
    """The file `making`, in which the volume of seal is made, and whether an
    earlier start has begun it. Its third sector says of which volume it is; a
    file that does not say so is made anew, all of it zeros."""
    out = open_uncached(making, os.O_RDWR | os.O_CREAT)
    name = f"volmove uncopy {seal.sum}\n".encode()
    begun = os.fstat(out).st_size == seal.size and read_at(out, THIRD[0], len(name)) == name
    if not begun:
        os.ftruncate(out, 0)
        os.ftruncate(out, seal.size)
        write_at(out, THIRD[0], name)
        flush(out)
    return out, begun


def open_copy(copy, image, progress):
    """Make image, the volume, from its copy: the used blocks, and zeros where
    free ones were. It has its name only once it is whole, and until then
    another, with which the same call goes on after a stop. The third sector
    comes last."""
    if os.path.exists(image):
        raise Refused(f"{image} is there already")
    seal, making = _seal_in(copy), image + ".making"
    judge_copy(copy, seal, progress)
    with disk_of(copy, "the copy"):
        source = open_uncached(copy, os.O_RDONLY)
    with disk_of(image, "the volume"):
        out, begun = _open_making(making, seal)
    if begun:
        progress.say(f"{making} was begun before; the pieces it has are read back and stay")
    end, at = os.fstat(source).st_size, len(_head(seal))
    progress.begin("opening the copy", len(seal.used))
    for n in sorted(seal.used):
        with disk_of(copy, f"piece {n}"):
            frame = _frame(source, at, end)
            data = _open_frame(source, frame) if frame else None
        if data is None or frame[1] != seal.used[n]:
            raise Stopped(f"{copy}: piece {n} is missing or wrong")
        with disk_of(image, f"piece {n}"):
            there = begun and gather(read_at(out, *span(n, seal.size)), seal.runs[n]) == data
            done = 0
            for where, count in () if there else seal.runs[n]:
                write_at(out, n * PIECE + where, data[done : done + count])
                done += count
        at = frame[2] + frame[3]
        progress.step(n)
    with disk_of(image, "the volume"):
        flush(out)
        write_at(out, THIRD[0], seal.third)
        flush(out)
        os.close(out)
        os.rename(making, image)
        flush_dir(image)
    os.close(source)
    progress.end()
