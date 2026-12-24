#!/usr/bin/env python3
"""check.py: run a case of the ext4 suite: power cuts under a writer of ext3
or ext4, each replayed three ways and judged.

A case boots Linux, or Rach2 when its name begins with `rach2-`, with the
program of the ext2cut suite as process 1 and a fresh volume of 64 MiB behind QEMU's
blklogwrites driver, which logs each write and each flush. The program runs
one of its loads, names on the console what it has synced and what it is about
to change, unmounts the volume and powers off. e2fsck -fn must then find the
volume clean, and cuts.py cuts the log and judges each cut.

The volumes have the features that mke2fs gives ext3 and ext4 by default, with
blocks of 4 KiB, inodes of 256 bytes and a journal of 1024 blocks, the
smallest, so that a load of a few seconds fills it and goes round it.

Usage: python3 -I tests/system/ext4/check.py --list
       python3 -I tests/system/ext4/check.py [--keep] [--patient]
           [--kernel FILE] [--guest DIR] [--seed S] [--jobs N] [--cuts N]
           [--replay PROGRAM] [--fault FAULT] [--words WORDS] CASE ...

A case is FS-LOAD, as ext4-runtime; or FS-faults, which shows that the judge
finds each of the faults that journal.py and cuts.py can build in: the log of
the load that forces a fault must pass without it and fail with it; or
FS-turns, FS being ext2 too, in which Linux and Rach2 write one volume TURNS
times each, one after the other: each checks what is there before it changes
it, and after each the host reads every file and e2fsck -fn is clean. A name
without its file system, as runtime or rach2-runtime, is the case on ext3 and
then on ext4. A case works in a directory of the host's
memory, /dev/shm, as ../ext2cut/check.py does; `room` says how much it may
take, and a case for which the memory has no room fails before it starts.
Each case prints `ext4: CASE: pass` or `ext4: CASE: fail: WHY`, and the status
is 0 when all passed. The directory of a failed case is moved to TMPDIR and
kept, with the log, the volumes, the notes and the console, from which
`cuts.py --seed S DIR` cuts again.

A load is cut at up to 1000 points, `runtime` at 6000, or at --cuts of them.
--replay names the program that replays each cut beside e2fsprogs, in place of
Rach2's own, the host test of its replay; `model` is the model of journal.py,
in which the faults are built.

It needs `make ARCH=x86_64 build/x86_64/ext4/linux/initrd
build/x86_64/ext4/replay`, and where Rach2 writes Rach2's kernel, or that of
--kernel, and the image of the ext2cut suite.
"""

import os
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
import replay  # noqa: E402  pylint: disable=wrong-import-position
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
# The guest, its volume and the most cuts, as a case changes them. A `strict`
# case asks that a file's data come before its size, synced or not, as Rach2's
# driver has it: Linux's ext4 then mounts with STRICT, since by default it
# chooses a file's blocks late and its commit does not wait for them. The free
# blocks of an `old` case's volume hold OLD, the bytes of files long gone,
# which no file may show.
SHAPE = {"memory": 256, "cpus": 2, "mib": VOLUME_MIB, "git": 0, "strict": 0, "old": 0,
         "cuts": 1000}
STRICT = "nodelalloc,dioread_lock"
OLD = (b"the bytes of a file that was removed long ago\n" * 90)[:4096]

