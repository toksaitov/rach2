#!/usr/bin/env python3
"""lxcut.py PROGRAM KERNEL MODULES ext4|ext2 [packed]: make twelve commits with
the host's git on Linux and judge the volume after every write of its disk.

PROGRAM is gitload.c built by ../timers-graphics/build.sh, KERNEL a NixOS
kernel and MODULES the package of its modules. QEMU's blklogwrites driver logs
the writes. A cut keeps every write before it, as a stop does; e2fsck -fy then
plays the journal back, and `git fsck` and `git log` must find the branch's
commits whole, from the first on. The guest's files and the volumes are in a
directory of TMPDIR that goes at the end. EXT2CUT names the directory of
ext2cut's check.py with the case `commits`, tests/system/ext2cut when unset."""

import collections
import concurrent.futures
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

MODULES = ("drivers/virtio/virtio_ring", "drivers/virtio/virtio",
           "drivers/virtio/virtio_pci_modern_dev", "drivers/virtio/virtio_pci_legacy_dev",
           "drivers/virtio/virtio_pci", "drivers/block/virtio_blk", "lib/crc/crc16",
           "fs/mbcache", "fs/jbd2/jbd2", "fs/ext4/ext4", "fs/ext2/ext2")
MAGIC = 0x6A736677736872
SECTOR = 512
FLUSH, DISCARD = 1, 4
JOBS = 6


def tell(*argv, env=None):
    """Run a command; its status and what it said."""
    p = subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, env=env, check=False)
    return p.returncode, p.stdout.decode(errors="replace")


def boot(work, program, kernel, modules, kind, word):
    """Make the disks in `work` and run the load to its end."""
    sys.path.insert(0, os.environ.get("EXT2CUT", "tests/system/ext2cut"))
    import check  # for the disk with git

    os.makedirs(work + "/root/m")
    shutil.copy(program, work + "/root/init")
    files = [f for m in MODULES
             for f in glob.glob("%s/lib/modules/*/kernel/%s.ko.xz" % (modules, m))]
    for n, name in enumerate(files):
        with open("%s/root/m/%d.ko" % (work, n), "wb") as f:
            f.write(subprocess.check_output(["xz", "-dc", name]))
    subprocess.run("cd '%s/root' && find . | cpio -o -H newc --quiet >../initrd" % work,
                   shell=True, check=True)
    check.make_git(work + "/git.img", 32)
    with open(work + "/base", "wb") as f:
        f.truncate(64 << 20)
    subprocess.run(["mke2fs", "-q", "-F", "-t", kind, "-b", "4096", "-E",
                    "root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0", work + "/base"],
                   check=True)
    shutil.copyfile(work + "/base", work + "/disk")
    open(work + "/log", "wb").close()
    drive = []
    for text in ("driver=file,filename=%s/disk,node-name=disk0" % work,
                 "driver=raw,file=disk0,node-name=disk",
                 "driver=file,filename=%s/log,node-name=log" % work,
                 "driver=blklogwrites,file=disk,log=log,log-sector-size=512,node-name=cut"):
        drive += ["-blockdev", text]
    subprocess.run(["qemu-system-x86_64", "-nodefaults", "-accel", "kvm", "-cpu", "host",
                    "-smp", "2", "-m", "512", "-kernel", kernel, "-initrd", work + "/initrd",
                    "-append", "console=ttyS0 quiet panic=-1 fs=%s %s" % (kind, word),
                    "-no-reboot", "-display", "none", "-serial", "file:%s/console" % work]
                   + drive + ["-device", "virtio-blk-pci,drive=cut", "-drive",
                              "file=%s/git.img,format=raw,if=none,id=git,readonly=on" % work,
                              "-device", "virtio-blk-pci,drive=git"],
                   stdin=subprocess.DEVNULL, timeout=300, check=True)
    with open(work + "/console", errors="replace") as f:
        said = f.read()
    if "gitload: done" not in said:
        sys.exit("lxcut: the load did not end: " + said[-400:])


