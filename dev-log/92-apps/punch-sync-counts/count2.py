#!/usr/bin/env python3
# count2.py KERNEL DISK OUT: boot KERNEL with the ext2 disk as its root and
# read QEMU's block counters of the disk at each LOAD line of the console.
import json, os, socket, subprocess, sys, time
kernel, disk, out = sys.argv[1:4]
d = os.path.dirname(out); con, mon = d + "/con.sock", d + "/qmp.sock"
argv = ["qemu-system-x86_64", "-accel", "kvm", "-nodefaults", "-display", "none", "-no-reboot", "-cpu", "max",
        "-smp", "4", "-m", "1024", "-kernel", kernel, "-device", "ich9-ahci,id=a",
        "-drive", "file=%s,format=raw,if=none,id=d0" % disk, "-device", "ide-hd,drive=d0,bus=a.0",
        "-chardev", "socket,id=con,path=%s,server=on,wait=off" % con, "-serial", "chardev:con",
        "-chardev", "socket,id=qmp,path=%s,server=on,wait=off" % mon, "-mon", "chardev=qmp,mode=control",
        "-append", "rach2.root=ext2"]
log = open(out, "w", buffering=1); log.write("# " + " ".join(argv) + "\n")
q = subprocess.Popen(argv, stdout=open(out + ".qemu", "w"), stderr=subprocess.STDOUT)
for _ in range(100):
    if os.path.exists(con) and os.path.exists(mon): break
    time.sleep(0.1)
m = socket.socket(socket.AF_UNIX); m.connect(mon); f = m.makefile("rw"); f.readline()
def qmp(c):
    f.write(json.dumps({"execute": c}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r: return r
qmp("qmp_capabilities"); t0 = time.monotonic()
def stats(tag):
    for e in qmp("query-blockstats")["return"]:
        s = e["stats"]
        log.write("STATS %s t=%.2f wr_ops=%d wr_bytes=%d flush_ops=%d\n" % (tag, time.monotonic() - t0,
                  s["wr_operations"], s["wr_bytes"], s["flush_operations"])); return
c = socket.socket(socket.AF_UNIX); c.connect(con); buf = b""
while True:
    try: data = c.recv(65536)
    except OSError: break
    if not data: break
    buf += data
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1); t = line.decode("latin-1").rstrip("\r"); log.write(t + "\n")
        if t.startswith("LOAD "):
            try: stats(t[5:])
            except (OSError, ValueError): pass
            if t == "LOAD END":
                time.sleep(3)
                try: qmp("quit")
                except (OSError, ValueError): pass
q.wait()
