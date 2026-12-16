#!/usr/bin/env python3
"""check.py: run a case of the ext2cut suite, ext2's order of writes through
power cuts that lose what the disk had not flushed.

A case boots Rach2 with a RAM root whose process 1 is load.c and a fresh ext2
volume of the installed root's features as its only disk, behind QEMU's
blklogwrites driver, which logs each write and each flush the guest sends the
disk. The load makes and removes many directories with a small file each,
syncs some and says so on the console, and in the case `mix` runs a loop of
temporary files beside them. Each time the guest names a synced file, and
before it removes one, which waits for the host's answer, this script notes
how far the log had come, so that replay.py knows when each file must be on
the disk. The guest unmounts the volume and powers off; e2fsck -fn must then
find the volume clean, and replay.py judges the cuts.

Usage: python3 -I tests/system/ext2cut/check.py --list
       python3 -I tests/system/ext2cut/check.py [--keep] [--patient]
           [--kernel FILE] [--seed S] CASE ...

The cases run in order; `--list` names them. Each prints `ext2cut: CASE:
pass` or `ext2cut: CASE: fail: WHY`, and the status is 0 when all passed. A
failed case's directory is kept, with the console, the log, the volume before
and after and the notes, from which `replay.py --seed S DIR` cuts again;
`--keep` keeps the others too. `--kernel` boots another kernel than the
build's. A machine that says nothing for SILENCE seconds fails its case,
unless `--patient` leaves the end of a stuck machine to whoever runs the
script.

It needs `make ARCH=x86_64 rach2 build/x86_64/images/ext2cut-test.krffs`,
qemu-system-x86_64, mke2fs and e2fsck. QEMU's accelerator is the one
RACH2_QEMU_ACCEL names, or else KVM when /dev/kvm is there and TCG when not.
"""

import os
import select
import shutil
import signal
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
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

# Each case: the kernel's arguments for the load, the guest's memory in MiB
# and its processors.
CASES = {
    "tree": ("cut.n=1000 cut.rounds=2 cut.every=50", 256, 2),
    "mix": ("cut.n=600 cut.rounds=2 cut.every=40 cut.mix", 256, 2),
}


class Failed(Exception):
    """A case's failure, with its reason."""


def accel():
    """QEMU's accelerator for this host."""
    named = os.environ.get("RACH2_QEMU_ACCEL")
    if named:
        return named
    return "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


def make_volume(path):
    """Make at `path` the volume a case starts from."""
    env = dict(os.environ, E2FSPROGS_FAKE_TIME="1700000000", LC_ALL="C")
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256", "-O", PROFILE,
                    "-U", UUID, "-E", "hash_seed=" + UUID, path, "%dM" % VOLUME_MIB],
                   env=env, check=True, stdin=subprocess.DEVNULL)


def boot(work, kernel, words, memory, cpus, patient):
    """Boot the load on the volume of `work` and keep its notes, each line
    of the guest's that names a file with the size the log had when it was
    read. Raise Failed when the load does not end with the volume
    unmounted."""
    log = os.path.join(work, "log")
    open(log, "wb").close()
    argv = ["qemu-system-x86_64", "-accel", accel(), "-cpu", "max", "-m", str(memory),
            "-smp", str(cpus), "-nodefaults", "-display", "none", "-no-reboot",
            "-serial", "stdio", "-monitor", "none", "-kernel", kernel, "-initrd", ROOT,
            "-append", "console=ttyS0 panic=-1 " + words,
            "-blockdev", "driver=file,filename=%s,node-name=disk" % os.path.join(work, "disk.img"),
            "-blockdev", "driver=file,filename=%s,node-name=log" % log,
            "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,"
                         "node-name=cut",
            "-device", "virtio-blk-pci,drive=cut"]
    console = open(os.path.join(work, "console"), "wb")
    notes = open(os.path.join(work, "notes"), "w")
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
                if word[1] in ("synced", "remove"):
                    size = os.stat(log).st_size
                    notes.write("%s %s %s %s %d\n" % (word[1], word[2], word[3], word[4], size))
                    notes.flush()
                    if word[1] == "remove":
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


def run_case(name, work, kernel, seed, patient):
    """Run case `name` in the directory `work`; raise Failed on a fault."""
    words, memory, cpus = CASES[name]
    base = os.path.join(work, "base.img")
    make_volume(base)
    shutil.copyfile(base, os.path.join(work, "disk.img"))
    boot(work, kernel, words, memory, cpus, patient)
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
            print("\n".join(CASES))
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
    if not args or any(a not in CASES for a in args):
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
