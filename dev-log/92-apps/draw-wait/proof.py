#!/usr/bin/env python3
"""proof.py: show on a machine that draws go on while memory is short, and
that every pixel drawn meanwhile is right.

Usage: python3 -I dev-log/92-apps/draw-wait/proof.py [-p PART,...] [-s] DIR \\
           PROBE BIN SSH-ARGUMENT...

DIR is a new directory of this host for the records, PROBE rdp-probe, which
`make ARCH=x86_64 build/nix/rdp/rdp-probe` builds, SSH-ARGUMENTs are ssh(1)'s
for a login as root: options, then root@MACHINE, and BIN holds five static
programs for x86-64, each built by
`cc -O2 -static -I/usr/include/libdrm -o BIN/NAME NAME.c`: drawer, drawcheck
and pattern of this directory, gemforce of ../case1-probes, and memload of
tools/lenovo/memaccept. The parts, all of them unless -p names some:

  clients  gemforce for 45 s, 2 GiB past what memory is available; then the
           same beside drawer, and then beside two of drawcheck. No call may be
           refused and no pixel wrong. Some 3 minutes.
  rounds   five rounds of 90 s of a remote desktop that shows pattern's window,
           beside 4 GiB in a tmpfs, or a quarter of memory if that is less, and
           gemforce. Some 9 minutes.
  full     the same desktop for 160 s beside gemforce with 1 GiB more than
           memory and swap have together, so that both fill.

In rounds and full clients come one after the other, and each picture of the
screen, one in about 1.5 s, is compared with the pattern, whose own first cells
say which frame it is and how large. Every whole cell on the screen must have
its color. Only where the video is still blurred after a change may a cell or
two that stand alone differ; they are printed. Before that, frames with a wrong
line one pixel high are shown, which the comparison must find on this machine.
The compositor must be the same process to the end, no page refused, and only a
process of the load ended for memory, which in full must happen, or swap fill. The gaps between new pictures are printed
and not judged, but for one over 30 s.

What the comparison cannot see: a fault within 6 pixels of a cell's edge, since
it takes the mean of each row of a cell's middle 20 pixels; a mean off by less
than 96 of 255, which the video's loss may cause; a fault of one cell in a
blurred picture; a fault gone within 1.5 s; what is outside the window, and the
screen's lowest 66 rows, where the dock comes and goes.

The machine gets an account of its own, a second listener on its loopback, and
the programs in /run/drawproof; all of it is removed at the end, by
memaccept's target.sh. It plays no sound and the machine's own screen shows
nothing. With somebody signed in it ends at once, and when somebody signs in
later or uses the machine's own keyboard or pointer the load is ended within
some 3 s, and the run with it. On a machine with no i915 memload stands for
gemforce and the part clients is refused. With -s the processor draws the
pattern, for a machine whose compositor has no GPU.

Status 0 when all passed, 1 when not, 2 for a wrong usage.
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent / "release-system"))
import lockcheck  # noqa: E402  pylint: disable=wrong-import-position

lockcheck.USER, lockcheck.PLACE = "drawproof", "/data/trial/drawproof"
USER, PLACE, PASSWORD, PUBLIC = lockcheck.USER, lockcheck.PLACE, "Draw-proof-1", "/run/drawproof"
PROGRAMS = ("drawer", "drawcheck", "pattern", "gemforce", "memload")
SCREEN = (1366, 768)
CELL, NEAR, ROW = 32, 64, 96
# A picture is sharp when nine cells in ten differ by no more than this inside.
SHARP = 10
PALETTE = [bytes.fromhex(c) for c in
           ("e02020", "20c020", "2020e0", "f0f0f0", "101010", "e0c020", "c020c0", "20c0c0")]
MAGIC = (0, 1, 2, 3, 4, 0, 2, 1)
# The desktop's dock comes and goes below this row, as wide as its programs are
# many: a cell with its middle there is not compared.
DOCK = 702
BEGIN = time.monotonic()


class Picture:
    """A picture of the screen, a PPM that rdp-probe saved."""

    def __init__(self, path):
        head, self.data = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", path.read_bytes()), b""
        self.width, self.height = int(head[1]), int(head[2])
        self.data = head.string[head.end():]

    def near(self, x, y, color):
        """Whether the pixel is `color`, but for the video's loss."""
        at = (y * self.width + x) * 3
        return 0 <= x < self.width and 0 <= y < self.height and all(
            abs(a - b) < NEAR for a, b in zip(self.data[at:at + 3], color))

    def rows(self, x, y, color):
        """Whether each row of the 20 pixels square around (x, y) is `color` in
        its mean, which a line one pixel high of another color is not."""
        for row in range(y - 10, y + 10):
            at = (row * self.width + x - 10) * 3
            for c in range(3):
                if abs(sum(self.data[at + c:at + 60:3]) - 20 * color[c]) >= 20 * ROW:
                    return False
        return True

    def spread(self, x, y):
        """The most that a color differs along one of 7 rows around (x, y)."""
        most = 0
        for row in range(y - 10, y + 10, 3):
            at = (row * self.width + x - 10) * 3
            for c in range(3):
                line = self.data[at + c:at + 60:3]
                most = max(most, max(line) - min(line))
        return most

    def find(self):
        """The corner of the pattern's window, or None."""
        for y in range(8, self.height - 2 * CELL, CELL // 2):
            for x in range(8, self.width - 16 * CELL + 9, CELL // 2):
                if all(self.near(x + i * CELL, y, PALETTE[c]) for i, c in enumerate(MAGIC)):
                    # By the first cell's right and lower edges, which are the
                    # pattern's own; the wallpaper beyond the others is reddish.
                    right, low = x, y
                    while self.near(right, y, PALETTE[0]):
                        right += 1
                    while self.near(x, low, PALETTE[0]):
                        low += 1
                    return right - CELL, low - CELL
        return None

    def check(self):
        """(frame, cells, wrong cells as [(x, y)], whether the video is sharp),
        or None with no window."""
        corner = self.find()
        if corner is None:
            return None
        left, top = (v + CELL // 2 for v in corner)

        def byte(column, row):
            return sum(self.near(left + (column + i) * CELL, top + row * CELL, PALETTE[3]) << i
                       for i in range(8))
        frame, wide, high = byte(8, 0), byte(0, 1), byte(8, 1)
        if not (16 <= wide <= self.width // CELL and 3 <= high <= self.height // CELL):
            return frame, 1, [(0, 1)], True
        # A window put back shows its maximized picture for a moment, over the
        # screen's edges.
        spreads, wrong = [], []
        for y in range(min(high, (self.height - corner[1]) // CELL)):
            for x in range(min(wide, (self.width - corner[0]) // CELL)):
                if top + y * CELL > DOCK:
                    continue
                spreads.append(self.spread(left + x * CELL, top + y * CELL))
                if y == 0 and x < 16:
                    want = MAGIC[x] if x < 8 else 3 if frame >> (x - 8) & 1 else 4
                elif y == 1 and x < 16:
                    want = 3 if (wide if x < 8 else high) >> (x & 7) & 1 else 4
                else:
                    want = (((x * 73856093 ^ y * 19349663 ^ (frame >> 4) * 83492791) & 0xffffffff)
                            * 2654435761 & 0xffffffff) >> 29
                if not self.rows(left + x * CELL, top + y * CELL, PALETTE[want]):
                    wrong.append((x, y))
        spreads.sort()
        return frame, len(spreads), wrong, spreads[len(spreads) * 9 // 10] <= SHARP


class Proof(lockcheck.Remote):
    """The machine, and what the run has seen of it."""

    def __init__(self, probe, state, target, how):
        super().__init__(probe, state, target)
        self.password = PASSWORD
        self.failed, self.taken = [], threading.Event()
        self.how, self.watcher = how, None
        self.pictures = self.cells = self.sharp = 0
        self.client = None  # the last rdp-probe
        self.found = None  # wrong pictures in the control, or None after it
        self.record = open(state / "proof.log", "w", encoding="utf-8")

    def say(self, what):
        """Print a line and keep it."""
        line = "proof: %4d s: %s" % (time.monotonic() - BEGIN, what)
        print(line, flush=True)
        print(line, file=self.record, flush=True)

    def judge(self, good, what):
        """Say a result, and keep it when it is a failure."""
        self.say(("ok: " if good else "FAIL: ") + what)
        if not good:
            self.failed.append(what)

    def begin(self, command, name):
        """Start a command on the machine; its output goes to DIR/NAME."""
        with open(self.state / name, "wb") as out:
            return subprocess.Popen([*self.ssh, command], cwd=self.state, stdin=subprocess.DEVNULL,
                                    stdout=out, stderr=subprocess.STDOUT)

    def text(self, name):
        """What a command begun as NAME printed."""
        return (self.state / name).read_text(encoding="utf-8", errors="replace")

    def open(self):  # pylint: disable=arguments-differ
        """Open the shared connection, with the run's listener forwarded. The
        run makes and removes its things itself, by the verbs below, and not by
        lockcheck.py's lockguard.sh, which knows nothing of a load."""
        ssh = ["ssh", "-F", "none", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
               "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
               "-o", "LogLevel=ERROR", "-S", "./ssh"]
        self.ssh = [*ssh, *self.target]
        self.master = subprocess.Popen(
            [*ssh, "-MN", "-o", "ExitOnForwardFailure=yes", "-o", "PermitLocalCommand=yes",
             "-o", "LocalCommand=echo ready",
             "-L", f"127.0.0.1:{self.port}:127.0.0.1:{lockcheck.PORT}", *self.target],
            cwd=self.state, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True)
        if self.master.stdout.readline().strip() != "ready":
            raise RuntimeError("no connection to the machine")

    def close(self):
        """End the shared connection."""
        if self.master is not None:
            self.master.terminate()
            self.master.wait()
            self.master = None

    def give(self, path, data):
        """Write a root's file of the machine."""
        subprocess.run([*self.ssh, f"umask 077; cat > {path}"], cwd=self.state, input=data,
                       check=True)

    def idle(self):
        """End unless nobody is signed in and nothing of an earlier run is
        there, which clean() would otherwise remove."""
        if self.command("loginctl list-sessions --no-legend --no-pager | "
                        "awk '$2 >= 1000 && $2 < 60000' | wc -l") != "0":
            raise RuntimeError("somebody is signed in")
        if self.command(f"id {USER} 2> /dev/null; ls -d {PLACE} {PUBLIC} 2> /dev/null; :"):
            raise RuntimeError(f"the machine has {USER}, {PLACE} or {PUBLIC} already")

    def clean(self):
        """Remove the account, the listener and PLACE."""
        said = subprocess.run([*self.ssh, f"cp {PLACE}/target.sh /run/target.sh && "
                               f"sh /run/target.sh {PLACE} clean; rm -f /run/target.sh; "
                               f"! id {USER} 2> /dev/null && [ ! -e {PLACE} ]"], cwd=self.state,
                              stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False)
        for line in said.stdout.splitlines():
            self.say(line)
        if said.returncode:
            raise RuntimeError("the machine is not as it was: " + said.stderr)

    def enrol(self):
        """Make the account, the listener and the programs' directory."""
        self.command(f"mkdir -p {PLACE} && chmod 700 {PLACE} && mkdir {PUBLIC}")
        self.give(f"{PLACE}/target.sh", lockcheck.TARGET.read_bytes())
        self.give(f"{PLACE}/password", (PASSWORD + "\n").encode())
        for name in PROGRAMS:
            self.give(f"{PUBLIC}/{name}", (self.bin / name).read_bytes())
        self.command(f"chmod 755 {PUBLIC} {PUBLIC}/*")
        self.say(self.command(f"cd {PLACE} && sh target.sh {PLACE} enrol {USER} {lockcheck.PORT} "
                              "< password"))
        self.certificate()
        self.install_as()
        # Whoever else signs in, or uses the machine's own keyboard or pointer,
        # ends the load first, and then the run.
        self.watcher = threading.Thread(target=self.watch, daemon=True)
        self.watcher.start()

    def watch(self):
        """Wait for a session of anybody else or an event of the machine's own
        keyboards and pointers, and end the load, whose programs go first so
        that none starts again, and the client."""
        said = subprocess.run([*self.ssh, f"""u=$(id -u {USER}) i=0 kids=
            for d in /dev/input/by-path/*-event-kbd /dev/input/by-path/*-event-mouse; do
                [ -c "$d" ] || continue
                i=$((i + 1)); dd if="$d" of={PLACE}/event.$i bs=4096 count=1 2> /dev/null &
                kids="$kids $!"; done
            while [ -d {PUBLIC} ]; do
            if [ -n "$(find {PLACE} -maxdepth 1 -name 'event.*' -size +0)" ] ||
                loginctl list-sessions --no-legend --no-pager |
                awk -v u="$u" '$2 >= 1000 && $2 < 60000 && $2 != u {{ n++ }} END {{ exit !n }}'; then
                rm -rf {PUBLIC}; pkill -KILL -f '^{PUBLIC}/'; echo taken; break; fi; sleep 3; done
            [ -z "$kids" ] || kill $kids 2> /dev/null"""],
                              cwd=self.state, stdin=subprocess.DEVNULL, capture_output=True,
                              text=True, check=False)
        if "taken" in said.stdout:
            self.taken.set()
            if self.client is not None:
                self.client.terminate()

    def leave(self):
        """End the programs and remove all that the run made."""
        self.command(f"pkill -KILL -f '^{PUBLIC}/' || :; umount {PLACE}/fill 2> /dev/null; "
                     f"rm -rf {PUBLIC}; rm -f /run/as")
        self.clean()

    def free(self):
        """End the run when somebody has come to the machine."""
        if self.taken.is_set():
            raise RuntimeError("somebody signed in or used the machine's keyboard or pointer, so "
                               "the load was ended")

    def field(self, name, path="/proc/meminfo"):
        """A number of the kernel's."""
        return int(self.command(f"awk '$1 ~ /^{name}:?$/ {{ print $2 }}' {path}"))

    def refusals(self):
        """The pages the i915 driver refused since the start, or None without
        the driver."""
        said = self.command("cat /sys/kernel/debug/dri/*/i915_gem_objects 2> /dev/null | "
                            "sed -n 's/^page refusals: //p'")
        return int(said.split()[0]) if said else None

    def killed(self):
        """The names of the processes ended for memory since the start."""
        return re.findall(r"oom: killed pid \d+ \(([^)]*)\)", self.command("dmesg"))

    def compositor(self):
        """The desktop's compositor: its process and the time it began."""
        return self.command(f"for p in $(pgrep -u {USER} labwc); do "
                            "echo $p $(sed 's/.*) //' /proc/$p/stat | cut -d' ' -f20); done")

    def load(self, seconds, over):
        """The command of the load."""
        if self.refusals() is None:
            one = f"timeout {seconds} {PUBLIC}/memload cycle " \
                  f"{((self.field('MemAvailable') >> 10) + over) // 4} 1000"
            return f"{one} & {one} & {one} & {one}; case $? in 124 | 137) ;; *) exit 1 ;; esac; wait"
        return f"{PUBLIC}/gemforce {seconds} {over}"

    def clients(self):
        """The part clients."""
        if self.refusals() is None:
            raise RuntimeError("the machine has no i915, which the part clients needs")
        load = f"{PUBLIC}/gemforce 45 2048"
        before = self.refusals()
        self.begin(load, "gemforce.out").wait()
        self.judge("gemforce: result: PASS" in self.text("gemforce.out"), "gemforce alone: "
                   + "; ".join(re.findall(r"gemforce: (.*longest.*)", self.text("gemforce.out"))))
        self.free()
        self.begin(f"{PUBLIC}/drawer 60 & sleep 1; {load}; wait", "drawer.out").wait()
        rows = re.findall(r"^drawer: (.*?): \d+ calls, (\d+) refused.*longest ([\d.]+) ms",
                          self.text("drawer.out"), re.M)
        self.judge(rows and not any(int(r[1]) for r in rows) and
                   "gemforce: result: PASS" in self.text("drawer.out"),
                   "drawer beside gemforce, the longest call in ms: "
                   + ", ".join(f"{r[0]} {r[2]}" for r in rows))
        self.free()
        self.begin(f"{PUBLIC}/drawcheck 60 & {PUBLIC}/drawcheck 60 & sleep 1; {load}; wait",
                   "drawcheck.out").wait()
        rows = re.findall(r"^drawcheck: ((?:PASS|FAIL): .*)", self.text("drawcheck.out"), re.M)
        self.judge(len(rows) == 2 and all(r.startswith("PASS") for r in rows) and
                   "gemforce: result: PASS" in self.text("drawcheck.out"),
                   "two of drawcheck beside gemforce: " + "; ".join(rows))
        self.judge(self.refusals() == before, f"pages refused: {self.refusals() - before}")
        self.free()

    def desk(self):
        """Open the desktop, with the pattern's window on it."""
        # This connection starts the whole desktop, some 4 s after the load.
        self.look(15, "open", False)
        # The control: every second frame has a wrong line for these 14 s.
        wrong = self.begin(f"exec /run/as {USER} {PUBLIC}/pattern {self.how} -w 14", "control.out")
        time.sleep(1)
        self.found = 0
        self.look(12, "control", True)
        self.judge(self.found > 1, f"the comparison finds a wrong line: in {self.found} of "
                                   f"{self.pictures} pictures")
        self.found = None
        wrong.wait()
        self.begin(f"exec /run/as {USER} {PUBLIC}/pattern {self.how} 3000",
                   "pattern.out")
        time.sleep(3)
        gaps = self.look(8, "quiet", True)
        self.say("the desktop shows the pattern, compositor " + self.compositor() +
                 ", the longest gap with no load %.2f s" % max(gaps or [0]))

    def look(self, seconds, name, compare):
        """Watch the desktop for SECONDS, by one client after another, since
        each takes 256 commands: the gaps between new pictures, and with
        COMPARE the pictures compared."""
        gaps, end, failures = [], time.monotonic() + seconds, len(self.failed)
        while end - time.monotonic() > 2 and len(self.failed) == failures:
            gaps += self.connection(end - time.monotonic(), name, compare)
        return gaps

    def connection(self, seconds, name, compare):
        """One client for at most SECONDS."""
        path = self.state / "screen.ppm"
        # The pointer rests on the panel, off the window.
        args = [self.probe, "-p", "-e", "move 500 8"]
        for _ in range(36):
            args += ["-e", "frame"] * 6 + ["-e", f"save {path}"]
        args += ["--", f"/v:127.0.0.1:{self.port}", f"/u:{USER}", "/sec:nla",
                 f"/cert:fingerprint:sha256:{self.fingerprint}", "/size:%dx%d" % SCREEN,
                 "/from-stdin:force"]
        client = subprocess.Popen([str(a) for a in args], cwd=self.state, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  env=dict(os.environ, HOME=str(self.state)))
        self.client = client
        client.stdin.write((self.password + "\n").encode())
        client.stdin.close()
        gaps, last, doing, stop = [], 0.0, "", threading.Timer(seconds, client.terminate)
        stop.start()
        with open(self.state / f"client-{name}.log", "ab") as log:
            for line in client.stdout:
                at = time.monotonic()
                log.write(b"%.3f " % at + line)
                if not line.startswith(b"rdp-probe: "):
                    continue
                if doing == "frame":
                    if last:
                        gaps.append(at - last)
                    last = at
                elif doing == "save" and compare:
                    self.compare(path, name)
                    last += time.monotonic() - at
                doing = line[11:].split()[0].decode() if len(line) > 12 else ""
        ended = not stop.is_alive()
        stop.cancel()
        status = client.wait()
        if last and ended:
            gaps.append(time.monotonic() - last)
        self.free()
        if not ended and status:
            self.judge(False, f"{name}: the connection ended by itself with {status}, after "
                              f"{len(gaps)} pictures")
        elif not last:
            self.judge(False, f"{name}: no picture came")
        return gaps

    def compare(self, path, name):
        """Compare a picture with the pattern."""
        found = Picture(path).check()
        self.pictures += 1
        keep = self.state / f"{name}-{self.pictures}.ppm"
        if found is None:
            path.rename(keep)
            self.judge(False, f"{keep.name}: the pattern's window is not in the picture")
            return
        frame, cells, wrong, sharp = found
        # In a blurred picture a cell or two alone is what the video has not
        # sent yet; a page of the buffer spans several.
        lone = not sharp and len(wrong) < 3 and not any(
            abs(x - u) + abs(y - v) == 1 for x, y in wrong for u, v in wrong)
        self.sharp += sharp
        if wrong and not lone and self.found is not None:
            self.found += 1
        elif wrong and not lone:
            path.rename(keep)
            self.judge(False, f"{keep.name}: frame {frame}: {len(wrong)} of {cells} cells "
                              f"wrong, the first {wrong[:4]}")
        else:
            self.cells += cells
            if wrong:
                self.say(f"{keep.name}: blurred, and the video lacks {wrong}")
            if wrong or self.pictures % 40 == 1:
                path.rename(keep)

    def beside(self, name, seconds, over):
        """The desktop beside a load for SECONDS; whether it filled memory and
        swap, which a process ended for memory shows too."""
        self.free()
        same, refused, killed = self.compositor(), self.refusals(), len(self.killed())
        pictures, sharp, bad = self.pictures, self.sharp, len(self.failed)
        low = self.begin(f"""low=$(awk '/^SwapFree/ {{ print $2 }}' /proc/meminfo)
            end=$(($(date +%s) + {seconds}))
            while [ -d {PUBLIC} ] && [ "$(date +%s)" -lt $end ]; do sleep 0.5
            now=$(awk '/^SwapFree/ {{ print $2 }}' /proc/meminfo)
            [ "${{now:-$low}}" -ge "$low" ] || low=$now; done; echo "$low" """, f"swap-{name}.out")
        load = self.begin(self.load(seconds, over), f"load-{name}.out")
        gaps = []
        for _ in range(2):
            gaps += self.look(seconds // 2 - 2, name, True)
        done = load.wait()
        low.wait()
        self.free()
        swap, total = int(self.text(f"swap-{name}.out")), self.field("SwapTotal")
        ends = self.killed()[killed:]
        self.say("%s: %d pictures compared, %d of them sharp; gaps between new pictures: longest %.2f s, over 1, 2, "
                 "5 s: %s; ended for memory: %s; the least swap free: %d of %d kB" % (
                     name, self.pictures - pictures, self.sharp - sharp, max(gaps or [0]),
                     ", ".join(str(sum(g > k for g in gaps)) for k in (1, 2, 5)),
                     ", ".join(ends) or "none", swap, total))
        self.judge(len(self.failed) == bad and self.pictures > pictures, f"{name}: every cell right")
        self.judge(max(gaps or [99]) <= 30, f"{name}: the picture never stood still for 30 s")
        self.judge(self.compositor() == same, f"{name}: the same compositor")
        self.judge(self.refusals() == refused, f"{name}: no page refused")
        self.judge(done == 0, f"{name}: the load's calls: " + (re.findall(
            r"result: .*", self.text(f"load-{name}.out")) or [f"status {done}"])[-1])
        self.judge(all(e in ("gemforce", "memload") for e in ends),
                   f"{name}: nothing but the load ended for memory")
        return ends or swap < total // 20

    def rounds(self):
        """The part rounds."""
        mib = min(4096, self.field("MemTotal") >> 12)
        self.command(f"mkdir {PLACE}/fill && mount -t tmpfs -o size={mib + 64}m tmpfs {PLACE}/fill "
                     f"&& {PUBLIC}/memload fill {PLACE}/fill/file {mib} 6793")
        for i in range(5):
            self.beside(f"round-{i + 1}", 90, 2048)
        said = self.command(f"{PUBLIC}/memload check {PLACE}/fill/file {mib} 6793 && echo right; :")
        self.judge(said.endswith("right"), f"the {mib} MiB in the tmpfs read back whole")
        self.command(f"umount {PLACE}/fill")

    def full(self):
        """The part full."""
        self.judge(self.beside("full", 160, (self.field("SwapFree") >> 10) + 1024),
                   "full: memory and swap both filled")


def main(args):
    """Run the parts; returns the status."""
    parts, how = ["clients", "rounds", "full"], ""
    while args and args[0] in ("-p", "-s"):
        if args.pop(0) == "-s":
            how = "-s"
        else:
            parts = args.pop(0).split(",") if args else [""]
    if len(args) < 4 or not args[-1].startswith("root@") or \
            set(parts) - {"clients", "rounds", "full"} or \
            not all((Path(args[2]) / name).is_file() for name in PROGRAMS):
        print("usage: proof.py [-p PART,...] [-s] DIR PROBE BIN SSH-ARGUMENT...", file=sys.stderr)
        return 2
    state = Path(args[0]).resolve()
    state.mkdir(parents=True)
    guest = Proof(Path(args[1]).resolve(), state, args[3:], how)
    guest.bin = Path(args[2]).resolve()
    try:
        guest.open()
        guest.idle()
        try:
            guest.enrol()
            guest.say("kernel: " + guest.command("cat /proc/version"))
            if "clients" in parts:
                guest.clients()
            if "rounds" in parts or "full" in parts:
                guest.desk()
            for name in ("rounds", "full"):
                if name in parts:
                    getattr(guest, name)()
        finally:
            for name in ("dmesg", f"cat {PLACE}/rdp/rdpd.log"):
                guest.begin(name, name.split("/")[-1] + ("" if "/" in name else ".txt")).wait()
            guest.leave()
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as why:
        guest.judge(False, f"the run ended: {why} {getattr(why, 'output', None) or ''}")
    finally:
        guest.close()
    guest.say("result: %s: %d pictures, %d cells compared, %d failures" % (
        "FAIL" if guest.failed else "PASS", guest.pictures, guest.cells, len(guest.failed)))
    return 1 if guest.failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
