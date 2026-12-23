"""usbguest.py KERNEL PROGRAMS LOG WHAT [N] [BOOT WORDS]: one guest for the USB
stack's lock, its disks in memory. WHAT is `lamp` (the keyboard's Caps Lock lamp
lit or put out N times by a program while the stack rests), `pulls` (one stick, N pulls while it
is written, read, mounted and unmounted), `two` (two sticks, pulled in turn),
`input` (a keyboard and a mouse in use while a stick comes and goes, N times; HOGS=1 with
N 0, beside two programs that hold the big lock again and again; PS2=1 without the USB
keyboard and mouse, so that the PS/2 ones take the keys), `hub` (a stick, a
keyboard and a mouse behind two hubs, pulled whole at the first), `camera` (an
emulated camera, pulled while it streams and is set; UVC names the directory of
uvcredir.py), `idle` (wakes of an idle machine in N seconds), `setup` (one stick set up, its writes
and flushes logged), `speed` (N times 8 MiB written to a stick and 16 MiB read from it cold; HOGS=1 beside
two programs that hold the big lock again and again), `shell` (the kernel's own shell, where no thread runs, typed
to on the USB keyboard while a stick goes and comes) or `suspend` (N suspends to
idle, each ended by a key of that keyboard). PROGRAMS holds usbload and busybox."""
import datetime, json, os, random, re, shutil, socket, struct, subprocess, sys, tempfile, threading, time

kernel, programs, log, what = sys.argv[1:5]
count = int(sys.argv[5]) if len(sys.argv) > 5 else 60
words = " ".join(sys.argv[6:])
random.seed(int(os.environ.get("SEED", "1")))
d = tempfile.mkdtemp(prefix="usb.", dir="/dev/shm" if os.environ.get("SHM") else None)
sh = lambda *a, **k: subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **k)
MIB = 1 << 20
TABLE = b"2048,49152,L\n51200,32768,L\n83968,16384,L\n"


def stick(path):
    sh("truncate", "-s", "64M", path)
    sh("sfdisk", "-q", path, input=TABLE)
    for first, size in ((2048, 24), (83968, 8)):
        sh("mke2fs", "-q", "-t", "ext2", "-b", "4096", "-E", "root_owner=0:0", d + "/part", f"{size}M")
        sh("dd", f"if={d}/part", f"of={path}", "bs=512", f"seek={first}", "conv=notrunc")
        os.unlink(d + "/part")
    with open(path, "r+b") as f:
        f.seek(51200 * 512)
        f.write(b"".join(struct.pack("<Q", n) * 64 for n in range(51200, 51200 + 32768)))


