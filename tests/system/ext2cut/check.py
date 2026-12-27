#!/usr/bin/env python3
"""check.py: run a case of the ext2cut suite, ext2's order of writes through
power cuts that lose what the disk had not flushed.

A case boots Rach2 with a RAM root whose process 1 is load.c and a fresh ext2
volume as its disk, behind QEMU's blklogwrites driver, which logs each
write and each flush the guest sends the disk. The cases `tree` and `mix`
make and remove many directories with a small file each on a volume of the
installed root's features, the second with a loop of temporary files beside
them. The case `locks` writes many files each behind a lock file, made before
the file and removed after it, then given a byte that tells a waiter it is
stale, as Nix writes its store, so that each removal has newer names behind
it in its block and frees an inode the next file takes, and a block whose
free the mount keeps. In the cases `names` and `names-mix` hundreds of new
names still wait in the cache when the removals begin, from the last name
back, and a short queue keeps the disk's requests small, so that a removal's
write has a long way of blocks before it. The case `moves` moves synced files
and directories into directories made a moment before, by rename and by link,
with no sync between. The case `places` puts 600 synced files in their places
as Steam puts an update's, each renamed from one directory into one of 40
made and synced before, with no sync between, and is cut after each write
too; every case prints the flushes of the disk its moves took.
`places-flusher` does the same with the flusher waking every 50 ms, so that
the moves' old names are written and their files let go while the moves go
on. The case `closed` writes and closes files with no sync, twelve at a time,
in a directory the disk has or in three nested new ones, renames some, or links
them under a second name with the first removed or kept, or renames the new
directory they are in, and then opens each again and syncs it alone, or moves
synced files into new directories and syncs each directory alone, in every
other twelve after 70,000 other lookups have pushed the files' nodes out of
memory: from its sync on a file must be there with its bytes, at a cut after
each write too. Four synced logs beside each twelve grow in the block they have
and are closed before those syncs: they may end where they did or hold the new
bytes, but no zeros in their place. The case `commits` makes twelve commits
with the host's git, which the guest runs from a second disk, each of four
files changed and one in a new directory, with nothing behind a commit, another
program's fdatasync of a file as old as the volume, a sync, or the write-back:
git syncs nothing by itself, so a cut may lose the last commits, but at every
cut `git fsck` must find each object the branch reaches and `git log` the
commits from the first to the branch's, at a cut after each write too. The case
`tags` has git pack the branch before each commit and tag the commit, so that
the names of both are new and nothing on the disk orders them behind their
objects: there git has `core.fsync=committed`, which syncs both, the setting
that the GNU root's Readme gives for a volume without a journal. The case
`runtime` sets up a runtime four times as Steam's container does at each start:
it removes the last copy, links 120 synced files into a new one, makes files
and a directory there and removes them, and then removes names of the copy,
renames them out of it, or removes the file's older name first, while another
process syncs the volume in three of the four rounds, so that the disk has
none, some or all of the copy's names when they go; it is cut after each write
too. The case `again` gives names a second time: it removes the names of synced
files that keep another, one block of the directory after another, lets a link
take each one's room, and gives the name again in another block, to a new file
or by the rename of a synced one, and takes the last name of every fourth file,
whose inode a new file takes; then it does so with directories, each with a
synced file that goes first; no name may stand twice in its directory.
The case `sizes` cuts synced files inside their block and makes them
longer again, then syncs the file beside each, and takes two files past 2 GiB
in two processes, on a volume without `large_file`. The case `saves` syncs 300
files and saves each three times as an editor does, written to a second name
and renamed over the first, with an fsync before the rename in every other save
and a directory's fsync now and then; each file must be there at every cut from
its first sync on, with one of its generations whole.
The case `saves-copy` grows a copy by 1 MiB, unsynced, before each of eight
saves of four such files whose inodes share its inode table block, each
synced before its rename, with the flusher's periodic write-back stopped and
the dirty thresholds raised, as an editor saves beside a `cp` of a large
file; then it saves once while the directory block that takes the save's
name holds the name of a second copy not yet on the disk, and once just
after two mkdirs in the copy's table block. None of the eight may write a
block of the copies between the marks the guest gives at the save's start
and end, which this script counts (`judge_copies`), and each copy must hold
its own bytes below its size at every cut.
The case `mapped` runs the load of maps.c: eight processes store through
shared mappings of one file, each into a sector of its own in every page, with
a number that only rises and a check in every word, beside msync of a range,
fsync, fdatasync, an munmap and a new mmap, and four times an end of the file's
last mapping, while a ninth cuts the file's end and makes it longer, past
those pages. A group's memory.high and a process that holds the machine's
memory short have reclaim take the file's pages under those stores, 100 of
them at least, or the case fails. At each cut every sector must be whole and
hold no number below the last that a returned sync covered, and the file must
end where the ninth process put its end since the last fsync that kept it; it
is cut after each write too.
The cases of ops.c run four processes, each drawing operations from the seed:
files written, grown, overwritten in place, truncated and replaced, with a
block behind each level of pointer blocks; renames in a directory and between
two, over a file and over an empty directory; hard links; short and long
symbolic links; extended attributes, among them a block that files of the
volume share, some of which go; O_TMPFILE files named or not; files removed
while open; directories up to three deep, new ones among them into which
synced files and directories move by rename and by link; with fsync,
fdatasync, a directory's fsync and sync between; and at their end one process
adds files as Nix adds store paths through a remount read-only and back, a
fill to ENOSPC and, in `ops-root`, a mount stopped by a failed read of the
inode table block of /trap, so that ext2 keeps frees through each (`coda` of
ops.c). `ops` runs them on a volume of the data partition's features,
`ops-root` on one of the root's behind a queue of 4, `ops-pressure` on an
AHCI disk with 96 MiB of memory and a hog that leaves 1 MiB of it, the
flusher waking every 50 ms, and `ops-moves` runs the moves alone. The case
`truncs` has two processes of ops.c make files of 1 to 64 blocks, sync them,
and cut each to nothing or remove it, while two more make directories with a
file in each,
on a volume of one group filled to 400 blocks above the 256 below which ext2
keeps no free, so that the frees it keeps meet new owners: in a phase for
each way the kept frees are made, a sync, an fsync of the cut files alone or
of the new ones alone, the writeback, a list past its room and ENOSPC. The
case `renames` has one process rename files in one block of a directory, to
a free name, over another file, there and back, and by an editor's save, each
for an old name the device has and for one it never had, with and without an
fsync of the file and of the directory after; the case `renames-beside` does
the same beside two processes that make and remove files in that block. Those
three, `again` and `saves-copy` are cut at every write, with each write since
the last flush lost in turn, and each volume a cut leaves that e2fsck -fn
passes is then mounted, as the installed system mounts it, so that the kernel's
check repairs it, and judged again. The cases whose names end in -1k or -2k
run shorter loads of the same kinds on a volume with blocks of 1 or 2 KiB,
which the cache keeps in buffers of that size, so that ext2 orders their writes
as it does those of 4 KiB. Each case has a shape of the machine and the volume
(SHAPE): the guest's memory and processors, the disk's bus and queue, and the
volume's features, size, blocks, groups and inodes.

Each time the guest names a synced file, with its size and the digest of its
bytes, and before it changes one or moves it to another name, which waits for
the host's answer, this script notes how far the log had come, so that
replay.py knows when each file must be on the disk as it was synced, and
under which names; before it renames a directory, so that the directory may
have both names from then on; and before it removes one, by an rmdir or a
rename over it, with its inode and generation, so that the directory may
have no name from then on and must have one before. The guest unmounts the
volume and powers off; e2fsck -fn must then find the volume clean, and
replay.py judges the cuts, for the cases of ops.c a cut after each write
among them. Every run of e2fsck -fn must end with 0, or 4 for the faults it
left, once its pass 5 has begun.

The case `mount` boots instead a volume one such cut left, kept beside this
script, and mounts it writable, as the installed system mounts its volumes at
boot, so that the kernel's check runs first. The cut is one of a kernel that
wrote inode tables before the bitmaps that mark their inodes and blocks
(28bb37f6e, the load of `cut.n=1000 cut.rounds=2 cut.every=1002`, 500
directories to a directory, removed from the last back, on a queue of 4,
seed 6315, the cut at entry 2255): five files of 2500 bytes that no name
reaches have their inodes and blocks in use with their bits clear. The check
must mount the volume writable with every file there with its bytes and leave
only what a stop may leave, those five kept with their bytes and with their
bits and those of their blocks set; then the guest fills the volume's inodes
and blocks until statfs counts none free, which would give out again any the
check left clear, and the volume is judged again, with the same inodes that
no name reaches and those five kept as before.

The cases `rename_i686` and `rename_x86_64` boot, on each architecture,
volumes that a stop in the rename of a directory left with both its names,
kept beside this script: cuts of #6319's load of many operations on the
released kernel (090bd7d9e, the data partition's features, seeds 1 and 4),
`rename-SEED-ENTRY.img.xz`, one renamed in its directory, one between two
whose `..` names the new, one between two whose `..` names the old. Beside
them are two volumes with the new name alone and the `..` of the old
directory, which never named it, since the old name had not reached the disk:
kills of that load's renames of directories on a kernel of #6317 (ded8e7ec0,
seeds 1 and 3), `oldparent-SEED-ENTRY.img.xz`, the second with an old
directory that no name reaches either; a volume with the new name alone in a
new directory whose own name, and its parent's, had not reached the disk, a
cut of #6319's load of directory moves on e3b3f5b8d (seed 1),
`movein-SEED.img.xz`; a volume of nested mkdirs whose first directory holds
the second while its own name had not reached the disk, a kill of the load of
many operations narrowed to mkdir, create, movenew, fsync and sync on a kernel
of #6317 (da86039c5, seed 1), `nested-SEED-ENTRY.img.xz`; and one volume of
damage that no stop leaves but that the check settles too,
`damage-below.img.xz`, a directory named again below itself. Each must mount
writable with every directory the root reaches named once, its `..` naming
that directory's parent and the root's the root, every count matching its
names, the root's among them, every inode that a name reached before still
reached with the same bytes, and nothing for e2fsck -fn but what a stop may
leave; and so must the volume of a kill before each write of that mount,
which cuts its repair short. Two volumes of damage that the check does not
settle must still mount read-only: `damage-loop.img.xz`, two directories
naming each other with no path from the root, and `damage-dotdot.img.xz`, a
directory named in two whose `..` names a third.

Usage: python3 -I tests/system/ext2cut/check.py --list
       python3 -I tests/system/ext2cut/check.py [--keep] [--patient]
           [--kernel FILE] [--seed S] [--jobs N] [--kills] [--words WORDS]
           [--shape KEY=VALUE] CASE ...

A case works in a directory of replay.py's MEMORY, a file system in the
host's memory, and not in TMPDIR: the replay copies the whole volume over one
file for each cut that is mounted, and ext4 sends a file that was emptied,
written again and closed to the disk at once, so that on a disk a case would
write its volume once for each such cut. A case for whose directory the memory
has no room (`room`) fails before it starts. A host without MEMORY, as macOS,
works in TMPDIR.

The cases run in order; `--list` names them. Each prints `ext2cut: CASE:
pass` or `ext2cut: CASE: fail: WHY`, and the status is 0 when all passed. A
failed case's directory is moved to TMPDIR, or to build/tmp when that is not
set, and kept, with the console, the log, the volume before and after, the
notes and the case's words and shape, from which `replay.py --seed S DIR` cuts
again, or for `mount` the console and the volume as the cut left it and as it
is now, and for a `rename` case those of each volume;
`--keep` keeps the others too. `--kernel` boots another kernel than the
build's. `--seed` draws the load's operations and the cuts, 6315 unless
given; `--jobs` is the replay's processes, 4 unless given; `--kills` adds a
cut after each write that keeps every write before it. `--words` adds the
kernel's arguments of the load, which take the place of the case's own, and
`--shape` changes one key of the shape, as `--shape queue=4` or `--shape
bus=ahci`. `--arch i686` boots the cases on i686, with that build's kernel
and root, but for those of a rename, which their names choose. A machine
that says nothing for SILENCE seconds fails its case, as does a guest of the
replay's mounts, unless `--patient` leaves the end of a stuck machine to
whoever runs the script.

It needs `make ARCH=x86_64 rach2 build/x86_64/images/ext2cut-test.krffs`,
qemu-system-x86_64, mke2fs, e2fsck and, for a shared attribute block,
debugfs, and for `rename_i686` and `--arch i686` `make ARCH=i686 rach2
build/images/ext2cut-test.krffs` and qemu-system-i386. It finds e2fsprogs
where ../../../tools/setup/e2fsprogs_path.py looks, /usr/sbin among them.
QEMU's accelerator is the one RACH2_QEMU_ACCEL names, or else KVM when
/dev/kvm is there and TCG when not. The script first refuses io_uring to
itself and to every program it starts, by replay.py's refuse_uring, so that
each machine runs QEMU's main loop on epoll in a run by hand as under etude.
"""

