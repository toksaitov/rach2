#!/usr/bin/env python3
"""run.py: show what one write that the disk refuses costs, on kernels in turn.

Usage: python3 -I run.py [--out DIR] NAME=ARCH:KERNEL ... [NAME=linux:DIR]

Each NAME gets three guests at once with refused.c as process 1 and disks that
refuse.c spoils: one goes through those that refuse data, one does the same and
is killed before it unmounts, as a loss of power would end it, whose disks a
fourth guest then looks at, and one goes through those that must stop. ARCH is
i686 or x86_64, and DIR has the Linux that ../../../tests/system/ext4/mklinux.sh
makes. The table has a line for each answer and a column for each NAME; a name
that begins with `after` is judged too, by EXPECT and by e2fsck, and the status
is 0 when each of these is as it should be.

TREE names a built tree for its musl and its KRFFS tools, and this one unless
set. The disks, the consoles and what refused.c said go into a directory of
TMPDIR, best on a tmpfs, or stay in DIR. It takes some 20 s.
"""
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
TREE = os.environ.get("TREE", REPO)
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "tests/system"))
import guest_limit  # noqa: E402

DATA = ["ext2-data", "ext3-data", "ext4-data"]
STOPS = ["ext2-place", "ext2-flush"] + [
    "%s-%s" % (t, what) for t in ("ext3", "ext4") for what in ("log", "place", "flush")]
DISKS = DATA + STOPS
MIB = 48
LIMIT = 90
GCC = {"i686": ("i686-elf-gcc", "-m32", "vendor/musl/install"),
       "x86_64": ("x86_64-elf-gcc", "-m64", "build/x86_64/vendor-work/musl/install")}
QEMU = {"i686": "qemu-system-i386", "x86_64": "qemu-system-x86_64", "linux": "qemu-system-x86_64"}

# What the kernel with the repair answers, a pattern for the whole of it: first
# for every disk that refuses data, then for those of one type, then the rest.
WHOLE = "n{16}"
EXPECT = [
    (r"-data$", r"^(its fsync|fsync by another descriptor|syncfs|fsync after the flusher|"
                r"syncfs after the close|fsync of the file opened again|msync of a mapping|"
                r"fsync of the mapped file by another descriptor|O_DIRECT write)$", "EIO"),
    (r"-data$", r"next|^(write|its close|its write|the size|a new file|the fsync|O_DIRECT write of|"
                r"unmount|mount)", "0"),
    (r"-data$", r"^(beside|later) holds", WHOLE),
    (r"-data$", r"^over holds, after the (unmount|cut)", r"n{5}wn{10}"),
    (r"-data$", r"^over holds", r"n{5}[wR]n{5}[nwR]n{4}"),
    (r"-data$", r"^(new|closed) holds", r"n{5}\.n{10}"),
    (r"-data$", r"^mapped holds, before", r"n{5}[.R]n{10}"),
    (r"-data$", r"^mapped holds, after", r"n{5}\.n{10}"),
    (r"-(log|place|flush)$", r"^a new file after it$", "EROFS"),
]


def run(argv, **how):
    """Run a tool and return what it says; its failure ends the script."""
    return subprocess.run(argv, check=True, stdout=subprocess.PIPE, text=True, **how).stdout


