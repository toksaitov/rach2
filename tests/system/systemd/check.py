#!/usr/bin/env python3
"""check.py: run systemd as process 1 of Rach2 and judge what it does.

Each case boots an overlay of one disk, which mkdisk.sh builds from a
generation of ../../../nix/systemd/console.nix, in QEMU on the x86-64 kernel,
logs in at the console as root and runs lines there. A case judges the
answers of systemd and of the kernel's files, never the time they took; a
console that stays silent for SILENCE seconds ends it as stuck.

Usage: python3 -I tests/system/systemd/check.py [--keep] DISK [CASE ...]

The cases are the functions below named case_*, all by default. Each prints
`systemd: CASE: pass` or `systemd: CASE: fail: WHY`, and the status is 0 when
all passed. A failed case's directory is kept, with its console in `console`;
`--keep` keeps the others too. The case `shell` runs only when it is named: it
boots and runs each line of standard input as root.

Needs `make ARCH=x86_64 rach2`, qemu-system-x86_64 and qemu-img. It uses
/dev/kvm when it is there, and RACH2_QEMU_ACCEL=tcg has it not.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
KERNEL = os.path.join(REPO, "build/x86_64/rach2/kernel")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")
ROOT = "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2"

# Seconds without a byte on the console after which a machine counts as stuck:
# more than the 90 that systemd gives a unit to start or to stop.
SILENCE = 120


class Failed(Exception):
    """A case met something other than what it expects."""


class Machine:
    """An overlay of the disk and the QEMU that boots it."""

    def __init__(self, work, disk):
        self.work = work
        self.log = os.path.join(work, "console")
        self.text = ""
        self.seen = 0
        self.heard = 0.0
        self.qemu = None
        self.disk = os.path.join(work, "disk.qcow2")
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b",
                        os.path.abspath(disk), self.disk], check=True)

    def start(self, words=""):
        """Switch the machine on, with `words` added to the kernel's line."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or \
            ("kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none",
             "-accel", accel, "-cpu", "host" if accel == "kvm" else "max", "-m", "4G",
             "-smp", "4", "-kernel", KERNEL, "-append", (ROOT + " " + words).strip(),
             "-drive", "file=%s,format=qcow2,if=virtio" % self.disk,
             "-nic", "user,model=virtio-net-pci", "-device", "virtio-rng-pci",
             "-serial", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.heard = time.monotonic()
        threading.Thread(target=self.listen, args=(self.qemu,), daemon=True).start()

    def listen(self, qemu):
        """Add what `qemu` prints to the text and the log, until it ends."""
        with open(self.log, "a", encoding="utf-8") as log:
            while True:
                got = os.read(qemu.stdout.fileno(), 65536)
                if not got:
                    return
                got = got.decode(errors="replace").replace("\r", "")
                log.write(got)
                log.flush()
                self.text += got
                self.heard = time.monotonic()

    def expect(self, want):
        """Wait for the regular expression `want` past what was matched before,
        and return its match."""
        while True:
            ended = self.qemu.poll() is not None
            found = re.search(want, self.text[self.seen:])
            if found:
                self.seen += found.end()
                return found
            if ended:
                raise Failed("the machine ended before '%s'" % want)
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before '%s'" % (SILENCE, want))
            time.sleep(0.05)

    def type(self, line):
        """Type a line at the console."""
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def login(self):
        """Log in at the console as root, and make its shell a plain one."""
        self.expect("login: ")
        self.type("root")
        self.expect("assword: ")
        with open(PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())
        self.expect("[#] ")
        self.type("exec env -i PATH=$PATH TERM=dumb HOME=/root PS1= bash --norc --noediting")
        self.type("stty -echo; export SYSTEMD_PAGER=cat SYSTEMD_COLORS=0; echo READY")
        self.expect("(?m)^READY$")

    def do(self, line):
        """Run a line in the shell; returns what it printed and its status."""
        begin = self.seen
        self.type(line + "\necho \"DONE $?\"")
        done = self.expect(r"(?m)^DONE ([0-9]+)$")
        return self.text[begin:self.seen - len(done.group())].strip("\n"), int(done.group(1))

    def ended(self):
        """Wait until the machine has switched itself off."""
        while self.qemu.poll() is None:
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before the power went off" % SILENCE)
            time.sleep(0.05)

    def cut(self):
        """Take the power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()


def case_login(m):
    """The console's login comes up and every unit has started."""
    m.start()
    m.login()
    said, _ = m.do("systemctl is-system-running --wait; systemctl --failed --no-legend")
    if said.split("\n")[0] != "running":
        raise Failed("the system is: " + said)


def case_shell(m):
    """Runs the lines of standard input."""
    m.start()
    m.login()
    for line in sys.stdin:
        said, status = m.do(line.rstrip("\n"))
        print("$ %s%s\n[%d]" % (line, said, status), flush=True)


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    args = [a for a in args if a != "--keep"]
    if not args or [a for a in args[1:] if a not in cases]:
        print("usage: check.py [--keep] DISK [CASE ...]", file=sys.stderr)
        return 2
    for f in (args[0], KERNEL, PASSWORD):
        if not os.path.exists(f):
            print("systemd: %s: not built" % f, file=sys.stderr)
            return 2
    status = 0
    for name in args[1:] or [c for c in cases if c != "shell"]:
        work = tempfile.mkdtemp(prefix="rach2-systemd.", dir=os.environ.get("TMPDIR"))
        why = None
        m = None
        try:
            m = Machine(work, args[0])
            cases[name](m)
        except Failed as e:
            why = str(e)
        finally:
            if m:
                m.cut()
            if not why and not keep:
                shutil.rmtree(work)
        if why:
            status = 1
            print("systemd: %s: fail: %s (%s)" % (name, why, work), flush=True)
        else:
            print("systemd: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
