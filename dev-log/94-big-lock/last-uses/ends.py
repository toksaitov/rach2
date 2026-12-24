"""ends.py KERNEL ROOT LOG [N]: a guest whose kernel's own shell runs ends.c as
process 1, N times, each time told by the shell's answer to `help` that it is
back. QEMU names the emulator."""
import os, re, shutil, socket, subprocess, sys, tempfile, time
kernel, root, log = sys.argv[1:4]
n = int(sys.argv[4]) if len(sys.argv) > 4 else 5
d = tempfile.mkdtemp()
q = subprocess.Popen([os.environ.get("QEMU", "qemu-system-x86_64"), "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", "4", "-m", "512",
                      "-kernel", kernel, "-append", "console=ttyS0 rach2.rescue panic=-1", "-initrd", root, "-display", "none", "-vga", "none",
                      "-no-reboot", "-serial", f"unix:{d}/s,server=on,wait=off"], stdin=subprocess.DEVNULL)
text = b""
try:
    s = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try: s.connect(d + "/s"); break
        except OSError: time.sleep(0.05)
    s.settimeout(0.2)
    def wait(what, count, limit=12):
        global text
        end = time.time() + limit
        while len(re.findall(what, text)) < count and time.time() < end:
            try: text += s.recv(65536)
            except OSError: pass
        return len(re.findall(what, text)) >= count
    good = wait(rb"debug shell active", 1)
    for k in range(n):
        if not good: break
        s.sendall(b"exec /sbin/init\r")
        good = wait(rb"Returning to kernel debug shell", k + 1)
        s.sendall(b"help\r")
        good = good and wait(rb"Show this help message", k + 1)
    print(f"ends: {'back each time' if good else 'NOT BACK'}, {len(re.findall(rb'Returning to kernel debug shell', text))} ends of init,",
          "a panic," if b"panic: stopped" in text else "no panic,", len(re.findall(rb"lockdep: (?!on|ready)", text)), "reports of the checker")
finally:
    q.kill(); q.wait()
    shutil.rmtree(d)
    open(log, "wb").write(text)