import errno
import lzma
import os
import re
import resource
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
# The configuration that has git sync each object before the name that leads to
# it, which a volume without a journal needs.
GITCONFIG = "[core]\n\tfsync = committed\n"
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
sys.path.insert(1, os.path.join(REPO, "tools/setup"))
sys.path.insert(2, os.path.join(REPO, "tests/system"))
import e2fsprogs_path  # noqa: E402  pylint: disable=wrong-import-position
import guest_limit  # noqa: E402  pylint: disable=wrong-import-position
import replay  # noqa: E402  pylint: disable=wrong-import-position

e2fsprogs_path.add()
# Each architecture's build directory and QEMU.
ARCHES = {"i686": ("build", "qemu-system-i386"), "x86_64": ("build/x86_64", "qemu-system-x86_64")}
SILENCE = 300
# The most address space of each process of replay.py, in bytes: a judge that
# grows past it fails at once and does not take the host's memory.
JUDGE_MEMORY = 8 << 30
# Where the guest mounts the volume, load.c's VOLUME.
GUEST_MOUNT = "/v"
VOLUME_MIB = 64
# The installed root's features, as tools/image/mkext2.sh makes its volume.
PROFILE = ("sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal,"
           "^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize")
# The features and inode ratio of the Lenovo's data partition, which
# rach2-install makes with `mke2fs -t ext2 -T huge`.
DATA = ("sparse_super,large_file,filetype,dir_index,resize_inode,ext_attr,^has_journal,"
        "^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize")
# The root's features without `large_file`, which mke2fs sets for the size
# of the resize inode, and so without that inode.
SMALL = PROFILE.replace("large_file", "^large_file").replace("resize", "^resize")
UUID = "6315e2c0-7000-4000-8000-000000006315"
# The most MiB that the log, the notes and the console of a case take.
LOG_MIB = 256
# The value of the attribute that the files of /x share in one block, as
# replay.py knows it.
SHARED_VALUE = (b"shared " * 40)[:200]

