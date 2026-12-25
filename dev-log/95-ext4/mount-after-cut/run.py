#!/usr/bin/env python3
"""run.py: time the mount of an ext4 volume of 200,000 files whose power was
cut under a load, on Rach2 and on Linux, each on a copy of the same volume.

Usage: python3 -I run.py [--writer rach2|linux] [--seconds S] [--size SIZE]
           [--journal MIB] [--base FILE] [--cut FILE] RACH2 LINUX PROGRAM MODULE

RACH2 is our kernel, LINUX a bzImage with ext4 built in and MODULE its
virtio_blk.ko, both from tests/system/ext4/mklinux.sh; PROGRAM is aftercut.c,
built by ../../94-big-lock/timers-graphics/build.sh. mke2fs makes the volume,
of 8 GiB unless SIZE says otherwise, with the features and the journal it gives
ext4 by default, or a journal of MIB. The writer's guest changes files all over
it for S seconds, 3 unless given, and is then killed, which loses what it had
not sent to the disk. A longer load fills more of the log. The FILE of --base
keeps the volume as it was before the load, for another run, and that of --cut
the volume as the cut left it, for ../several-writes/run.py.

The guests have four processors and 4 GiB, one runs at a time, and the disks are
sparse files in TMPDIR, best on a tmpfs, of which it takes up to 8 GiB. All go
at the end. It prints how many blocks Rach2 replayed, of the journal's 16,384 by
default, the mounts' times and what `e2fsck -fn` says of each volume after its
mount, and ends with 0 when each was clean and every file could be read. A run
takes some 10 s, and 20 s more to make the volume.
"""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

TOP = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(TOP, "tests", "system"))
import guest_limit  # noqa: E402  pylint: disable=wrong-import-position

DIRS, FILES = 2000, 100
LIMIT = 60


def tree_make(work):
    """The files of the volume, in a directory of the host."""
    tree = os.path.join(work, "tree")
    for d in range(DIRS):
        path = os.path.join(tree, "d%d" % d)
        os.makedirs(path)
        for f in range(FILES):
            with open(os.path.join(path, "f%d" % f), "wb") as out:
                out.write(b"%d %d\n" % (d, f) * (1 + f * 5))
    return tree


def base_make(path, work, args):
    """The volume before the load, at `path`."""
    tree = tree_make(work)
    more = ["-J", "size=%d" % args.journal] if args.journal else []
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext4", "-E", "root_owner=0:0", *more, "-d", tree,
                    path, args.size], check=True)
    shutil.rmtree(tree)


def copy(source, target):
    """A sparse copy."""
    subprocess.run(["cp", "--sparse=always", source, target], check=True)


def image_make(kind, work, args):
    """The first root of a guest with PROGRAM as process 1: its file."""
    path = os.path.join(work, kind + ".image")
    if kind == "linux":
        root = os.path.join(work, "root")
        os.makedirs(os.path.join(root, "m"))
        shutil.copy(args.program, os.path.join(root, "init"))
        shutil.copy(args.module, os.path.join(root, "m", "0.ko"))
        names = subprocess.run(["find", "."], cwd=root, capture_output=True, check=True).stdout
        with open(path, "wb") as out:
            subprocess.run(["cpio", "-o", "-H", "newc", "--quiet"], cwd=root, input=names,
                           stdout=out, check=True)
        return path
    krffs = os.path.join(TOP, "build", "krffs")
    listing = os.path.join(work, "list")
    with open(listing, "w", encoding="ascii") as out:
        out.write("dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n"
                  % os.path.abspath(args.program))
    with open(path, "wb") as out:
        out.truncate(4 << 20)
    quiet = {"stdout": subprocess.DEVNULL, "check": True}
    subprocess.run([os.path.join(krffs, "mkfs.krffs"), path], **quiet)
    subprocess.run([os.path.join(krffs, "stageimage.krffs"), listing, path],
                   env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **quiet)
    return path


