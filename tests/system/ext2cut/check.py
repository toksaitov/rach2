#!/usr/bin/env python3
"""check.py: run a case of the ext2cut suite, ext2's order of writes through
power cuts that lose what the disk had not flushed.

A case boots Rach2 with a RAM root whose process 1 is load.c and a fresh ext2
volume of the installed root's features as its only disk, behind QEMU's
blklogwrites driver, which logs each write and each flush the guest sends the
disk. The load makes and removes many directories with a small file each, syncs
some and says so on the console, and in the case `mix` runs a loop of temporary
files beside them. In the cases `names` and `names-mix` hundreds of new names
still wait in the cache when the removals begin, from the last name back, and a
short queue keeps the disk's requests small, so that a removal's write has a
long way of blocks before it. The case `moves` moves synced files and
directories into directories made a moment before, by rename and by link, with
no sync between. The case `sizes` cuts synced files inside their block and
makes them longer again, then syncs the file beside each, and takes two files
past 2 GiB in two processes, on a volume without `large_file`. Each time the
guest names a synced file, and before it removes or moves one, which waits for
the host's answer, this script notes how far the log had come, so that
replay.py knows when each file must be on the disk, and where. The guest
unmounts the volume and powers off; e2fsck -fn must then find the volume clean,
and replay.py judges the cuts.

The case `mount` boots instead a volume one such cut left, kept beside this
script, and mounts it writable, as the installed system mounts its volumes at
boot, so that the kernel's check runs first. The cut is one of a kernel that
wrote inode tables before the bitmaps that mark their inodes and blocks
(28bb37f6e, the load of `cut.n=1000 cut.rounds=2 cut.every=1002`, 500
directories to a directory, removed from the last back, on a queue of 4,
seed 6315, the cut at entry 2255): new directories whose names had not
reached the disk have their inodes and blocks in use with their bits clear.
The check must mount the volume writable with every file there with its
bytes and leave only what a stop may leave, such inodes among them; then the
guest fills the volume's inodes and blocks, which would give out again any
the check left clear, and the volume is judged again, with the same inodes
that no name reaches.

Usage: python3 -I tests/system/ext2cut/check.py --list
       python3 -I tests/system/ext2cut/check.py [--keep] [--patient]
           [--kernel FILE] [--seed S] CASE ...

The cases run in order; `--list` names them. Each prints `ext2cut: CASE:
pass` or `ext2cut: CASE: fail: WHY`, and the status is 0 when all passed. A
failed case's directory is kept, with the console, the log, the volume before
and after and the notes, from which `replay.py --seed S DIR` cuts again, or
for `mount` the console and the volume as the cut left it and as it is now;
`--keep` keeps the others too. `--kernel` boots another kernel than the
build's. A machine that says nothing for SILENCE seconds fails its case,
unless `--patient` leaves the end of a stuck machine to whoever runs the
script.

It needs `make ARCH=x86_64 rach2 build/x86_64/images/ext2cut-test.krffs`,
qemu-system-x86_64, mke2fs and e2fsck. QEMU's accelerator is the one
RACH2_QEMU_ACCEL names, or else KVM when /dev/kvm is there and TCG when not.
"""

import lzma
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
import replay  # noqa: E402  pylint: disable=wrong-import-position

REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
BUILD = os.path.join(REPO, "build/x86_64")
KERNEL = os.path.join(BUILD, "rach2/kernel")
ROOT = os.path.join(BUILD, "images/ext2cut-test.krffs")
SILENCE = 300
VOLUME_MIB = 64
# The installed root's features, as tools/image/mkext2.sh makes its volume.
PROFILE = ("sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal,"
           "^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize")
UUID = "6315e2c0-7000-4000-8000-000000006315"

# Each case: the kernel's arguments for the load, the guest's memory in MiB,
# its processors and the entries of the disk's queue, or 0 for QEMU's own.
CASES = {
    "tree": ("cut.n=1000 cut.rounds=2 cut.every=50", 256, 2, 0),
    "mix": ("cut.n=600 cut.rounds=2 cut.every=40 cut.mix", 256, 2, 0),
    "names": ("cut.n=1000 cut.rounds=2 cut.every=1002 cut.group=500 cut.back", 1024, 2, 4),
    "names-mix": ("cut.n=1000 cut.rounds=2 cut.every=1002 cut.group=500 cut.back cut.mix",
                  1024, 2, 4),
    "moves": ("cut.moves=180", 256, 2, 0),
    "sizes": ("cut.sizes=24", 256, 2, 0),
}

# The features of the cases on another volume: without `large_file`, which
# mke2fs sets for the size of the resize inode.
PROFILES = {
    "sizes": PROFILE.replace("large_file", "^large_file").replace("resize", "^resize"),
}

# Each case of a volume a cut left: its image beside this script, compressed
# by xz, and the directories to a directory of the load that made it.
IMAGES = {
    "mount": ("cut-6315-2255.img.xz", 500),
}


