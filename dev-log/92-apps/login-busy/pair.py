#!/usr/bin/env python3
"""pair.py: task 6865's comparison of a login's time on two busy kernels.

    pair.py OUT DISK KEY OLD NEW IDEBUSY STATLOG [ROUNDS [SECONDS]]

Two guests with four processors each run the installed system of DISK, a disk
of tests/system/systemd/mkdisk.sh, on overlays, one on the kernel OLD and one
on NEW, at the same time. Each guest's processors are held to four of the
host's, and the two places change hands every round, since the host's other
work and its processors are not alike. A round starts IDEBUSY on both, waits
10 s, and makes one login by SSH every 2 s on each, `true` as root with the
KEY, as memaccept's case 1 does, for SECONDS, 120 unless given. After every
fifth round both guests start afresh, so that no result hangs on one boot.

OUT gets `logins`, a line for each login: kernel, round, place, start, seconds
and exit status; `rounds`, a line for each round: IDEBUSY's counts and the
time QEMU's processors ran and waited for the host's; `NAME.ROUND.stat`,
STATLOG's lines and the kernel's rows before and after the round; and the
guests' consoles. The environment may give:

    MEMORY   each guest's memory, 8G unless given
    LOAD     IDEBUSY's programs, threads and MiB of heap, `4 9 300`
    FILL     the MiB of a tmpfs filled before the first round, 0
    CYCLE    the MiB that MEMLOAD, the program of tools/lenovo/memaccept/
             memload.c, sweeps in each round, 0
    SWAP     the GiB of a swap disk, 8; without one the system's start waits
             90 s for it
    DRAWBUF  the program of drawbuf.c, two of which then draw 20 pictures of
             1280 pages a second each on the kernel's fake i915
    WORDS    more words for the kernel's line; DRAWBUF needs rach2.i915fake
    PLACES   the host's processors for the two guests, `8-11,12-15`
"""

import json, os, signal, socket, subprocess, sys, threading, time

out, disk, key, old, new, busy, statlog = sys.argv[1:8]
rounds = int(sys.argv[8]) if len(sys.argv) > 8 else 10
seconds = int(sys.argv[9]) if len(sys.argv) > 9 else 120
memory = os.environ.get("MEMORY", "8G")
programs, threads, heap = os.environ.get("LOAD", "4 9 300").split()
fill = int(os.environ.get("FILL", "0"))
cycle, memload = int(os.environ.get("CYCLE", "0")), os.environ.get("MEMLOAD", "")
swap = int(os.environ.get("SWAP", "8"))
draw, words = os.environ.get("DRAWBUF", ""), os.environ.get("WORDS", "")
places = [[int(c) for c in range(int(p.split("-")[0]), int(p.split("-")[1]) + 1)]
          for p in os.environ.get("PLACES", "8-11,12-15").split(",")]
# The kernel's own counts before and after a round: the big lock's holds by
# entry, flushrows.patch's rows of the flushes where the kernel has them, and
# kswapd's processor time in hundredths of a second.
ROWS = ("{ echo rows; grep -E '^(tlb_row|bkl_hold_entry) ' /proc/stat; "
        "cut -d' ' -f2,14,15 $(grep -ls '(kswapd0)' /proc/[0-9]*/stat | head -n 1); }")
TRUE = "/run/current-system/sw/bin/true"
os.makedirs(out)
out = os.path.abspath(out)
lock = threading.Lock()


def say(text, name="log"):
    with lock, open(f"{out}/{name}", "a") as f:
        f.write(text + "\n")
    if name == "log":
        print(time.strftime("%H:%M:%S"), text, flush=True)