# Each load: the kernel's words for it and its shape where it differs from
# SHAPE. A case is one of them on ext3 or on ext4.
LOADS = {
    "tree": ("cut.n=1000 cut.rounds=2 cut.every=50", {}),
    "moves": ("cut.moves=180", {}),
    "places": ("cut.places=600", {}),
    "closed": ("cut.closed=192", {}),
    "runtime": ("cut.runtime=4", {"cuts": 6000}),
    "again": ("cut.again=40", {}),
    "saves": ("cut.saves=300", {"strict": 1}),
    "ops": ("cut.load=ops cut.procs=4 cut.ops=300 cut.fill0=300 cut.fill1=600", {}),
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
}
# The loads that force the faults of `faults`, each with those it forces.
FAULTY = {"revoke": ("revoke",), "full": ("commit", "flush1", "flush2")}
# How often each system writes in FS-turns, and the files a turn of forced.c
# makes.
TURNS, EACH = 5, 240
# The most cuts of a volume with a fault built in, which some dozen show.
FAULT_CUTS = 300
# The volumes a process of cuts.py has at once: the cut, its three replays and
# the end of one that is cut; and those that wait for Linux, its MOUNTS.
VOLUMES, WAITING = 5, 8
LINUX = "build/x86_64/ext4/linux"
REPLAY = "build/x86_64/ext4/replay"
RACH2 = ("build/x86_64/rach2/kernel", "build/x86_64/images/ext2cut-test.krffs")


def make_volume(path, fs, shape):
    """Make at `path` the volume a case of `fs` and `shape` starts from. An
    inode of ext2 has no room for attributes, which Rach2's ext2 keeps in
    blocks alone."""
    ext2cut.run(["mke2fs", "-q", "-F", "-t", fs, "-b", "4096", "-I",
                 "128" if fs == "ext2" else "256", "-U", UUID, "-O",
                 FEATURES[fs]] + (["-J", "size=4"] if fs != "ext2" else []) + ["-E",
                 "hash_seed=%s,root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0" % UUID,
                 "-m", "0", path, "%dM" % shape["mib"]])
    if shape["old"]:
        free = re.findall(r"^  Free blocks: (.*)$", ext2cut.run(["dumpe2fs", path]), re.M)
        with open(path, "r+b") as f:
            for part in re.findall(r"\d+(?:-\d+)?", " ".join(free)):
                first, _, last = part.partition("-")
                f.seek(int(first) * len(OLD))
                f.write(OLD * (int(last or first) - int(first) + 1))


def boot(work, how, writer, words, shape):
    """Boot the load on the system `writer` with the volume of `work` behind
    its log; return what it said. QEMU joins no neighbouring writes, so that
    the log has each as the guest sent it."""
    disk, log = os.path.join(work, "disk.img"), os.path.join(work, "log")
    open(log, "wb").close()
    argv = ["qemu-system-x86_64", "-accel", ext2cut.accel(), "-cpu", "max", "-m",
            str(shape["memory"]), "-smp", str(shape["cpus"]), "-nodefaults", "-display", "none",
            "-no-reboot", "-serial", "stdio", "-monitor", "none", "-kernel", how[writer][0],
            "-initrd", how[writer][1], "-append", "console=ttyS0 panic=-1 " + words,
            "-blockdev", "driver=file,filename=%s,node-name=disk" % disk,
            "-blockdev", "driver=file,filename=%s,node-name=log" % log,
            "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,node-name=cut",
            "-device", "virtio-blk-pci,drive=cut,request-merging=off"]
    if shape["git"]:
        argv += ["-drive", "file=%s,format=raw,if=none,id=git,readonly=on"
                 % os.path.join(work, "git.img"), "-device", "virtio-blk-pci,drive=git"]
    return ext2cut.talk(work, argv, how["patient"])


def parts(name):
    """The system that writes in case `name`, its file system and its load."""
    writer = "rach2" if name.startswith("rach2-") else "linux"
    fs, load = name[len("rach2-") if writer == "rach2" else 0:].split("-", 1)
    return writer, fs, load


def record(name, work, how):
    """Make the volume of case `name` in `work` and run its load on it."""
    writer, fs, load = parts(name)
    words, own = LOADS[load]
    shape = dict(SHAPE, **own)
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
    asked = re.search(r"\bcut\.load=(\S+)", words)
    if asked and "ext2cut: load " + asked.group(1) not in said:
        raise Failed("the guest did not run the load %s: its image is older than the case"
                     % asked.group(1))
    ext2cut.run(["e2fsck", "-fn", os.path.join(work, "disk.img")])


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
        argv += ["--linux", os.path.join(how["guest"], "vmlinuz"),
                 os.path.join(how["guest"], "initrd")]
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