class Guest:
    def __init__(self):
        r = d + "/root"
        for x in ("sbin", "dev", "proc", "sys", "tmp"):
            os.makedirs(f"{r}/{x}")
        shutil.copy(programs + "/usbload", r + "/sbin/init")
        shutil.copy(programs + "/busybox", r + "/sbin/busybox")
        sh("mke2fs", "-q", "-t", "ext2", "-b", "4096", "-E", "root_owner=0:0", "-d", r, d + "/part", "24M")
        sh("truncate", "-s", "28M", d + "/disk")
        sh("sfdisk", "-q", d + "/disk", input=b"2048,49152,L\n")
        sh("dd", f"if={d}/part", f"of={d}/disk", "bs=1M", "seek=1", "conv=notrunc")
        os.unlink(d + "/part")
        rescue = " rach2.rescue" if what == "shell" else ""
        load = {"pulls": "one", "two": "two", "input": "one+input", "hub": "one+input", "camera": "camera"}.get(what, "none")
        if what == "input" and count == 0:
            load = "none+input" + ("+hogs" if os.environ.get("HOGS") else "")
        if what == "lost":
            load = "none"
        if what == "speed" and os.environ.get("HOGS"):
            load = "none+hogs"
        accel = ["-accel", "kvm", "-cpu", "host,invtsc=on"]
        a = ["qemu-system-x86_64", "-nodefaults", "-display", "none", *accel, "-smp", os.environ.get("CPUS", "4"),
             "-m", "512M", "-no-reboot", "-kernel", kernel, "-chardev", f"socket,id=s,path={d}/ser,server=on,wait=off,logfile={log}",
             "-serial", "chardev:s", "-append", f"console=ttyS0 rach2.root=ext2 rach2.loglevel=7 load={load}{rescue} {words}",
             "-qmp", f"unix:{d}/qmp,server=on,wait=off", "-device", "qemu-xhci,id=xhci",
             "-drive", f"file={d}/disk,format=raw,if=virtio,cache=unsafe"]
        self.sticks = []
        for k in range(2 if what == "two" else 0 if what == "camera" or what == "idle" and not os.environ.get("STICK") else 1):
            path = f"{d}/stick{k}"
            stick(path)
            shutil.copy(path, path + ".new")
            if what == "setup":
                open(f"{log}.writes", "wb").close()
                sh("truncate", "-s", "256M", f"{log}.writes")
                a += ["-blockdev", f"driver=blklogwrites,node-name=st{k},file.driver=file,file.filename={path},log.driver=file,log.filename={log}.writes"]
            else:
                a += ["-blockdev", f"driver=raw,node-name=st{k},file.driver=file,file.filename={path}"]
            if what == "hub":
                a += [x for t in self.tree(0) for x in ("-device", ",".join(f"{k}={v}" if k != "driver" else v for k, v in t.items()))]
            else:
                a += ["-device", f"usb-storage,bus=xhci.0,drive=st{k},id=dev{k}n0"]
            self.sticks.append([path, 0])
        self.camera = None
        if what == "camera":
            self.camera = subprocess.Popen(["python3", "-B", os.environ["UVC"] + "/uvcredir.py", d + "/cam"], stdin=subprocess.PIPE,
                                           stdout=open(log + ".cam", "w"), text=True)
            while not os.path.exists(d + "/cam"):
                time.sleep(0.02)
            a += ["-chardev", f"socket,id=cam,path={d}/cam", "-device", "usb-redir,chardev=cam,bus=xhci.0,id=cam0"]
        if what == "lamp":
            a += ["-msg", "timestamp=on", "-trace", "enable=usb_xhci_xfer_start", "-D", log + ".trace"]
        if what in ("input", "idle", "shell", "suspend", "lamp") and not os.environ.get("PS2"):
            a += ["-device", "usb-kbd,bus=xhci.0,id=kbd", "-device", "usb-mouse,bus=xhci.0,id=mouse"]
        open(log, "w").close()
        self.q = subprocess.Popen(a, stdin=subprocess.DEVNULL)
        self.lock, self.answers, self.deleted = threading.Lock(), [], set()
        self.f = self.connect("qmp")
        self.f.readline()
        threading.Thread(target=self.listen, daemon=True).start()
        self.qmp("qmp_capabilities")
        self.serial = self.connect("ser")
        threading.Thread(target=lambda: [None for _ in iter(lambda: self.serial.read(1), "")], daemon=True).start()

    def tree(self, n):
        """The devices of the `hub` load's `n`th coming, the hub first."""
        rows = (("usb-hub", "1", "hub"), ("usb-storage", "1.1", "dev0"), ("usb-hub", "1.2", "low"), ("usb-kbd", "1.2.1", "kbd"), ("usb-mouse", "1.2.2", "mouse"))
        return [dict(driver=t, bus="xhci.0", port=p, id=f"{i}n{n}", **({"drive": "st0"} if t == "usb-storage" else {})) for t, p, i in rows]

    def tell(self, word):
        self.camera.stdin.write(word + "\n")
        self.camera.stdin.flush()

    def connect(self, name):
        for _ in range(200):
            try:
                s = socket.socket(socket.AF_UNIX)
                s.connect(f"{d}/{name}")
                return s.makefile("rw", errors="replace")
            except OSError:
                time.sleep(0.05)
        raise SystemExit("guest: no socket")

    def listen(self):
        for l in self.f:
            m = json.loads(l)
            if m.get("event") == "DEVICE_DELETED":
                self.deleted.add(m["data"].get("device"))
            elif "return" in m or "error" in m:
                self.answers.append(m)

    def qmp(self, cmd, **kw):
        with self.lock:
            n = len(self.answers)
            self.f.write(json.dumps({"execute": cmd, "arguments": kw}) + "\n")
            self.f.flush()
            while len(self.answers) == n:
                if self.q.poll() is not None:
                    raise SystemExit("guest: qemu has ended")
                time.sleep(0.0005)
            if "error" in self.answers[-1]:
                print("qmp:", cmd, kw, self.answers[-1]["error"].get("desc"))
            return self.answers[-1].get("return")

    def text(self):
        return open(log, errors="replace").read()

    def wait(self, pattern, n, limit=25.0):
        """Wait until the log has `n` matches of `pattern`."""
        end = time.time() + limit
        while len(re.findall(pattern, self.text())) < n:
            if what != "shell" and "panic" in self.text() or self.q.poll() is not None or time.time() > end:
                return False
            time.sleep(0.004)
        return True

    def say(self, line):
        self.serial.write("\n" + line + "\n")  # what a keyboard typed ends first
        self.serial.flush()

    def pull(self, k, limit=25.0):
        path, n = self.sticks[k]
        gone = len(re.findall(r"usbdisk: disk\d+: reclaimed", self.text()))
        began = time.time()
        self.qmp("device_del", id=f"hubn{n}" if what == "hub" else f"dev{k}n{n}")
        while f"dev{k}n{n}" not in self.deleted and time.time() < began + 10:
            time.sleep(0.001)
        ok = self.wait(r"usbdisk: disk\d+: reclaimed", gone + 1, limit)
        return ok, time.time() - began

    def plug(self, k):
        path = self.sticks[k][0]
        with open(path + ".new", "rb") as new, open(path, "r+b") as old:
            shutil.copyfileobj(new, old, MIB)
        self.sticks[k][1] += 1
        up = len(re.findall(r"usbdisk: disk\d+: mbr", self.text()))
        began = time.time()
        for t in self.tree(self.sticks[k][1]) if what == "hub" else [dict(driver="usb-storage", bus="xhci.0", drive=f"st{k}", id=f"dev{k}n{self.sticks[k][1]}")]:
            self.qmp("device_add", **t)
        ok = self.wait(r"usbdisk: disk\d+: mbr", up + 1)
        return ok, time.time() - began

    def press(self, text):
        for c in text:
            code = {"\n": "ret", " ": "spc", "/": "slash", "-": "minus"}.get(c, c)
            for down in (True, False):
                self.qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": code}}}])
                time.sleep(0.02)

    def end(self):
        if what == "shell":
            try:
                self.press("poweroff\n")
            except OSError:
                pass  # the guest ended at the key
        else:
            self.say("off")
        try:
            self.q.wait(60)
        except subprocess.TimeoutExpired:
            print("guest: DID NOT END")
            self.q.terminate()
            self.q.wait()


