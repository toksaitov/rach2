"""held.py: a directory removed while somebody has it, on KRFFS of Rach2 beside
Linux, and what a cut of the power leaves on the volume.

    held.py OUT TREE LINUX MODULES TAG...

It runs held.c as process 1 of a guest on each kernel OUT/k/TAG/kernel64 and
OUT/k/TAG/kernel32, with a KRFFS volume, and on the bzImage LINUX, whose modules
are below MODULES, with an ext4 one, all at once. TREE is a built tree, for its
musl and its KRFFS tools. A guest that says `HELD cut` is killed, with three
removed directories held; a second one mounts the volume after that and unmounts
it. Then the volume must be sound for `fsck.krffs`, and hold nothing but the
directory the rows were in. Each line that differs from Linux's is printed with
both answers; the consoles stay in OUT/r."""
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

MODULES = ("lib/crc/crc16 fs/mbcache fs/jbd2/jbd2 fs/ext4/ext4 drivers/virtio/virtio_ring drivers/virtio/virtio "
           "drivers/virtio/virtio_pci_legacy_dev drivers/virtio/virtio_pci_modern_dev drivers/virtio/virtio_pci "
           "drivers/block/virtio_blk").split()
QUIET = dict(stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def build(r, tree, modules):
    for bits, cc, musl in (("64", "x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install"),
                           ("32", "i686-elf-gcc", "vendor/musl/install")):
        lib, o = "%s/%s/lib/" % (tree, musl), "%s/held-%s" % (r, bits)
        gcc = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
        subprocess.run([cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2", "-w",
                        "-isystem", "%s/%s/include" % (tree, musl), "-Wl,-z,max-page-size=0x1000", "-o", o,
                        lib + "crt1.o", lib + "crti.o", HERE + "/held.c", lib + "libc.a", gcc,
                        lib + "crtn.o"], check=True)
        with open(o + ".list", "w") as f:
            f.write("dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n" % o)
        volume(tree, o + ".root", 4)
        subprocess.run([tree + "/build/krffs/stageimage.krffs", o + ".list", o + ".root"], check=True,
                       env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **QUIET)
    top = r + "/linux"
    subprocess.run(["rm", "-rf", top], check=True)
    for d in ("m", "tmp", "dev", "proc"):
        os.makedirs("%s/%s" % (top, d))
    subprocess.run(["cp", r + "/held-64", top + "/init"], check=True)
    for i, m in enumerate(MODULES):
        with lzma.open("%s/kernel/%s.ko.xz" % (modules, m)) as f, open("%s/m/%d.ko" % (top, i), "wb") as g:
            g.write(f.read())
    with open(r + "/held-linux.root", "wb") as f:
        subprocess.run("find . | cpio -o -H newc --quiet", shell=True, cwd=top, stdout=f, check=True)


def volume(tree, path, mib):
    with open(path, "wb") as f:
        f.truncate(mib << 20)
    subprocess.run([tree + "/build/krffs/mkfs.krffs", path], check=True, **QUIET)


def guest(r, name, kernel, bits, words):
    linux = name == "linux"
    o = "%s/%s" % (r, name)
    log = o + (".after" if words else "") + ".log"
    open(log, "w").close()
    argv = ["qemu-system-i386" if bits == "32" else "qemu-system-x86_64", "-nodefaults", "-accel", "kvm",
            "-cpu", "max", "-smp", "4", "-m", "256", "-kernel", kernel, "-initrd",
            "%s/held-%s.root" % (r, "linux" if linux else bits), "-append",
            ("console=ttyS0 quiet panic=-1 " if linux else "rach2.loglevel=4 ") + words,
            "-vga", "none", "-display", "none", "-serial", "file:" + log, "-no-reboot",
            "-drive", "file=%s.disk,format=raw,if=virtio,cache=writeback,aio=threads" % o]
    p = guest_limit.start(argv, stdin=subprocess.DEVNULL, **QUIET)
    end = time.time() + 45
    said = ""
    while p.poll() is None and time.time() < end and "HELD cut" not in said:
        time.sleep(0.1)
        with open(log, errors="replace") as f:
            said = f.read()
    stood = p.poll() is None and "HELD cut" not in said
    if stood:
        guest_limit.stopped(p, log + ".stopped", log)
    p.kill()
    p.wait()
    with open(log, errors="replace") as f:
        said = f.read().replace("\r", "") + ("\nHELD stood" if stood else "")
    return re.findall(r"^(?:HELD|load) .*|^.*(?:panic|BUG|lockdep:|krffs: ).*", said, re.M)


def run(r, tree, name, kernel, bits):
    path = "%s/%s.disk" % (r, name)
    if name == "linux":
        with open(path, "wb") as f:
            f.truncate(32 << 20)
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", "ext4", "-F", path], check=True)
        return guest(r, name, kernel, bits, "")
    volume(tree, path, 8)
    lines = guest(r, name, kernel, bits, "")
    lines += ["  after: " + s for s in guest(r, name, kernel, bits, "p.after")]
    n = subprocess.run([tree + "/build/krffs/fsck.krffs", path], capture_output=True, text=True)
    lines.append("  after: fsck.krffs: %d %s" % (n.returncode, (n.stdout + n.stderr).strip()[-300:]))
    return lines


def main():
    out, tree, linux, modules = sys.argv[1:5]
    r = out + "/r"
    os.makedirs(r, exist_ok=True)
    build(r, tree, modules)
    jobs = [("linux", linux, "64")] + [(t + b, "%s/k/%s/kernel%s" % (out, t, b), b) for t in sys.argv[5:]
                                       for b in ("64", "32")]
    with cf.ThreadPoolExecutor(len(jobs)) as ex:
        said = list(ex.map(lambda j: run(r, tree, *j), jobs))
    model = [s for s in said[0] if s.startswith("HELD")]
    print("== linux: %d lines" % len(model))
    print("\n".join("  " + s for s in said[0] if "volume" in s or not s.startswith("HELD")))
    for (name, _, _), lines in zip(jobs[1:], said[1:]):
        own = [s for s in lines if s.startswith("HELD")]
        other = [(a, b) for a, b in zip(model, own) if a != b]
        print("== %s: %d lines, %d not as on Linux" % (name, len(own), len(other) + abs(len(model) - len(own))))
        for a, b in other:
            print("  %s\n    Linux: %s" % (b, a.split(": ", 1)[-1]))
        print("\n".join("  " + s for s in lines if not s.startswith("HELD")))


main()
