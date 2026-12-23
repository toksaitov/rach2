#!/usr/bin/env python3
"""trykernelprove.py: walk trykernel.sh in QEMU, by UEFI, with some kernels.

Usage: python3 -I dev-log/92-apps/release-system/trykernelprove.py disk DIR INSTALLED
       python3 -I dev-log/92-apps/release-system/trykernelprove.py walk DIR INSTALLED KERNEL...

INSTALLED is the file of the kernel that install.sh installs and each KERNEL one
to try. The systems are install.sh's: the installed one, the one behind it, and
the trial's, whose paths Nix must have here.

disk  makes DIR/base.disk, which runs the installed system on INSTALLED with the
      system before it as its fallback, by installprove.py's way, and keeps in
      DIR/state what undo must bring back.
walk  on one guest, for one KERNEL after the other: before, install, check trial,
      commit and accept, which must refuse, restart, check old, and undo, after
      which the records, the menu and both slots must be as they were. It then
      ends the first one's trial once more by undo alone. DIR/walk is kept when
      it fails.

It needs what installprove.py needs. Status 0 when all passed, 1 when a step
failed, 2 for a wrong usage.
"""

import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
import installprove as i  # noqa: E402  pylint: disable=wrong-import-position

b, t, Failed = i.b, i.t, i.Failed


def values():
    """Give installprove.py the trial's values in place of the install's."""
    with open(os.path.join(HERE, "install.sh"), encoding="ascii") as f:
        said = dict(re.findall(r"(?m)^    ([A-Z]+)=(\S+)$", f.read()))
    i.PREVIOUS, i.OLD, i.NEW = i.OLD, i.NEW, said["NEW"]
    i.HELD = i.WANT
    i.KEPT = "/data/nixos/" + said["NAME"]
    i.RECORD = re.sub(r"(?m)^system .*$", "system " + i.OLD, i.RECORD)
    i.INSTALL = os.path.join(HERE, "trykernel.sh")


def named(path):
    """The bytes of a kernel, whose name of its commit the starts then know."""
    with open(path, "rb") as f:
        data = f.read()
    i.NAMES[b.digest(path)] = re.search(rb"build \0([0-9a-f]{12})\0", data).group(1)
    return data


def disk(top, installed):
    """Make the disk and keep its state. No line of its menu has rach2.noncq."""
    data = named(installed)
    t.Machine = lambda at, walk, names: i.Machine(at, walk)
    t.make_disk(top, (i.PREVIOUS, i.OLD, i.NEW), (data, data), i.ready)
    b.run("mcopy", "-n", "-o", "-i", top + "/base.disk@@1M", "::/boot/grub/grub.cfg", top + "/grub.cfg")
    m = i.Machine(top, "menu")
    try:
        m.start()
        m.now(m.up(), i.OLD, i.HELD, word=0)
        with open(top + "/state", "w", encoding="utf-8") as f:
            f.write(m.left())
    finally:
        m.stop()
        print("\n".join(m.said), flush=True)
    shutil.rmtree(m.state)


def armed(m, path):
    """From the installed system to the trial of the kernel in the file `path`."""
    want = os.environ["NEW_KERNEL"] = b.digest(path)
    m.do("cat > %s; sync" % i.FILE, named(path))
    m.part("before", i.FILE, m.today())
    m.part("install", i.FILE, m.today())
    m.now(m.up(), i.NEW, want, "rach2.slot=trialroot", word=0)
    m.part("check", "trial")


def ended(m):
    """The installed system runs on its kernel, and undo leaves all as it was."""
    m.now(m.up(), i.OLD, i.HELD, "rach2.slot=candidate", word=0)
    m.part("check", "old")
    if "step: back: " not in m.install("undo"):
        raise Failed("undo did not end the trial")
    m.as_before(i.PREVIOUS)
    m.same_menu()


def walk(top, kernels):
    """All of the trials on one guest."""
    m = i.Machine(top, "walk")
    begin = time.monotonic()
    try:
        m.start()
        m.now(m.up(), i.OLD, i.HELD, word=0)
        for path in kernels:
            armed(m, path)
            for verb in ("commit", "accept", "volumes"):
                m.install(verb, status=1)
            m.part("restart")
            ended(m)
        armed(m, kernels[0])
        m.install("undo")
        ended(m)
        m.say("trykernelprove: pass, %d s" % (time.monotonic() - begin))
    finally:
        m.stop()
        print("\n".join(m.said), flush=True)
    shutil.rmtree(m.state)


def main(args):
    """Returns the exit status."""
    if not (len(args) == 3 and args[0] == "disk" or len(args) > 3 and args[0] == "walk"):
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    top = os.path.abspath(args[1])
    os.makedirs(top, exist_ok=True)
    try:
        values()
        if b.digest(args[2]) != i.HELD:
            raise Failed("%s is not %s" % (args[2], i.HELD))
        named(args[2])
        if args[0] == "disk":
            disk(top, args[2])
        else:
            walk(top, args[3:])
        return 0
    except (Failed, OSError, subprocess.SubprocessError) as why:
        print("trykernelprove: fail: %s" % why, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