# The machine and its volume, as each case changes them: the guest's memory
# in MiB and its processors; the virtio queue's size, or QEMU's; the disk's
# bus, virtio or ahci; the volume's features, the root's, the data
# partition's or SMALL, its size in MiB, the bytes of its block, its blocks to
# a group and its inodes, or mke2fs's; how many files of /x share an attribute
# block; and whether the volume has /trap, whose inode table block QEMU fails
# the first read of, so that ops.c's `coda` stops the mount there
# (`make_trap`), on a volume of 8192 inodes unless `inodes` says otherwise.
SHAPE = {"memory": 256, "cpus": 2, "queue": 0, "bus": "virtio", "volume": "root",
         "mib": VOLUME_MIB, "block": 4096, "group": 0, "inodes": 0, "share": 0, "trap": 0, "git": 0}

# The load of ops.c: four processes of 300 operations each, with 300 and 600
# names more in two of its directories, which then take 2 and 3 blocks, and
# the frees ext2 keeps at its end (`coda`); fewer of all of them; and the same
# processes moving synced files alone.
OPS = "cut.load=ops cut.procs=4 cut.ops=300 cut.fill0=300 cut.fill1=600 cut.coda"
FEW_OPS = "cut.load=ops cut.procs=4 cut.ops=20 cut.fill0=60 cut.fill1=120 cut.coda"
MOVES = ("cut.load=ops cut.procs=4 cut.ops=200 cut.only=create,fsync,movenew,link,unlink,"
         "replace,rename,overdir,mkdir,rmdir,sync")

# Each case: the kernel's arguments for the load, its shape where it differs
# from SHAPE, and whether replay.py cuts it after each write too (--kills),
# or, for "every", at every write with each write since the flush lost in
# turn and each volume mounted after its e2fsck (--every --mount).
CASES = {
    "tree": ("cut.n=1000 cut.rounds=2 cut.every=50", {}, False),
    "mix": ("cut.n=600 cut.rounds=2 cut.every=40 cut.mix", {}, False),
    "names": ("cut.n=1000 cut.rounds=2 cut.every=1002 cut.group=500 cut.back",
              {"memory": 1024, "queue": 4}, False),
    "names-mix": ("cut.n=1000 cut.rounds=2 cut.every=1002 cut.group=500 cut.back cut.mix",
                  {"memory": 1024, "queue": 4}, False),
    "moves": ("cut.moves=180", {}, False),
    "places": ("cut.places=600", {}, True),
    "places-flusher": ("cut.places=600 cut.flusher", {}, True),
    "closed": ("cut.closed=192", {"mib": 16}, True),
    "commits": ("cut.commits=12", {"mib": 16, "git": 32}, True),
    "tags": ("cut.commits=12 cut.tags cut.synced", {"mib": 16, "git": 32}, True),
    "runtime": ("cut.runtime=4", {"volume": "data"}, True),
    "again": ("cut.again=40", {"mib": 16}, "every"),
    "locks": ("cut.n=1000 cut.rounds=2 cut.every=50 cut.locks", {}, False),
    "sizes": ("cut.sizes=24", {"volume": "small"}, False),
    "saves": ("cut.saves=300", {}, True),
    "saves-copy": ("cut.copy=8", {"memory": 1024, "group": 1024}, "every"),
    "ops": (OPS, {"volume": "data", "share": 4}, True),
    "ops-root": (OPS, {"queue": 4, "trap": 1}, True),
    "ops-pressure": (OPS + " cut.spare=1024 cut.taken=1000 cut.flusher",
                     {"volume": "data", "share": 4, "memory": 96, "bus": "ahci"}, True),
    "ops-moves": (MOVES, {"volume": "data", "share": 4}, True),
    "truncs": ("cut.load=truncs cut.files=12 cut.room=400", {"mib": 16}, "every"),
    "renames": ("cut.load=renames cut.rounds=4", {"mib": 16}, "every"),
    "mapped": ("cut.load=mapped cut.rounds=4 cut.steps=20 cut.leave=512 cut.high=512 cut.taken=100",
               {"mib": 16, "memory": 96, "cpus": 4}, True),
    "renames-beside": ("cut.load=renames cut.rounds=4 cut.beside=2", {"mib": 16, "cpus": 4},
                       "every"),
    # On blocks smaller than a page, which the cache keeps in buffers of their
    # size: shorter loads, since the order is the one of the cases above.
    "ops-1k": (FEW_OPS, {"volume": "data", "share": 4, "block": 1024}, True),
    "ops-2k": (FEW_OPS, {"volume": "data", "share": 4, "block": 2048}, True),
    "closed-1k": ("cut.closed=48", {"mib": 16, "block": 1024}, True),
    "commits-1k": ("cut.commits=3", {"mib": 16, "git": 32, "block": 1024}, True),
    "again-1k": ("cut.again=4", {"mib": 16, "block": 1024}, "every"),
    "truncs-1k": ("cut.load=truncs cut.files=1 cut.room=400", {"mib": 16, "block": 1024}, True),
    "mapped-1k": ("cut.load=mapped cut.rounds=2 cut.steps=20 cut.leave=512 cut.high=512 "
                  "cut.taken=50", {"mib": 16, "memory": 96, "cpus": 4, "block": 1024}, True),
}

# Each case of a volume a cut left: its image beside this script, compressed
# by xz, and the directories to a directory of the load that made it.
IMAGES = {
    "mount": ("cut-6315-2255.img.xz", 500),
}

# The loads of files that a case asks for by a count, `cut.NAME=`, as load.c's
# `counted_loads` has them.
COUNTED = ("moves", "places", "closed", "commits", "runtime", "again", "sizes", "saves", "copy")

# Each case of a directory's rename cut short: its architecture.
RENAMES = {"rename_i686": "i686", "rename_x86_64": "x86_64"}
# The volumes a stop in a rename or in nested mkdirs left, with the damage
# the check settles as it settles them, and the damage that must stop the
# check; and what e2fsck -fn says of each directory to be settled: its
# second name, a `..` that does not name the directory of its one name, or
# no name at all.
STOPPED = ("rename-1-3609.img.xz", "rename-4-1812.img.xz", "rename-4-5307.img.xz",
           "oldparent-1-48.img.xz", "oldparent-3-48.img.xz", "movein-1.img.xz",
           "nested-1-245.img.xz", "damage-below.img.xz")
DAMAGED = ("damage-loop.img.xz", "damage-dotdot.img.xz")
SETTLE = re.compile(r"^(Entry .* is a link to directory .*|"
                    r"'\.\.' in /.* \(\d+\) is .* \(\d+\), should be /.* \(\d+\)\.|"
                    r"Unconnected directory inode \d+ \(was in .*\))$", re.M)


class Failed(Exception):
    """A case's failure, with its reason."""


def accel():
    """QEMU's accelerator for this host."""
    named = os.environ.get("RACH2_QEMU_ACCEL")
    if named:
        return named
    return "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


def hold_judge():
    """Hold the process about to run replay.py, and the pool it forks, to
    JUDGE_MEMORY of address space each."""
    resource.setrlimit(resource.RLIMIT_AS, (JUDGE_MEMORY, JUDGE_MEMORY))