def entries(work):
    """The log's entries: sector, sectors, flags, and where the data is, or 0."""
    out = []
    with open(work + "/log", "rb") as f:
        magic, version, count, size = struct.unpack("<QQQI", f.read(28))
        if magic != MAGIC or version != 1:
            sys.exit("lxcut: no log of blklogwrites")
        at = size
        for _ in range(count):
            f.seek(at)
            sector, sectors, flags, _ = struct.unpack("<QQQQ", f.read(32))
            at += size
            data = sectors if not flags & DISCARD else 0
            out.append((sector, sectors, flags, at if data else 0))
            at += data * size
    return out


def judge(work, image):
    """What `image` holds: None before /ready is there, `whole N` for N commits,
    or the first fault."""
    if tell("e2fsck", "-fy", image)[0] > 1:
        return "e2fsck fails"
    if "Type: regular" not in tell("debugfs", "-R", "stat /ready", image)[1]:
        return None
    with tempfile.TemporaryDirectory(dir=work) as top:
        tell("debugfs", "-R", "rdump /git/.git " + top, image)
        for where, _, names in os.walk(top):
            for name in names:
                if name.endswith(".lock"):
                    os.unlink(os.path.join(where, name))
        git = ["git", "-c", "safe.directory=*", "--git-dir=%s/.git" % top]
        env = {"PATH": os.environ["PATH"], "HOME": top, "LC_ALL": "C", "GIT_CONFIG_NOSYSTEM": "1"}
        rc, said = tell(*git, "fsck", "--full", "--no-reflogs", "--no-dangling", "--no-progress",
                        env=env)
        if rc != 0:
            return re.sub("[0-9a-f]{38,40}", "HASH", said.replace(top, "").split("\n")[0])
        rc, said = tell(*git, "log", "--format=%s", "main", env=env)
    told = said.split()
    if rc != 0 or told != [str(n) for n in range(len(told), 0, -1)]:
        return "git log: " + said.split("\n")[0]
    return "whole %d" % len(told)


def cuts(job):
    """Judge every JOBS-th cut of `todo` from `first` on, over one image that
    takes the log's writes as it goes."""
    work, first, todo, log = job
    mine = tempfile.mkdtemp(dir=work)
    out, done = [], 0
    shutil.copyfile(work + "/base", mine + "/now")
    with open(work + "/log", "rb") as f, open(mine + "/now", "r+b") as now:
        for at in todo[first::JOBS]:
            for sector, sectors, flags, data in log[done:at]:
                now.seek(sector * SECTOR)
                if data:
                    f.seek(data)
                    now.write(f.read(sectors * SECTOR))
                elif flags & DISCARD:
                    now.write(bytes(sectors * SECTOR))
            done = at
            now.flush()
            subprocess.run(["cp", "--sparse=always", mine + "/now", mine + "/cut"], check=True)
            out.append((at, judge(mine, mine + "/cut")))
    return out


def main():
    """Run the load, judge the cuts and print where the answer changes."""
    if len(sys.argv) not in (5, 6):
        sys.exit("usage: lxcut.py PROGRAM KERNEL MODULES ext4|ext2 [packed]")
    program, kernel, modules, kind = sys.argv[1:5]
    word = sys.argv[5] if len(sys.argv) == 6 else ""
    with tempfile.TemporaryDirectory(prefix="lxcut.") as work:
        boot(work, program, kernel, modules, kind, word)
        log = entries(work)
        todo = [n + 1 for n, entry in enumerate(log) if entry[3]]
        with concurrent.futures.ProcessPoolExecutor(JOBS) as pool:
            parts = pool.map(cuts, [(work, n, todo, log) for n in range(JOBS)])
            seen = sorted(c for part in parts for c in part if c[1] is not None)
    bad = [what for _, what in seen if not what.startswith("whole")]
    print("lxcut: %s %s: %d writes, %d flushes, %d cuts judged, %d broken"
          % (kind, word, len(todo), sum(1 for e in log if e[2] & FLUSH), len(seen), len(bad)))
    for what, count in collections.Counter(bad).most_common(5):
        print("  %5d %s" % (count, what))
    last = None
    for at, what in seen:
        state = what if what.startswith("whole") else "broken"
        if state != last:
            print("  from write %d: %s" % (at, what))
        last = state


if __name__ == "__main__":
    main()
