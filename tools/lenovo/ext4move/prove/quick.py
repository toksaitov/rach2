#!/usr/bin/env python3
"""quick.py ARGUMENT ...: volmove itself with pieces of 4 MiB and short waits,
for cuts.py.

LOSE_DISK=PATH:N takes the external disk away: from the N-th read or write of
the file PATH on, each fails as those of an unplugged disk do.
"""

import errno
import os
import runpy
import sys

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

from movelib import durable, image, link  # noqa: E402

image.PIECE = 4 << 20
link.PAUSE = 0.05
link.SILENCE = 10

from movelib import steps  # noqa: E402

steps.SPARE = 1 << 20


def unplug(path, after):
    """Have the reads and writes of path fail once `after` of them are done."""
    left = [after]

    def fails(act):
        def call(fd, *rest):
            if os.readlink(f"/proc/self/fd/{fd}") == path:
                left[0] -= 1
                if left[0] < 0:
                    raise OSError(errno.ENXIO, os.strerror(errno.ENXIO))
            return act(fd, *rest)

        return call

    class Os:
        """os, but for the two calls that move a file's bytes."""

        pread, pwrite = staticmethod(fails(os.pread)), staticmethod(fails(os.pwrite))

        def __getattr__(self, name):
            return getattr(os, name)

    durable.os = Os()


if "LOSE_DISK" in os.environ:
    name, _, count = os.environ["LOSE_DISK"].rpartition(":")
    unplug(os.path.realpath(name), int(count))
sys.argv[0] = os.path.join(os.path.dirname(HERE), "volmove")
runpy.run_path(sys.argv[0], run_name="__main__")