def disk_words(drive, disk):
    """QEMU's words for the guest's disk, the drive `drive` on a controller."""
    if disk == "virtio":
        return ["-drive", drive + ",if=virtio"]
    device = {"ahci": ["-device", "ahci,id=ahci", "-device", "ide-hd,drive=d,bus=ahci.0"],
              "nvme": ["-device", "nvme,drive=d,serial=1"]}[disk]
    return ["-drive", drive + ",if=none,id=d", *device]


def guest(kind, what, volume, images, args, slow=None, disk="virtio"):
    """Run a guest of `kind` on `volume` and return its console; a load is
    killed `args.seconds` after its first call. `slow` is the library that has
    the disk answer late and the microseconds, and `disk` its controller."""
    console = volume + ".console"
    kernel, words = (args.linux, " mitigations=off") if kind == "linux" else (args.rach2, "")
    drive = "file=%s,format=raw,cache=%s" % (volume, "writeback,aio=threads" if slow else "unsafe")
    how = {"env": dict(os.environ, LD_PRELOAD=slow[0], SLOWDISK=str(slow[1]))} if slow else {}
    process = guest_limit.start(
        ["qemu-system-x86_64", "-nodefaults", "-accel", "kvm", "-cpu", "host", "-smp", "4",
         "-m", "4G", "-kernel", kernel, "-initrd", images[kind], "-append",
         "console=ttyS0 ac.do=" + what + words, *disk_words(drive, disk), "-serial",
         "file:" + console, "-display", "none", "-no-reboot"], stdin=subprocess.DEVNULL, **how)

    def said():
        try:
            with open(console, encoding="utf-8", errors="replace") as text:
                return text.read().replace("\r", "")
        except FileNotFoundError:
            return ""
    end = time.monotonic() + LIMIT
    try:
        if what == "load":
            while "aftercut: loading" not in said():
                if process.poll() is not None or time.monotonic() > end:
                    sys.exit("run.py: the load did not start:\n" + said()[-2000:])
                time.sleep(0.05)
            time.sleep(args.seconds)
            process.send_signal(signal.SIGKILL)
        process.wait(LIMIT)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    return said()


def main():
    """Make the volume, cut the load, time the mounts."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--writer", choices=("rach2", "linux"), default="rach2")
    parser.add_argument("--seconds", type=float, default=3)
    parser.add_argument("--size", default="8G")
    parser.add_argument("--journal", type=int)
    parser.add_argument("--base")
    parser.add_argument("--cut")
    for name in ("rach2", "linux", "program", "module"):
        parser.add_argument(name)
    args = parser.parse_args()
    good = True
    with tempfile.TemporaryDirectory(prefix="aftercut.") as work:
        base = args.base or os.path.join(work, "base")
        if not os.path.exists(base):
            base_make(base, work, args)
        images = {kind: image_make(kind, work, args) for kind in ("rach2", "linux")}
        cut = os.path.join(work, "cut")
        copy(base, cut)
        text = guest(args.writer, "load", cut, images, args)
        for line in re.findall(r"aftercut: .*ms|.*panic.*", text):
            print("%s writes: %s" % (args.writer, line))
        if args.cut:
            copy(cut, args.cut)
        for kind in ("rach2", "linux"):
            volume = os.path.join(work, "volume")
            copy(cut, volume)
            text = guest(kind, "mount", volume, images, args)
            for line in re.findall(r"aftercut: .*|.*journal: .*|.*orphan.*|.*panic.*", text):
                print("%s: %s" % (kind, line))
            check = subprocess.run(["e2fsck", "-fn", volume], capture_output=True, text=True,
                                   check=False)
            print("%s: e2fsck -fn: %d: %s" % (kind, check.returncode,
                                              check.stdout.strip().split("\n")[-1]))
            good = good and check.returncode == 0 and "aftercut: done" in text and \
                "aftercut: 0 files" in text
            os.unlink(volume)
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
