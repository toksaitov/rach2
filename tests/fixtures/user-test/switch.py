#!/usr/bin/env python3
"""switch.py: time U3's change of the system, GNOME Mines added, on one kernel.

Usage: python3 -I tests/fixtures/user-test/switch.py [-l LINUX | -k KERNEL] [-p] DIR DISK

It makes DIR, which must not exist, and starts DISK, an installed disk that
disk.py made, on a fresh overlay in it with
../../system/installed-desktop/run.sh: on Rach2 through the disk's own GRUB,
or with -k on the Rach2 kernel KERNEL in place of the disk's, or with -l on
the NixOS Linux kernel and initrd in the directory LINUX that `nix-build
nix/reference/installed.nix` made, each with the words of the disk's menu
entry on its line. Once every unit has started and the machine
has rested for a while, it adds system/mines.nix to /etc/nixos/configuration.nix
and runs `nixos-rebuild switch`, each line of whose output it stamps with the
host's clock as it comes. Then it checks that the new generation has GNOME
Mines, switches the machine off and removes the overlay. It stops no machine
and removes no overlay but the one it started in DIR.

DIR/switch.log is the stamped output and DIR/result.json the figures: the five
intervals of the switch, which begin at the start, the build plan, the start
of system-path's build, the first build after system-path's links are made
and the activation, and end at the end; the processor time of the whole
machine in the kernel and in programs, and its idle time, from /proc/stat; the
disk's flushes, writes and reads from QEMU's counters; and the host's load
meanwhile, with the share of the time the host's disk that holds DIR was busy
and its flushes a second, from /proc/diskstats. With -p on Rach2 it also has the kernel profile every tick in
kernel mode, debugfs's bkl/profile, and count the big lock's holds,
bkl/calls, from one boundary of the intervals to the next, and keeps both in
DIR/profile.N, N the interval's number.

The status is 0 when the switch ended with GNOME Mines, 1 otherwise and 2 for
a wrong usage.
"""

import json
import os
import re
import socket
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
RUN = os.path.join(REPO, "tests/system/installed-desktop/run.sh")
MINES = os.path.join(HERE, "system/mines.nix")
# The words of the candidate's entry in the menu that disk.py writes, as
# tests/system/generations/check.py names the disk and its partitions.
DISK_ID = "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001"
LINE = ("rach2.rootimage=%s,5:/nixos/root.ext2 rach2.root=%s,3 rach2.rootfstype=ext2 "
        "rach2.boot=%s,1 rach2.slot=candidate rach2.desktop=xfce" % ((DISK_ID,) * 3))
# Seconds the machine rests after its start, for what the boot left to end.
REST = 30
DEBUG = "/sys/kernel/debug/bkl"
# The boundaries of the intervals, after the start, in order.
MARKS = ("plan", "path", "after", "activate")


class Failed(Exception):
    """A step failed; the message says which."""