def run(argv, **kw):
    """Run a tool of e2fsprogs with its output kept; raise Failed when it
    fails, or when e2fsck -fn says that the checksum of a group's descriptor is
    wrong, after which it may still end with 0."""
    env = dict(os.environ, E2FSPROGS_FAKE_TIME="1700000000", LC_ALL="C",
               E2FSCK_CONFIG="/dev/null")
    p = subprocess.run(argv, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, check=False, **kw)
    said = p.stdout.decode("latin-1")
    if p.returncode != 0:
        raise Failed("%s exits %d: %s" % (argv[0], p.returncode, said.strip()[-300:]))
    if "descriptor checksums are invalid" in said:
        raise Failed("%s: %s" % (argv[0], said.strip()[:300]))
    return said


def make_volume(work, path, shape):
    """Make at `path` the volume a case of `shape` starts from; return the
    first sector of /trap's inode table block when the shape has /trap, or
    None."""
    argv = ["mke2fs", "-q", "-F", "-t", "ext2", "-b", str(shape["block"]), "-I", "256",
            "-U", UUID, "-E", "hash_seed=" + UUID]
    if shape["volume"] == "data":
        argv += ["-O", DATA, "-i", "65536"]
    else:
        argv += ["-O", SMALL if shape["volume"] == "small" else PROFILE]
    if shape["group"]:
        argv += ["-g", str(shape["group"])]
    if shape["inodes"]:
        argv += ["-N", str(shape["inodes"])]
    elif shape["trap"]:
        argv += ["-N", "8192"]
    run(argv + [path, "%dM" % shape["mib"]])
    if shape["share"]:
        share_block(work, path, shape["share"], shape["block"])
    return make_trap(work, path, shape) if shape["trap"] else None


def make_git(path, mib):
    """Make at `path` a volume of `mib` MiB with the host's git, the
    libraries it asks for, their loader and GITCONFIG, all in its root, for the
    load `commits`."""
    git = shutil.which("git")
    if git is None:
        raise Failed("there is no git on this host")
    with tempfile.TemporaryDirectory(dir=os.path.dirname(path)) as top:
        shutil.copyfile(git, os.path.join(top, "git"))
        os.chmod(os.path.join(top, "git"), 0o755)
        with open(os.path.join(top, "gitconfig"), "w", encoding="ascii") as f:
            f.write(GITCONFIG)
        for name, lib in re.findall(r"^\s*(\S+)(?: => (\S+))? \(0x", run(["ldd", git]), re.M):
            if (lib or name).startswith("/"):
                shutil.copyfile(lib or name, os.path.join(top, os.path.basename(name)))
                os.chmod(os.path.join(top, os.path.basename(name)), 0o755)
        run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-E", "root_owner=0:0", "-O",
             PROFILE, "-d", top, path, "%dM" % mib])


