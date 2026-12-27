#!/usr/bin/env python3
"""plug.py: add virtio consoles to a guest whose memory is used up.

Usage: python3 -I plug.py OUT NAME=BITS:KERNEL ...

Each KERNEL, of 64 or 32 BITS, gets a guest with plug.c as process 1 and one
virtio console. Once no frame is free, QMP adds a console port and a named port
to that device, and a second device with a console port, while hvc0 is asked for
an echo; the memory comes back seven seconds later. It prints what came, what
the host's ends of the new consoles read, and the kernel's lines about them, and
gives 1 when a console stayed away. TREE names a built tree for its musl and its
KRFFS tools, and this one unless set. The consoles stay in OUT/NAME. A guest
takes 256 MiB and some 20 s, and one follows the other.
"""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
TREE = os.environ.get("TREE", REPO)
BUILDS = {"64": ("x86_64-elf-gcc", "build/x86_64/vendor-work/musl/install", "qemu-system-x86_64"),
          "32": ("i686-elf-gcc", "vendor/musl/install", "qemu-system-i386")}
PLUGS = [dict(driver="virtconsole", id="p1", bus="vs0.0", chardev="c1"),
         dict(driver="virtserialport", id="p2", bus="vs0.0", chardev="c2", name="org.rach2.late"),
         dict(driver="virtio-serial-pci", id="vs1"),
         dict(driver="virtconsole", id="p3", bus="vs1.0", chardev="c3")]


def make_root(out, bits):
    """The guest's root in OUT/root, with plug.c as its init."""
    cc, musl, _ = BUILDS[bits]
    musl = os.path.join(TREE, musl)
    own = subprocess.check_output([cc, "-m" + bits, "-print-libgcc-file-name"], text=True).strip()
    subprocess.check_call(
        [cc, "-m" + bits, "-std=gnu11", "-static", "-nostdlib", "-nostartfiles", "-O2", "-w",
         "-isystem", musl + "/include", "-idirafter", "/usr/include",
         "-idirafter", "/usr/include/x86_64-linux-gnu", "-Wl,-z,max-page-size=0x1000",
         "-o", out + "/plug", musl + "/lib/crt1.o", musl + "/lib/crti.o", HERE + "/plug.c",
         musl + "/lib/libc.a", own, musl + "/lib/crtn.o"])
    with open(out + "/list", "w") as f:
        f.write("dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s/plug\n" % out)
    with open(out + "/root", "wb") as f:
        f.truncate(4 << 20)
    subprocess.check_call([TREE + "/build/krffs/mkfs.krffs", out + "/root"],
                          stdout=subprocess.DEVNULL)
    subprocess.check_call([TREE + "/build/krffs/stageimage.krffs", out + "/list", out + "/root"],
                          stdout=subprocess.DEVNULL, env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"))


class Monitor:
    """The guest's QMP socket."""

    def __init__(self, path):
        for _ in range(200):
            try:
                s = socket.socket(socket.AF_UNIX)
                s.connect(path)
                break
            except OSError:
                time.sleep(.05)
        self.f = s.makefile("rw")
        self.f.readline()
        self.ask("qmp_capabilities")

    def ask(self, what, **args):
        self.f.write(json.dumps({"execute": what, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            answer = json.loads(self.f.readline())
            if "return" in answer or "error" in answer:
                return answer.get("return", answer.get("error"))

    def echo(self, word):
        """How long hvc0 takes to send WORD back."""
        self.ask("ringbuf-write", device="c0", data=word)
        start = time.time()
        while time.time() - start < 2:
            if word in (self.ask("ringbuf-read", device="c0", size=4096) or ""):
                return "%.0f ms" % (1000 * (time.time() - start))
            time.sleep(.01)
        return "nothing in 2 s"


def run(out, name, bits, kernel):
    """One guest; whether both new consoles came."""
    make_root(out, bits)
    args = [BUILDS[bits][2], "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", "2", "-m", "256",
            "-kernel", kernel, "-append", "rach2.loglevel=6", "-initrd", out + "/root", "-vga", "none",
            "-display", "none", "-serial", "file:%s/log" % out, "-no-reboot",
            "-qmp", "unix:%s/qmp,server=on,wait=off" % out,
            "-device", "virtio-serial-pci,id=vs0,max_ports=8", "-device", "virtconsole,bus=vs0.0,chardev=c0"]
    for i in range(4):
        args += ["-chardev", "ringbuf,id=c%d,size=65536" % i]
    with open(out + "/qemu", "w") as f:
        guest = subprocess.Popen([sys.executable, REPO + "/tests/system/guest_limit.py", "60",
                                  out + "/stopped"] + args, stdin=subprocess.DEVNULL, stdout=f, stderr=f)

    def log():
        try:
            with open(out + "/log", errors="replace") as f:
                return f.read().replace("\r", "")
        except OSError:
            return ""

    def until(word):
        while guest.poll() is None and word not in log():
            time.sleep(.05)
        return guest.poll() is None

    print("== %s, %s bits" % (name, bits))
    monitor = Monitor(out + "/qmp")
    read = {}
    if until("PLUG ready"):
        print("hvc0 with memory free: " + monitor.echo("one"))
    if until("PLUG used up"):
        print("hvc0 with none: " + monitor.echo("two"))
        for plug in PLUGS:
            refused = monitor.ask("device_add", **plug)
            if refused:
                print("device_add: %s" % refused)
        time.sleep(1)
        print("hvc0 beside the new ones: " + monitor.echo("three"))
    if until("PLUG end"):
        read = {i: monitor.ask("ringbuf-read", device="c%d" % i, size=4096) for i in (1, 3)}
        print("the host read: %r and %r" % (read[1], read[3]))
    guest.wait()
    lines = log().split("\n")
    first = next((i for i, line in enumerate(lines) if "PLUG used up" in line), 0)
    for line in lines:
        if line.startswith("PLUG"):
            print(line)
    for line in lines[first:]:
        if re.search("virtio_console|hotplug|AE_NO_MEMORY|refused|panic|BUG", line) and "shutdown" not in line:
            print("  " + line[:150])
    return bool(read) and all("from hvc" in text for text in read.values())


def main():
    came = True
    for word in sys.argv[2:]:
        name, _, rest = word.partition("=")
        bits, _, kernel = rest.partition(":")
        out = os.path.join(os.path.abspath(sys.argv[1]), name)
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        came = run(out, name, bits, os.path.abspath(kernel)) and came
    return 0 if came else 1


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    sys.exit(main())
