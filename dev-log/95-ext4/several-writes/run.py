#!/usr/bin/env python3
"""run.py: time what writes many blocks at once to an ext4 volume, on a disk in
memory and on one that answers each request late, as an SSD does.

Usage: python3 -I run.py [--answer US] [--only LETTERS] [--rounds N]
           [--type ahci|nvme] [--cut FILE] [--base FILE]
           rach2|linux KERNEL SYNCS AFTERCUT [MODULE]

KERNEL is ours, or Linux's with MODULE, its virtio_blk.ko, both from
tests/system/ext4/mklinux.sh. SYNCS is syncs.c and AFTERCUT
../mount-after-cut/aftercut.c, both built by
../../94-big-lock/timers-graphics/build.sh. The disk answers after US
microseconds, 0 unless given (slowdisk.c).

BASE is the volume of 200,000 files that ../mount-after-cut/run.py makes, and
CUT the same volume after a load of Rach2's whose power was cut, which that
script leaves with --cut. Each is made there and kept, so that every kernel gets
the same blocks. LETTERS are syncs.c's, with `r` for the mount of CUT, which
replays its journal; all of them unless given. Each case has a guest of its own,
with 4 processors, 4 GiB and a copy of the volume in TMPDIR, best on a tmpfs, and
takes some seconds. Each is run N times, once unless given, and the line has the
median of each number. It ends with 0 when `e2fsck -fn` finds each volume clean.
"""
import argparse
import importlib.util
import os
import re
import statistics
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SPEC = importlib.util.spec_from_file_location(
    "aftercut", os.path.join(HERE, "..", "mount-after-cut", "run.py"))
aftercut = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(aftercut)


NUMBER = re.compile(r"\d+(?:\.\d+)?")


def median(lines):
    """One line with the median of each number in `lines`, which differ in those."""
    parts = [NUMBER.findall(line) for line in lines]
    middle = iter("%g" % statistics.median(float(n) for n in column) for column in zip(*parts))
    return NUMBER.sub(lambda _: next(middle), lines[0])


def main():
    """Run the cases one after another."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--answer", type=int, default=0)
    parser.add_argument("--only", default="rbfcls")
    parser.add_argument("--type", choices=("virtio", "ahci", "nvme"), default="virtio")
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--cut")
    parser.add_argument("--base")
    parser.add_argument("kind", choices=("rach2", "linux"))
    for name in ("kernel", "syncs", "aftercut"):
        parser.add_argument(name)
    parser.add_argument("module", nargs="?")
    args = parser.parse_args()
    args.rach2 = args.linux = args.kernel
    good = True
    with tempfile.TemporaryDirectory(prefix="syncs.") as work:
        slow = os.path.join(work, "slowdisk.so")
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-o", slow,
                        os.path.join(HERE, "slowdisk.c")], check=True)
        images = {}
        for name in ("aftercut", "syncs"):
            place = os.path.join(work, name)
            os.mkdir(place)
            args.program = getattr(args, name)
            images[name] = {args.kind: aftercut.image_make(args.kind, place, args)}
        for case in args.only:
            said = []
            for _ in range(args.rounds):
                volume = os.path.join(work, "volume")
                aftercut.copy(args.cut if case == "r" else args.base, volume)
                words = "mount" if case == "r" else "none sw.do=" + case
                text = aftercut.guest(args.kind, words, volume,
                                      images["aftercut" if case == "r" else "syncs"], args,
                                      slow=(slow, args.answer), disk=args.type)
                said += re.findall(r"aftercut: the mount after.*|syncs: .*:.*", text)
                for line in re.findall(r"measured: .*:.*", text):
                    print("    " + line)
                check = subprocess.run(["e2fsck", "-fn", volume], capture_output=True, text=True,
                                       check=False)
                if check.returncode != 0 or ": done" not in text or "aftercut: 0 f" not in text + (
                        "" if case == "r" else "aftercut: 0 f"):
                    print("run.py: %s: not whole: %s\n%s" % (case, check.stdout[-600:],
                                                             text[-1500:]))
                    good = False
                os.unlink(volume)
            if len(said) == args.rounds:
                print("%s, %d us: %s" % (args.kind, args.answer, median(said)), flush=True)
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