class Machine:
    """One machine of run.sh, in the directory `state`."""

    def __init__(self, state, disk, linux, kernel):
        self.state = state
        self.env = dict(os.environ, RACH2_DESKTOP=state, RACH2_DESKTOP_INSTALLED=disk)
        if linux:
            self.env["RACH2_DESKTOP_LINUX"] = linux
        if kernel:
            self.env["RACH2_DESKTOP_KERNEL"] = kernel
        self.line = bool(linux or kernel)
        self.started = False

    def start(self):
        """Boot the disk on a fresh overlay in the new directory and wait for
        its units."""
        args = ["sh", RUN, "start"] + (LINE.split() if self.line else [])
        self.started = True
        if subprocess.run(args, env=self.env, check=False).returncode != 0:
            raise Failed("the machine did not start")

    def ssh(self, command, data=None):
        """Run `command` as root; returns its standard output."""
        with open(os.path.join(self.state, "port"), encoding="ascii") as f:
            port = f.read().strip()
        done = subprocess.run(
            ["ssh", "-F", "/dev/null", "-i", os.path.join(self.state, "key"), "-p", port,
             "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
             "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=60", "root@127.0.0.1", command],
            input=data, capture_output=True, check=False)
        if done.returncode != 0:
            raise Failed("%s: %s" % (command.split("\n")[0], done.stderr.decode(errors="replace")))
        return done.stdout.decode(errors="replace")

    def stream(self, command):
        """Start `command` as root; returns the process, whose output is a pipe."""
        with open(os.path.join(self.state, "port"), encoding="ascii") as f:
            port = f.read().strip()
        return subprocess.Popen(
            ["ssh", "-F", "/dev/null", "-i", os.path.join(self.state, "key"), "-p", port,
             "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
             "-o", "LogLevel=ERROR", "root@127.0.0.1", command],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def qmp(self, command):
        """Run a QMP command; returns its answer's `return`."""
        s = socket.socket(socket.AF_UNIX)
        s.connect(os.path.join(self.state, "qmp"))
        f = s.makefile("rw")
        f.readline()
        for message in ({"execute": "qmp_capabilities"}, {"execute": command}):
            f.write(json.dumps(message) + "\n")
            f.flush()
            while True:
                answer = json.loads(f.readline())
                if "return" in answer or "error" in answer:
                    break
        s.close()
        if "error" in answer:
            raise Failed("qmp %s: %s" % (command, answer["error"]))
        return answer["return"]

    def stop(self):
        """Switch off the machine that start began, wait for its QEMU and
        remove its overlay; nothing when start was not called."""
        if not self.started:
            return
        try:
            with open(os.path.join(self.state, "pid"), encoding="ascii") as f:
                pid = int(f.read())
        except (OSError, ValueError):
            pid = 0
        try:
            self.ssh("systemctl poweroff")
        except Failed:
            pass
        for _ in range(120):
            if not pid or not alive(pid):
                break
            time.sleep(1)
        if pid and alive(pid):
            os.kill(pid, 15)
            for _ in range(30):
                if not alive(pid):
                    break
                time.sleep(1)
        overlay = os.path.join(self.state, "disk.qcow2")
        if os.path.exists(overlay):
            os.remove(overlay)


def alive(pid):
    """Whether process `pid` is there."""
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    return True


def disk(machine):
    """The disk's counters: flushes, writes and reads, with bytes."""
    total = {}
    for device in machine.qmp("query-blockstats"):
        for key, value in device.get("stats", {}).items():
            if isinstance(value, int) and key.split("_")[0] in ("flush", "wr", "rd"):
                total[key] = total.get(key, 0) + value
    return total


def guest(machine):
    """The guest's uptime and its processors' time from /proc/stat, in
    seconds, and the big lock's wait where the kernel counts it."""
    text = machine.ssh("cat /proc/uptime /proc/stat")
    lines = text.splitlines()
    numbers = [float(n) for n in lines[1].split()[1:]]
    names = ("user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal")
    figures = {"uptime": float(lines[0].split()[0])}
    figures.update({name: numbers[i] / 100 for i, name in enumerate(names)})
    for line in lines:
        if line.startswith("bkl_wait_us "):
            figures["bkl_wait"] = int(line.split()[1]) / 1e6
    return figures


class Host(threading.Thread):
    """Read the host's load, its processors and the disk that holds `path`
    every five seconds."""

    def __init__(self, path):
        super().__init__(daemon=True)
        st = os.stat(path)
        self.device = (os.major(st.st_dev), os.minor(st.st_dev))
        self.loads = []
        self.first = self.read() + (self.disk(), time.monotonic())
        self.last = self.first
        self.running = True

    @staticmethod
    def read():
        """The host's busy and total time from /proc/stat. Its first eight
        fields hold all the time; guest and guest_nice, after them, are
        counted in user and nice already."""
        with open("/proc/stat", encoding="ascii") as f:
            numbers = [int(n) for n in f.readline().split()[1:9]]
        return sum(numbers) - numbers[3] - numbers[4], sum(numbers)

    def disk(self):
        """The disk's milliseconds with requests in flight and its flushes,
        from /proc/diskstats, or None when it has no line there."""
        with open("/proc/diskstats", encoding="ascii") as f:
            for line in f:
                words = line.split()
                if (int(words[0]), int(words[1])) == self.device:
                    return int(words[12]), int(words[18]) if len(words) > 18 else 0
        return None

    def run(self):
        while self.running:
            with open("/proc/loadavg", encoding="ascii") as f:
                self.loads.append(float(f.read().split()[0]))
            self.last = self.read() + (self.disk(), time.monotonic())
            time.sleep(5)

    def figures(self):
        """The mean of the 1-minute load, the share of the processors busy,
        and the share of the time the disk had requests in flight and its
        flushes a second."""
        self.running = False
        busy = self.last[0] - self.first[0]
        total = self.last[1] - self.first[1]
        result = {"load": round(sum(self.loads) / max(len(self.loads), 1), 1),
                  "busy": round(busy / max(total, 1), 2), "threads": os.cpu_count()}
        seconds = self.last[3] - self.first[3]
        if self.first[2] and self.last[2] and seconds > 0:
            result["disk_busy"] = round((self.last[2][0] - self.first[2][0]) / 1000 / seconds, 2)
            result["disk_flushes"] = round((self.last[2][1] - self.first[2][1]) / seconds)
        return result


def mark(line, seen):
    """The boundary `line` begins, if it begins one not yet seen."""
    if "plan" not in seen and re.search(r"derivations? will be built|paths? will be fetched", line):
        return "plan"
    if "path" not in seen and re.search(r"building '/nix/store/[^']*-system-path\.drv'", line):
        return "path"
    if "links" not in seen and re.search(r"created \d+ symlinks in user environment", line):
        return "links"
    if "links" in seen and "after" not in seen and line.startswith("building '"):
        return "after"
    if "activate" not in seen and "switch-to-configuration switch" in line:
        return "activate"
    return None


def profile(machine, n, reset):
    """Keep the profile and the counts of interval `n` in DIR/profile.N, and
    start the next interval's when `reset`."""
    text = machine.ssh("cat %s/profile %s/calls" % (DEBUG, DEBUG) +
                       ("; echo kernel > %s/profile; echo > %s/calls" % (DEBUG, DEBUG)
                        if reset else ""))
    with open(os.path.join(machine.state, "profile.%d" % n), "w", encoding="ascii") as f:
        f.write(text)


def snapshot(machine, name, snaps):
    """Keep the guest's and the disk's counters at boundary `name` in `snaps`."""
    try:
        snaps[name] = (guest(machine), disk(machine))
    except (Failed, OSError, ValueError) as e:
        print("switch: counters at %s: %s" % (name, e), file=sys.stderr)


def switch(machine, sample, snaps):
    """Run the switch, keeping the counters at each boundary in `snaps`;
    returns the stamps of the boundaries and the switch's status."""
    machine.ssh("cat > /etc/nixos/mines.nix", open(MINES, "rb").read())
    machine.ssh("sed -i 's|imports = \\[|&\\n    ./mines.nix|' /etc/nixos/configuration.nix && "
                "grep -q ./mines.nix /etc/nixos/configuration.nix")
    if sample:
        machine.ssh("echo kernel > %s/profile; echo > %s/calls" % (DEBUG, DEBUG))
    stamps = {}
    keeps = []
    log = open(os.path.join(machine.state, "switch.log"), "w", encoding="utf-8")
    t0 = time.monotonic()
    process = machine.stream("nixos-rebuild switch; s=$?; echo; echo switch: status $s")
    status = None
    for raw in process.stdout:
        now = time.monotonic() - t0
        line = raw.decode(errors="replace").rstrip("\n")
        log.write("%8.2f %s\n" % (now, line))
        log.flush()
        found = mark(line, stamps)
        if found:
            stamps[found] = now
            if found in MARKS:
                keep = threading.Thread(target=snapshot, args=(machine, found, snaps))
                keep.start()
                keeps.append(keep)
            if sample and found in MARKS:
                n = MARKS.index(found) + 1
                keep = threading.Thread(target=profile, args=(machine, n, True))
                keep.start()
                keeps.append(keep)
        found = re.match(r"switch: status (\d+)$", line)
        if found:
            status = int(found.group(1))
    process.wait()
    stamps["end"] = time.monotonic() - t0
    log.close()
    for keep in keeps:
        keep.join()
    if sample:
        profile(machine, len(MARKS) + 1, False)
    return stamps, status


def change(before, after):
    """The guest's and the disk's counters from `before` to `after`."""
    kept = ("flush_operations", "wr_operations", "rd_operations", "wr_bytes", "rd_bytes",
            "flush_total_time_ns")
    return ({k: round(after[0][k] - before[0][k], 1) for k in after[0] if k in before[0]},
            {k: after[1][k] - before[1].get(k, 0) for k in after[1] if k in kept})


def main(args):
    """Time one switch as the module's text says; returns the status."""
    linux = kernel = None
    sample = False
    while args and args[0].startswith("-"):
        if args[0] == "-l" and len(args) > 1:
            linux = os.path.abspath(args[1])
            args = args[2:]
        elif args[0] == "-k" and len(args) > 1:
            kernel = os.path.abspath(args[1])
            args = args[2:]
        elif args[0] == "-p":
            sample = True
            args = args[1:]
        else:
            break
    if len(args) != 2 or (sample and linux) or (linux and kernel):
        print("usage: switch.py [-l LINUX | -k KERNEL] [-p] DIR DISK", file=sys.stderr)
        return 2
    state, image = (os.path.abspath(a) for a in args)
    try:
        os.makedirs(state)
    except OSError as e:
        print("switch: %s: %s; give a directory that does not exist" % (state, e.strerror),
              file=sys.stderr)
        return 2
    machine = Machine(state, image, linux, kernel)
    result = {"kernel": "linux" if linux else kernel or "rach2"}
    try:
        machine.start()
        time.sleep(REST)
        result["uname"] = machine.ssh("uname -r").strip()
        host = Host(state)
        host.start()
        before = (guest(machine), disk(machine))
        snaps = {"start": before}
        stamps, status = switch(machine, sample, snaps)
        after = (guest(machine), disk(machine))
        snaps["end"] = after
        result["host"] = host.figures()
        result["status"] = status
        result["mines"] = machine.ssh(
            "test -x /run/current-system/sw/bin/gnome-mines && echo yes || echo no").strip()
        bounds = ["start"] + list(MARKS) + ["end"]
        stamps["start"] = 0.0
        result["intervals"] = [round(stamps[b] - stamps[a], 1) if a in stamps and b in stamps
                               else None for a, b in zip(bounds, bounds[1:])]
        result["whole"] = round(stamps["end"], 1)
        result["guest"] = change(before, after)[0]
        result["disk"] = change(before, after)[1]
        result["each"] = [change(snaps[a], snaps[b]) if a in snaps and b in snaps else None
                          for a, b in zip(bounds, bounds[1:])]
    except (Failed, OSError, KeyError, ValueError) as e:
        print("switch: %s" % e, file=sys.stderr)
        result["error"] = str(e)
    finally:
        machine.stop()
    with open(os.path.join(state, "result.json"), "w", encoding="ascii") as f:
        json.dump(result, f, indent=1)
    print("switch: %s: %s" % (state, json.dumps(result)))
    return 0 if result.get("status") == 0 and result.get("mines") == "yes" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
