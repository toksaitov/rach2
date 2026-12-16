#!/usr/bin/env python3
"""check.py: run systemd as process 1 of Rach2 and judge what it does.

Each case boots an overlay of one disk, which mkdisk.sh builds from a
generation of ../../../nix/systemd/console.nix, in QEMU on the x86-64 kernel,
logs in at the console as root and runs lines there, for most cases a guest
script beside this file, whose `ok:` and `bad:` lines are its checks. A case
judges the answers of systemd and of the kernel's files, never the time they
took; a console that stays silent for SILENCE seconds ends it as stuck.

Usage: python3 -I tests/system/systemd/check.py [--keep] DISK [CASE ...]

The cases are the functions below named case_*, all by default. Each prints
`systemd: CASE: pass` or `systemd: CASE: fail: WHY`, and the status is 0 when
all passed. A failed case's directory is kept, with its console in `console`;
`--keep` keeps the others too. The case `shell` runs only when it is named: it
boots and runs each line of standard input as root.

Needs `make ARCH=x86_64 rach2`, qemu-system-x86_64 and qemu-img. It uses
/dev/kvm when it is there, and RACH2_QEMU_ACCEL=tcg has it not.
"""

import json
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
KERNEL = os.path.join(REPO, "build/x86_64/rach2/kernel")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")
ROOT = "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2"
SEAT_DEVICES = ("-device", "virtio-vga", "-device", "qemu-xhci,id=xhci",
                "-device", "usb-kbd,bus=xhci.0")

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
        self.script = os.path.join(work, "script")
        open(self.script, "wb").close()
        self.disk = os.path.join(work, "disk.qcow2")
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b",
                        os.path.abspath(disk), self.disk], check=True)

    def start(self, words="", devices=()):
        """Boot with extra kernel arguments and QEMU device options."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or \
            ("kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none",
             "-accel", accel, "-cpu", "host" if accel == "kvm" else "max", "-m", "4G",
             "-smp", "4", "-kernel", KERNEL, "-append", (ROOT + " " + words).strip(),
             "-drive", "file=%s,format=qcow2,if=virtio" % self.disk,
             "-drive", "file=%s,format=raw,if=virtio,readonly=on" % self.script,
             "-nic", "user,model=virtio-net-pci", "-device", "virtio-rng-pci",
             "-serial", "stdio", *devices],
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
        self.expect(r"\]#")
        self.type("exec env -i PATH=$PATH TERM=dumb HOME=/root PS1= bash --norc --noediting")
        self.type("stty -echo; export SYSTEMD_PAGER=cat SYSTEMD_COLORS=0; echo REA''DY")
        self.expect("READY\n")

    def do(self, line):
        """Run a line in the shell; returns what it printed and its status.
        It is all one line of input, since systemd drops what is typed ahead
        when it resets the console."""
        begin = self.seen
        self.type("eval %s; echo \"DONE $?\"" % shlex.quote(line))
        done = self.expect(r"(?m)^DONE ([0-9]+)$")
        return self.text[begin:self.seen - len(done.group())].strip("\n"), int(done.group(1))

    def check(self):
        """Run the guest script, which the machine has as its second disk,
        and judge its checks."""
        said, status = self.do("cat /dev/disk1 > /run/script && bash /run/script < /dev/null")
        bad = re.findall(r"(?m)^bad: .*", said)
        if bad or status or "\nscript: end" not in said:
            raise Failed("; ".join(bad) or "the script stopped, status %d" % status)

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


def run_script(m, name, devices=()):
    """Boot with the guest script `name`, after what lib.sh gives it, log in,
    wait for the last unit to start and run it."""
    with open(m.script, "wb") as out:
        for part in ("lib.sh", name + ".sh"):
            with open(os.path.join(HERE, part), "rb") as f:
                out.write(f.read())
        out.write(b"echo script: end\n")
        # A disk is whole sectors; the shell reads the rest as empty lines.
        out.write(b"\n" * (-out.tell() % 512))
    m.start(devices=devices)
    m.login()
    m.do("systemctl is-system-running --wait")
    m.check()


def checked(m, line):
    """Run a command that must succeed and return its output."""
    said, status = m.do(line)
    if status:
        raise Failed("%s: status %d: %s" % (line, status, said))
    return said


def qmp(stream, command, **args):
    """Send one monitor command and read its reply past any events."""
    stream.write(json.dumps({"execute": command, "arguments": args}).encode() + b"\n")
    while line := stream.readline():
        reply = json.loads(line)
        if "return" in reply:
            return
        if "error" in reply:
            raise Failed("%s: %s" % (command, reply["error"]["desc"]))
    raise Failed("%s: QEMU closed its monitor" % command)


def case_udev(m):
    """Find the boot devices and apply a rule to a USB keyboard added later."""
    monitor = os.path.join(m.work, "qmp")
    devices = SEAT_DEVICES + ("-audiodev", "none,id=silent", "-device", "intel-hda",
                              "-device", "hda-duplex,audiodev=silent", "-qmp",
                              "unix:%s,server=on,wait=off" % monitor)
    run_script(m, "udev", devices)
    rule = ('ACTION=="add", SUBSYSTEM=="input", KERNEL=="event*", OWNER="test", '
            'GROUP="input", MODE="0640", SYMLINK+="rach2-udev-hot"')
    checked(m, "mkdir -p /run/udev/rules.d && printf '%s\\n' " + shlex.quote(rule)
            + " > /run/udev/rules.d/99-rach2-hot.rules && udevadm control --reload")
    with socket.socket(socket.AF_UNIX) as connection:
        connection.connect(monitor)
        with connection.makefile("rwb", buffering=0) as stream:
            hello = json.loads(stream.readline())
            if "QMP" not in hello:
                raise Failed("no greeting from QEMU's monitor")
            qmp(stream, "qmp_capabilities")
            qmp(stream, "device_add", driver="usb-kbd", bus="xhci.0", id="hot")
            link = "/dev/rach2-udev-hot"
            checked(m, "udevadm wait --timeout=infinity " + link)
            node = checked(m, "readlink -f " + link)
            if not re.fullmatch(r"/dev/input/event[0-9]+", node):
                raise Failed("the new keyboard link points to " + node)
            checked(m, f"test \"$(stat -Lc '%U:%G:%a' {link})\" = test:input:640")
            checked(m, "udevadm info --query=property --name=%s | grep -qx ID_BUS=usb" % link)
            qmp(stream, "device_del", id="hot")
            checked(m, "udevadm wait --timeout=infinity --removed %s %s" % (node, link))


def case_services(m):
    """Services, sockets, paths and timers start, stop and restart, and the
    journal has what they say."""
    run_script(m, "services")


def case_restrict(m):
    """Each restriction a unit asks for holds."""
    run_script(m, "restrict")


def case_delegate(m):
    """A delegated group is its user's, and nothing outside it is."""
    run_script(m, "delegate")