def program(work, arch):
    """The root image of our guests with refused.c for `arch`."""
    out = os.path.join(work, "refused-" + arch)
    gcc, bits, musl = GCC[arch]
    lib = os.path.join(TREE, musl, "lib")
    run([gcc, bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O1", "-w", "-isystem",
         os.path.join(TREE, musl, "include"), "-Wl,-z,max-page-size=0x1000", "-o", out,
         lib + "/crt1.o", lib + "/crti.o", os.path.join(HERE, "refused.c"), lib + "/libc.a",
         run([gcc, bits, "-print-libgcc-file-name"]).strip(), lib + "/crtn.o"])
    with open(out + ".list", "w", encoding="ascii") as f:
        f.write("dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n" % out)
    with open(out + ".root", "wb") as f:
        f.truncate(4 << 20)
    tools = os.path.join(TREE, "build/krffs")
    run([tools + "/mkfs.krffs", out + ".root"])
    run([tools + "/stageimage.krffs", out + ".list", out + ".root"],
        env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"))
    return out


def volumes(work):
    """Make each disk of DISKS once and return the bytes of their journals."""
    logs = []
    for disk in DISKS:
        path = os.path.join(work, disk)
        with open(path, "wb") as f:
            f.truncate(MIB << 20)
        run(["mke2fs", "-q", "-F", "-t", disk[:4], "-b", "4096", "-E", "root_owner=0:0", path])
        if not disk.startswith("ext2"):
            text = run(["debugfs", "-R", "stat <8>", path], stderr=subprocess.DEVNULL)
            text = text[re.search("BLOCKS|EXTENTS", text).start():]
            at = [int(x) for run_ in re.findall(r"\):(\d+)(?:-(\d+))?", text) for x in run_ if x]
            logs.append("%s=%d-%d" % (disk, min(at) * 4096, (max(at) + 1) * 4096))
    return ",".join(logs)


class Machine:
    """A guest of `arch` on the disks `disks` in the directory `at`."""

    def __init__(self, work, at, arch, kernel, disks, words, logs):
        self.console = os.path.join(at, "console" + ("-look" if "look" in words else ""))
        argv = [QEMU[arch], "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", "4", "-m", "512",
                "-display", "none", "-no-reboot", "-serial", "file:" + self.console]
        words = "console=ttyS0 %s rf.disks=%s" % (words, ",".join(disks))
        if arch == "linux":
            argv += ["-kernel", kernel + "/vmlinuz", "-initrd", os.path.join(work, "linux.cpio"),
                     "-append", "quiet loglevel=1 panic=-1 " + words]
        else:
            argv += ["-kernel", kernel, "-initrd", os.path.join(work, "refused-%s.root" % arch),
                     "-append", words]
        for disk in disks:
            argv += ["-drive", "file=%s,format=raw,if=virtio,cache=writeback,aio=threads,"
                     "werror=report" % os.path.join(at, disk)]
        env = dict(os.environ, LD_PRELOAD=os.path.join(work, "refuse.so"), REFUSE_LOG=logs)
        self.qemu = guest_limit.start(argv, stdin=subprocess.DEVNULL, env=env)

    def said(self):
        """What the console has so far."""
        if not os.path.exists(self.console):
            return ""
        with open(self.console, encoding="latin-1") as f:
            return f.read().replace("\r", "")

    def end(self, mark=None):
        """Wait for the guest's end, or kill it once it has said `mark`."""
        until = time.monotonic() + LIMIT
        while self.qemu.poll() is None:
            if mark and mark in self.said():
                self.qemu.send_signal(signal.SIGKILL)
                self.qemu.wait()
            elif time.monotonic() > until:
                print("run: a guest stands: %s"
                      % guest_limit.stopped(self.qemu, self.console + ".stopped"))
                self.qemu.kill()
                self.qemu.wait()
            time.sleep(0.05)
        return self.said()


def answers(said, into):
    """The lines of refused.c in `said`, as (disk, what) and the answer."""
    for line in said.split("\n"):
        got = re.search(r"refused: (\S+): (.*): (.*)$", line)
        if got and got.group(1) != "all":
            into[got.group(1), got.group(2)] = got.group(3)
        elif re.search(r"panic:|BUG|cannot go on", line):
            into["-", line[:100]] = "!"


def turn(work, name, arch, kernel, logs, results):
    """The guests of one NAME."""
    guests = []
    into = results[name] = {}
    for kind, disks in (("whole", DATA), ("cut", DATA), ("stops", STOPS)):
        at = os.path.join(work, name, kind)
        os.makedirs(at)
        for disk in disks:
            run(["cp", "--sparse=always", os.path.join(work, disk), at])
        guests.append(Machine(work, at, arch, kernel, disks, "rf.cut=%d" % (kind == "cut"), logs))
    said = guests[1].end("ready for the cut")
    answers(guests[0].end(), into)
    answers(guests[2].end(), into)
    again = {}
    answers(said, again)
    for key, value in again.items():
        if into.get(key) != value:
            into[key[0], key[1] + " (cut run)"] = value
    at = os.path.join(work, name, "cut")
    answers(Machine(work, at, arch, kernel, DATA, "rf.look=1", logs).end(), into)
    for kind in ("whole", "cut"):
        for disk in DATA:
            done = subprocess.run(["e2fsck", "-fn", os.path.join(work, name, kind, disk)],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
            into[disk, "e2fsck, " + kind] = str(done.returncode)
            with open(os.path.join(work, name, kind, disk + ".fsck"), "wb") as f:
                f.write(done.stdout)


def judge(name, into):
    """The number of answers of `name` that are not as EXPECT has them."""
    bad = 0
    for (disk, what), value in sorted(into.items()):
        plain = what.replace(" (cut run)", "")
        want = next((w for d, p, w in EXPECT if re.search(d, disk) and re.search(p, plain)), None)
        want = "0" if what.startswith("e2fsck") else want
        if disk == "-" or (want and not re.fullmatch(want, value)):
            print("run: %s: %s: %s: %s, where it should be %s" % (name, disk, what, value, want))
            bad += 1
    if len(into) < 100:
        print("run: %s: only %d answers" % (name, len(into)))
        bad += 1
    return bad


def main(args):
    """Run the guests that `args` name."""
    keep = None
    if args[:1] == ["--out"]:
        keep, args = args[1], args[2:]
    if not args or any(not re.fullmatch(r"[^=]+=(i686|x86_64|linux):.+", a) for a in args):
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    asked = [re.fullmatch(r"([^=]+)=([^:]+):(.+)", a).groups() for a in args]
    work = tempfile.mkdtemp(prefix="refused.", dir=os.environ.get("TMPDIR", "/tmp"))
    try:
        run(["cc", "-shared", "-fPIC", "-O1", "-o", work + "/refuse.so", HERE + "/refuse.c", "-ldl"])
        for arch in ("i686", "x86_64"):
            program(work, arch)
        if any(arch == "linux" for _, arch, _ in asked):
            cpio(work)
        logs = volumes(work)
        results = {}
        turns = [threading.Thread(target=turn, args=(work, *a, logs, results)) for a in asked]
        guest_limit.refuse_uring()
        for t in turns:
            t.start()
        for t in turns:
            t.join()
        names = [a[0] for a in asked]
        table(names, results)
        return 1 if sum(judge(n, results[n]) for n in names if n.startswith("after")) else 0
    finally:
        if keep:
            shutil.copytree(work, keep, dirs_exist_ok=True)
        shutil.rmtree(work)


def cpio(work):
    """The initramfs of the Linux guest: refused.c and the disks' module, which
    the one of the ext4 suite has."""
    module = os.path.join(work, "virtio_blk.ko")
    root = os.path.join(TREE, "build/x86_64/ext4/linux/initrd")
    with open(root, "rb") as f:
        data = f.read()
    head = re.search(rb"070701[0-9A-Fa-f]{104}virtio_blk\.ko\0", data)
    size = int(data[head.start() + 54:head.start() + 62], 16)
    start = (head.end() + 3) & ~3
    with open(module, "wb") as f:
        f.write(data[start:start + size])
    with open(work + "/linux.list", "w", encoding="ascii") as f:
        f.write("f\t755\tinit\t%s/refused-x86_64\nf\t644\tvirtio_blk.ko\t%s\n" % (work, module))
    run([os.path.join(TREE, "build/tools/wifi/mkcpio"), work + "/linux.cpio", work + "/linux.list"])


def table(names, results):
    """Print a line for each answer, with a column for each of `names`."""
    keys = []
    for name in names:
        for key in results[name]:
            if key not in keys:
                keys.append(key)
    keys.sort(key=lambda k: DISKS.index(k[0]) if k[0] in DISKS else -1)
    for key in keys:
        print("%-11s%-48s%s" % (key[0], key[1], " ".join(
            "%-17s" % results[n].get(key, "-") for n in names)))
    print("%-59s%s" % ("", " ".join("%-17s" % n for n in names)))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
