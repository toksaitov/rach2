#!/usr/bin/env python3
# count.py: run punchmusl on one kernel against a disk image, and at each of
# its round lines read QEMU's block counters of the disk. Usage:
# count.py KERNEL INITRD DISK OUT [THROTTLE]
import json, os, socket, subprocess, sys, time

kernel, initrd, disk, out = sys.argv[1:5]
extra = sys.argv[5] if len(sys.argv) > 5 else ""
sock_dir = os.path.dirname(out)
con_path = os.path.join(sock_dir, "con.sock")
qmp_path = os.path.join(sock_dir, "qmp.sock")
for p in (con_path, qmp_path):
    if os.path.exists(p):
        os.unlink(p)

drive = "file=%s,format=raw,if=none,id=etude-disk0%s" % (disk, extra)
argv = ["qemu-system-x86_64", "-accel", "kvm", "-nodefaults", "-display", "none",
        "-no-reboot", "-cpu", "max", "-smp", "4", "-m", "536870912B",
        "-kernel", kernel, "-initrd", initrd,
        "-device", "ich9-ahci,id=etude-ahci",
        "-drive", drive, "-device", "ide-hd,drive=etude-disk0,bus=etude-ahci.0",
        "-chardev", "socket,id=con,path=%s,server=on,wait=off" % con_path,
        "-serial", "chardev:con",
        "-chardev", "socket,id=qmp,path=%s,server=on,wait=off" % qmp_path,
        "-mon", "chardev=qmp,mode=control", "-append", "rach2.rescue"]
log = open(out, "w", buffering=1)
log.write("# " + " ".join(argv) + "\n")
q = subprocess.Popen(argv, stdout=open(out + ".qemu", "w"), stderr=subprocess.STDOUT)
for _ in range(100):
    if os.path.exists(con_path) and os.path.exists(qmp_path):
        break
    time.sleep(0.1)
qs = socket.socket(socket.AF_UNIX); qs.connect(qmp_path)
qf = qs.makefile("rw")
qf.readline()

def qmp(cmd):
    qf.write(json.dumps({"execute": cmd}) + "\n"); qf.flush()
    while True:
        r = json.loads(qf.readline())
        if "return" in r or "error" in r:
            return r

qmp("qmp_capabilities")
cs = socket.socket(socket.AF_UNIX); cs.connect(con_path)
t0 = time.monotonic()

def stats(tag):
    r = qmp("query-blockstats")["return"]
    for d in r:
        if d.get("qdev", "").find("etude") >= 0 or d.get("device") == "etude-disk0" or len(r) == 1:
            s = d["stats"]
            log.write("STATS %s t=%.1f wr_ops=%d wr_bytes=%d flush_ops=%d rd_ops=%d rd_bytes=%d "
                      "wr_ns=%d flush_ns=%d\n" % (tag, time.monotonic() - t0, s["wr_operations"],
                      s["wr_bytes"], s["flush_operations"], s["rd_operations"], s["rd_bytes"],
                      s["wr_total_time_ns"], s["flush_total_time_ns"]))
            return

buf = b""
pre = b""
typed = False
while True:
    data = cs.recv(65536)
    if not data:
        break
    buf += data
    if not typed:
        pre += data
        h = pre.find(b"Type 'help'")
        if h >= 0 and b"\n> " in pre[h:]:
            stats("start")
            cs.sendall(b"exec /musl/punchmusl /dev/disk0p1 6\r")
            typed = True
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1)
        text = line.decode("latin-1").rstrip("\r")
        log.write(text + "\n")
        if typed and ("PUNCH ROUND" in text or "phase done" in text or "PUNCH TOTAL" in text
                      or "PUNCH FAIL" in text):
            stats(text.split("PUNCH ")[-1] if "PUNCH" in text else text)
        if typed and "returning to kernel shell" in text:
            stats("end")
            qmp("quit")
            q.wait()
            sys.exit(0)
q.wait()
