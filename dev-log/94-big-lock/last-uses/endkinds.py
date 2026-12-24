"""endkinds.py KERNEL ROOT LOG [ROUNDS]: a guest whose kernel's own shell runs
endkinds.c as process 1 once for each of KINDS, ROUNDS times over, each time told
by the shell's answer to `help` that it is back. Says at which end the shell was
lost, and how often an init found a process of the one before it still there. QEMU names the emulator,
CPUS the processors, WORDS more of the kernel's line.
"""
import os, re, shutil, socket, subprocess, sys, tempfile, time
kernel, root, log = sys.argv[1:4]
rounds = int(sys.argv[4]) if len(sys.argv) > 4 else 3
kinds = os.environ.get("KINDS", "alone second first signal many exec fifo").split()
d = tempfile.mkdtemp()
q = subprocess.Popen([os.environ.get("QEMU", "qemu-system-x86_64"), "-nodefaults", "-accel", "kvm", "-cpu", "max", "-smp", os.environ.get("CPUS", "4"), "-m", "512",
                      "-kernel", kernel, "-append", "console=ttyS0 rach2.rescue panic=-1 " + os.environ.get("WORDS", ""), "-initrd", root, "-display", "none", "-vga", "none",
                      "-no-reboot", "-serial", f"unix:{d}/s,server=on,wait=off"], stdin=subprocess.DEVNULL)
text, BACK, HELP = b"", rb"Returning to kernel debug shell", rb"Show this help message"
try:
    s = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try: s.connect(d + "/s"); break
        except OSError: time.sleep(0.05)
    s.settimeout(0.1)
    def send(line):
        try: s.sendall(line)
        except OSError: pass
    def wait(what, count, limit=5):
        global text
        end = time.time() + limit
        while len(re.findall(what, text)) < count and time.time() < end and q.poll() is None:
            try: text += s.recv(65536)
            except OSError: pass
        return len(re.findall(what, text)) >= count
    good, n, lost = wait(rb"debug shell active", 1, 12), 0, ""
    for k in kinds * rounds:
        if not good: break
        n += 1
        send(b"exec /sbin/init " + k.encode() + b"\r")
        good = wait(BACK, n)
        send(b"help\r")
        good = good and wait(HELP, n)
        if not good: lost = f"lost at end {n}, {k}"
    wait(b"never", 1, 0.3)
    if not good: wait(rb"panic: report: page fault|restart|rebooting", 1, 3)
    p = re.search(rb"panic: stopped: ([^\r\n]*)", text)
    print(f"{'back from all ' + str(n) if good and q.poll() is None else lost or 'lost'};", f"{text.count(b'left behind')} left behind;",
          "panic: " + p.group(1).decode(errors="replace") if p else "no panic;", len(re.findall(rb"lockdep: (?!on|ready)", text)), "reports of the checker")
finally:
    q.kill(); q.wait()
    shutil.rmtree(d)
    open(log, "wb").write(text)
