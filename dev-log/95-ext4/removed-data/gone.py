"""gone.py: whether a cut of the power leaves a file with other bytes than its
own while files are made, replaced and removed beside the syncs of a volume.

    gone.py build OUT TREE              the roots, with the musl and tools of TREE
    gone.py run OUT TAG BITS WORDS      one guest of gone.c on OUT/k/TAG.BITS

QEMU's blklogwrites driver logs the writes and flushes of the disk, which writes
RATE bytes a second, 16 MiB unless set, so that a commit is long enough for
files that it names to be removed meanwhile. The volume, of 24 MiB so that freed blocks
are soon wanted again, is made as a cut would leave it at each flush: with all
that was written before it, and with a part besides, drawn by chance, of what
was written until the next. e2fsck replays its journal, and every file that has a
name must hold its own bytes in each sector below its size. The words `g.block=N`
set the size of the volume's blocks, 4096 unless given. With `g.cut=1` files
that have a name are cut too, and one whose number leaves 4 at 11 may have a
hole, sectors of zeros behind its first. The last line counts the bytes that the
disk was given, which `g.rounds=N` makes a measure of the data of blocks cut
off."""
import concurrent.futures as cf
import os
import random
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(TOP, "tests/system/ext2cut"))
sys.path.insert(0, os.path.join(TOP, "tests/system"))
SIZE = 24 << 20


def build(out, tree):
    os.makedirs(out + "/r", exist_ok=True)
    for bits, cc, musl in (("64", "x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install"),
                           ("32", "i686-elf-gcc", "vendor/musl/install")):
        lib, o = "%s/%s/lib/" % (tree, musl), "%s/r/gone-%s" % (out, bits)
        gcc = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
        subprocess.run([cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2",
                        "-Wall", "-Wno-unused-result", "-isystem", "%s/%s/include" % (tree, musl),
                        "-Wl,-z,max-page-size=0x1000", "-o", o, lib + "crt1.o", lib + "crti.o",
                        HERE + "/gone.c", lib + "libc.a", gcc, lib + "crtn.o"], check=True)
        with open(o + ".list", "w") as f:
            f.write("dir 0755 /sbin\ndir 0755 /a\nfile 0755 /sbin/init %s\n" % o)
        with open(o + ".root", "wb") as f:
            f.truncate(4 << 20)
        quiet = dict(stdout=subprocess.DEVNULL, check=True)
        subprocess.run([tree + "/build/krffs/mkfs.krffs", o + ".root"], **quiet)
        subprocess.run([tree + "/build/krffs/stageimage.krffs", o + ".list", o + ".root"],
                       env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **quiet)


def boot(out, tag, bits, words, work):
    import guest_limit
    open(work + "/log", "wb").close()
    q = "qemu-system-x86_64" if bits == "64" else "qemu-system-i386"
    argv = [q, "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", "4", "-m", "512",
            "-kernel", "%s/k/%s.%s" % (out, tag, bits), "-initrd", "%s/r/gone-%s.root" % (out, bits),
            "-append", "rach2.loglevel=4 " + words, "-display", "none", "-vga", "none", "-no-reboot",
            "-serial", "file:%s/console" % work,
            "-object", "throttle-group,id=slow,x-bps-write=%s" % os.environ.get("RATE", 16 << 20),
            "-blockdev", "driver=file,filename=%s/vol,node-name=disk" % work,
            "-blockdev", "driver=file,filename=%s/log,node-name=log" % work,
            "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,node-name=cut",
            "-blockdev", "driver=throttle,throttle-group=slow,file=cut,node-name=slowed",
            "-device", "virtio-blk-pci,drive=slowed,request-merging=off"]
    p = guest_limit.start(argv, stdin=subprocess.DEVNULL)
    try:
        p.wait(60)
    except subprocess.TimeoutExpired:
        p.kill()
        print("the guest did not end in 60 s")
    with open(work + "/console", errors="replace") as f:
        said = f.read().replace("\r", "").splitlines()
    told = [s for s in said if re.match(r"GONE |.*(panic|BUG|lockdep:)", s)]
    for s in told[:3] + told[3:][-2:]:
        print("  " + s)
    return len([s for s in told if "GONE BAD" in s])