class Failed(Exception):
    """A case's failure, with its reason."""


def accel():
    """QEMU's accelerator for this host."""
    named = os.environ.get("RACH2_QEMU_ACCEL")
    if named:
        return named
    return "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


def make_volume(path, profile=PROFILE):
    """Make at `path` the volume, of features `profile`, a case starts
    from."""
    env = dict(os.environ, E2FSPROGS_FAKE_TIME="1700000000", LC_ALL="C")
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256", "-O", profile,
                    "-U", UUID, "-E", "hash_seed=" + UUID, path, "%dM" % VOLUME_MIB],
                   env=env, check=True, stdin=subprocess.DEVNULL)


def boot(work, kernel, case, patient, logged=True):
    """Boot the load of `case`, its words and machine as in CASES, on the
    volume of `work`, and keep its arguments in `load` for replay.py and its
    notes, each line of the guest's that names a file with the size the log
    had when it was read, and its writes in the log unless `logged` is
    false. Return the guest's lines. Raise Failed when the load does not end
    with the volume unmounted."""
    words, memory, cpus, queue = case
    with open(os.path.join(work, "load"), "w") as load:
        load.write(words + "\n")
    disk = os.path.join(work, "disk.img")
    log = os.path.join(work, "log")
    if logged:
        open(log, "wb").close()
        drive = ["-blockdev", "driver=file,filename=%s,node-name=disk" % disk,
                 "-blockdev", "driver=file,filename=%s,node-name=log" % log,
                 "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,"
                              "node-name=cut"]
    else:
        drive = ["-blockdev", "driver=file,filename=%s,node-name=cut" % disk]
    argv = ["qemu-system-x86_64", "-accel", accel(), "-cpu", "max", "-m", str(memory),
            "-smp", str(cpus), "-nodefaults", "-display", "none", "-no-reboot",
            "-serial", "stdio", "-monitor", "none", "-kernel", kernel, "-initrd", ROOT,
            "-append", "console=ttyS0 panic=-1 " + words] + drive + \
        ["-device", "virtio-blk-pci,drive=cut" + (",queue-size=%d" % queue if queue else "")]
    console = open(os.path.join(work, "console"), "ab")
    notes = open(os.path.join(work, "notes"), "a")
    qemu = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    said = []
    pending = b""
    try:
        while True:
            ready, _, _ = select.select([qemu.stdout], [], [], None if patient else SILENCE)
            if not ready:
                raise Failed("the machine said nothing for %d s" % SILENCE)
            chunk = os.read(qemu.stdout.fileno(), 65536)
            if not chunk:
                break
            console.write(chunk)
            pending += chunk
            *lines, pending = pending.split(b"\n")
            for raw in lines:
                line = raw.decode("latin-1").strip()
                if not line.startswith("ext2cut: "):
                    continue
                said.append(line)
                word = line.split()
                if word[1] in ("synced", "remove", "move"):
                    size = os.stat(log).st_size
                    notes.write("%s %s %s %s %d\n" % (word[1], word[2], word[3], word[4], size))
                    notes.flush()
                    if word[1] != "synced":
                        qemu.stdin.write(b"g\n")
                        qemu.stdin.flush()
    finally:
        if qemu.poll() is None:
            qemu.kill()
        qemu.wait()
        console.close()
        notes.close()
    for line in said:
        if line.startswith("ext2cut: fail"):
            raise Failed(line[len("ext2cut: "):])
    if "ext2cut: unmounted" not in said:
        raise Failed("the load did not unmount the volume; QEMU exits %d" % qemu.returncode)
    return said


