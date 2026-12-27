"""kept.py: whether all that was written before a syncfs or an msync is on the
disk when the call returns, by a cut of the power at each return.

    kept.py build OUT TREE              the roots, with the musl and tools of TREE
    kept.py run OUT TAG BITS WORDS      one guest of kept.c on OUT/k/TAG.BITS

QEMU's blklogwrites driver logs the writes and flushes of the disk, and the guest
marks the disk past the cache after each call, in a volume of its own. For each mark the volume is made
as a cut would leave it at the worst: the writes that a flush followed before the
mark, and none after. e2fsck replays its journal, and debugfs reads what the
rounds of kept.c changed."""
import concurrent.futures as cf
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(TOP, "tests/system/ext2cut"))
sys.path.insert(0, os.path.join(TOP, "tests/system"))
FIRST, LENGTH = 1 << 20, 96 << 20  # of the partition with the volume
MARKS, ROOM = FIRST + LENGTH, 1 << 20  # of the one with the volume of the marks


def build(out, tree):
    os.makedirs(out + "/r", exist_ok=True)
    for bits, cc, musl in (("64", "x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install"),
                           ("32", "i686-elf-gcc", "vendor/musl/install")):
        lib, o = "%s/%s/lib/" % (tree, musl), "%s/r/kept-%s" % (out, bits)
        gcc = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
        subprocess.run([cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2",
                        "-Wall", "-Wno-unused-result", "-isystem", "%s/%s/include" % (tree, musl),
                        "-idirafter", "/usr/include", "-idirafter", "/usr/include/x86_64-linux-gnu",
                        "-Wl,-z,max-page-size=0x1000", "-o", o, lib + "crt1.o", lib + "crti.o",
                        HERE + "/kept.c", lib + "libc.a", gcc, lib + "crtn.o"], check=True)
        with open(o + ".list", "w") as f:
            f.write("dir 0755 /sbin\ndir 0755 /a\ndir 0755 /m\ndir 0755 /k\nfile 0755 /sbin/init %s\n" % o)
        with open(o + ".root", "wb") as f:
            f.truncate(4 << 20)
        quiet = dict(stdout=subprocess.DEVNULL, check=True)
        subprocess.run([tree + "/build/krffs/mkfs.krffs", o + ".root"], **quiet)
        subprocess.run([tree + "/build/krffs/stageimage.krffs", o + ".list", o + ".root"],
                       env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **quiet)
    subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-w", "-o", out + "/r/refuse.so",
                    TOP + "/dev-log/95-ext4/refused-data/refuse.c", "-ldl"], check=True)


def volume(work, fs):
    """The partition's bytes: an empty volume with the directories of the
    overlay and, in the file `inner`, a smaller volume."""
    tree, vol = work + "/tree", work + "/vol"
    for d in ("lower", "upper", "work", "mine"):
        os.makedirs(tree + "/" + d)
    with open(tree + "/inner", "wb") as f:
        f.truncate(32 << 20)
    for path, more in ((tree + "/inner", []), (vol, ["-d", tree])):
        if path == vol:
            with open(vol, "wb") as f:
                f.truncate(LENGTH)
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", fs, "-b", "4096", "-O", "^metadata_csum_seed",
                        "-E", "root_owner=0:0", "-F"] + more + [path], check=True)
    shutil.rmtree(tree)
    os.makedirs(tree)
    with open(tree + "/mark", "wb") as f:
        f.write(b"no mark yet".ljust(4096))
    with open(work + "/marks", "wb") as f:
        f.truncate(ROOM)
    subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", "ext2", "-b", "4096", "-d", tree, "-F",
                    work + "/marks"], check=True)
    with open(vol, "rb") as f, open(work + "/marks", "rb") as g:
        return f.read(), g.read()