def typist(g, stop, sent):
    codes = ["1", "2", "3", "4", "5", "6", "7", "8", "9"]
    while not stop.is_set():
        key = {"type": "qcode", "data": codes[sent[0] % 9]}
        for down in (True, False):
            g.qmp("input-send-event", events=[{"type": "key", "data": {"down": down, "key": key}}])
            time.sleep(0.012)
        g.qmp("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": 3}}])
        sent[0] += 1
        time.sleep(0.006)


def worst(times):
    times = sorted(times)
    return f"median {times[len(times) // 2]:.3f} s, longest {times[-1]:.3f} s" if times else "none"


def control():
    """When each control transfer began, by QEMU's trace."""
    found = re.findall(r"(\d{4}-\S+T[\d:.]+)Z usb_xhci_xfer_start .*slotid \d+, epid 1\b", open(log + ".trace").read())
    return [datetime.datetime.fromisoformat(t + "+00:00").timestamp() for t in found]


g = None
try:
    g = Guest()
    if not g.wait(r"Kernel debug shell active" if what == "shell" else r"load: started", 1, 60):
        print("guest: init did not start")
    began = time.time()
    if what in ("pulls", "two", "input", "hub"):
        gone, back, lost = [], [], 0
        stop, sent = threading.Event(), [0]
        if what in ("input", "hub"):
            g.wait(r"load: input: .* Mouse", 1)
            time.sleep(0.5)
            t = threading.Thread(target=typist, args=(g, stop, sent))
            t.start()
        for i in range(count):
            k = i % len(g.sticks)
            time.sleep(random.random() * 0.5)
            ok, s = g.pull(k)
            if not ok:
                print(f"pull {i}: NOT RECLAIMED in {s:.1f} s")
                lost += 1
                if g.q.poll() is not None or "panic" in g.text():
                    break
            else:
                gone.append(s)
            ok, s = g.plug(k)
            if not ok:
                print(f"plug {i}: NOT A DISK in {s:.1f} s")
                lost += 1
                break
            back.append(s)
        if what in ("input", "hub"):
            time.sleep(1)
            stop.set()
            t.join()
            time.sleep(0.5)
            print(f"sent: keys {sent[0]} motion {3 * sent[0]}")
            if os.environ.get("PS2"):  # calls, wall us, holds of the big lock, held us, waited us
                g.say("/sbin/busybox grep -E '^vector (33|44) ' /sys/kernel/debug/bkl/calls")
                g.wait("load: did", 1)
        print(f"pulls: {len(gone)} reclaimed, {lost} lost, in {time.time() - began:.0f} s; pull to reclaimed: {worst(gone)}; plug to disk: {worst(back)}")
    elif what == "camera":
        times, back = [], []
        for i in range(count):
            time.sleep(0.7 + random.random() * 1.5)
            gone, t0 = len(re.findall(r"usb: device: port \S+: gone", g.text())), time.time()
            g.tell("unplug")
            if not g.wait(r"usb: device: port \S+: gone", gone + 1, 10):
                print(f"camera: pull {i}: NOT SEEN")
            times.append(time.time() - t0)
            found, t0 = len(re.findall(r"uvc: found", g.text())), time.time()
            time.sleep(0.2)
            g.tell("plug")
            if not g.wait(r"uvc: found", found + 1, 10):
                print(f"camera: plug {i}: NOT FOUND")
                break
            back.append(time.time() - t0)
        time.sleep(2)
        print(f"camera: {len(back)} pulls in {time.time() - began:.0f} s; pull to gone: {worst(times)}; plug to found: {worst(back)}")
    elif what == "shell":
        time.sleep(1)
        g.press("help\n")
        print("shell: help by the USB keyboard:", g.wait("Show this help message", 1, 5))
        for i in range(count):
            print(f"shell: pull {i}: %s in %.3f s; plug: %s in %.3f s" % (*g.pull(0), *g.plug(0)))
        g.press("help\n")
        print("shell: help again:", g.wait("Show this help message", 2, 5))
    elif what == "suspend":
        time.sleep(3)
        for i in range(count):
            g.say("/sbin/busybox sh -c 'echo freeze >/sys/power/state'")
            print(f"suspend {i}: begun", g.wait("freeze: the processes are held", i + 1, 5), end="")
            time.sleep(1.5)
            early = len(re.findall("freeze: woken", g.text())) > i
            t0 = time.time()
            g.press("1")
            print(f", ended early {early}, ended by the key", g.wait("freeze: woken", i + 1, 5), f"in {time.time() - t0:.3f} s")
            time.sleep(0.5)
    elif what == "idle":
        time.sleep(5)
        g.say("/sbin/busybox cat /proc/interrupts /sys/kernel/debug/usb/pump")
        g.wait("load: did", 1)
        time.sleep(count)
        g.say("/sbin/busybox cat /proc/interrupts /sys/kernel/debug/usb/pump")
        g.wait("load: did", 2)
        parts = g.text().split("load: did")
        find = lambda name, p: re.search(r"^ *\d+:([ \d]+)LAPIC +timer" if name == "timer" else rf"^{name}(.*)$", p, re.M)
        for name in ("timer", "passes", "interrupts "):
            v = [sum(int(x) for x in re.findall(r"\b\d+\b", find(name, p).group(1))) for p in parts[:2] if find(name, p)]
            if len(v) == 2:
                print(f"idle: {name.strip()}: {(v[1] - v[0]) / count:.1f} a second")
    elif what == "speed":
        g.wait(r"usbdisk: disk1: mbr", 1)
        for i in range(count):
            g.say("speed")
            g.wait(r"load: did: speed", i + 1, 60)
            if i + 1 < count and not (g.pull(0)[0] and g.plug(0)[0]):
                print("speed: the stick did not come back")
                break
        times = re.findall(r"write (\d+) ms, read (\d+) ms of 16384 KiB(.*)", g.text())
        for k, name in enumerate(("8 MiB written and synced", "16 MiB read cold")):
            v = sorted(int(t[k]) for t in times)
            print(f"speed: {name}: median {v[len(v) // 2]} ms, {v[0]} to {v[-1]}, {len(v)} times; failed {sum('FAILED' in t[2] for t in times)}")
    elif what == "lost":
        time.sleep(count)
        look = "/sbin/busybox sh -c 'B=/sbin/busybox; $B cat /proc/uptime /sys/kernel/debug/usb/pump; $B grep -E \"^(usb|clock|wake|event|event_service|rearm|sched) \" /sys/kernel/debug/bkl/tick; $B grep -i timer /proc/interrupts'"
        g.say(look)
        time.sleep(6)
        ok, s = g.pull(0)
        g.say(look)
        time.sleep(0.5)
        print(f"lost: the pull of a stick at rest: {'reclaimed' if ok else 'NOT RECLAIMED'} in {s:.3f} s")
    elif what == "lamp":
        time.sleep(3)
        times, late = [], 0
        for i in range(count):
            before = len(control())
            t0 = time.time()
            g.say("lamp " + ("f" if i % 2 else "n"))
            g.wait("load: did: lamp", i + 1, 5)
            time.sleep(1.5)
            sent = control()[before:]
            times += [sent[0] - t0] if sent else []
            late += not sent
        print(f"lamp: {len(times)} sent to the keyboard, {late} not within 1.5 s; from the command to the transfer: {worst(times)}")
    elif what == "setup":
        g.wait(r"usbdisk: disk1: mbr", 1)
        g.say("setup")
        g.wait("load: did", 1)
    g.end()
    t = g.text()
    for l in re.findall(r"^.*(?:load: (?:disk|input: end|STUCK|HUNG|all done)|_us |^passes|^vector|FALLBACK|panic|lockdep:|WARN|usb: pump|did: s).*$", t, re.M)[:400]:
        print(l.strip()[:200])
    if what == "setup":
        w = open(f"{log}.writes", "rb").read()
        magic, version, entries, size = struct.unpack_from("<QQQI", w)
        at, lines = size, []
        for _ in range(entries):
            sector, n, flags, length = struct.unpack_from("<QQQQ", w, at)
            at += size + (0 if flags & 4 else n * size)
            lines.append(f"{'flush' if flags & 1 else 'discard' if flags & 4 else 'write'} {sector} {n}")
        os.unlink(f"{log}.writes")
        open(f"{log}.order", "w").write("\n".join(lines) + "\n")
        print(f"setup: {sum(l.startswith('write') for l in lines)} writes, {sum(l.startswith('flush') for l in lines)} flushes, {sum(int(l.split()[2]) for l in lines if l.startswith('write'))} sectors")
finally:
    if g and getattr(g, "camera", None):
        g.camera.terminate()
        g.camera.wait()
    if g and g.q.poll() is None:
        g.q.kill()
        g.q.wait()
    shutil.rmtree(d)
