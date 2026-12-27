"""asked.py: what a FUSE server is asked for by an open, an access check, a chdir
and a chroot, on Rach2 beside Linux.

    asked.py OUT TREE LINUX MODULES TAG...

It runs asked.c as process 1 of a guest on each kernel OUT/k/TAG/kernel64 and
OUT/k/TAG/kernel32, and on the bzImage LINUX, whose modules are below MODULES,
three at a time. TREE is a built tree, for its musl and its KRFFS tools. It
prints, for each mount, how many answers and how many lists of requests are not
Linux's, and each line whose answer is not; those whose requests alone differ are
in OUT/r/TAG64.other and OUT/r/TAG32.other, and the consoles beside them."""
import concurrent.futures as cf
import lzma
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../../../tests/system"))
import guest_limit

QUIET = dict(stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def build(r, tree, modules):
    for bits, cc, musl in (("64", "x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install"),
                           ("32", "i686-elf-gcc", "vendor/musl/install")):
        lib, o = "%s/%s/lib/" % (tree, musl), "%s/asked-%s" % (r, bits)
        gcc = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
        subprocess.run([cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2", "-w",
                        "-isystem", "%s/%s/include" % (tree, musl), "-Wl,-z,max-page-size=0x1000", "-o", o,
                        lib + "crt1.o", lib + "crti.o", HERE + "/asked.c", lib + "libc.a", gcc,
                        lib + "crtn.o"], check=True)
        with open(o + ".list", "w") as f:
            f.write("dir 0755 /sbin\ndir 0755 /m\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n" % o)
        with open(o + ".root", "wb") as f:
            f.truncate(4 << 20)
        subprocess.run([tree + "/build/krffs/mkfs.krffs", o + ".root"], check=True, **QUIET)
        subprocess.run([tree + "/build/krffs/stageimage.krffs", o + ".list", o + ".root"], check=True,
                       env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **QUIET)
    top = r + "/linux"
    subprocess.run(["rm", "-rf", top], check=True)
    for d in ("m", "tmp", "dev", "proc"):
        os.makedirs("%s/%s" % (top, d))
    subprocess.run(["cp", r + "/asked-64", top + "/init"], check=True)
    with lzma.open(modules + "/kernel/fs/fuse/fuse.ko.xz") as f, open(top + "/f.ko", "wb") as g:
        g.write(f.read())
    with open(r + "/asked-linux.root", "wb") as f:
        subprocess.run("find . | cpio -o -H newc --quiet", shell=True, cwd=top, stdout=f, check=True)


def guest(r, name, kernel, bits):
    linux = name == "linux"
    log = "%s/%s.log" % (r, name)
    p = guest_limit.start(["qemu-system-i386" if bits == "32" else "qemu-system-x86_64", "-nodefaults",
                           "-accel", "kvm", "-cpu", "max", "-smp", "2", "-m", "256", "-kernel", kernel, "-initrd",
                           "%s/asked-%s.root" % (r, "linux" if linux else bits), "-append",
                           "console=ttyS0 quiet panic=-1" if linux else "rach2.loglevel=4", "-vga", "none",
                           "-display", "none", "-serial", "file:" + log, "-no-reboot"],
                          stdin=subprocess.DEVNULL, **QUIET)
    try:
        p.wait(40)
    except subprocess.TimeoutExpired:
        guest_limit.stopped(p, log + ".stopped", log)
        p.kill()
        p.wait()
    with open(log, errors="replace") as f:
        return f.read().replace("\r", "").split("\n")


def rows(lines):
    return {s.split(" = ")[0]: s.split(" = ")[1] for s in lines if s.startswith("ASK") and " = " in s}


def judge(r, name, model, lines):
    own = rows(lines)
    count = {}
    other = []
    print("== %s: %d lines of %d" % (name, len(own), len(model)))
    for s in lines:
        if re.search("panic|BUG|lockdep:", s) or (s.startswith("ASK") and " = " not in s and s != "ASK END"):
            print("  " + s)
    for row, want in model.items():
        n = count.setdefault(row[4:].split(": ")[0], [0, 0, 0])
        got = own.get(row, "none |")
        n[0] += 1
        if got.split(" |")[0] != want.split(" |")[0]:
            n[1] += 1
            print("  %s = %s\n    Linux: %s" % (row, got, want))
        elif got != want:
            other.append("%s = %s\n    Linux: %s\n" % (row, got, want))
        n[2] += got.split(" |")[1] != want.split(" |")[1]
    for place, n in count.items():
        print("  %s: of %d calls %d answers and %d lists of requests are not Linux's" % ((place,) + tuple(n)))
    with open("%s/%s.other" % (r, name), "w") as f:
        f.writelines(other)


def main():
    out, tree, linux, modules = sys.argv[1:5]
    r = out + "/r"
    os.makedirs(r, exist_ok=True)
    build(r, tree, modules)
    jobs = [("linux", linux, "64")] + [(t + b, "%s/k/%s/kernel%s" % (out, t, b), b) for t in sys.argv[5:]
                                       for b in ("64", "32")]
    with cf.ThreadPoolExecutor(3) as ex:
        said = list(ex.map(lambda j: guest(r, *j), jobs))
    model = rows(said[0])
    for (name, _, _), lines in zip(jobs[1:], said[1:]):
        judge(r, name, model, lines)


main()