def foreign(path, holes):
    """What the file at `path` holds that is not its own, or None; with `holes`
    a file that may have one may have sectors of zeros."""
    with open(path, "rb") as f:
        b = f.read()
    own = None
    for at in range(0, len(b) - 511, 512):
        magic, number, sector = struct.unpack_from("<III", b, at)
        own = number if own is None else own
        if holes and own % 11 == 4 and at and not any(b[at:at + 512]):
            continue
        if magic != 0x454E4F47 or number != own or sector != at // 512:
            return "sector %d of %d is %s" % (at // 512, len(b) // 512, "sector %d of file %x" % (
                sector, number) if magic == 0x454E4F47 else "0" if not any(b[at:at + 512]) else "old")
    return None


def judge(work, name, vol, holes):
    at = "%s/%s" % (work, name)
    os.mkdir(at)
    try:
        with open(at + "/vol", "wb") as f:
            f.write(vol)
        r = subprocess.run(["/usr/sbin/e2fsck", "-fp", at + "/vol"], capture_output=True, text=True)
        if r.returncode > 1:
            return ["e2fsck: " + r.stdout[-200:]], 0
        os.mkdir(at + "/t")
        subprocess.run(["/usr/sbin/debugfs", "-R", "rdump / %s/t" % at, at + "/vol"],
                       capture_output=True, check=True)
        files = [f for f in sorted(os.listdir(at + "/t")) if f != "lost+found"]
        wrong = [(f, foreign("%s/t/%s" % (at, f), holes)) for f in files]
        return ["%s: %s" % x for x in wrong if x[1]], len(files)
    finally:
        shutil.rmtree(at)


def run(out, tag, bits, words):
    import replay
    fs, block = re.search(r"g\.fs=(\w+)", words), re.search(r"g\.block=(\d+)", words)
    work = "%s/r/gone-%s-%s-%d" % (out, tag, bits, os.getpid())
    os.makedirs(work)
    print("== %s, %s bits: %s" % (tag, bits, words), flush=True)
    try:
        with open(work + "/vol", "wb") as f:
            f.truncate(SIZE)
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", fs.group(1) if fs else "ext4", "-b",
                        block.group(1) if block else "4096", "-J", "size=4", "-F", work + "/vol"],
                       check=True)
        with open(work + "/vol", "rb") as f:
            vol = bytearray(f.read())
        guest_bad = boot(out, tag, bits, words, work)
        entries, log = replay.parse(work + "/log")
        chance, jobs, waiting, holes = random.Random(7287), [], [], "g.cut=1" in words

        def put(to, e):
            to[e.disk:e.disk + e.length] = log[e.data:e.data + e.length] if e.data else bytes(e.length)

        with cf.ThreadPoolExecutor(8) as pool:
            for e in entries:
                if not e.flush:
                    waiting.append(e)
                    continue
                n = len(jobs)
                if waiting and n:
                    part = bytearray(vol)
                    for w in waiting:
                        if chance.random() < 0.5:
                            put(part, w)
                    jobs.append(pool.submit(judge, work, "part-%d" % n, bytes(part), holes))
                for w in waiting:
                    put(vol, w)
                waiting = []
                jobs.append(pool.submit(judge, work, "cut-%d" % n, bytes(vol), holes))
                if len(jobs) > 16:
                    jobs[-16].result()
            done = [j.result() for j in jobs]
        bad = [w for w, _ in done if w]
        print("  %d cuts of %d files, %d bad; %d lines of the guest; %d KiB to the disk" % (
            len(done), sum(n for _, n in done), len(bad), guest_bad,
            sum(e.length for e in entries if not e.flush) >> 10))
        for w in bad[:2]:
            print("    " + "; ".join(w[:3]))
    finally:
        shutil.rmtree(work)


if sys.argv[1] == "build":
    build(os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3]))
else:
    run(os.path.abspath(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5])
