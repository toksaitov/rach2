"""guest.py KERNEL PROGRAMS LOG LOADS: the loads, such as "+net +race", in one
guest on a kernel with the lock checker; PROGRAMS holds what build.sh linked,
init.c as init. The USB stick is taken and given back while netusb runs."""
import json, os, shutil, socket, subprocess, sys, tempfile, threading, time
kernel, here, log, append = sys.argv[1:5]
d = tempfile.mkdtemp(prefix="locks.")
try:
    r = d + "/root"
    for x in ("sbin", "dev", "proc", "sys", "mnt", "tmp"): os.makedirs(f"{r}/{x}")
    os.chmod(r + "/tmp", 0o1777)
    for p in os.listdir(here): shutil.copy(f"{here}/{p}", f"{r}/sbin/{p}")
    sh = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL)
    sh("mke2fs", "-q", "-t", "ext2", "-b", "4096", "-E", "root_owner=0:0", "-d", r, d + "/part", "128M")
    sh("mke2fs", "-q", "-t", "ext2", "-b", "4096", "-N", "120000", "-E", "root_owner=0:0", d + "/second", "768M")
    sh("truncate", "-s", "132M", d + "/disk"); subprocess.run(["sfdisk", "-q", d + "/disk"], input=b"2048,262144,L\n", check=True)
    sh("dd", f"if={d}/part", f"of={d}/disk", "bs=1M", "seek=1", "conv=notrunc", "status=none"); os.unlink(d + "/part")
    sh("truncate", "-s", "6G", d + "/swap"); sh("mkswap", "-q", d + "/swap"); sh("truncate", "-s", "64M", d + "/stick")
    a = ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", "kvm", "-cpu", "host", "-smp", "4", "-m", os.environ.get("MEM", "512M"),
         "-no-reboot", "-kernel", kernel, "-serial", "file:" + log, "-append", "console=ttyS0 rach2.root=ext2 " + append,
         "-qmp", f"unix:{d}/qmp,server=on,wait=off"]
    for x in ("disk", "second", "swap"): a += ["-drive", f"file={d}/{x},format=raw,if=virtio,cache=unsafe,discard=unmap"]
    a += ["-blockdev", f"driver=raw,node-name=stick,file.driver=file,file.filename={d}/stick", "-device", "qemu-xhci,id=xhci", "-device", "usb-storage,bus=xhci.0,drive=stick,id=st"]
    for i, m in enumerate(("rtl8139", "e1000", "virtio-net-pci")):
        a += ["-netdev", f"user,id=n{i},net=10.0.{i+2}.0/24,restrict=on,guestfwd=tcp:10.0.{i+2}.100:7-cmd:/usr/bin/cat", "-device", f"{m},netdev=n{i}"]
    q = subprocess.Popen(a, stdin=subprocess.DEVNULL)
    def text():
        try: return open(log, errors="replace").read()
        except OSError: return ""
    limit = time.time() + int(os.environ.get("LIMIT", "1100")); step = 0; at = 0; f = None
    def qmp(cmd, **kw):
        f.write(json.dumps({"execute": cmd, "arguments": kw}) + "\n"); f.flush()
        while True:
            l = json.loads(f.readline())
            if "return" in l or "error" in l: print("qmp", cmd, l, flush=True); return
    while q.poll() is None and time.time() < limit:
        time.sleep(0.5)
        if step == 0 and "netusb: started" in text():
            s = socket.socket(socket.AF_UNIX); s.connect(d + "/qmp"); f = s.makefile("rw"); f.readline(); qmp("qmp_capabilities"); step, at = 1, time.time()
        elif step == 1 and time.time() - at > 9: qmp("device_del", id="st"); step = 2
        elif step == 2 and time.time() - at > 13: qmp("device_add", driver="usb-storage", bus="xhci.0", drive="stick", id="st2"); step = 3
        if "panic: stopped" in text() and time.time() < limit - 5: limit = time.time() + 5
    if q.poll() is None: print("boot: stopped at the limit"); q.terminate()
    print("boot: qemu ended with", q.wait())
finally:
    shutil.rmtree(d)