def disk_of(path, vol, marks):
    table = bytearray(512)
    for i, (at, size) in enumerate(((FIRST, LENGTH), (MARKS, ROOM))):
        struct.pack_into("<BBBBBBBBII", table, 446 + 16 * i, 0, 0, 2, 0, 0x83, 0, 2, 0, at // 512,
                         size // 512)
    table[510:512] = b"\x55\xaa"
    with open(path, "wb") as f:
        f.write(table)
        f.seek(FIRST)
        f.write(vol + marks)
        f.truncate(MARKS + 2 * ROOM)


def boot(out, tag, bits, words, work):
    import guest_limit
    disk, log = work + "/kept-data", work + "/log"
    open(log, "wb").close()
    refuse = "k.refuse" in words
    env = dict(os.environ)
    drive = ["-drive", "file=%s,format=raw,if=virtio,cache=writeback,aio=threads,werror=report" % disk]
    if refuse:
        env["LD_PRELOAD"] = out + "/r/refuse.so"
    else:
        drive = ["-blockdev", "driver=file,filename=%s,node-name=disk" % disk,
                 "-blockdev", "driver=file,filename=%s,node-name=log" % log,
                 "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,node-name=cut",
                 "-device", "virtio-blk-pci,drive=cut,request-merging=off"]
    q = "qemu-system-x86_64" if bits == "64" else "qemu-system-i386"
    argv = [q, "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", "4", "-m", "512",
            "-kernel", "%s/k/%s.%s" % (out, tag, bits), "-initrd", "%s/r/kept-%s.root" % (out, bits),
            "-append", "rach2.loglevel=4 " + words, "-display", "none", "-vga", "none", "-no-reboot",
            "-serial", "file:%s/console" % work] + drive
    p = guest_limit.start(argv, stdin=subprocess.DEVNULL, env=env)
    try:
        p.wait(60)
    except subprocess.TimeoutExpired:
        p.kill()
        print("the guest did not end in 60 s")
    with open(work + "/console", errors="replace") as f:
        said = f.read().replace("\r", "")
    for s in said.splitlines():
        if re.match(r"KEPT |.*(panic|BUG|lockdep:)", s):
            print("  " + s)
    return log


def debugfs(path, requests):
    r = subprocess.run(["/usr/sbin/debugfs", "-f", "-", path], input="\n".join(requests) + "\n",
                       capture_output=True, text=True, errors="replace")
    return r.stdout


def judge(work, n, vol, over):
    """What is wrong with the volume `vol` at the mark of round `n`."""
    at = "%s/cut-%d" % (work, n)
    wrong = []
    os.mkdir(at)
    path = at + "/vol"
    with open(path, "wb") as f:
        f.write(vol)
    try:
        for inner in ([False, True] if over == "loop" else [False]):
            if inner:
                debugfs(path, ["dump /inner %s/inner" % at])
                path = at + "/inner"
            r = subprocess.run(["/usr/sbin/e2fsck", "-fp", path], capture_output=True, text=True)
            if r.returncode > 1:
                return ["e2fsck: " + r.stdout[-200:]]
        top = {"plain": "/mine", "loop": "/mine"}.get(over, "/upper/mine")
        names = ["again", "map"] + ["name-%d" % (i % 4) for i in range(max(1, n - 3), n + 1)]
        said = debugfs(path, ["dump %s/%s %s/%s" % (top, x, at, x) for x in names] +
                       ["stat %s/again" % top, "ea_get %s/again user.n -x" % top, "ls -p " + top])
        for x in names:
            m = n - (n - int(x[5:])) % 4 if x.startswith("name-") else n
            size = {"again": 16, "map": 1024}.get(x, 1 + m % 5) * 4096
            try:
                with open(at + "/" + x, "rb") as f:
                    b = f.read()
            except OSError:
                wrong.append("no " + x)
                continue
            step = 16 if x == "map" else 1
            if len(b) < size:
                wrong.append("%s has %d bytes of %d" % (x, len(b), size))
            for i in range(0, size // 4096, step):
                had = struct.unpack_from("<I", b.ljust(size, b"\0"), i * 4096)[0]
                if had != m:
                    wrong.append("page %d of %s is of round %d, not %d" % (i, x, had, m))
                    break
        if "Mode:  %04o" % (0o600 | n & 0o77) not in said:
            wrong.append("the mode of again")
        if struct.pack("<I", n).hex(" ") not in said:
            wrong.append("the attribute of again")
        dirs = set(re.findall(r"/(dir-\d+)/", said))
        if dirs != {"dir-%d" % i for i in range(max(1, n - 1), n + 1)}:
            wrong.append("the directories are %s" % sorted(dirs))
    finally:
        shutil.rmtree(at)
    return wrong


def run(out, tag, bits, words):
    import replay
    over = re.search(r"k\.over=(\w+)", words)
    over = over.group(1) if over else "plain"
    fs = re.search(r"k\.fs=(\w+)", words)
    work = "%s/r/work-%s-%s-%d" % (out, tag, bits, os.getpid())
    os.makedirs(work)
    print("== %s, %s bits: %s" % (tag, bits, words), flush=True)
    try:
        vol, second = volume(work, fs.group(1) if fs else "ext4")
        disk_of(work + "/kept-data", vol, second)
        vol = bytearray(vol)
        entries, log = replay.parse(boot(out, tag, bits, words, work)) \
            if "k.refuse" not in words else (boot(out, tag, bits, words, work), None)
        if log is None:
            return
        waiting, marks, bad = [], 0, []
        with cf.ThreadPoolExecutor(8) as pool:
            jobs = []
            for e in entries:
                if e.flush:
                    for w in waiting:
                        vol[w.disk - FIRST:w.disk - FIRST + w.length] = \
                            log[w.data:w.data + w.length] if w.data is not None else bytes(w.length)
                    waiting = []
                elif e.disk >= MARKS:
                    n = re.match(rb"KEPT MARK (\d+)", log[e.data:e.data + 32]) if e.data else None
                    if not n:
                        continue
                    n = int(n.group(1))
                    jobs.append((n, pool.submit(judge, work, n, bytes(vol), over)))
                    if len(jobs) > 8:
                        jobs[-8][1].result()
                else:
                    waiting.append(e)
            for n, j in jobs:
                marks += 1
                if j.result():
                    bad.append((n, j.result()))
        print("  %d cuts, %d bad" % (marks, len(bad)))
        for n, w in bad[:3]:
            print("    round %d: %s" % (n, "; ".join(w[:4])))
    finally:
        shutil.rmtree(work)


if sys.argv[1] == "build":
    build(os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3]))
else:
    run(os.path.abspath(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5])
