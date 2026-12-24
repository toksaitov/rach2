#!/usr/bin/env python3
"""turns.py: task 6875's logins on a busy machine as its memory runs short,
with the disk's command queue and without it, in turn.

    turns.py OUT DISK KEY BIN ROUNDS NAME=KERNEL,MODE[,WORD]...

Each NAME is a guest on the kernel file KERNEL. One runs at a time: each boots,
makes EACH rounds, 2, and stops, and the order is turned round after each pass,
so that what else the host does falls on all alike. A guest has four processors
held together to CAP of one of the host's, 130%, so that they are
about as slow as the LENOVO's. Its system and its swap are the two partitions
of DISK on one AHCI disk, which slowdisk.c serves in MODE, `pass` or `fifo`, at
SPEED, `160 500 50 100`; what a guest writes goes with it. WORD, such as
rach2.noncq, joins the kernel's line. BIN has slowdisk, idebusy, statlog,
memload and reads.

A round first puts FILL MiB, 2048, of MEMORY, 4G, in a tmpfs. Then it makes a
login by SSH every 2 s, `true` as root with KEY, while idebusy keeps LOAD, 4
programs of 9 threads and 200 MiB, ready, and reads.c faults in pages of the
store's files READS times a second, 160 unless given and none for 0. After 10 s memload sweeps CYCLE MiB,
1536, which do not fit, so that the writes to swap begin; LENGTH s, 70, after its
start the round ends. ROUNDS is each guest's.

OUT gets `logins`, a line each: name, round, start, seconds, exit status;
NAME.ROUND.stat, statlog's lines with the processor time of the kernel's threads, 1/100 s, before and after; NAME.ROUND.log,
the kernel's log; and NAME.BOOT.disk, slowdisk's lines.
"""

import os, signal, socket, subprocess, sys, time

out, disk, key, tools, rounds = sys.argv[1:6]
arms = [a.split("=", 1) for a in sys.argv[6:]]
get = os.environ.get
cap, speed, load = get("CAP", "130"), get("SPEED", "160 500 50 100").split(), get("LOAD", "4 9 200")
fill, cycle, memory = get("FILL", "2048"), get("CYCLE", "1536"), get("MEMORY", "4G")
length, each = int(get("LENGTH", "70")), int(get("EACH", "2"))
reads = get("READS", "160")
TRUE = "/run/current-system/sw/bin/true"
os.makedirs(out)
out = os.path.abspath(out)


def say(text, name="log"):
    with open(f"{out}/{name}", "a") as f:
        f.write(text + "\n")
    if name == "log":
        print(time.strftime("%H:%M:%S"), text, flush=True)