def run_case(name, work, kernel, seed, patient):
    """Run case `name` in the directory `work`; raise Failed on a fault."""
    base = os.path.join(work, "base.img")
    make_volume(base, PROFILES.get(name, PROFILE))
    shutil.copyfile(base, os.path.join(work, "disk.img"))
    boot(work, kernel, CASES[name], patient)
    p = subprocess.run(["e2fsck", "-fn", os.path.join(work, "disk.img")],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, check=False,
                       env=dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null"))
    if p.returncode != 0:
        raise Failed("e2fsck -fn exits %d on the volume unmounted: %s"
                     % (p.returncode, p.stdout.decode("latin-1").splitlines()[-1]))
    with open(os.path.join(work, "replay.out"), "w") as out:
        p = subprocess.run([sys.executable, "-B", "-I", os.path.join(HERE, "replay.py"),
                            "--seed", str(seed), work], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, check=False)
        text = p.stdout.decode("latin-1")
        out.write(text)
    sys.stdout.write("".join("  " + line + "\n" for line in text.splitlines()))
    if p.returncode != 0:
        last = text.splitlines()[-1] if text else "replay.py said nothing"
        raise Failed(last[len("replay: fail: "):] if last.startswith("replay: fail: ") else last)


def fsck(path):
    """The lines of e2fsck -fn on the volume at `path` that a stop may not
    leave, as replay.py judges them, and the inodes it finds no name
    reaches."""
    p = subprocess.run(["e2fsck", "-fn", path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                       env=dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null"))
    output = p.stdout.decode("latin-1")
    orphans = re.findall(r"^Unattached (?:zero-length )?inode (\d+)|"
                         r"^Unconnected directory inode (\d+)", output, re.M)
    return replay.judge_fsck(output), {int(a or b) for a, b in orphans}


def files(path, group):
    """The files of the volume at `path`, by path, each with its inode, size
    and whether it holds its own bytes, and what is wrong with them."""
    with open(path, "rb") as f:
        img = f.read()
    reader = replay.Reader(img, replay.Volume(img), group)
    try:
        return reader.walk(), reader.faults
    except (ValueError, IndexError) as why:
        return {}, ["the volume cannot be read: %s" % why]


def run_image_case(name, work, kernel, patient):
    """Run the case `name` of IMAGES in the directory `work`: mount the
    volume once, as the installed system does at boot, and then once to fill
    it, each time judging it; raise Failed on a fault."""
    image, group = IMAGES[name]
    disk = os.path.join(work, "disk.img")
    with lzma.open(os.path.join(HERE, image)) as src, open(disk, "wb") as dst:
        shutil.copyfileobj(src, dst)
    shutil.copyfile(disk, os.path.join(work, "cut.img"))
    bad, _ = fsck(disk)
    if not any(re.match(r"(Block|Inode) bitmap differences: .*\+", line) for line in bad):
        raise Failed("e2fsck -fn finds no bit clear in use on the image: %s" % bad)
    before, faults = files(disk, group)
    if faults:
        raise Failed("the image: %s" % faults[0])
    kept = None
    for words in ("cut.check", "cut.check cut.fill"):
        console = os.path.join(work, "console")
        start = os.path.getsize(console) if os.path.exists(console) else 0
        said = boot(work, kernel, (words, 256, 2, 0), patient, logged=False)
        with open(console, "rb") as f:
            f.seek(start)
            for line in f.read().decode("latin-1").splitlines():
                if "ext2: check" in line:
                    print("  %s: %s" % (words, line.strip()))
        if "ext2cut: mounted writable" not in said:
            raise Failed("%s: the volume mounted read-only" % words)
        bad, orphans = fsck(disk)
        if bad:
            raise Failed("%s: e2fsck -fn: %s" % (words, bad[0]))
        # An inode or a block the check left clear goes to the fill.
        if kept is not None and orphans != kept:
            raise Failed("%s: the inodes no name reaches were %s, and are now %s"
                         % (words, sorted(kept), sorted(orphans)))
        kept = orphans
        after, faults = files(disk, group)
        if faults:
            raise Failed("%s: %s" % (words, faults[0]))
        for path, was in sorted(before.items()):
            if after.get(path) != was:
                raise Failed("%s: %s, inode %d of %d bytes, is now %s"
                             % (words, path, was[0], was[1], after.get(path)))
        filled = "".join("; " + x[len("ext2cut: "):] for x in said if "filled" in x)
        print("  %s: %d files there with their bytes, %d inodes no name reaches%s"
              % (words, len(before), len(orphans), filled))


def main(argv):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    keep = patient = False
    kernel = KERNEL
    seed = 6315
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--list":
            print("\n".join(list(CASES) + list(IMAGES)))
            return 0
        if opt == "--keep":
            keep = True
        elif opt == "--patient":
            patient = True
        elif opt == "--kernel":
            kernel = os.path.abspath(args.pop(0))
        elif opt == "--seed":
            seed = int(args.pop(0))
        else:
            args = []
            break
    if not args or any(a not in CASES and a not in IMAGES for a in args):
        print("usage: check.py [--keep] [--patient] [--kernel FILE] [--seed S] CASE ...",
              file=sys.stderr)
        return 2
    for path in (kernel, ROOT):
        if not os.path.isfile(path):
            print("ext2cut: %s: fail: %s is not built" % (args[0], path))
            return 1
    scratch = os.environ.get("TMPDIR") or os.path.join(REPO, "build/tmp")
    os.makedirs(scratch, exist_ok=True)
    status = 0
    for name in args:
        work = tempfile.mkdtemp(prefix="rach2-ext2cut-%s." % name, dir=scratch)
        try:
            if name in IMAGES:
                run_image_case(name, work, kernel, patient)
            else:
                run_case(name, work, kernel, seed, patient)
        except (Failed, OSError, subprocess.CalledProcessError) as why:
            print("ext2cut: %s: kept %s" % (name, work))
            print("ext2cut: %s: fail: %s" % (name, why), flush=True)
            status = 1
            continue
        except BaseException:
            print("ext2cut: %s: kept %s" % (name, work), flush=True)
            raise
        if keep:
            print("ext2cut: %s: kept %s" % (name, work))
        else:
            shutil.rmtree(work)
        print("ext2cut: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