def make_trap(work, path, shape):
    """Give the volume at `path` the empty file /trap on its last inode and
    return the first sector of 512 bytes of its inode table block. The load
    must read that block first through /trap: the cache reads up to 32
    blocks ahead of a run of misses and passes over a failed read ahead, so
    the block lies far past the table blocks of the inodes the load uses."""
    ino = int(re.search(r"^Inode count:\s+(\d+)$", run(["debugfs", "-R", "stats", path]),
                        re.M).group(1))
    script = os.path.join(work, "debugfs.in")
    with open(script, "w") as f:
        f.write("seti <%d>\nsif <%d> mode 0100644\nsif <%d> links_count 1\nln <%d> trap\n"
                % (ino, ino, ino, ino))
    run(["debugfs", "-w", "-f", script, path])
    os.unlink(script)
    # debugfs leaves the free counts to e2fsck, which exits 1 having fixed them.
    p = subprocess.run(["e2fsck", "-fy", path], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, check=False,
                       env=dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null"))
    if p.returncode not in (0, 1):
        raise Failed("e2fsck -fy exits %d after /trap was made" % p.returncode)
    run(["e2fsck", "-fn", path])
    at = re.search(r"located at block (\d+),", run(["debugfs", "-R", "imap <%d>" % ino, path]))
    if not at:
        raise Failed("debugfs does not place inode %d" % ino)
    return int(at.group(1)) * shape["block"] // 512


def share_block(work, path, n, size):
    """Give the volume at `path` the files /x/x.0 to /x/x.N-1, N being `n`
    in hex, which share one attribute block of `size` bytes, as Linux's ext2
    shares the blocks of equal attributes and Rach2's never does."""
    value = os.path.join(work, "value")
    empty = os.path.join(work, "empty")
    with open(value, "wb") as f:
        f.write(SHARED_VALUE)
    open(empty, "wb").close()
    cmds = ["mkdir x"] + ["write %s x/x.%x" % (empty, k) for k in range(n)]
    cmds += ["ea_set -f %s x/x.0 user.s" % value]
    script = os.path.join(work, "debugfs.in")
    with open(script, "w") as f:
        f.write("\n".join(cmds) + "\n")
    run(["debugfs", "-w", "-f", script, path])
    acl = re.search(r"File ACL: (\d+)", run(["debugfs", "-R", "stat x/x.0", path]))
    if not acl or acl.group(1) == "0":
        raise Failed("debugfs gave /x/x.0 no attribute block")
    block = int(acl.group(1))
    with open(script, "w") as f:
        f.write("".join("sif x/x.%x file_acl %d\nsif x/x.%x blocks %d\n" %
                        (k, block, k, size // 512) for k in range(1, n)))
    run(["debugfs", "-w", "-f", script, path])
    with open(path, "r+b") as f:
        f.seek(block * size + 4)
        f.write(struct.pack("<I", n))
    run(["e2fsck", "-fn", path])
    for name in (value, empty, script):
        os.unlink(name)


def inside(path):
    """The path the guest names, /v/NAME, as a path of the volume, /NAME."""
    return path[len(GUEST_MOUNT):] if path.startswith(GUEST_MOUNT + "/") else path


def boot(work, kernel, words, shape, patient, logged=True, arch="x86_64", trap=None):
    """Boot the load on the volume of `work` on `arch` and keep its notes,
    each line of the guest's that names a file with the size the log had
    when it was read, and its writes in the log unless `logged` is false;
    with `trap`, a sector, fail the first read that holds it with EIO.
    Return the guest's lines. Raise Failed when the load does not end with
    the volume unmounted."""
    disk = os.path.join(work, "disk.img")
    log = os.path.join(work, "log")
    if shape["bus"] == "ahci":
        device = ["-device", "ahci,id=ahci", "-device", "ide-hd,drive=cut,bus=ahci.0"]
    else:
        # The log fails a joined request of as many pieces as the host takes.
        device = ["-device", "virtio-blk-pci,drive=cut,request-merging=off" +
                  (",queue-size=%d" % shape["queue"] if shape["queue"] else "")]
    image = "image" if trap is not None else "disk" if logged else "cut"
    drive = ["-blockdev", "driver=file,filename=%s,node-name=%s" % (disk, image)]
    if trap is not None:
        # blkdebug's rule waits for the event that the raw node above it sends.
        drive += ["-blockdev", "driver=blkdebug,image=image,node-name=fails,"
                               "inject-error.0.event=read_aio,inject-error.0.iotype=read,"
                               "inject-error.0.sector=%d,inject-error.0.once=on,"
                               "inject-error.0.errno=5" % trap,
                  "-blockdev", "driver=raw,file=fails,node-name=%s" % ("disk" if logged else "cut")]
    if logged:
        open(log, "wb").close()
        drive += ["-blockdev", "driver=file,filename=%s,node-name=log" % log,
                  "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,"
                               "node-name=cut"]
    if shape["git"]:
        drive += ["-drive", "file=%s,format=raw,if=none,id=git,readonly=on"
                  % os.path.join(work, "git.img")]
        device += ["-device", "virtio-blk-pci,drive=git"]
    build, program = ARCHES[arch]
    root = os.path.join(REPO, build, "images/ext2cut-test.krffs")
    return talk(work, [program, "-accel", accel(), "-cpu", "max", "-m", str(shape["memory"]),
                       "-smp", str(shape["cpus"]), "-nodefaults", "-display", "none", "-no-reboot",
                       "-serial", "stdio", "-monitor", "none", "-kernel", kernel, "-initrd", root,
                       "-append", "console=ttyS0 panic=-1 " + words] + drive + device, patient)


def talk(work, argv, patient, answers=None):
    """Run the guest `argv` to its end, answer the lines of its load that wait
    for the host, and keep its console and its notes in `work`, each note with
    the size the log had when it was read. A line `arm ...` is for `answers`,
    which returns what the guest is told. Return the guest's lines. Raise
    Failed when the load does not end with the volume unmounted, or says nothing
    for SILENCE seconds, whatever the kernel says of a processor that never
    comes back."""
    log = os.path.join(work, "log")
    console = open(os.path.join(work, "console"), "ab")
    notes = open(os.path.join(work, "notes"), "a")
    qemu = guest_limit.start(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    said = []
    pending = b""
    heard = time.monotonic()
    try:
        while True:
            left = None if patient else max(0, heard + SILENCE - time.monotonic())
            ready, _, _ = select.select([qemu.stdout], [], [], left)
            if not ready or left == 0:
                raise Failed("the load said nothing for %d s; %s; the last line of its load: %s"
                             % (SILENCE, guest_limit.stopped(qemu, os.path.join(work, "stopped")),
                                said[-1] if said else "none"))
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
                heard = time.monotonic()
                word = line.split()
                if word[1] == "synced" and len(word) == 6:
                    size = os.stat(log).st_size
                    notes.write("synced %s %s %s %s %d\n"
                                % (word[2], inside(word[3]), word[4], word[5], size))
                    notes.flush()
                elif word[1] in ("held", "ended", "did"):
                    # What a load knows on the disk; it does not wait.
                    size = os.stat(log).st_size
                    notes.write("%s %d\n" % (" ".join(word[1:]), size))
                    notes.flush()
                elif (word[1] in ("change", "move", "dirmove") and len(word) in (3, 4) or
                      word[1] == "ending" and len(word) == 4 or
                      word[1] == "rmdir" and len(word) == 5 or
                      word[1] == "mark" and len(word) == 5 or
                      word[1] == "step"):
                    size = os.stat(log).st_size
                    notes.write("%s %s %d\n"
                                % (word[1], " ".join(inside(w) for w in word[2:]), size))
                    notes.flush()
                    qemu.stdin.write(b"g\n")
                    qemu.stdin.flush()
                elif word[1] == "arm" and answers:
                    qemu.stdin.write(answers(word[2:]).encode() + b"\n")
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


def move_flushes(work):
    """The moves the guest of `work` named, and the flushes its log has from
    the note of the first to that of the last: what the moves but the last
    cost, with what the write-back sent meanwhile."""
    with open(os.path.join(work, "notes")) as f:
        at = [int(line.split()[-1]) for line in f if line.startswith("move ")]
    if len(at) < 2:
        return len(at), 0
    entries = replay.parse(os.path.join(work, "log"))[0]
    first, last = replay.prefix(entries, at[0]), replay.prefix(entries, at[-1])
    return len(at), sum(1 for e in entries[first:last] if e.flush)


def require_loads(words, said):
    """Raise Failed unless the guest that said the lines `said` told the name
    of each load that the kernel's arguments `words` ask for: a program built
    before a load was written runs another in its place. The last of several
    counts holds, as in load.c."""
    args = dict(word.partition("=")[::2] for word in words.split())
    if "cut.load" in args:
        asked = [args["cut.load"]]
    else:
        asked = [name for name in COUNTED if int(args.get("cut." + name) or 0) > 0]
    for name in asked or ["locks" if "cut.locks" in args else "tree"]:
        if "ext2cut: load " + name not in said:
            raise Failed("the guest did not run the load %s: its image is older than the case"
                         % name)


def run_case(name, work, kernel, seed, patient, more, changes, jobs, kills, arch="x86_64"):
    """Run case `name` in the directory `work` on `arch`, with the kernel's
    arguments `more` added and the shape's `changes` made; raise Failed on a
    fault."""
    words, own, always = CASES[name]
    kills = kills or always
    build, program = ARCHES[arch]
    if kills == "every":
        how = ["--every", "--mount", kernel, os.path.join(REPO, build, "images/ext2cut-test.krffs"),
               program] + (["--patient"] if patient else [])
    else:
        how = ["--kills"] if kills else []
    shape = dict(SHAPE, **own)
    shape.update(changes)
    words = "%s cut.seed=%d%s %s" % (words, seed, " cut.trap" if shape["trap"] else "", more)
    with open(os.path.join(work, "case"), "w") as f:
        f.write("%s: %s; %s\n" % (name, words.strip(),
                                    ", ".join("%s=%s" % kv for kv in sorted(shape.items()))))
    base = os.path.join(work, "base.img")
    trap = make_volume(work, base, shape)
    if shape["git"]:
        make_git(os.path.join(work, "git.img"), shape["git"])
    shutil.copyfile(base, os.path.join(work, "disk.img"))
    said = boot(work, kernel, words, shape, patient, arch=arch, trap=trap)
    require_loads(words, said)
    if "cut.copy=" in words:
        judge_copies(work, said)
    for line in said:
        if "reclaim took" in line:
            print("  " + line[len("ext2cut: "):], flush=True)
    moves, flushes = move_flushes(work)
    if moves > 1:
        print("ext2cut: %s: %d moves took %d flushes of the disk" % (name, moves, flushes),
              flush=True)
    status, output = e2fsck(os.path.join(work, "disk.img"))
    if trap is not None:
        # The stop keeps the error bit for e2fsck, and the frees the mount
        # kept leave their blocks taken, as a cut may.
        bad = replay.judge_fsck(output)
        if bad:
            raise Failed("e2fsck -fn on the volume unmounted: %s" % bad[0])
    elif status != 0:
        raise Failed("e2fsck -fn exits %d on the volume unmounted: %s"
                     % (status, output.splitlines()[-1]))
    with open(os.path.join(work, "replay.out"), "w") as out:
        # Its own group, so that an end of this script ends its pool too, and
        # each of its processes held to JUDGE_MEMORY.
        p = subprocess.Popen([sys.executable, "-B", "-I", os.path.join(HERE, "replay.py"),
                              "--seed", str(seed), "--jobs", str(jobs)] + how + [work],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             start_new_session=True, preexec_fn=hold_judge)
        try:
            text = p.communicate()[0].decode("latin-1")
        finally:
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGTERM)
                p.wait()
        out.write(text)
    sys.stdout.write("".join("  " + line + "\n" for line in text.splitlines()))
    if p.returncode != 0:
        last = text.splitlines()[-1] if text else "replay.py said nothing"
        raise Failed(last[len("replay: fail: "):] if last.startswith("replay: fail: ") else last)


def judge_copies(work, said):
    """Count the blocks of the copies of load.c's `copies` that each save
    beside them wrote, from its first mark to its last, and raise Failed
    when a save of the kind "near" wrote one or took an inode outside copy
    0's table block. A block of a copy is a write that holds a copy's record
    at its start, or one of a pointer block that a copy has at the end whose
    every pointer is 0 or the one the block has at the end: a block a
    document held and a copy took later is neither."""
    entries, log = replay.parse(os.path.join(work, "log"))
    with open(os.path.join(work, "disk.img"), "rb") as f:
        img = f.read()
    reader = replay.Reader(img, replay.Volume(img))
    save = dict(reader.entries(2))["save"]
    pointers = set()
    for name, ino in reader.entries(save):
        if replay.COPY.fullmatch("/save/" + name):
            _, size, _, ptrs, _, _ = reader.inode(ino)
            blocks_of(reader, ptrs, size, pointers)
    held = {b: struct.unpack_from("<1024I", reader.block(b)) for b in pointers}
    marks = {}
    with open(os.path.join(work, "notes")) as f:
        for note in f:
            word = note.split()
            if word[0] == "mark":
                marks.setdefault((word[2], int(word[3])), {})[word[1]] = \
                    replay.prefix(entries, int(word[4]))
    times = {}
    for line in said:
        m = re.fullmatch(r"ext2cut: saved (\w+) (\d+) inode (\d+) copy (\d+) put (\d+) rename (\d+)",
                         line)
        if m:
            times[(m.group(1), int(m.group(2)))] = tuple(int(x) for x in m.group(3, 4, 5, 6))
    per = reader.vol.bsize // reader.vol.isize
    bad = []
    for key in sorted(marks, key=lambda k: marks[k].get("begin", 0)):
        if set(marks[key]) != {"begin", "end"} or key not in times:
            raise Failed("save %s %d has no begin, end or time" % key)
        writes = flushes = blocks = copied = 0
        for e in entries[marks[key]["begin"]:marks[key]["end"]]:
            if e.flush:
                flushes += 1
                continue
            writes += 1
            for off in range(0, e.length, 4096):
                if (e.disk + off) % 4096:
                    continue
                blocks += 1
                data = log[e.data + off:e.data + off + 4096]
                b = (e.disk + off) // 4096
                if data[:4] == b"copy" or (b in held and len(data) == 4096 and all(
                        x in (0, y) for x, y in zip(struct.unpack_from("<1024I", data), held[b]))):
                    copied += 1
        doc, copy, put_us, rename_us = times[key]
        print("  %s save %d: inode %d beside copy 0's %d: %d writes of %d blocks, %d flushes, %d "
              "of the copies' blocks; %.1f ms to make, write and fsync, %.1f ms to rename"
              % (key[0], key[1], doc, copy, writes, blocks, flushes, copied, put_us / 1000.0,
                 rename_us / 1000.0))
        if key[0] == "near" and (doc - 1) // per != (copy - 1) // per:
            bad.append("near save %d took inode %d, outside copy 0's table block" % (key[1], doc))
        if key[0] == "near" and copied:
            bad.append("near save %d wrote %d of the copies' blocks" % (key[1], copied))
    if not any(k[0] == "near" for k in marks):
        bad.append("the load made no save beside the copy")
    if bad:
        raise Failed("%s, and %d faults more" % (bad[0], len(bad) - 1) if len(bad) > 1 else bad[0])


def e2fsck(path):
    """The status and output of e2fsck -fn on the volume at `path`. Raise
    Failed when it did not finish its check (replay.py's `unfinished`)."""
    p = subprocess.run(["e2fsck", "-fn", path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                       env=dict(os.environ, LC_ALL="C", E2FSCK_CONFIG="/dev/null"))
    output = p.stdout.decode("latin-1")
    why = replay.unfinished(p.returncode, output)
    if why:
        raise Failed("%s on %s: %s" % (why, os.path.basename(path),
                                       output.strip()[-300:]))
    return p.returncode, output


def fsck(path):
    """The lines of e2fsck -fn on the volume at `path` that a stop may not
    leave, as replay.py judges them, and the inodes it finds no name
    reaches."""
    _, output = e2fsck(path)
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


def run_image_case(name, work, kernel, patient, arch="x86_64"):
    """Run the case `name` of IMAGES in the directory `work` on `arch`:
    mount the volume once, as the installed system does at boot, and then
    once to fill it, each time judging it; raise Failed on a fault."""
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
    # The live inodes no name reaches whose bits, or those of their blocks,
    # are clear, which the check must keep with their bytes and mark used.
    lost = {ino: was for ino, was in unnamed(disk).items() if not was[3] or was[5]}
    if not lost:
        raise Failed("the image has no live inode that no name reaches with a bit clear")
    kept = None
    for words in ("cut.check", "cut.check cut.fill"):
        console = os.path.join(work, "console")
        start = os.path.getsize(console) if os.path.exists(console) else 0
        said = boot(work, kernel, words, SHAPE, patient, logged=False, arch=arch)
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
        bad = judge_unnamed(lost, unnamed(disk))
        if bad:
            raise Failed("%s: %s" % (words, bad[0]))
        after, faults = files(disk, group)
        if faults:
            raise Failed("%s: %s" % (words, faults[0]))
        for path, was in sorted(before.items()):
            if after.get(path) != was:
                raise Failed("%s: %s, inode %d of %d bytes, is now %s"
                             % (words, path, was[0], was[1], after.get(path)))
        filled = "".join("; " + x[len("ext2cut: "):] for x in said if "filled" in x)
        print("  %s: %d files there with their bytes, %d inodes no name reaches, the %d the "
              "cut left with bits clear kept%s" % (words, len(before), len(orphans), len(lost),
                                                    filled))


def blocks_of(reader, ptrs, size, pointers=None):
    """The blocks that an inode's pointers `ptrs` name below `size` bytes,
    by number in the file, through every level of pointer blocks, which
    go into the set `pointers` when one is given."""
    per = reader.vol.bsize // 4
    need = (size + reader.vol.bsize - 1) // reader.vol.bsize
    out = {}

    def walk(b, level, first):
        if b == 0 or first >= need:
            return
        if level == 0:
            out[first] = b
            return
        if pointers is not None:
            pointers.add(b)
        span = per ** (level - 1)
        for n, child in enumerate(struct.unpack_from("<%dI" % per, reader.block(b), 0)):
            walk(child, level - 1, first + n * span)

    for n in range(12):
        walk(ptrs[n], 0, n)
    for level in (1, 2, 3):
        walk(ptrs[11 + level], level, 12 + sum(per ** k for k in range(1, level)))
    return out


def names(path):
    """Read the volume at `path` from the root, as no load in particular
    made it. Return each inode an entry reaches with the (directory, name)
    of its entries; each directory's `..`; and each inode reached with its
    mode, its link count and, but for a directory, the CRC of its size,
    pointers and blocks."""
    with open(path, "rb") as f:
        img = f.read()
    reader = replay.Reader(img, replay.Volume(img))
    bs = reader.vol.bsize
    named, dotdot, nodes = {}, {}, {}
    seen, todo = {2}, [2]
    while todo:
        d = todo.pop()
        _, size, _, ptrs = reader.inode(d)[:4]
        for n, b in sorted(blocks_of(reader, ptrs, size).items()):
            block = reader.block(b)
            at = 0
            while at < len(block):
                ino, rec, length = struct.unpack_from("<IHB", block, at)
                if rec < 8 or at + rec > bs:
                    raise ValueError("directory %d has a bad record at byte %d" % (d, n * bs + at))
                name = block[at + 8:at + 8 + length].decode("latin-1")
                if name == "..":
                    dotdot[d] = ino
                elif ino != 0 and name != ".":
                    named.setdefault(ino, []).append((d, name))
                    if ino not in seen:
                        seen.add(ino)
                        if reader.inode(ino)[0] & 0xF000 == 0x4000:
                            todo.append(ino)
                at += rec
    for ino in seen:
        mode, size, links, ptrs = reader.inode(ino)[:4]
        nodes[ino] = (mode, links, content(reader, mode, size, ptrs))
    return named, dotdot, nodes


def content(reader, mode, size, ptrs):
    """The CRC of an inode's size, pointers and blocks, or 0 for a
    directory, whose entries a check may set."""
    if mode & 0xF000 == 0x4000:
        return 0
    crc = zlib.crc32(struct.pack("<Q15I", size, *ptrs))
    try:
        for n, b in sorted(blocks_of(reader, ptrs, size).items()):
            crc = zlib.crc32(struct.pack("<Q", n) + reader.block(b), crc)
    except ValueError:
        # A file not synced may name a block past the volume.
        crc = -crc - 1
    return crc


def bit(img, vol, block, n):
    """Bit `n` of the bitmap in block `block` of the volume `img`, whose
    geometry is `vol`."""
    return img[block * vol.bsize + n // 8] >> (n % 8) & 1


def unnamed(path):
    """The live inodes of the volume at `path` that no path from the root
    reaches, each with its mode, link count, content (`content`), whether
    its bit is set and the blocks it names, data and pointer blocks, whose
    bits are clear."""
    with open(path, "rb") as f:
        img = f.read()
    vol = replay.Volume(img)
    reader = replay.Reader(img, vol)
    first = struct.unpack_from("<I", img, 1024 + 84)[0]
    reached = names(path)[2]
    out = {}
    for ino in range(first, vol.inodes + 1):
        node = reader.inode(ino)
        if ino in reached or node[0] == 0 or node[2] == 0:
            continue
        mode, size, links, ptrs = node[:4]
        pointers = set()
        blocks = set(blocks_of(reader, ptrs, size, pointers).values()) | pointers
        g, k = divmod(ino - 1, vol.ipg)
        clear = sorted(b for b in blocks
                       if not bit(img, vol, vol.groups[(b - vol.first) // vol.bpg][0],
                                  (b - vol.first) % vol.bpg))
        out[ino] = (mode, links if mode & 0xF000 != 0x4000 else None,
                    content(reader, mode, size, ptrs), bit(img, vol, vol.groups[g][1], k),
                    sorted(blocks), clear)
    return out


def judge_unnamed(before, after):
    """What is wrong with the inodes `before` that no path reached on a volume
    a cut left, by `unnamed`, after a mount, `after`: each must still be
    there with its mode, link count but for a directory's, and content, its
    bit set and every block it names with its bit set."""
    bad = []
    for ino, (mode, links, crc, _, blocks, _) in sorted(before.items()):
        now = after.get(ino)
        if now is None:
            bad.append("inode %d, which no name reached, is no live inode no name reaches"
                       % ino)
        elif (now[0], now[1], now[2], now[4]) != (mode, links, crc, blocks):
            bad.append("inode %d, which no name reached, has changed" % ino)
        elif not now[3] or now[5]:
            bad.append("inode %d, which no name reached, has its bit clear, or that of "
                       "blocks %s" % (ino, now[5]))
    return bad


def judge_names(before, after):
    """What is wrong with the names of a volume after a mount, `after`,
    read by `names`, against those before it, `before`: an inode reached
    before and not after, or changed; a directory with other than one name,
    or whose `..` does not name the directory of its name, or a root whose
    `..` does not name itself; a link count that does not match the names,
    the root's among them."""
    named0, _, nodes0 = before
    named, dotdot, nodes = after
    bad = []
    for ino, (mode, _, crc) in sorted(nodes0.items()):
        if ino not in nodes:
            bad.append("inode %d, named %s, is reached no more" % (ino, named0.get(ino)))
        elif (nodes[ino][0], nodes[ino][2]) != (mode, crc):
            bad.append("inode %d, named %s, has changed" % (ino, named0.get(ino)))
    subdirs = {}
    for ino, where in named.items():
        if nodes[ino][0] & 0xF000 == 0x4000:
            for d, _ in where:
                subdirs[d] = subdirs.get(d, 0) + 1
    for ino, where in sorted(named.items()):
        mode, links, _ = nodes[ino]
        if mode & 0xF000 == 0x4000:
            want = 2 + subdirs.get(ino, 0)
            if len(where) != 1:
                bad.append("directory %d has %d names, %s" % (ino, len(where), where))
            elif dotdot.get(ino) != where[0][0]:
                bad.append("directory %d is named in %d and its .. is %s"
                           % (ino, where[0][0], dotdot.get(ino)))
        else:
            want = len(where)
        if links != want:
            bad.append("inode %d has a link count of %d and %d names" % (ino, links, want))
    # The root has no entry of its own: its `..` names itself.
    if nodes[2][1] != 2 + subdirs.get(2, 0):
        bad.append("the root has a link count of %d and %d subdirectories"
                   % (nodes[2][1], subdirs.get(2, 0)))
    if dotdot.get(2) != 2:
        bad.append("the root's .. is %s" % dotdot.get(2))
    return bad


def unpack(image, work):
    """Make `work` and write in it, as disk.img and cut.img, the volume
    of `image`, a file beside this script compressed by xz. Return the
    path of cut.img."""
    os.makedirs(work)
    disk = os.path.join(work, "disk.img")
    with lzma.open(os.path.join(HERE, image)) as src, open(disk, "wb") as dst:
        shutil.copyfileobj(src, dst)
    cut = os.path.join(work, "cut.img")
    shutil.copyfile(disk, cut)
    return cut


def run_rename_case(name, work, kernel, patient):
    """Run the case `name` of RENAMES in the directory `work`: mount each
    volume of STOPPED, and each volume of a kill in that mount's writes,
    which must leave each directory the root reaches one name and a `..` that
    names its parent, with all that the names reached; and each of DAMAGED,
    which must mount read-only. Raise Failed on a fault."""
    arch = RENAMES[name]
    for image in STOPPED:
        sub = os.path.join(work, image[:-len(".img.xz")])
        cut = unpack(image, sub)
        disk = os.path.join(sub, "disk.img")
        found = SETTLE.search(e2fsck(cut)[1])
        if not found:
            raise Failed("%s: e2fsck -fn finds no directory for the check to settle" % image)
        before = names(cut)
        said = boot(sub, kernel, "cut.check", SHAPE, patient, arch=arch)
        if "ext2cut: mounted writable" not in said:
            raise Failed("%s: the volume mounted read-only" % image)
        bad, _ = fsck(disk)
        bad += judge_names(before, names(disk))
        if bad:
            raise Failed("%s: %s" % (image, bad[0]))
        entries, log = replay.parse(os.path.join(sub, "log"))
        writes = [k for k, e in enumerate(entries) if not e.flush]
        for j in writes:
            shutil.copyfile(cut, disk)
            with open(disk, "r+b") as f:
                for e in entries[:j]:
                    if not e.flush:
                        f.seek(e.disk)
                        f.write(bytes(e.length) if e.data is None
                                else log[e.data:e.data + e.length])
            said = boot(sub, kernel, "cut.check", SHAPE, patient, logged=False, arch=arch)
            if "ext2cut: mounted writable" not in said:
                raise Failed("%s: a kill before write %d of the repair: the volume mounted "
                             "read-only" % (image, j))
            bad, _ = fsck(disk)
            bad += judge_names(before, names(disk))
            if bad:
                raise Failed("%s: a kill before write %d of the repair: %s" % (image, j, bad[0]))
        print("  %s: %s; settled, and after a kill before each of the repair's %d writes"
              % (image, found.group(1), len(writes)))
    for image in DAMAGED:
        sub = os.path.join(work, image[:-len(".img.xz")])
        unpack(image, sub)
        said = boot(sub, kernel, "cut.check", SHAPE, patient, logged=False, arch=arch)
        if "ext2cut: mounted read-only" not in said:
            raise Failed("%s: the check did not stop at the damage" % image)
        print("  %s: mounted read-only" % image)


def room(name, changes, jobs, kills):
    """The most MiB that the directory of case `name` takes. A case of a load
    has its volume as it was before the load and after it, one more for what a
    failure keeps, and for each of the replay's `jobs` processes one, beside
    those a guest mounts at once when each cut is mounted. A case of volumes
    kept beside this script has two of each."""
    if name in RENAMES:
        return 2 * VOLUME_MIB * len(STOPPED + DAMAGED) + LOG_MIB
    if name in IMAGES:
        return 2 * VOLUME_MIB + LOG_MIB
    _, own, always = CASES[name]
    each = 1 + (replay.MOUNTS if (kills or always) == "every" else 0)
    return dict(dict(SHAPE, **own), **changes)["mib"] * (3 + jobs * each) + LOG_MIB


def free():
    """The MiB that may still be written in replay.py's MEMORY: what its file
    system has left, or what the host's memory has, when that is less."""
    left = os.statvfs(replay.MEMORY)
    with open("/proc/meminfo") as f:
        available = int(re.search(r"^MemAvailable:\s+(\d+) kB$", f.read(), re.M).group(1))
    return min(left.f_bavail * left.f_frsize >> 20, available >> 10)


def copy_data(source, target):
    """Copy the file `source` to `target` as shutil.copy2 does, with its holes
    left out: a volume of 20 TiB holds some hundred MiB, and its zeros would
    fill any disk."""
    with open(source, "rb") as src, open(target, "wb") as dst:
        size = os.fstat(src.fileno()).st_size
        dst.truncate(size)
        at = 0
        while at < size:
            try:
                at = os.lseek(src.fileno(), at, os.SEEK_DATA)
            except OSError as why:
                if why.errno != errno.ENXIO:
                    raise
                break
            end = os.lseek(src.fileno(), at, os.SEEK_HOLE)
            src.seek(at)
            dst.seek(at)
            while at < end:
                data = src.read(min(end - at, 1 << 20))
                if not data:
                    raise OSError(errno.EIO, "a file that got shorter", source)
                dst.write(data)
                at += len(data)
    shutil.copystat(source, target)
    return target


def keep_work(name, work, scratch):
    """Move `work`, the directory of case `name`, to a directory of `scratch`
    and print its name there; the volumes of the replay's processes, which one
    that was stopped leaves, go. A directory that `scratch` has no room for
    stays where it is."""
    kept = tempfile.mkdtemp(prefix="rach2-ext2cut-%s." % name, dir=scratch)
    try:
        shutil.copytree(work, kept, dirs_exist_ok=True, copy_function=copy_data,
                        ignore=shutil.ignore_patterns("cut.*.img", "mount.*.img"))
        shutil.rmtree(work)
    except OSError as why:
        print("ext2cut: %s: cannot move %s: %s" % (name, work, why))
        shutil.rmtree(kept, ignore_errors=True)
        kept = work
    print("ext2cut: %s: kept %s" % (name, kept), flush=True)


def main(argv):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    keep = patient = False
    kernel = None
    seed = 6315
    more = ""
    changes = {}
    jobs = 4
    kills = False
    arch = "x86_64"
    args = list(argv)
    while args and args[0].startswith("--"):
        opt = args.pop(0)
        if opt == "--list":
            print("\n".join(list(CASES) + list(IMAGES) + list(RENAMES)))
            return 0
        if opt == "--keep":
            keep = True
        elif opt == "--patient":
            patient = True
        elif opt == "--kernel":
            kernel = os.path.abspath(args.pop(0))
        elif opt == "--seed":
            seed = int(args.pop(0))
        elif opt == "--words":
            more += " " + args.pop(0)
        elif opt == "--jobs":
            jobs = int(args.pop(0))
        elif opt == "--kills":
            kills = True
        elif opt == "--arch":
            arch = args.pop(0)
            if arch not in ARCHES:
                args = []
                break
        elif opt == "--shape":
            key, _, value = args.pop(0).partition("=")
            if key not in SHAPE:
                args = []
                break
            changes[key] = value if isinstance(SHAPE[key], str) else int(value)
        else:
            args = []
            break
    if not args or any(a not in CASES and a not in IMAGES and a not in RENAMES for a in args):
        print("usage: check.py [--keep] [--patient] [--kernel FILE] [--seed S] [--jobs N]\n"
              "           [--kills] [--words WORDS] [--shape KEY=VALUE] [--arch ARCH] CASE ...",
              file=sys.stderr)
        return 2
    for name in args:
        build = ARCHES[RENAMES.get(name, arch)][0]
        for path in (kernel or os.path.join(REPO, build, "rach2/kernel"),
                     os.path.join(REPO, build, "images/ext2cut-test.krffs")):
            if not os.path.isfile(path):
                print("ext2cut: %s: fail: %s is not built" % (name, path))
                return 1
    scratch = os.environ.get("TMPDIR") or os.path.join(REPO, "build/tmp")
    os.makedirs(scratch, exist_ok=True)
    memory = os.path.isdir(replay.MEMORY)
    status = 0
    for name in args:
        if memory and free() < room(name, changes, jobs, kills):
            print("ext2cut: %s: fail: %s has room for %d MiB and the case may take %d"
                  % (name, replay.MEMORY, free(), room(name, changes, jobs, kills)), flush=True)
            status = 1
            continue
        # A name that `stems` of tools/flow/lib.sh finds, so that the sweep
        # removes what a killed run leaves.
        work = tempfile.mkdtemp(prefix="rach2-ext2cut.",
                                dir=replay.MEMORY if memory else scratch)
        try:
            built = kernel or os.path.join(REPO, ARCHES[RENAMES.get(name, arch)][0],
                                           "rach2/kernel")
            if name in RENAMES:
                run_rename_case(name, work, built, patient)
            elif name in IMAGES:
                run_image_case(name, work, built, patient, arch)
            else:
                run_case(name, work, built, seed, patient, more, changes, jobs, kills, arch)
        except (Failed, OSError, subprocess.CalledProcessError) as why:
            keep_work(name, work, scratch)
            print("ext2cut: %s: fail: %s" % (name, why), flush=True)
            status = 1
            continue
        except BaseException:
            keep_work(name, work, scratch)
            raise
        if keep:
            keep_work(name, work, scratch)
        else:
            shutil.rmtree(work)
        print("ext2cut: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    replay.refuse_uring()
    sys.exit(main(sys.argv[1:]))
