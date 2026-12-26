"""run.py KERNEL PROGRAM DISK CASE [WORDS]: one guest of ahead.c, built as PROGRAM, on KERNEL, a kernel with
force.patch, whose volume lies on a USB disk that DISK serves: slowdisk.c of ../../92-apps/queue-logins with
../stores/head.patch and disk.patch. CASE is
  stall   the 20th read into page frames or a later one, with others behind it, is taken for stalled
  fail    the same for a failed one, so that the class's reset runs
  silent  the disk holds an answer for 2.5 s, and the kernel gives a transfer 1 s
  error   the disk refuses a read
  pull    the stick is pulled during a read, and another comes
  gone    the same with the volume unmounted first
WORDS go to the boot line. `ra.slowend` holds the end of each failed read for 0.4 s after its completion, and
`ra.oldholds` leaves out what counts such a read as a hold of its disk. `ra.noend` leaves a failed read's completion out.
`rach2.dma32 rach2.framehigh` with HIGH=1 sends every page through one below 4 GiB. The last line is
`run: result: pass` or `fail`; everything lies in TMPDIR and goes at the end."""
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

PAGES = 6144
top = subprocess.check_output(["git", "rev-parse", "--show-toplevel"], text=True).strip()
krffs = os.environ.get("KRFFS", top + "/build/krffs")
kernel, program, disk, case = (os.path.abspath(a) if i < 3 else a for i, a in enumerate(sys.argv[1:5]))
words = {"stall": "ra.stall ", "fail": "ra.fail ", "silent": "ra.short "}.get(case, "") + " ".join(sys.argv[5:])
pulled = case in ("pull", "gone")
high = "HIGH" in os.environ
quiet = {"stdin": subprocess.DEVNULL, "stdout": subprocess.DEVNULL}


def images():
    """The volume with its numbered file, and the root with the program as its init."""
    os.mkdir("files")
    with open("files/big", "wb") as f:
        for page in range(PAGES):
            f.write(struct.pack("<I", page) * 1024)
    with open("list", "w") as f:
        f.write(f"dir 0755 /sbin\ndir 0755 /data\nfile 0755 /sbin/init {program}\n")
    for name, size in ("disk", 40 << 20), ("initrd", 4 << 20):
        with open(name, "wb") as f:
            f.truncate(size)
    subprocess.check_call(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-m", "0", "-d", "files", "disk"])
    subprocess.check_call([krffs + "/mkfs.krffs", "initrd"], **quiet)
    subprocess.check_call([krffs + "/stageimage.krffs", "list", "initrd"],
                          env=dict(os.environ, STAGEIMAGE_DEPS="/dev/null"), **quiet)


def console():
    try:
        with open("console", "rb") as f:
            return f.read().decode("latin1").replace("\r", "")
    except FileNotFoundError:
        return ""


def wait_for(what, guest, limit):
    end = time.time() + limit
    while what not in console() and guest.poll() is None and time.time() < end:
        time.sleep(0.005)
    return what in console()


def until(path, process):
    while not os.path.exists(path) and process.poll() is None:
        time.sleep(0.02)


class Monitor:
    """QEMU's monitor, one command at a time."""

    def __init__(self):
        s = socket.socket(socket.AF_UNIX)
        s.connect("monitor")
        self.f = s.makefile("rw")
        self.f.readline()
        self.tell("qmp_capabilities")

    def tell(self, command, **arguments):
        self.f.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
        self.f.flush()
        while True:
            answer = json.loads(self.f.readline())
            if "error" in answer:
                sys.exit(f"run: {command}: {answer['error']['desc']}")
            if "return" in answer:
                return


def run():
    env = dict(os.environ)
    env.update({"silent": {"HOLD": "30:2500"}, "error": {"FAIL": "30"}}.get(case, {}))
    read_us = "60000" if pulled else "3000"
    with open("served", "w") as told:
        server = subprocess.Popen([disk, "disk", "socket", "fifo", read_us, "400", "100", "400"], env=env,
                                  stderr=told, **quiet)
    until("socket", server)
    guest = subprocess.Popen(
        ["qemu-system-x86_64", "-nodefaults", "-accel", "kvm", "-cpu", "host", "-smp", "4",
         "-machine", "pc,max-ram-below-4g=128M" if high else "pc", "-m", "1024" if high else "256",
         "-kernel", kernel, "-initrd", "initrd", "-append", f"console=ttyS0 panic=-1 case={case} {words}",
         "-device", "qemu-xhci,id=x", "-blockdev", "driver=raw,node-name=d,read-only=on,file.driver=nbd,"
         "file.server.type=unix,file.server.path=socket", "-device", "usb-storage,drive=d,id=stick,bus=x.0",
         "-serial", "file:console", "-qmp", "unix:monitor,server=on,wait=off", "-display", "none", "-no-reboot"],
        **quiet)
    try:
        if pulled:
            until("monitor", guest)
            monitor = Monitor()
            wait_for("ahead: reading", guest, 20)
            time.sleep(0.35 if case == "pull" else 0.1)
            monitor.tell("device_del", id="stick")
            if wait_for("ahead: plug", guest, 15):
                monitor.tell("device_add", driver="usb-storage", drive="d", id="next", bus="x.0")
        guest.wait(30)
    except subprocess.TimeoutExpired:
        print("run: the guest did not end")
    finally:
        for process in guest, server:
            process.kill()
            process.wait()


top_dir = os.getcwd()
work = tempfile.mkdtemp(prefix="usb-ahead.")
try:
    os.chdir(work)
    images()
    run()
    text = console()
    with open("served") as f:
        print(f.read(), end="")
finally:
    os.chdir(top_dir)
    shutil.rmtree(work)
for row in text.split("\n"):
    if re.search(r"ahead: |usbdisk: |panic: [^t]|refused: ", row):
        print("  " + row[:150])
counts = re.search(r"started (\d+) ended (\d+) failed (\d+)", text)
good = ("RESULT good" in text and "RECLAIMED" not in text and counts and counts[1] == counts[2]
        and (case in ("error", "gone") or int(counts[3]) > 0))
print(f"run: result: {'pass' if good else 'fail'}: {case} {words}")
sys.exit(not good)
