"""behind.py: the case `ext4-behind` of check.py: e2fsck on a file that has
blocks behind its size, so many in pieces that whole leaves of its extent tree
lie there.

A program that writes on leaves such a file at a power cut, and fallocate with
FALLOC_FL_KEEP_SIZE at any time. The blocks behind the size are marked
unwritten, and then the volume is sound: e2fsck must find nothing, and with
its repairs allowed must keep every block. One of them that is marked written
is a fault, and e2fsck must name that one and no other. debugfs makes both
volumes, so that no system runs.
"""

import os
import re

import volume

BLOCK = 1024
# The file's blocks below its size and behind it, each with a hole after it,
# and the one of those behind it that the second volume has written. A leaf
# has room for 84 extents, and the inode for four entries.
BELOW, BEHIND, WRITTEN = 400, 100, 450
SIZE = BELOW * 2 * BLOCK
FILE = "/file"


def _debugfs(run, path, *lines):
    """Have debugfs do `lines` on the volume `path`; return what it says."""
    script = path + ".do"
    with open(script, "w", encoding="ascii") as f:
        f.write("".join(line + "\n" for line in lines))
    return run(["debugfs", "-w", "-f", script, path])


def _make(run, path, features, written):
    """Make at `path` a volume with the file, whose blocks behind its size are
    unwritten but for those of `written`; return the blocks it has."""
    data = path + ".data"
    with open(data, "wb") as f:
        for k in list(range(BELOW)) + written:
            f.seek(2 * k * BLOCK)
            f.write(b"%-*d" % (BLOCK, k))
    run(["mke2fs", "-q", "-F", "-t", "ext4", "-b", str(BLOCK), "-I", "256", "-O", features,
         path, "16M"])
    _debugfs(run, path, "write %s %s" % (data, FILE), "sif %s size %d" % (FILE, SIZE),
             *("fallocate %s %d %d" % (FILE, 2 * k, 2 * k)
               for k in range(BELOW, BELOW + BEHIND) if k not in written))
    return _blocks(run, path)


def _blocks(run, path):
    """The blocks of the file of the volume `path`, those of its tree too."""
    return _debugfs(run, path, "blocks " + FILE).split("\n", 1)[1].split()


def _faults(said):
    """The first of what e2fsck `said` of its pass 1."""
    return said.split("and sizes\n", 1)[-1][:300]


def run_behind(work, features, run, failed):
    """Make both volumes in the directory `work` and hold e2fsck against them;
    raise `failed` on a fault."""
    sound, wrong = (os.path.join(work, name) for name in ("sound.img", "wrong.img"))
    had = _make(run, sound, features, [])
    nodes = re.findall(r"^ *1/ *2 +\d+/ *\d+ +(\d+) - ", _debugfs(run, sound, "ex " + FILE), re.M)
    if len(had) < BELOW + BEHIND or not nodes or int(nodes[-1]) * BLOCK < SIZE:
        raise failed("no leaf of the file's %d blocks lies behind its size" % len(had))
    for how in ("-fn", "-fp", "-fy"):
        status, said = volume.tool(volume.E2FSCK, how, "-E", "no_optimize_extents", sound)
        if status != 0:
            raise failed("e2fsck %s exits %d on a sound volume: %s" % (how, status, _faults(said)))
    if _blocks(run, sound) != had:
        raise failed("e2fsck -fy changed the blocks of a sound file")
    _make(run, wrong, features, [WRITTEN])
    status, said = volume.tool(volume.E2FSCK, "-fn", "-E", "no_optimize_extents", wrong)
    named = re.findall(r"exceeds allowed value\n\t\(logical block (\d+), .* len (\d+)\)", said)
    if status != 4 or named != [(str(2 * WRITTEN), "1")]:
        raise failed("e2fsck -fn exits %d where block %d behind the size is marked written: %s"
                     % (status, 2 * WRITTEN, _faults(said)))