class Guest:
    """One guest on the kernel file `kernel`, called `name`."""

    def __init__(self, name, kernel):
        self.name, self.kernel, self.boots, self.qemu = name, os.path.abspath(kernel), 0, None

    def start(self):
        self.boots += 1
        base = f"{out}/{self.name}"
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        overlay = f"{base}.qcow2"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b", os.path.abspath(disk), overlay],
                       check=True)
        more = []
        if swap:
            image = f"{base}.swap"
            subprocess.run(["truncate", "-s", f"{swap * 1024 + 2}M", image], check=True)
            subprocess.run(["sfdisk", "-q", image], check=True, text=True,
                           input=f"label: gpt\nstart=2048, size={swap * 2097152}, type=swap\n")
            subprocess.run(["mkswap", "-q", "-L", "swap", "-o", "1048576", image, str(swap << 20)], check=True)
            more = ["-drive", f"file={image},format=raw,if=virtio,cache=unsafe"]
        mac = "52:54:00:12:34:56"
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", "kvm", "-cpu", "host,invtsc=on",
             "-m", memory, "-smp", "4", "-kernel", self.kernel, "-no-reboot", "-append",
             "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2 "
             f"rach2.ifaddr={mac},10.0.2.15/24,10.0.2.2 {words}",
             "-drive", f"file={overlay},format=qcow2,if=none,id=d0,cache=unsafe", "-device", "ahci,id=ahci",
             "-device", "ide-hd,drive=d0,bus=ahci.0", "-device", "virtio-rng-pci",
             "-nic", f"user,model=virtio-net-pci,mac={mac},hostfwd=tcp:127.0.0.1:{self.port}-:22",
             *(["-device", "edu"] if draw else []),
             "-qmp", f"unix:{base}.qmp,server=on,wait=off", "-serial", f"file:{base}.{self.boots}.serial"] + more,
            stdin=subprocess.DEVNULL)
        end = time.time() + 120
        while self.ssh("true", 10)[0] != 0:
            if time.time() > end or self.qemu.poll() is not None or "denied" in self.error:
                raise SystemExit(f"{self.name}: no login after the start: {self.error}")
            time.sleep(1)
        self.ssh("systemctl is-system-running --wait", 180)
        for path in [busy, statlog] + [memload] * bool(cycle) + [draw] * bool(draw):
            with open(path, "rb") as f:
                self.ssh(f"cat > /root/{os.path.basename(path)}; chmod 755 /root/{os.path.basename(path)}", data=f.read())
        self.ssh("systemctl stop display-manager greetd rdpd rdpd.socket 2> /dev/null")
        if fill:
            self.ssh(f"mkdir -p /fill && mount -t tmpfs -o size={fill + 64}m fill /fill && "
                     f"head -c {fill}M /dev/urandom > /fill/f", 300)
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(f"{base}.qmp")
            f = s.makefile("rw")
            f.readline()
            for c in "qmp_capabilities", "query-cpus-fast":
                f.write(json.dumps({"execute": c}) + "\n")
                f.flush()
                answer = json.loads(f.readline())
            self.cpus = [c["thread-id"] for c in answer["return"]]
        say(f"{self.name}: boot {self.boots}: " + self.ssh("cat /proc/version; grep -E 'MemTotal|SwapTotal' /proc/meminfo")[1]
            .replace("\n", "; "))

    def ssh(self, command, limit=60, data=None):
        """The status and the output of COMMAND on a login of its own."""
        try:
            r = subprocess.run(
                ["ssh", "-F", "/dev/null", "-i", key, "-p", str(self.port), "-o", "BatchMode=yes", "-o",
                 f"ConnectTimeout={limit}", "-o", "LogLevel=ERROR", "-o", "UserKnownHostsFile=/dev/null", "-o",
                 "StrictHostKeyChecking=no", "root@127.0.0.1", command],
                input=data if data is not None else b"", capture_output=True, timeout=limit)
            self.error = r.stderr.decode(errors="replace").strip()
            return r.returncode, r.stdout.decode(errors="replace").strip()
        except subprocess.TimeoutExpired:
            self.error = "no answer"
            return 255, ""

    def waited(self):
        """The seconds the guest's processors ran, and waited for the host's."""
        run = wait = 0
        for t in self.cpus:
            with open(f"/proc/{self.qemu.pid}/task/{t}/schedstat") as f:
                a = f.read().split()
            run, wait = run + int(a[0]) / 1e9, wait + int(a[1]) / 1e9
        return run, wait

    def stop(self):
        if self.qemu and self.qemu.poll() is None:
            self.ssh("sync; poweroff -f", 10)
            try:
                self.qemu.wait(20)
            except subprocess.TimeoutExpired:
                self.qemu.kill()
                self.qemu.wait()
        for end in "qcow2", "swap", "qmp":
            if os.path.exists(f"{out}/{self.name}.{end}"):
                os.unlink(f"{out}/{self.name}.{end}")

    def round(self, number, place):
        for t, c in zip(self.cpus, places[place]):
            os.sched_setaffinity(t, {c})
        load = seconds + 15
        held = subprocess.Popen(
            ["ssh", "-F", "/dev/null", "-i", key, "-p", str(self.port), "-o", "BatchMode=yes", "-o", "LogLevel=ERROR",
             "-o", "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no", "root@127.0.0.1",
             f"{ROWS} > /root/rows; " +
             (f"timeout -s TERM {load} /root/memload cycle {cycle} 0 > /root/cycle & " if cycle else "") +
             (f"for i in 1 2; do /root/drawbuf {load} 1280 20 & done > /root/draw 2>&1; " if draw else "") +
             f"/root/statlog {load} > /root/stat & /root/idebusy {programs} {threads} {heap} {load} {TRUE}; wait; "
             f"{ROWS} >> /root/rows; cat /root/stat /root/rows; tail -n 1 /root/cycle 2> /dev/null; "
             "cat /root/draw 2> /dev/null; dmesg | tail -n 3"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        time.sleep(10)
        before, first = self.waited(), time.time()
        made = 0
        while time.time() < first + seconds:
            start = time.time()
            status, _ = self.ssh("true", 60)
            took = time.time() - start
            say(f"{self.name} {number} {place} {start:.3f} {took:.3f} {status}", "logins")
            made += 1
            time.sleep(max(0, start + 2 - time.time()))
        after = self.waited()
        text = held.communicate(timeout=300)[0].decode(errors="replace")
        with open(f"{out}/{self.name}.{number}.stat", "w") as f:
            f.write(text)
        line = next((l for l in text.splitlines() if l.startswith("idebusy: ")), "idebusy: no counts")
        say(f"{self.name} {number} {place} logins {made} ran {after[0] - before[0]:.1f} waited "
            f"{after[1] - before[1]:.1f} {line}", "rounds")


def figures(times):
    t = sorted(times)
    return (f"{len(t)} logins, median {t[(len(t) - 1) // 2]:.2f}, 99% {t[max(0, -(-len(t) * 99 // 100) - 1)]:.2f}, "
            f"longest {t[-1]:.2f}, over 1, 2, 3 s: " + ", ".join(str(sum(x > b for x in t)) for b in (1, 2, 3)))


def report(number):
    with open(f"{out}/logins") as f:
        rows = [l.split() for l in f]
    for g in guests:
        mine = [r for r in rows if r[0] == g.name]
        say(f"after round {number}: {g.name}: {figures([float(r[4]) for r in mine])}, "
            f"failed {sum(r[5] != '0' for r in mine)}; this round: "
            f"{figures([float(r[4]) for r in mine if r[1] == str(number)])}")


def both(work):
    """Run WORK on both guests at once and pass its failure on."""
    wrong = []

    def one(g, i):
        try:
            work(g, i)
        except BaseException as e:  # noqa: B902 - the main thread raises it
            wrong.append(e)

    ts = [threading.Thread(target=one, args=(g, i)) for i, g in enumerate(guests)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    if wrong:
        raise wrong[0]


guests = [Guest("old", old), Guest("new", new)]
signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
try:
    for r in range(1, rounds + 1):
        if r % 5 == 1:
            both(lambda g, i: (g.stop(), g.start()))
        both(lambda g, i: g.round(r, (i + r) % 2))
        report(r)
finally:
    for g in guests:
        g.stop()