class Guest:
    def __init__(self, name, rest):
        self.name, (self.kernel, self.mode, *words) = name, rest.split(",")
        self.words, self.boots, self.qemu, self.disk = " ".join(words), 0, None, None

    def start(self, ready=True):
        """Boot, and make it ready for a round."""
        self.boots += 1
        base = f"{out}/{self.name}"
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        with open(f"{base}.{self.boots}.disk", "w") as f:
            self.disk = subprocess.Popen([f"{tools}/slowdisk", disk, f"{base}.sock", self.mode, *speed], stdout=f)
        while not os.path.exists(f"{base}.sock"):
            time.sleep(0.05)
        mac, unit = "52:54:00:12:34:56", f"turns-{os.getpid()}-{self.name}-{self.boots}"
        self.qemu = subprocess.Popen(
            ["systemd-run", "--user", "--scope", "--quiet", "--collect", "-p", "Delegate=yes", f"--unit={unit}",
             "qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", "kvm", "-cpu", "host,invtsc=on",
             "-name", "turns,debug-threads=on", "-m", memory, "-mem-prealloc", "-smp", "4", "-kernel", self.kernel,
             "-no-reboot", "-append",
             "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2 "
             f"rach2.ifaddr={mac},10.0.2.15/24,10.0.2.2 {self.words}",
             "-blockdev", f"driver=nbd,node-name=d0,server.type=unix,server.path={base}.sock",
             "-device", "ahci,id=ahci", "-device", "ide-hd,drive=d0,bus=ahci.0", "-device", "virtio-rng-pci",
             "-nic", f"user,model=virtio-net-pci,mac={mac},hostfwd=tcp:127.0.0.1:{self.port}-:22",
             "-serial", f"file:{base}.{self.boots}.serial"], stdin=subprocess.DEVNULL)
        self.hold()
        end = time.time() + 150
        while self.ssh("true", 10)[0] != 0:
            if time.time() > end or self.qemu.poll() is not None or "denied" in self.error:
                raise SystemExit(f"{self.name}: no login after the start: {self.error}")
            time.sleep(0.5)
        if not ready:
            return
        for name in "idebusy", "statlog", "memload", "reads":
            with open(f"{tools}/{name}", "rb") as f:
                self.ssh(f"cat > /root/{name}; chmod 755 /root/{name}", data=f.read())
        # The memory settings of nix/memory, which the base system leaves out.
        self.ssh("systemctl stop display-manager greetd rdpd rdpd.socket 2> /dev/null; mkdir -p /fill; "
                 "cd /sys/module/zswap/parameters && echo lz4 > compressor; echo 20 > max_pool_percent; echo Y > enabled; "
                 "sysctl -q vm.swappiness=100 vm.page-cluster=0 vm.watermark_scale_factor=125 vm.overcommit_memory=0; "
                 "swapon -p 10 /dev/disk0p2; find /nix/store -type f -size +256k > /root/names")
        said = self.ssh("cat /proc/swaps | tail -n 1; dmesg | grep -E 'ahci: port 0: NCQ|crypt: XTS'")[1]
        say(f"{self.name}: boot {self.boots}: " + said.replace("\n", "; "))

    def hold(self):
        """Hold the guest's processors, and nothing else of QEMU, to `cap`."""
        task, cpus = f"/proc/{self.qemu.pid}/task", []
        while len(cpus) < 4 and self.qemu.poll() is None:
            time.sleep(0.05)
            cpus = []
            for t in os.listdir(task):
                with open(f"{task}/{t}/comm") as f:
                    if f.read().startswith("CPU "):
                        cpus.append(t)
        if cap == "0":
            return
        with open(f"/proc/{self.qemu.pid}/cgroup") as f:
            group = "/sys/fs/cgroup" + f.read().strip().split("::")[1]
        os.makedirs(f"{group}/cpus", exist_ok=True)
        for path, text in [("cpus/cgroup.type", "threaded"), ("cgroup.subtree_control", "+cpu"),
                           *[("cpus/cgroup.threads", t) for t in cpus],
                           ("cpus/cpu.max", f"{int(cap) * 40} 4000")]:
            with open(f"{group}/{path}", "w") as f:
                f.write(text)

    def ssh(self, command, limit=60, data=b""):
        """The status and the output of COMMAND on a login of its own."""
        try:
            r = subprocess.run(self.line(command), input=data, capture_output=True, timeout=limit)
            self.error = r.stderr.decode(errors="replace").strip()
            return r.returncode, r.stdout.decode(errors="replace").strip()
        except subprocess.TimeoutExpired:
            self.error = "no answer"
            return 255, ""

    def line(self, command):
        return ["ssh", "-F", "/dev/null", "-i", key, "-p", str(self.port), "-o", "BatchMode=yes", "-o",
                "ConnectTimeout=60", "-o", "LogLevel=ERROR", "-o", "UserKnownHostsFile=/dev/null", "-o",
                "StrictHostKeyChecking=no", "root@127.0.0.1", command]

    def stop(self):
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()
        if self.disk:
            self.disk.kill()
            self.disk.wait()

    def round(self, number):
        say(f"{self.name} {number}: the host's load {os.getloadavg()[0]:.1f}")
        kswapd = "cut -d' ' -f14,15 $(grep -ls '(kswapd0)' /proc/[0-9]*/stat | head -n 1)"
        # The kernel's threads, which have no memory of their own.
        threads = "awk '$23 == 0 && $14 + $15 > 0 { print \"thread\", $2, $14 + $15 }' /proc/[0-9]*/stat 2> /dev/null"
        held = subprocess.Popen(self.line(
            f"mount -t tmpfs -o size={int(fill) + 64}m fill /fill; /root/memload fill /fill/f {fill} 11 > /dev/null; "
            f"echo ready; dmesg -C; echo kswapd $({kswapd}) > /root/k; {threads} >> /root/k; /root/statlog {length} > /root/stat & "
            f"timeout {length + 5} dmesg -w > /run/kmsg & /root/idebusy {load} {length} {TRUE} > /root/busy & "
            + (f"/root/reads {reads} {length} < /root/names > /root/reads.out & " if reads != "0" else "") +
            f"sleep 10; echo cycle $(cut -d' ' -f1 /proc/uptime) >> /root/k; "
            f"timeout -s TERM {length - 10} /root/memload cycle {cycle} 0 > /root/cycle; wait; "
            f"echo kswapd $({kswapd}) >> /root/k; {threads} >> /root/k; umount /fill; "
            "cat /root/k /root/stat /root/busy /root/reads.out; tail -n 1 /root/cycle; echo ==; cat /run/kmsg; rm /run/kmsg"),
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        held.stdout.readline()
        first = time.time()
        while time.time() < first + length:
            start = time.time()
            status, _ = self.ssh("true")
            say(f"{self.name} {number} {start:.3f} {time.time() - start:.3f} {status}", "logins")
            time.sleep(max(0, start + 2 - time.time()))
        text = held.communicate(timeout=300)[0].decode(errors="replace").split("\n==\n")
        for end, part in zip(("stat", "log"), text):
            with open(f"{out}/{self.name}.{number}.{end}", "w") as f:
                f.write(part + "\n")


if __name__ == "__main__":
    guests = [Guest(*a) for a in arms]
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        for first in range(1, int(rounds) + 1, each):
            for g in guests:
                g.start()
                for r in range(first, min(first + each, int(rounds) + 1)):
                    g.round(r)
                g.stop()
                with open(f"{out}/logins") as f:
                    t = sorted(float(l.split()[3]) for l in f if l.split()[0] == g.name)
                say(f"{g.name}: {len(t)} logins, median {t[len(t) // 2]:.2f}, longest {t[-1]:.2f}, "
                    f"over 1, 2, 3 s: {[sum(x > b for x in t) for b in (1, 2, 3)]}")
            guests.reverse()
    finally:
        for g in guests:
            g.stop()
