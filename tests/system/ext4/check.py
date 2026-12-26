#!/usr/bin/env python3
"""check.py: run a case of the ext4 suite: power cuts under a writer of ext3
or ext4, each replayed three ways and judged, and volumes that Linux and Rach2
write and read in turn.

A case boots Linux, or Rach2 when its name begins with `rach2-`, with the
program of the ext2cut suite as process 1 and a fresh volume of 64 MiB behind
QEMU's blklogwrites driver, which logs each write and each flush. The program runs
one of its loads, names on the console what it has synced and what it is about
to change, unmounts the volume and powers off. e2fsck -fn must then find the
volume clean, and cuts.py cuts the log and judges each cut.

The volumes have the features that mke2fs gives ext3 and ext4 by default, with
blocks of 4 KiB, or of 1 or 2 KiB in a case whose name ends in -1k or -2k,
inodes of 256 bytes and a journal of 1024 blocks, the smallest, so that a load
of a few seconds fills it and goes round it. Those of the load `tight` alone are
larger, with journals of 7168 blocks.

Usage: python3 -I tests/system/ext4/check.py --list
       python3 -I tests/system/ext4/check.py [--keep] [--patient]
           [--kernel FILE] [--guest DIR] [--seed S] [--jobs N] [--cuts N]
           [--replay PROGRAM] [--fault FAULT] [--words WORDS] [--arch ARCH]
           [--only NAME,NAME] [--without FEATURE,FEATURE] CASE ...

A case is FS-LOAD, as ext4-runtime; or FS-faults, which shows that the judge
finds each of the faults that journal.py and cuts.py can build in: the log of
the load that forces a fault must pass without it and fail with it; or
rach2-FS-fails-KIND, in which the disk fails one request of that kind of
disk.py's under a writer, who must be told, must write nothing in place from
then on, but for `data`, which costs one file those bytes and nothing else, and
must keep each file it had synced, where Linux, which mounts what the failure
left, finds them too, and without its -KIND stands for them all; or
rach2-FS-mounts, in which it fails one request after the other of the mounts of
a volume that was cut, and of their ends; or FS-turns, FS being ext2 too, in
which Linux and Rach2 write one volume TURNS times each, one after the other:
each checks what is there before it changes it, and after each the host reads
every file and e2fsck -fn is clean; or FS-pulled, FS being ext3 or ext4, in
which they do so and each turn ends with a pulled plug, so that each replays the
journal of the other: what it then finds must be what e2fsprogs' replay of the
same cut leaves, and ext4-older-pulled does it on a volume with the features of
OLDER, in 16 groups; or FS-trees and rach2-FS-trees, in which Linux or Rach2 fills,
cuts and empties the volumes of trees.py, or those that --only names, and both
must see the same on them each time, FS-crowd, with a directory of 65,301
others, and FS-wide, on a volume of 20 TiB; or rach2-ext4-damage, in which Rach2
mounts, reads and writes the volumes of damage.py, each broken in one place, or
those that --only names; or ext4-behind, in which e2fsck checks the two volumes
of behind.py and no system runs. A name without its file system, as runtime or
rach2-runtime, is the case on ext3 and then on ext4. A case works in a directory
of the host's memory, /dev/shm, as ../ext2cut/check.py does; `room` says how
much it may take, and a case for which the memory has no room fails before it
starts. Each case prints `ext4: CASE: pass` or `ext4: CASE: fail: WHY`, and the
status is 0 when all passed. The directory of a failed case is moved to TMPDIR
and kept, with the log, the volumes, the notes and the console, from which
`cuts.py --seed S DIR` cuts again.

A run whose log does not show what its case forces is made again, TRIES in all.
A load is cut at up to 1000 points, `runtime` at 6000, one on small blocks at
SMALL_CUTS, or at --cuts of them.
--replay names the program that replays each cut beside e2fsprogs, in place of
Rach2's own, the host test of its replay; `model` is the model of journal.py,
in which the faults are built.

--without leaves features out of those that a case's volumes have.

--arch i686 boots Rach2 on i686, with that build's kernel and image. With the
lock checker's kernel, of `make rach2-lockdep`, a case fails for each report.

It needs `make ARCH=x86_64 build/x86_64/ext4/linux/initrd
build/x86_64/ext4/replay`, and Rach2's kernel, or that of --kernel, and the
image of the ext2cut suite.
"""

import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
sys.path.insert(1, os.path.join(os.path.dirname(HERE), "ext2cut"))
import behind  # noqa: E402  pylint: disable=wrong-import-position
import cuts  # noqa: E402  pylint: disable=wrong-import-position
import damage  # noqa: E402  pylint: disable=wrong-import-position
import disk as failing  # noqa: E402  pylint: disable=wrong-import-position
import journal  # noqa: E402  pylint: disable=wrong-import-position
import replay  # noqa: E402  pylint: disable=wrong-import-position
import trees  # noqa: E402  pylint: disable=wrong-import-position
import volume  # noqa: E402  pylint: disable=wrong-import-position


