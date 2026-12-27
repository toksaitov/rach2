"""parents.py: the `..` of a removed directory whose parent is removed too, on
Rach2 beside Linux, and what a cut of the power leaves.

    parents.py OUT TREE LINUX MODULES TAG...

It runs parents.c as process 1 of a guest on each kernel OUT/k/TAG64 and
OUT/k/TAG32 and on the bzImage LINUX, whose modules are below MODULES, all at
once, each with an ext2, an ext3 and an ext4 volume. TREE is a built tree, for
its musl and its KRFFS tools. A guest that says `PARENTS cut` is killed, with
three removed directories held by the innermost; a second one mounts the volumes
after that. The ext2 volume, which has no journal, is given to `e2fsck -fy`
first, as after any cut. Then each must be sound for `e2fsck -fn` and have the
free inodes and blocks it was made with. Each line that differs from Linux's is
printed with both answers; the consoles stay in OUT/r."""
import concurrent.futures as cf
import lzma
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../../../tests/system"))
import guest_limit

VOLUMES = ("ext2", "ext3", "ext4")
MODULES = ("lib/crc/crc16 fs/mbcache fs/jbd2/jbd2 fs/ext4/ext4 drivers/virtio/virtio_ring drivers/virtio/virtio "
           "drivers/virtio/virtio_pci_legacy_dev drivers/virtio/virtio_pci_modern_dev drivers/virtio/virtio_pci "
           "drivers/block/virtio_blk").split()
QUIET = dict(stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def build(r, tree, modules):
    for bits, cc, musl in (("64", "x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install"),
                           ("32", "i686-elf-gcc", "vendor/musl/install")):
        lib, o = "%s/%s/lib/" % (tree, musl), "%s/parents-%s" % (r, bits)
        gcc = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
        subprocess.run([cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2", "-w",
                        "-isystem", "%s/%s/include" % (tree, musl), "-Wl,-z,max-page-size=0x1000", "-o", o,
                        lib + "crt1.o", lib + "crti.o", HERE + "/parents.c", lib + "libc.a", gcc,
                        lib + "crtn.o"], check=True)
        with open(o + ".list", "w") as f:
            f.write("dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n" % o)
        with open(o + ".root", "wb") as f:
            f.truncate(4 << 20)
        subprocess.run([tree + "/build/krffs/mkfs.krffs", o + ".root"], check=True, **QUIET)
        subprocess.run([tree + "/build/krffs/stageimage.krffs", o + ".list", o + ".root"], check=True,
                       env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **QUIET)
    top = r + "/linux"
    subprocess.run(["rm", "-rf", top], check=True)
    for d in ("m", "tmp", "dev", "proc"):
        os.makedirs("%s/%s" % (top, d))
    subprocess.run(["cp", r + "/parents-64", top + "/init"], check=True)
    for i, m in enumerate(MODULES):
        with lzma.open("%s/kernel/%s.ko.xz" % (modules, m)) as f, open("%s/m/%d.ko" % (top, i), "wb") as g:
            g.write(f.read())
    with open(r + "/parents-linux.root", "wb") as f:
        subprocess.run("find . | cpio -o -H newc --quiet", shell=True, cwd=top, stdout=f, check=True)


def free_of(path):
    said = subprocess.run(["/usr/sbin/dumpe2fs", "-h", path], capture_output=True, text=True).stdout
    return re.findall(r"^Free (?:blocks|inodes): +(\d+)", said, re.M)


def guest(r, name, kernel, bits, words):
    linux = name == "linux"
    o = "%s/%s" % (r, name)
    log = o + (".after" if words else "") + ".log"
    open(log, "w").close()
    argv = ["qemu-system-i386" if bits == "32" else "qemu-system-x86_64", "-nodefaults", "-accel", "kvm",
            "-cpu", "max", "-smp", "4", "-m", "256", "-kernel", kernel, "-initrd",
            "%s/parents-%s.root" % (r, "linux" if linux else bits), "-append",
            ("console=ttyS0 quiet panic=-1 " if linux else "rach2.loglevel=4 ") + words,
            "-vga", "none", "-display", "none", "-serial", "file:" + log, "-no-reboot"]
    for v in VOLUMES:
        argv += ["-drive", "file=%s.%s,format=raw,if=virtio,cache=writeback,aio=threads" % (o, v)]
    p = guest_limit.start(argv, stdin=subprocess.DEVNULL, **QUIET)
    end = time.time() + 50
    said = ""
    while p.poll() is None and time.time() < end and "PARENTS cut" not in said:
        time.sleep(0.1)
        with open(log, errors="replace") as f:
            said = f.read()
    if p.poll() is None and "PARENTS cut" not in said:
        guest_limit.stopped(p, log + ".stopped", log)
        said += "\nPARENTS stood\n"
    p.kill()
    p.wait()
    with open(log, errors="replace") as f:
        said = f.read().replace("\r", "") + ("\nPARENTS stood" if said.endswith("stood\n") else "")
    return re.findall(r"^(?:PARENTS|load) .*|^.*(?:panic|BUG|lockdep:|not freed|not stored).*", said, re.M)


def run(r, name, kernel, bits):
    o = "%s/%s" % (r, name)
    begun = {}
    for v in VOLUMES:
        path = "%s.%s" % (o, v)
        with open(path, "wb") as f:
            f.truncate(0)
            f.truncate(32 << 20)
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", v, "-b", "4096", "-F", path], check=True)
        begun[v] = free_of(path)
    lines = guest(r, name, kernel, bits, "")
    subprocess.run(["/usr/sbin/e2fsck", "-fy", o + ".ext2"], **QUIET)
    lines += guest(r, name, kernel, bits, "p.after")
    for v in VOLUMES:
        path = "%s.%s" % (o, v)
        n = subprocess.run(["/usr/sbin/e2fsck", "-fn", path], capture_output=True, text=True)
        now = free_of(path)
        lines.append("PARENTS %s after the cut: %s" % (v, "sound" if n.returncode == 0 else n.stdout[-300:]))
        lines.append("PARENTS %s free after the cut: %s" %
                     (v, "ok" if now == begun[v] else "%s, not %s" % (now, begun[v])))
        os.unlink(path)
    return lines


def main():
    out, tree, linux, modules = sys.argv[1:5]
    r = out + "/r"
    os.makedirs(r, exist_ok=True)
    build(r, tree, modules)
    jobs = [("linux", linux, "64")] + [(t + b, "%s/k/%s%s" % (out, t, b), b) for t in sys.argv[5:]
                                       for b in ("64", "32")]
    with cf.ThreadPoolExecutor(len(jobs)) as ex:
        said = list(ex.map(lambda j: run(r, *j), jobs))
    model = [s for s in said[0] if s.startswith("PARENTS")]
    print("== linux: %d lines" % len(model))
    print("\n".join("  " + s for s in said[0] if "ext4" in s or not s.startswith("PARENTS")))
    for (name, _, _), lines in zip(jobs[1:], said[1:]):
        own = [s for s in lines if s.startswith("PARENTS")]
        other = [(a, b) for a, b in zip(model, own) if a != b]
        print("== %s: %d lines, %d not as on Linux" % (name, len(own), len(other) + abs(len(model) - len(own))))
        for a, b in other:
            print("  %s\n    Linux: %s" % (b, a.split(": ", 1)[-1]))
        print("\n".join("  " + s for s in lines if not s.startswith("PARENTS")))


main()
