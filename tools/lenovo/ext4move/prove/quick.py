#!/usr/bin/env python3
"""quick.py ARGUMENT ...: volmove itself with pieces of 4 MiB and short waits,
for cuts.py, or for rehearse.py, with SPARSE=1, as it is but for this: zeros
that it writes to a file are left out as holes, so that a volume of the real
size, most of it zeros, fits into memory, and the room is not asked for. With
PROGRAM=volmake it is volmake that runs so.

LOSE_DISK=PATH:N takes the external disk away: from the N-th read or write of
the file PATH on, each fails as those of an unplugged disk do. FULL_DISK=PATH:N
fills it: from the N-th write on, each finds no room. FREE=BYTES is the room that
every disk says it has.

HOLD=WHEN[,WHEN...] has volmove stop, as SIGSTOP stops it, once its record has
the mark WHEN, or as many pieces as the number WHEN says, so that what started
it can break something at that place and have it go on by SIGCONT.
"""

import ctypes
import errno
import os
import runpy
import signal
import sys
import types

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

from movelib import durable, image, link  # noqa: E402

SPARSE = "SPARSE" in os.environ
if not SPARSE:
    image.PIECE = 4 << 20
    link.PAUSE = 0.05
    link.SILENCE = 10


def write_holes(fd, at, data, write=durable.write_at, step=1 << 16):
    """write_at, but for the zeros: a hole there reads the same."""
    if data.count(0) == len(data):
        step = max(len(data), 1)
    for n in range(0, len(data), step):
        part = data[n : n + step]
        if part.count(0) == len(part):
            os.ftruncate(fd, max(os.fstat(fd).st_size, at + n + len(part)))
            punch(fd, at + n, len(part))
        else:
            write(fd, at + n, part)


def punch(fd, at, count):
    """Make a hole of a file's range."""
    libc = ctypes.CDLL(None, use_errno=True)
    libc.fallocate.argtypes = (ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long)
    if libc.fallocate(fd, 3, at, count):  # FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE
        raise OSError(ctypes.get_errno(), "fallocate")


if SPARSE:
    durable.write_at = write_holes

from movelib import steps  # noqa: E402

steps.SPARE = 1 << 20
if SPARSE:
    steps.need_room = lambda *_: None


def unplug(path, after, error=errno.ENXIO):
    """Have the reads and writes of path fail once `after` of them are done, or
    its writes alone for want of room."""
    left = [after]

    def fails(act):
        def call(fd, *rest):
            if os.readlink(f"/proc/self/fd/{fd}") == path:
                left[0] -= 1
                if left[0] < 0:
                    raise OSError(error, os.strerror(error))
            return act(fd, *rest)

        return call

    class Os:
        """os, but for the two calls that move a file's bytes."""

        pread = staticmethod(os.pread if error == errno.ENOSPC else fails(os.pread))
        pwrite = staticmethod(fails(os.pwrite))

        def __getattr__(self, name):
            return getattr(os, name)

    durable.os = Os()


def hold(places):
    """Have a record's mark, or its count of pieces, stop this process."""
    mark, note = durable.Record.mark, durable.Record.note

    def reach(there):
        for place in list(filter(there, places)):
            places.remove(place)
            os.kill(os.getpid(), signal.SIGSTOP)

    def marks(record, word, rest=""):
        mark(record, word, rest)
        reach(lambda place: place == word)

    def notes(record, pieces):
        note(record, pieces)
        reach(lambda place: place.isdigit() and int(place) <= len(record.pieces))

    durable.Record.mark, durable.Record.note = marks, notes


if "HOLD" in os.environ:
    hold(os.environ["HOLD"].split(","))
for word, fault in (("LOSE_DISK", errno.ENXIO), ("FULL_DISK", errno.ENOSPC)):
    if word in os.environ:
        name, _, count = os.environ[word].rpartition(":")
        unplug(os.path.realpath(name), int(count), fault)
if "FREE" in os.environ:
    room = types.SimpleNamespace(f_bavail=int(os.environ["FREE"]), f_frsize=1)
    os.statvfs = lambda _: room
sys.argv[0] = os.path.join(os.path.dirname(HERE), os.environ.get("PROGRAM", "volmove"))
runpy.run_path(sys.argv[0], run_name="__main__")