def run_faults(name, work, how):
    """Run the case `name` of the built-in faults in the directory `work`;
    raise Failed when one is not found."""
    for load, faults in FAULTY.items():
        part = os.path.join(work, load)
        os.mkdir(part)
        record(name[:-len("faults")] + load, part, how)
        for fault in (None,) + faults:
            cuts = budget(load, how)
            status, last = judge(part, how, min(cuts, FAULT_CUTS) if fault else cuts, fault)
            if fault is None and status != 0:
                raise Failed("%s, with no fault: %s" % (load, last))
            if fault is not None and status != 1:
                raise Failed("the fault %s was not found: %s" % (fault, last))
            if fault is not None:
                print("  ext4: found: %s, by the load %s" % (fault, load), flush=True)
        shutil.rmtree(part)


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
        ext2cut.run(["e2fsck", "-fn", disk])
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


def run_case(name, work, how):
    """Run case `name` in the directory `work`; raise Failed on a fault."""
    if name.endswith("-faults"):
        run_faults(name, work, how)
        return
    if name.endswith("-turns"):
        run_turns(name, work, how)
        return
    record(name, work, how)
    status, last = judge(work, how, budget(parts(name)[2], how), how["fault"])
    if status != 0:
        raise Failed(re.sub(r"^cuts: (fail: )?", "", last))


def budget(load, how):
    """The most cuts of `load`: those that --cuts asks for, or its own."""
    return how["cuts"] or dict(SHAPE, **LOADS[load][1])["cuts"]


def room(name, jobs):
    """The most MiB the directory of case `name` takes: the volume before the
    load and after it and one for what a failure keeps, the log, and for each
    of the `jobs` processes the VOLUMES it works on and those that wait for
    Linux."""
    mib = dict(SHAPE, **LOADS.get(parts(name)[2], ("", {}))[1])["mib"]
    return mib * 3 + ext2cut.LOG_MIB + jobs * mib * (VOLUMES + WAITING)


def names():
    """Every case, in order."""
    own = ["%s-%s" % (fs, load) for load in list(LOADS) + ["faults"] for fs in ("ext3", "ext4")]
    return own + ["%s-turns" % fs for fs in FEATURES] + ["rach2-" + name for name in own]


def members(name):
    """The cases that `name` stands for: itself, or itself on ext3 and on
    ext4; none for a name that is no case's."""
    ours = "rach2-" if name.startswith("rach2-") else ""
    both = ["%s%s-%s" % (ours, fs, name[len(ours):]) for fs in ("ext3", "ext4")]
    return [n for n in ([name] if name in names() else both) if n in names()]


def main(argv):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    how = {"kernel": None, "guest": os.path.join(REPO, LINUX), "seed": 6988,
           "jobs": 4, "cuts": None, "replay": os.path.join(REPO, REPLAY),
           "fault": None, "words": "", "patient": False}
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
        elif opt in ("kernel", "guest", "replay", "fault") and args:
            how[opt] = args.pop(0)
        else:
            args = []
    if not args or not all(members(a) for a in args):
        print("usage: check.py [--keep] [--patient] [--kernel FILE] [--guest DIR] [--seed S]\n"
              "                [--jobs N] [--cuts N] [--replay PROGRAM] [--fault FAULT]\n"
              "                [--words WORDS] CASE ...", file=sys.stderr)
        return 2
    how["linux"] = [os.path.join(how["guest"], n) for n in ("vmlinuz", "initrd")]
    how["rach2"] = [how["kernel"] or os.path.join(REPO, RACH2[0]), os.path.join(REPO, RACH2[1])]
    ours = any(a.startswith("rach2-") or a.endswith("turns") for a in args)
    for path in how["linux"] + (how["rach2"] if ours else []) \
            + ([how["replay"]] if how["replay"] != "model" else []):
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