def case_manager(m):
    """systemd re-executes itself with services kept and mounts changing."""
    run_script(m, "manager")


def case_shutdown(m):
    """A shutdown stops every service in order, leaves no process to kill and
    no file system mounted, and the next boot finds nothing lost."""
    run_script(m, "last")
    m.type("systemctl poweroff")
    m.ended()
    said = re.sub(r"\x1b\[[0-9;]*m", "", m.text[m.seen:])
    for want in ("Reached target System Power Off", "shutdown[1]: All filesystems unmounted",
                 "shutdown: root: unmounted", "poweroff: powering off"):
        if want not in said:
            raise Failed("no '%s'" % want)
    left = re.search(r"Sending SIGKILL to PID .*|Remaining process.*|"
                     r"Unable to finalize remaining file systems.*", said)
    if left:
        raise Failed(left.group())
    m.seen = len(m.text)
    m.start()
    m.login()
    for line, want in (
            ("cat /var/lib/last.stopped", "in order"),
            ("journalctl -q -b -1 -u writes -o cat | grep -c Stopped", "1"),
            ("journalctl -q -b -1 -u deaf -o cat | "
             "grep -qF '(bash) with signal SIGKILL'; echo $?", "0"),
            ("journalctl -q -b -1 -p err -o cat | grep -i 'corrupt\\|unclean'", "")):
        said, _ = m.do(line)
        if said != want:
            raise Failed("%s: want '%s', got '%s'" % (line, want, said))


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