def _ext2cut():
    """The module of the ext2cut suite's check.py, whose name this one has."""
    import importlib.util  # pylint: disable=import-outside-toplevel
    spec = importlib.util.spec_from_file_location(
        "ext2cut_check", os.path.join(os.path.dirname(HERE), "ext2cut", "check.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ext2cut = _ext2cut()
Failed = ext2cut.Failed

VOLUME_MIB = 64
# The blocks of a journal, the fewest that mke2fs makes.
JOURNAL = 1024
UUID = "6988e2c0-7000-4000-8000-000000006988"
# The features mke2fs gives each type by default, named so that no mke2fs.conf
# of the host changes them.
FEATURES = {
    "ext2": "none,ext_attr,filetype,sparse_super,large_file",
    "ext3": "none,has_journal,ext_attr,resize_inode,dir_index,filetype,sparse_super,large_file",
    "ext4": ("none,has_journal,ext_attr,resize_inode,dir_index,orphan_file,filetype,extent,64bit,"
             "flex_bg,metadata_csum_seed,sparse_super,large_file,huge_file,dir_nlink,extra_isize,"
             "metadata_csum"),
}
# Those that mke2fs gave ext4 before e2fsprogs 1.43, with checksums in the
# groups' descriptors alone.
OLDER = ("none,has_journal,ext_attr,resize_inode,dir_index,filetype,extent,flex_bg,sparse_super,"
         "large_file,huge_file,uninit_bg,dir_nlink,extra_isize")
# The guest, its volume, the bytes of the volume's block and the most cuts, as a
# case changes them. A `strict` case asks that a file's data come before its
# size, synced or not, as Rach2's driver has it: Linux's ext4 then mounts with
# STRICT, since by default it chooses a file's blocks late and its commit does
# not wait for them. The free blocks of an `old` case's volume hold OLD, the
# bytes of files long gone, which no file may show; those of every volume that
# Rach2 writes do. With `inner` the volume has another of the same type and that
# many MiB in its file /inner.img, for a loop device of Rach2's. A `slow` case's
# disk writes that many KiB in a second, so that a load can do something while
# it writes. An `older` one's volume has the features of OLDER, and groups so
# small that mke2fs leaves most of them marked as never used.
SHAPE = {"memory": 256, "cpus": 2, "mib": VOLUME_MIB, "block": 4096, "git": 0, "strict": 0,
         "old": 0, "inner": 0, "slow": 0, "cuts": 1000, "journal": JOURNAL, "older": 0}
STRICT = "nodelalloc,dioread_lock"
OLD = (b"the bytes of a file that was removed long ago\n" * 90)[:4096]

OPS = "cut.load=ops cut.procs=4 cut.ops=300 cut.fill0=300 cut.fill1=600"

# Each load: the kernel's words for it and its shape where it differs from
# SHAPE. A case is one of them on ext3 or on ext4; those of OURS are Rach2's
# alone.
LOADS = {
    "tree": ("cut.n=1000 cut.rounds=2 cut.every=50", {}),
    "moves": ("cut.moves=180", {}),
    "places": ("cut.places=600", {}),
    "closed": ("cut.closed=192", {}),
    "runtime": ("cut.runtime=4", {"cuts": 6000}),
    "again": ("cut.again=40", {}),
    "saves": ("cut.saves=300", {"strict": 1}),
    "ops": (OPS, {}),
    "commits": ("cut.commits=12", {"git": 32, "strict": 1}),
    "packs": ("cut.commits=12 cut.packed", {"git": 32, "strict": 1}),
    # Those of forced.c.
    "revoke": ("cut.load=revoke", {}),
    "full": ("cut.load=full", {}),
    "largest": ("cut.load=largest", {}),
    "held": ("cut.load=held", {}),
    "half": ("cut.load=half", {}),
    "beside": ("cut.load=beside", {}),
    "tail": ("cut.load=tail", {"old": 1}),
    "rest": ("cut.load=rest", {"old": 1}),
    "marks": ("cut.load=marks", {}),
    "calls": ("cut.load=calls", {}),
    "locks": ("cut.load=locks", {}),
    # That of broken.c.
    "first": ("cut.load=first", {}),
    # Those of saves.c.
    "last": ("cut.load=last cut.rounds=5", {"strict": 1}),
    "upon": ("cut.load=upon cut.spare=1024 cut.taken=1000", {"inner": 20, "memory": 96, "cuts": 300}),
    # A quarter of its journals is more blocks than the cache has buffers.
    "tight": ("cut.load=tight cut.rounds=8 cut.spare=1024 cut.taken=1000",
              {"mib": 112, "inner": 60, "journal": 7168, "memory": 64, "cuts": 300}),
    # Those of fresh.c.
    "writing": ("cut.load=writing", {}),
    "growing": ("cut.load=growing", {}),
    "naming": ("cut.load=naming", {"cuts": 2000}),
    "runs": ("cut.load=runs", {"slow": 512}),
    "stranger": ("cut.load=stranger", {}),
    # Those of ops.c with memory short.
    "ops-pressure": (OPS + " cut.spare=1024 cut.taken=1000 cut.flusher", {"memory": 96}),
    # That of maps.c, stores through shared mappings, with memory short.
    "mapped": ("cut.load=mapped cut.rounds=4 cut.steps=20 cut.leave=512 cut.high=512 cut.taken=100",
               {"memory": 96, "cpus": 4}),
}
OURS = ("upon", "tight", "ops-pressure", "mapped", "writing", "growing", "naming", "runs",
        "stranger")
# Those of them that need a file with an extent tree.
TREES = ("writing", "growing", "naming", "runs")
# The bytes of a block that the end of a case's name asks for, where they are
# not 4096, and the loads that are cut so, up to SMALL_CUTS times each: those
# that change every kind of block and those that force what a journal does with
# one, and of Linux's the ones whose journal holds the most for Rach2's replay.
SMALL = {"-1k": 1024, "-2k": 2048}
SMALL_CUTS = 400
PARTS = {
    "linux": ("ops-1k", "revoke-1k", "full-1k"),
    "rach2": ("again-1k", "ops-1k", "revoke-1k", "full-1k", "half-1k", "tail-1k", "rest-1k",
              "writing-1k", "growing-1k", "naming-1k", "ops-2k", "revoke-2k", "full-2k"),
}
# The loads that force the faults of `faults`, each with those it forces.
FAULTY = {"revoke": ("revoke",), "full": ("commit", "flush1", "flush2")}
# The kinds of a request that FS-fails-KIND fails, each with the number of
# requests of its kind that pass before it; and the files that the cut volume
# of FS-mounts has.
FAILS = {"log": 7, "head": 0, "data": 9, "place": 3, "flush": 5, "gone": 40}
HAVE = 12
# How often each system writes in FS-turns, and the files a turn of forced.c
# makes.
TURNS, EACH = 5, 240
# What the cut of each two turns of FS-pulled, one of either system, leaves for
# the next one, by cases.py's names, with the load that it falls in; and the
# cuts of each turn that are judged and thrown away beside it.
PULLED = (("commit", "cut.load=rest"), ("orphan", OPS), ("half", "cut.load=half"),
          ("revoke", "cut.load=revoke"), ("place", OPS))
PULLED_CUTS = 60
# How often a case is run whose log does not show what it forces.
TRIES = 4
# The most cuts of a volume with a fault built in, which some dozen show.
FAULT_CUTS = 300
# The volumes a process of cuts.py has at once: the cut, its three replays and
# the end of one that is cut; and those that wait for Linux and for Rach2, its
# MOUNTS each.
VOLUMES, WAITING = 5, 16
LINUX = "build/x86_64/ext4/linux"
REPLAY = "build/x86_64/ext4/replay"
RACH2 = ("rach2/kernel", "images/ext2cut-test.krffs")


def make_volume(path, fs, shape):
    """Make at `path` the volume a case of `fs` and `shape` starts from."""
    block = shape["block"]
    argv = ["mke2fs", "-q", "-F", "-t", fs, "-b", str(block), "-I", "256", "-U", UUID,
            "-O", OLDER if shape["older"] else FEATURES[fs], "-m", "0", "-E",
            "hash_seed=%s,root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0" % UUID]
    if shape["older"]:
        argv += ["-g", "1024"]
    if fs != "ext2":
        argv += ["-J", "size=%d" % (shape["journal"] * block >> 20)]
    ext2cut.run(argv + [path, "%dM" % shape["mib"]])
    if shape["inner"]:
        make_volume(path + ".in", fs, dict(SHAPE, mib=shape["inner"], block=block, old=1,
                                           journal=shape["journal"]))
        ext2cut.run(["debugfs", "-w", "-R", "write %s.in inner.img" % path, path])
        os.unlink(path + ".in")
    if shape["old"]:
        free = re.findall(r"^  Free blocks: (.*)$", ext2cut.run(["dumpe2fs", path]), re.M)
        with open(path, "r+b") as f:
            for part in re.findall(r"\d+(?:-\d+)?", " ".join(free)):
                first, _, last = part.partition("-")
                f.seek(int(first) * block)
                f.write(OLD[:block] * (int(last or first) - int(first) + 1))


def locks_judged(said):
    """Print what the lock checker of a guest that has one counted, by the lines
    `said`, and raise Failed for a report."""
    for _, word, reports, state, handles in (line.split() for line in said
                                             if line.startswith("ext2cut: checker ")):
        print("  ext4: the lock %s: %s reports, %s, a journal's handle named %s times"
              % (word, reports, state, handles), flush=True)
        if reports != "0" or state != "on":
            raise Failed("the lock checker made %s reports and is %s" % (reports, state))


def boot_trees(work, how, system, words, disks):
    """Boot the load `trees` on `system` with the raw disks `disks`, whose
    writes nobody logs; return what it said."""
    open(os.path.join(work, "log"), "wb").close()
    argv = [how["qemu"] if system == "rach2" else "qemu-system-x86_64", "-accel", ext2cut.accel(),
            "-cpu", "max", "-m", "512", "-smp", "2", "-nodefaults", "-display", "none",
            "-no-reboot", "-serial", "stdio", "-monitor", "none", "-kernel", how[system][0],
            "-initrd", how[system][1], "-append", "console=ttyS0 panic=-1 " + words]
    for disk in disks:
        argv += ["-drive", "file=%s,format=raw,if=virtio,cache=unsafe" % disk]
    said = ext2cut.talk(work, argv, how["patient"])
    locks_judged(said)
    return said


def boot(work, how, writer, words, shape, disk=None):
    """Boot the load on the system `writer` with the volume of `work` behind
    its log, or on `disk`, one that fails, with no log; return what it
    said. QEMU joins no requests, since its log fails one that has as many
    pieces of memory as the host takes, to which it adds its own."""
    image, log = os.path.join(work, "disk.img"), os.path.join(work, "log")
    open(log, "wb").close()
    argv = [how["qemu"] if writer == "rach2" else "qemu-system-x86_64", "-accel", ext2cut.accel(),
            "-cpu", "max", "-m", str(shape["memory"]), "-smp", str(shape["cpus"]), "-nodefaults",
            "-display", "none",
            "-no-reboot", "-serial", "stdio", "-monitor", "none", "-kernel", how[writer][0],
            "-initrd", how[writer][1], "-append", "console=ttyS0 panic=-1 " + words]
    if disk:
        argv += ["-blockdev", "driver=nbd,server.type=unix,server.path=%s,node-name=cut"
                 % disk.socket]
    else:
        argv += ["-blockdev", "driver=file,filename=%s,node-name=disk" % image,
                 "-blockdev", "driver=file,filename=%s,node-name=log" % log, "-blockdev",
                 "driver=blklogwrites,file=disk,log=log,log-sector-size=512,node-name=%s"
                 % ("fast" if shape["slow"] else "cut")]
        if shape["slow"]:
            argv += ["-object", "throttle-group,id=slow,x-bps-write=%d" % (shape["slow"] << 10),
                     "-blockdev", "driver=throttle,throttle-group=slow,file=fast,node-name=cut"]
    argv += ["-device",
             "virtio-blk-pci,drive=cut,request-merging=off,werror=report,rerror=report"]
    if shape["git"]:
        argv += ["-drive", "file=%s,format=raw,if=none,id=git,readonly=on"
                 % os.path.join(work, "git.img"), "-device", "virtio-blk-pci,drive=git"]
    said = ext2cut.talk(work, argv, how["patient"],
                        disk and (lambda w: "y" if disk.arm(w[0], int(w[1])) else "n"))
    locks_judged(said)
    return said


def parts(name):
    """The system that writes in case `name`, its file system and its load,
    without what the name says of the blocks."""
    writer = "rach2" if name.startswith("rach2-") else "linux"
    fs, load = name[len("rach2-") if writer == "rach2" else 0:].split("-", 1)
    return writer, fs, load[:-3] if load[-3:] in SMALL else load


def shape_of(name):
    """The shape of case `name`: SHAPE, what its load changes of it, and the
    blocks that the end of its name asks for."""
    shape = dict(SHAPE, **LOADS.get(parts(name)[2], ("", {}))[1])
    if name[-3:] in SMALL:
        shape.update(block=SMALL[name[-3:]], cuts=min(shape["cuts"], SMALL_CUTS))
    return shape


def record(name, work, how):
    """Make the volume of case `name` in `work` and run its load on it."""
    writer, fs, load = parts(name)
    words, shape = LOADS[load][0], shape_of(name)
    if writer == "rach2":
        shape["old"] = 1
    words += " cut.fs=%s cut.seed=%d" % (fs, how["seed"])
    if writer == "linux":
        words += " quiet cut.linux"
        if shape["strict"] and fs == "ext4":
            words += " cut.opts=" + STRICT
    words += how["words"]
    with open(os.path.join(work, "case"), "w") as f:
        f.write("%s: %s; %s\n" % (name, words, ", ".join("%s=%s" % kv
                                                         for kv in sorted(shape.items()))))
    base = os.path.join(work, "base.img")
    make_volume(base, fs, shape)
    if shape["git"]:
        ext2cut.make_git(os.path.join(work, "git.img"), shape["git"])
    shutil.copyfile(base, os.path.join(work, "disk.img"))
    said = boot(work, how, writer, words, shape)
    ext2cut.require_loads(words, said)
    ext2cut.run([volume.E2FSCK, "-fn", os.path.join(work, "disk.img")])


def judge(work, how, cuts, fault=None):
    """Cut the log of `work` at up to `cuts` points and judge each; return
    cuts.py's status and its last line."""
    argv = [sys.executable, "-B", "-I", os.path.join(HERE, "cuts.py"), "--seed", str(how["seed"]),
            "--jobs", str(how["jobs"]), "--cuts", str(cuts)]
    if how["replay"] != "model" and not fault:
        argv += ["--replay", how["replay"]]
    if fault:
        argv += ["--fault", fault]
    else:
        argv += ["--linux"] + how["linux"] + ["--rach2", how["qemu"]] + how["rach2"]
    if how["patient"]:
        argv += ["--patient"]
    # Its own group, so that an end of this script ends its pool too.
    p = subprocess.Popen(argv + [work], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         start_new_session=True, preexec_fn=ext2cut.hold_judge)
    try:
        text = p.communicate()[0].decode("latin-1")
    finally:
        if p.poll() is None:
            os.killpg(p.pid, signal.SIGTERM)
            p.wait()
    sys.stdout.write("".join("  " + line + "\n" for line in text.splitlines()))
    return p.returncode, text.splitlines()[-1] if text else "cuts.py said nothing"


def attempt(name, work, how, cuts, fault=None):
    """Run case `name` in the directory `work` and judge it as `judge` does. A
    log that does not show what the case is there to force says nothing of the
    system, so such a run is made again, TRIES in all."""
    for left in reversed(range(TRIES)):
        record(name, work, how)
        status, last = judge(work, how, cuts, fault)
        if not left or not last.startswith("cuts: void: "):
            break
        print("  ext4: made again: %s" % last, flush=True)
        for entry in os.scandir(work):
            os.unlink(entry.path)
    return status, last


def run_faults(name, work, how):
    """Run the case `name` of the built-in faults in the directory `work`;
    raise Failed when one is not found."""
    for load, faults in FAULTY.items():
        part = os.path.join(work, load)
        os.mkdir(part)
        cuts = how["cuts"] or SHAPE["cuts"]
        status, last = attempt(name[:-len("faults")] + load, part, how, cuts)
        if status != 0:
            raise Failed("%s, with no fault: %s" % (load, last))
        for fault in faults:
            status, last = judge(part, how, min(cuts, FAULT_CUTS), fault)
            if status != 1:
                raise Failed("the fault %s was not found: %s" % (fault, last))
            print("  ext4: found: %s, by the load %s" % (fault, load), flush=True)
        shutil.rmtree(part)


def told(said):
    """The files that the lines `said` name as synced, by path, each (size,
    digest)."""
    return {ext2cut.inside(w[3]): (int(w[4]), int(w[5], 16))
            for w in (line.split() for line in said) if w[1] == "synced"}


def lost(path, files):
    """What is wrong with the volume at `path`, which e2fsck must find clean
    and which must have `files`, or None."""
    ext2cut.run([volume.E2FSCK, "-fn", path])
    with open(path, "rb") as f:
        img = f.read()
    reader = volume.Reader(img, volume.Volume(img), zeroed=True)
    found = reader.walk()
    faults = ["%s is %s and not %s" % (p, found.get(p), want) for p, want in sorted(files.items())
              if p not in found or found[p][1:3] != want]
    return "%d faults, the first: %s" % (len(faults), faults[0]) if faults else None


def found_by_linux(work, how, fs, path, files):
    """Have Linux mount the volume at `path`, which a journal left that was
    aborted, and unmount it; raise Failed unless it has `files` then."""
    said = boot_trees(work, how, "linux", "quiet cut.linux cut.check cut.disks=1 cut.fs=" + fs,
                      [path])
    if not any(line.endswith(": mounted writable") for line in said):
        raise Failed("Linux does not mount what the failure left: %s" % said)
    why = lost(path, files)
    if why:
        raise Failed("after Linux's mount of what the failure left: " + why)
    print("  ext4: Linux finds the %d files synced before the failure" % len(files), flush=True)


def run_fails(name, work, how):
    """Run the case `name`, whose disk fails one request, in the directory
    `work`; raise Failed on a fault."""
    writer, fs, load = parts(name)
    kind = load[len("fails-"):]
    path, after = os.path.join(work, "disk.img"), os.path.join(work, "after.img")
    make_volume(path, fs, dict(SHAPE, old=1))
    with open(path, "rb") as f:
        disk = failing.Disk(path, volume.Volume(f.read()), after)
    words = "cut.load=broken cut.fail=%s cut.after=%d cut.fs=%s cut.seed=%d%s%s" \
        % (kind, FAILS[kind], fs, how["seed"], " quiet cut.linux" if writer == "linux" else "",
           how["words"])
    try:
        files = told(boot(work, how, writer, words, SHAPE, disk))
    finally:
        disk.close()
    fell = [w for w in disk.writes if w[3]]
    if not fell or len(disk.arms) < 3:
        raise Failed("void: the disk failed %d requests" % len(fell))
    print("  ext4: %d requests, %d failed, the first %s; %d files synced"
          % (len(disk.writes), len(fell), fell[0][:3] if fell else None, len(files)), flush=True)
    # Between the call that told and the end of the mount.
    late = [w for w in disk.between(1, 2) if w[0] in ("log", "data", "place")]
    if kind == "data":
        if not any(w[0] == "log" for w in late):
            raise Failed("nothing was committed after a file had lost data")
        ext2cut.run([volume.E2FSCK, "-fn", after])
    elif late:
        raise Failed("%d writes after the failure was told, the first %s" % (len(late), late[0]))
    # A disk that works again gets the journal's note of the error, flushed.
    behind = [w[0] for w in disk.writes[disk.writes.index(fell[0]) + 1:disk.arms[2]]]
    if kind not in ("head", "gone", "data") and \
            "flush" not in behind[behind.index("head") if "head" in behind else len(behind):]:
        raise Failed("the error was not noted in the journal and flushed")
    # The last file is one made after the failure, when the disk works again.
    # The one before it had lost data, which was written once more.
    before = list(files.items())[:{"gone": None, "data": -2}.get(kind, -1)]
    found_by_linux(work, how, fs, after, dict(before))
    if kind == "gone":
        ext2cut.run([volume.E2FSCK, "-y", "-E", "journal_only", path])
    why = lost(path, files)
    if why:
        raise Failed(why)


def run_mounts(name, work, how):
    """Run the case `name` of the mounts of a cut volume in the directory
    `work`; raise Failed on a fault."""
    writer, fs, _ = parts(name)
    first = os.path.join(work, "first")
    os.mkdir(first)
    record(name[:-len("mounts")] + "first", first, dict(how, words=" cut.first=%d" % HAVE))
    run = cuts.Run(first, how["seed"])
    image = replay.Image(run, os.path.join(work, "cut.img"))
    image.advance(max(run.entry_at(note) for note in run.notes))
    path = os.path.join(work, "disk.img")
    shutil.copyfile(image.path, path)
    vol = volume.Volume(image.map)
    image.close()
    if not vol.recover:
        raise Failed("void: the cut volume has no journal to replay")
    disk = failing.Disk(path, vol)
    with open(os.path.join(first, "notes")) as f:
        files = {w[2]: (int(w[3]), int(w[4], 16)) for w in map(str.split, f) if w[0] == "synced"}
    words = "cut.load=mounts cut.have=%d cut.fs=%s cut.seed=%d%s%s" \
        % (HAVE, fs, how["seed"], " quiet cut.linux" if writer == "linux" else "", how["words"])
    try:
        said = boot(work, how, writer, words, SHAPE, disk)
    finally:
        disk.close()
    files.update(told(said))
    print("  ext4: %d requests, %d failed; %d files; %s"
          % (len(disk.writes), sum(1 for w in disk.writes if w[3]), len(files),
             ", ".join(line[len("ext2cut: did "):] for line in said if " did " in line)),
          flush=True)
    why = lost(path, files)
    if why:
        raise Failed(why)


def run_turns(name, work, how):
    """Run the case `name` of the turns in the directory `work`; raise Failed
    on a fault."""
    fs = parts(name)[1]
    disk = os.path.join(work, "disk.img")
    make_volume(disk, fs, SHAPE)
    files = {}
    for turn in range(1, 2 * TURNS + 1):
        writer = "linux" if turn % 2 else "rach2"
        words = "cut.load=turn cut.turn=%d cut.fs=%s%s%s" \
            % (turn, fs, " quiet cut.linux" if writer == "linux" else "", how["words"])
        try:
            said = boot(work, how, writer, words, SHAPE)
        except Failed as why:
            raise Failed("turn %d, %s: %s" % (turn, writer, why)) from why
        for word in (line.split() for line in said):
            if word[1] == "synced":
                files[ext2cut.inside(word[3])] = (int(word[4]), int(word[5], 16), True)
            elif word[1] == "change":
                del files[ext2cut.inside(word[2])]
            elif word[1] == "move":
                files[ext2cut.inside(word[3])] = files.pop(ext2cut.inside(word[2]))
        if len(files) < EACH:
            raise Failed("turn %d, %s, told of %d files" % (turn, writer, len(files)))
        ext2cut.run([volume.E2FSCK, "-fn", disk])
        with open(disk, "rb") as f:
            img = f.read()
        reader = volume.Reader(img, volume.Volume(img))
        found = reader.walk()
        faults = reader.faults + ["%s is %s and not %s" % (p, found.get(p), want)
                                  for p, want in sorted(files.items())
                                  if p not in found or found[p][1:] != want]
        if faults:
            raise Failed("after turn %d, %s: %d faults, the first: %s"
                         % (turn, writer, len(faults), faults[0]))
        print("  ext4: turn %d, %s: %d files whole" % (turn, writer, len(files)), flush=True)


def pulled_words(fs, turn, writer, how):
    """The kernel's words for turn `turn` of FS-pulled."""
    return "cut.load=pulled cut.turn=%d cut.fs=%s cut.seed=%d%s%s" \
        % (turn, fs, how["seed"] + turn, " quiet cut.linux" if writer == "linux" else "",
           how["words"])


def same_seen(said, want):
    """Raise Failed unless the files and links of which the guest's lines
    `said` tell before it changed anything are `want`, each (size, digest) by
    its path."""
    seen = told(said[:said.index("ext2cut: did pulled seen")])
    faults = ["%s is %s, and %s after e2fsprogs' replay" % (p, seen.get(p), want.get(p))
              for p in sorted(set(seen) | set(want)) if seen.get(p) != want.get(p)]
    if faults:
        raise Failed("it sees another volume than the cut left, %d faults, the first: %s"
                     % (len(faults), faults[0]))


def written(img, history, fault=None):
    """The blocks, each with its bytes, that the model's replay of the volume
    `img`, with `fault` built in, writes from the journal and that the volume
    does not have so."""
    vol = volume.Volume(img)
    writes = journal.Replay(img, vol, history.map, fault).writes
    return {b: data for b, data in writes[:writes.index(None) if writes else 0]
            if img[b * vol.bsize:(b + 1) * vol.bsize] != data}


def unwritten(img, reader, inodes, owed):
    """The blocks that files of `inodes` were given and that nothing wrote, by
    maps which the replay, whose volume `reader` reads and which writes the
    blocks `owed`, brings to the volume `img`. They hold a removed file's bytes
    on the disk, and must read as zeros."""
    out = set()
    for ino in inodes:
        _, size, _, ptrs, _, _ = reader.inode(ino)
        if not isinstance(ptrs, volume.Extents):
            continue
        own, at = [], reader.place(ino) + 40
        runs = reader.runs(ptrs, own)
        if img[at:at + 60] == reader.img[at:at + 60] and not set(own) & set(owed):
            continue
        for first, start, length, fresh in runs:
            for n in range(first, first + length if fresh else first):
                if n * reader.vol.bsize < size and any(reader.block(start + n - first)):
                    out.add(start + n - first)
    return out


def pull(work, how, state, seed, target):
    """Choose a cut of the run in `work` that leaves `state`, judge it, and
    make the volume it leaves at `target`. In the state commit the journal of a
    volume with extents also has a file with blocks that nothing wrote. Return
    the volume's files and links, each (size, digest) by its path, and what the
    cut is in words; or None where the log has no such cut."""
    run = cuts.Run(work, seed)
    given = state == "commit" and run.vol.incompat & volume.EXTENTS
    for c, f, kept in run.check.left(state, random.Random(seed)):
        judge_ = cuts.Judge(run, os.path.join(work, "part.0"),
                            cuts.How(None if how["replay"] == "model" else how["replay"],
                                     None, {}))
        try:
            judge_.advance(f)
            faults = judge_.judge(kept, c, deep=True)
            if faults:
                raise Failed("the cut at entry %d, flush at %d, kept %s: %s"
                             % (c, f, kept, faults[0]))
            reader = volume.Reader(judge_.files[0].map, volume.Volume(judge_.files[0].map),
                                   zeroed=True)
            found = reader.walk()
            nodes = [reader.inode(ino) for ino in {file[0] for file in found.values()}]
            held = {b for node in nodes if node[0] & 0xF000 == 0x8000
                    for b in reader.mapped(node[3], node[1]).values()}
            for k in kept:
                judge_.image.write(k)
            owed = written(judge_.image.map, run.history)
            saved = held & (set(written(judge_.image.map, run.history, "revoke")) - set(owed))
            fresh = unwritten(judge_.image.map, reader,
                              {file[0] for file in found.values()}, owed)
            if saved if state == "revoke" else fresh if given else owed:
                shutil.copyfile(judge_.image.path, target)
                last = run.history.txs[run.history.last(f, kept)].seq
                return {p: file[1:3] for p, file in found.items()}, \
                    "%s: transactions %d to %d to replay, %d blocks not in their places, %d of " \
                    "files that a revoke keeps, %d given to files and not written, %d of %d " \
                    "writes since the flush kept" \
                    % (state, run.check.tail(c), last, len(owed), len(saved), len(fresh),
                       len(kept), c - f - 1)
        finally:
            judge_.close()
    return None


def run_pulled(name, work, how):
    """Run the case `name` of the turns that each end with a pulled plug in the
    directory `work`; raise Failed on a fault. A turn whose log has no cut
    that leaves what it must is taken again from the same volume."""
    fs = parts(name)[1]
    left = os.path.join(work, "left.img")
    make_volume(left, fs, dict(SHAPE, old=1, older=int("-older-" in name)))
    files = {}
    for turn in range(1, 2 * TURNS + 1):
        writer, (state, then) = "linux" if turn % 2 else "rach2", PULLED[(turn - 1) // 2]
        seed = how["seed"] + turn
        words = "%s %s" % (then.replace("cut.load=", "cut.then="),
                           pulled_words(fs, turn, writer, how))
        part, after = os.path.join(work, "turn"), os.path.join(work, "after.img")
        for _ in range(TRIES):
            shutil.rmtree(part, ignore_errors=True)
            os.mkdir(part)
            with open(os.path.join(part, "case"), "w") as f:
                f.write("%s: %s; old=1\n" % (name, words))
            for image in ("base.img", "disk.img"):
                shutil.copyfile(left, os.path.join(part, image))
            try:
                same_seen(boot(part, how, writer, words, SHAPE), files)
                ext2cut.run([volume.E2FSCK, "-fn", os.path.join(part, "disk.img")])
                status, last = judge(part, dict(how, seed=seed), how["cuts"] or PULLED_CUTS)
                if status != 0:
                    raise Failed(last)
                cut = pull(part, how, state, seed, after)
            except Failed as why:
                raise Failed("turn %d, %s: %s" % (turn, writer, why)) from why
            if cut:
                break
            print("  ext4: turn %d, %s, taken again: no cut leaves the state %s"
                  % (turn, writer, state), flush=True)
        else:
            raise Failed("void: turn %d, %s: no cut leaves the state %s" % (turn, writer, state))
        files = cut[0]
        os.rename(after, left)
        print("  ext4: turn %d, %s: %d files and links; the plug pulled in the state %s"
              % (turn, writer, len(files), cut[1]), flush=True)
    # Both find the volume that the last turn left as it is.
    for writer in ("linux", "rach2"):
        shutil.rmtree(part)
        os.mkdir(part)
        shutil.copyfile(left, os.path.join(part, "disk.img"))
        try:
            same_seen(boot(part, how, writer, pulled_words(fs, 2 * TURNS + 1, writer, how) +
                           " cut.look", SHAPE), files)
            ext2cut.run([volume.E2FSCK, "-fn", os.path.join(part, "disk.img")])
        except Failed as why:
            raise Failed("the last look, %s: %s" % (writer, why)) from why


def run_case(name, work, how):
    """Run case `name` in the directory `work`; raise Failed on a fault."""
    if name.endswith("-faults"):
        run_faults(name, work, how)
        return
    if name.endswith("-turns"):
        run_turns(name, work, how)
        return
    if name.endswith("-pulled"):
        run_pulled(name, work, how)
        return
    if name.endswith(trees.CASES):
        trees.run_trees(name, work, how, boot_trees, ext2cut.run, Failed, UUID)
        return
    if name.endswith("-damage"):
        damage.run_damage(work, how, boot_trees, ext2cut.run, Failed, UUID)
        return
    if name.endswith("-behind"):
        behind.run_behind(work, FEATURES["ext4"], ext2cut.run, Failed)
        return
    if "-fails-" in name:
        run_fails(name, work, how)
        return
    if name.endswith("-mounts"):
        run_mounts(name, work, how)
        return
    status, last = attempt(name, work, how, how["cuts"] or shape_of(name)["cuts"], how["fault"])
    if status != 0:
        raise Failed(re.sub(r"^cuts: (fail: )?", "", last))


def room(name, jobs):
    """The most MiB the directory of case `name` takes: the volume before the
    load and after it and one for what a failure keeps, the log, and for each
    of the `jobs` processes the VOLUMES it works on and those that wait for
    Linux. The case of a tree has its volumes alone."""
    if name.endswith(trees.CASES):
        return trees.room(name)
    if name.endswith("-damage"):
        return damage.room()
    if name.endswith("-behind"):
        return VOLUME_MIB
    mib = shape_of(name)["mib"]
    return mib * 3 + ext2cut.LOG_MIB + jobs * mib * (VOLUMES + WAITING)


def names():
    """Every case, in order. The built-in faults try the judge on Linux's logs
    alone: Rach2 moves its journal's tail long before it needs the room, so that
    in a log of its own the loss of the flush behind that write shows nowhere.
    The load `first` is no case: it makes the volume of the case `mounts`."""
    both = [load for load in LOADS if load not in OURS and load != "first"]
    own = ["%s-%s" % (fs, load) for load in both for fs in ("ext3", "ext4")]
    faults = ["%s-faults" % fs for fs in ("ext3", "ext4")]
    broken = list(OURS) + ["mounts"] + ["fails-" + kind for kind in FAILS]
    ours = ["rach2-%s-%s" % (fs, load) for load in broken for fs in ("ext3", "ext4")
            if fs == "ext4" or load not in TREES]
    turns = ["%s-turns" % fs for fs in FEATURES] + ["ext3-pulled", "ext4-pulled",
                                                     "ext4-older-pulled"]
    grown = [who + "%s-trees" % fs for fs in trees.SHAPES for who in ("", "rach2-")]
    grown += ["ext4-crowd", "rach2-ext4-crowd", "ext4-wide", "rach2-ext4-wide",
              "rach2-ext4-damage", "ext4-behind"]
    small = ["%s%s-%s" % (who, fs, load) for who, system in (("", "linux"), ("rach2-", "rach2"))
             for load in PARTS[system] for fs in ("ext3", "ext4")
             if fs == "ext4" or load[:-3] not in TREES]
    return own + faults + turns + grown + ["rach2-" + name for name in own] + ours + small


def members(name):
    """The cases that `name` stands for: itself, itself on ext3 and on ext4, or
    for rach2-FS-fails that case of each kind; none for a name that is no
    case's."""
    if name.endswith("-fails"):
        return [n for n in names() if n.startswith(name + "-")]
    ours = "rach2-" if name.startswith("rach2-") else ""
    both = ["%s%s-%s" % (ours, fs, name[len(ours):]) for fs in ("ext3", "ext4")]
    return [n for n in ([name] if name in names() else both) if n in names()]


def main(argv):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    how = {"kernel": None, "guest": os.path.join(REPO, LINUX), "seed": 6988,
           "jobs": 4, "cuts": None, "replay": os.path.join(REPO, REPLAY),
           "fault": None, "words": "", "patient": False, "arch": "x86_64", "only": ""}
    keep = False
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)[2:]
        if opt == "list":
            print("\n".join(names()))
            return 0
        if opt == "keep":
            keep = True
        elif opt == "patient":
            how["patient"] = True
        elif opt in ("seed", "jobs", "cuts") and args:
            how[opt] = int(args.pop(0))
        elif opt == "words" and args:
            how["words"] += " " + args.pop(0)
        elif opt == "arch" and args and args[0] in ext2cut.ARCHES:
            how[opt] = args.pop(0)
        elif opt == "without" and args:
            out = args.pop(0).split(",")
            FEATURES.update((fs, ",".join(f for f in had.split(",") if f not in out))
                            for fs, had in FEATURES.items())
        elif opt in ("kernel", "guest", "replay", "fault", "only") and args:
            how[opt] = args.pop(0)
        else:
            args = []
    if not args or not all(members(a) for a in args):
        print("usage: check.py [--keep] [--patient] [--kernel FILE] [--guest DIR] [--seed S]\n"
              "                [--jobs N] [--cuts N] [--replay PROGRAM] [--fault FAULT]\n"
              "                [--words WORDS] [--arch ARCH] [--only NAME,NAME]\n"
              "                [--without FEATURE,FEATURE] CASE ...",
              file=sys.stderr)
        return 2
    how["linux"] = [os.path.join(how["guest"], n) for n in ("vmlinuz", "initrd")]
    build, how["qemu"] = ext2cut.ARCHES[how["arch"]]
    how["rach2"] = [os.path.join(REPO, build, part) for part in RACH2]
    how["rach2"][0] = how["kernel"] or how["rach2"][0]
    parts = how["linux"] + how["rach2"] + [volume.E2FSCK]
    for path in parts + ([how["replay"]] if how["replay"] != "model" else []):
        if not os.path.isfile(path):
            print("ext4: fail: %s is not built" % path)
            return 1
    scratch = os.environ.get("TMPDIR") or os.path.join(REPO, "build/tmp")
    os.makedirs(scratch, exist_ok=True)
    status = 0
    for arg in args:
        failed = [name for name in members(arg) if not whole_case(name, how, keep, scratch)]
        if failed:
            status = 1
        if members(arg) != [arg]:
            print("ext4: %s: %s" % (arg, "fail: " + ", ".join(failed) if failed else "pass"),
                  flush=True)
    return status


def whole_case(name, how, keep, scratch):
    """Run case `name` in a directory of its own, print its outcome and return
    whether it passed. A failed case's directory goes to one of `scratch`, and
    with `keep` a passed one's too."""
    memory = os.path.isdir(replay.MEMORY)
    if memory and ext2cut.free() < room(name, how["jobs"]):
        print("ext4: %s: fail: %s has room for %d MiB and the case may take %d"
              % (name, replay.MEMORY, ext2cut.free(), room(name, how["jobs"])), flush=True)
        return False
    work = tempfile.mkdtemp(prefix="rach2-ext4cut.", dir=replay.MEMORY if memory else scratch)
    try:
        run_case(name, work, how)
    except (Failed, OSError, subprocess.CalledProcessError) as why:
        keep_work(name, work, scratch)
        print("ext4: %s: fail: %s" % (name, why), flush=True)
        return False
    except BaseException:
        keep_work(name, work, scratch)
        raise
    if keep:
        keep_work(name, work, scratch)
    else:
        shutil.rmtree(work)
    print("ext4: %s: pass" % name, flush=True)
    return True


def keep_work(name, work, scratch):
    """Move `work`, the directory of case `name`, to one of `scratch`, without
    the volumes its processes worked on."""
    for part in os.listdir(work):
        if part.startswith(("part.", "narrow.", "whole.")):
            os.unlink(os.path.join(work, part))
    ext2cut.keep_work(name, work, scratch)


if __name__ == "__main__":
    replay.refuse_uring()
    sys.exit(main(sys.argv[1:]))
