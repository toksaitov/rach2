#!/usr/bin/env python3
"""prove.py: walk armgnu.sh and backgnu.sh through GRUB in QEMU.

Usage: python3 -I dev-log/92-apps/gnu-start/prove.py KERNEL [BOOTCTL]

The machine is nix/boot/check.py's: the installer's test disk, with GRUB, the
menu, two kernel slots and a small metal root on partition 3, which stands for
the GNU root, and a data partition with a root image and made-up systems, of
which g1 stands for the old system and g2 for the new one. Only the choice of
kernel, root and record is under test, and no system of the Lenovo's is there.
KERNEL is the trial kernel, and BOOTCTL the bootctl of the machine's GNU root when
it is older than this tree's. The slots hold this tree's kernel, and backgnu.sh is
given a third; those two have another digit in the version that `uname -v`
prints, so that a start shows which kernel runs. The menu's lines get the
Lenovo's words.

The machine is armed once, and each walk from there runs beside the others on a
copy of its disk, a minute in all. It needs what check.py needs. The disks are in
build/tmp/6799, which is removed when all passed; what each start showed goes to
standard output.
"""

import hashlib
import os
import re
import shutil
import socket
import sys
import time
from concurrent.futures import ThreadPoolExecutor

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "nix/boot"))
import check as c  # noqa: E402  pylint: disable=wrong-import-position

HERE = os.path.dirname(os.path.abspath(__file__))
VERSION = b"#1 Rach2 1.0.0"
BOOT_AT = 1024 * 1024
NET = "netconsole=6665@10.0.2.15/,6666@10.0.2.2/52:54:00:12:34:56"
WORDS = ("rach2.i915 rach2.console=term ramoops.mem_address=0x30000000 ramoops.mem_size=0x100000 "
         "ramoops.record_size=0x10000 ramoops.console_size=0x10000 ramoops.ecc=1 " + NET)
NEW, OLD = c.GEN["g2"], c.GEN["g1"]

QUIET = "echo 1 > /proc/sys/kernel/printk"
LOOK = """b=$(command -v rach2-bootctl || echo bootctl)
echo "cmdline: $(cat /proc/cmdline)"
echo "uname -v: $(uname -v)"
echo "root: $(grep ' / ' /proc/mounts | tail -n 1)"
$b status
at=$($b status | awk '$2 == "grubenv:" { sub(",", "", $5); print $5; exit }')
echo "GRUB's block:"
dd if=/dev/bootpart bs=512 skip=$at count=2 2>/dev/null | tr -d '#' | grep = | sed 's/^/    /'
[ ! -f /etc/rach2/generation ] || rach2-generation status
"""


def marked(kernel, digit):
    """The kernel with another last digit in its version."""
    if VERSION not in kernel:
        raise c.Failed("the kernel has no version " + VERSION.decode())
    return kernel.replace(VERSION, VERSION[:-1] + digit)


class Machine(c.Machine):
    """check.py's machine with the kernels, the scripts and a monitor."""

    def __init__(self, work, trial, bootctl, disk=None):
        os.makedirs(work)
        self.said, self.bootctl, self.base = [], bootctl, disk
        with open(trial, "rb") as f:
            self.trial = f.read()
        self.given = marked(self.trial, b"9")
        with open(os.path.join(c.BUILD, "rach2/kernel"), "rb") as f:
            self.installed = marked(f.read(), b"1")
        self.monitor = os.path.join(work, "monitor")
        super().__init__(work, c.SILENCE)

    def build(self):
        if self.base:
            c.run("cp", "--sparse=always", self.base, self.disk)
        else:
            super().build()

    def say(self, text):
        """Keep a line of the record."""
        self.said.append(text)

    def lay(self, data):
        """Add the kernels, the scripts and the commands of the installed
        systems, then give the disk the marked kernel and the Lenovo's words."""
        tools = data + c.TOOLS + "/bin/"
        if os.path.lexists(tools + "loginctl"):
            os.remove(tools + "loginctl")
        os.symlink("bootctl", tools + "rach2-bootctl")
        files = {
            tools + "rach2-generation": "#!%s/bin/sh\nexport RACH2_BOOTCTL=%s/bin/bootctl\n"
                                        "exec sh %s/rach2-generation.sh \"$@\"\n" % ((c.TOOLS,) * 3),
            tools + "loginctl": "#!%s/bin/sh\ncat /run/who 2> /dev/null || :\n" % c.TOOLS,
            data + "/t/look.sh": LOOK,
            data + "/t/trial.kernel": self.trial,
            data + "/t/given.kernel": self.given,
        }
        for name in ("armgnu.sh", "backgnu.sh"):
            with open(os.path.join(HERE, name), encoding="ascii") as f:
                files[data + "/t/" + name] = f.read()
        for path, text in files.items():
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(text if isinstance(text, bytes) else text.encode())
            os.chmod(path, 0o755)
        super().lay(data)
        if self.bootctl:
            root = re.search(r"(?m)^\S+disk3 : start= *(\d+)", c.run("sfdisk", "-d", self.disk))
            at = "%s?offset=%d" % (self.disk, int(root.group(1)) * 512)
            for order in ("rm /bin/bootctl", "write %s /bin/bootctl" % self.bootctl,
                          "sif /bin/bootctl mode 0100755"):
                c.run("debugfs", "-w", "-R", order, at)
        with open(self.disk, "r+b") as f:
            f.seek(BOOT_AT)
            size = int(re.search(r"(?m)^\S+disk1 : start= *\d+, size= *(\d+)",
                                 c.run("sfdisk", "-d", self.disk)).group(1)) * 512
            part = f.read(size)
            f.seek(BOOT_AT)
            f.write(marked(part, b"1"))
        at, cfg = "%s@@%d" % (self.disk, BOOT_AT), os.path.join(self.work, "grub.cfg")
        c.run("mcopy", "-n", "-i", at, "::/boot/grub/grub.cfg", cfg)
        with open(cfg, encoding="utf-8") as f:
            menu = f.read()
        menu, n = re.subn(r"(?m)^( *multiboot2 .*rach2\.slot=(?:candidate|fallback).*)$",
                          lambda m: m.group(1).rstrip() + " " + WORDS, menu)
        if not n:
            raise c.Failed("the menu has no line of a kernel slot")
        with open(cfg, "w", encoding="utf-8") as f:
            f.write(menu)
        c.run("mcopy", "-o", "-i", at, cfg, "::/boot/grub/grub.cfg")

    def wiring(self):
        return super().wiring() + ["-nic", "user,model=e1000",
                                   "-monitor", "unix:%s,server,nowait" % self.monitor]

    def reset(self):
        """Press the machine's reset button."""
        self.seen = len(self.text)
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(self.monitor)
            s.settimeout(5)
            while b"(qemu) " not in s.recv(4096):
                pass
            s.sendall(b"system_reset\n")
            time.sleep(0.3)

    def keep(self, name):
        """Write all, take the power away and keep the disk as `name`."""
        self.do("sync")
        self.cut()
        c.run("cp", "--sparse=always", self.disk, os.path.join(self.work, name))

    def new(self):
        """Switch on a machine kept before it was armed."""
        self.start()
        self.up("g2")
        self.healthy("g2")

    def arm(self, kernel="trial", script="/data/t/armgnu.sh", sha="", held=""):
        """Run armgnu.sh, or a part of it; returns what it said."""
        return self.do("sh -s /data/t/%s.kernel %s %s %s %s < %s; echo status $?" % (
            kernel, sha or digest(getattr(self, kernel)), held or digest(self.installed)[:12],
            NEW, OLD, script))

    def up(self, name, record="own", never=None):
        """check.py's, and then no kernel log amid what the console prints."""
        super().up(name, record, never)
        self.do(QUIET)

    def gnu(self):
        """Wait for partition 3's root, log in and mount the data partition."""
        self.login()
        self.root("grep -q ' /data ' /proc/mounts || { mkdir -p /data; mount -t ext2 /dev/disk0p5 /data; }")
        self.root(QUIET)

    def root(self, line):
        """Type a line at partition 3's shell; returns what it printed."""
        begin = self.seen
        self.type(line + "; echo 'DO''NE' $?")
        self.expect(r"(?m)^DONE \d+$")
        return self.text[begin:self.seen]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def look(m, step, do, kernel, *want):
    """Print what the running system says of its start, and compare it."""
    said = do("sh /data/t/look.sh")
    said = said[said.index("cmdline: "):said.rindex("DONE")].rstrip()
    m.say("\n== %s\n%s" % (step, said))
    for w in ("uname -v: #1 Rach2 1.0." + kernel,) + want:
        if not re.search(w, said):
            raise c.Failed("%s: no '%s'" % (step, w))


GNU = ("root: /dev/disk0p3 ", r"cmdline: (?!.*rootimage).*rach2\.root=\S*,3 .*rach2\.slot=candidate "
       r"rach2\.desktop=console rach2\.console=term", "next_entry: empty", "booted: candidate")
SAFE = (r"cmdline: .*rach2\.rootimage=\S+ rach2\.generation=fallback .*rach2\.slot=fallback",
        "next_entry: (empty|absent)", "rach2_generation=\n", "running: " + NEW, "fallback: " + OLD)


def passed(said, mark, what):
    """Fail unless a script's output has the mark of status 0."""
    if mark not in said:
        raise c.Failed("%s failed: %s" % (what, said))
    return said


def prepare(m):
    """The state armgnu.sh meets, what it refuses, and the machine armed."""
    m.say("kernels: installed %s\n         trial %s\n         given %s" % tuple(
        digest(k) for k in (m.installed, m.trial, m.given)))
    m.install()
    m.do("rach2-generation publish " + NEW)
    m.reboot()
    m.up("g2", "candidate")
    m.healthy("g2")
    look(m, "the new system, before armgnu.sh", m.do, "1", "running: " + NEW, "fallback: " + OLD)
    m.do("sh /data/t/look.sh > /run/was")
    for why, first, more in (
            ("somebody is signed in", "echo '3 1000 owner seat0' > /run/who", {}),
            ("trial.kernel is", "rm /run/who", {"sha": digest(m.given)}),
            ("the fallback slot holds", ":", {"held": digest(m.trial)})):
        m.do(first)
        said = m.arm(**more)
        if why not in said or "status 1" not in said:
            raise c.Failed("armgnu.sh did not refuse, '%s': %s" % (why, said))
        m.say("armgnu.sh refuses: " + re.search(r"armgnu: .*%s.*" % why, said).group(0))
    passed(m.do("sh /data/t/look.sh | cmp - /run/was; echo status $?"), "status 0",
           "the block after a refused armgnu.sh")
    m.keep("before")
    m.new()
    m.say("\n== armgnu.sh on the new system\n" + passed(m.arm(), "status 0", "armgnu.sh"))
    m.keep("armed")


def cut_early(m, stop, who, record):
    """A reset between two writes of armgnu.sh, before the command `stop`."""
    m.new()
    m.do("sed '/^%s/,$d' /data/t/armgnu.sh > /run/part.sh" % stop)
    passed(m.arm(script="/run/part.sh"), "status 0", "a part of armgnu.sh")
    m.reset()
    m.up(who, record)
    if "1.0.1" not in m.do("uname -v"):
        raise c.Failed("another kernel after a cut before " + stop)
    m.say("\n== a reset in armgnu.sh before `%s`: %s from its %s record, the installed kernel"
          % (stop, who, record))


def unplanned(m):
    """Point 1 and point 2: the GNU root, a reset, and another."""
    m.start()
    m.gnu()
    look(m, "start 1: the GNU root with the trial kernel", m.root, "0", *GNU, "rach2_generation=fallback")
    m.type("while :; do cp /bin/busybox /root/x; sync; done")
    time.sleep(2)
    m.reset()
    m.up("g1", "fallback")
    look(m, "start 2: after a reset, the old system with the installed kernel", m.do, "1", *SAFE)
    m.do("tool healthy")
    m.reset()
    m.gnu()
    look(m, "start 3: after a second reset, the menu's own default", m.root, "1", "root: /dev/disk0p3 ",
         r"cmdline: .*rach2\.slot=fallback", "booted: fallback", "saved_entry: fallback")


def no_load(m):
    """A trial kernel that does not load, and the start armed again."""
    at = "%s@@%d" % (m.disk, BOOT_AT)
    bad = os.path.join(m.work, "bad")
    c.run("mcopy", "-n", "-i", at, "::/boot/kernel", bad)
    with open(bad, "r+b") as f:
        f.write(bytes(16384))
    c.run("mcopy", "-o", "-i", at, bad, "::/boot/kernel")
    m.start()
    m.up("g1", "fallback")
    look(m, "a trial kernel that does not load: the old system at once", m.do, "1", *SAFE)
    passed(m.arm(), "status 0", "armgnu.sh on the old system")
    m.reboot()
    m.gnu()
    look(m, "armed again on the old system: the GNU root", m.root, "0", *GNU, "rach2_generation=fallback")


def back(m, end):
    """Point 3: backgnu.sh and the new system, then what `end` names: `cut`, a
    reset before backgnu.sh's last write; `power`, a power cut of the new
    system; `commit`, the new system kept."""
    m.start()
    m.gnu()
    line = "sh -s /data/t/given.kernel %s %s < %s"
    held = digest(m.installed)[:12]
    # BusyBox's shell runs its own `who` before any on the path, but not before
    # a function.
    m.root("{ echo 'who() { cat /tmp/who; }'; cat /data/t/backgnu.sh; } > /tmp/back.sh")
    for who, of, why in (("owner", m.given, "owner is signed in"), ("root", m.trial, "given.kernel is")):
        m.root("echo '%s pts/0' > /tmp/who" % who)
        said = m.root(line % (digest(of), held, "/tmp/back.sh"))
        if why not in said or "DONE 1" not in said:
            raise c.Failed("backgnu.sh did not refuse, '%s': %s" % (why, said))
    if end == "cut":
        m.root("sed '/^bootctl kernel/,$d' /tmp/back.sh > /tmp/part.sh")
        passed(m.root(line % (digest(m.given), held, "/tmp/part.sh")), "DONE 0", "a part of backgnu.sh")
        m.reset()
        m.up("g1", "fallback")
        look(m, "a reset in backgnu.sh before `bootctl kernel`: the old system", m.do, "1", *SAFE)
        return
    said = passed(m.root(line % (digest(m.given), held, "/tmp/back.sh")), "DONE 0", "backgnu.sh")
    m.type("sync; reboot")
    m.up("g2")
    want = ("booted: candidate", r"cmdline: (?!.*rach2\.generation).*rach2\.rootimage=\S+ .*rach2\.slot=candidate",
            "rach2_generation=fallback", "running: " + NEW)
    if end == "power":
        m.say("\n== backgnu.sh on the GNU root\n" + said)
        look(m, "start 4: the new system with the given kernel", m.do, "9", *want)
    m.healthy("g2")
    if end == "power":
        look(m, "the same, its checks passed", m.do, "9", *want)
        m.cut()
        m.start()
        m.up("g1", "fallback")
        look(m, "start 5: after a power cut, the old system with the installed kernel", m.do, "1", *SAFE)
        return
    passed(m.do("rach2-bootctl commit && rach2-bootctl generation none && echo '# empty' > /run/empty && "
                "rach2-bootctl config /run/empty; echo status $?"), "status 0", "the commit")
    m.reboot()
    m.up("g2")
    m.healthy("g2")
    look(m, "the new system committed and the menu emptied: an ordinary restart", m.do, "9",
         "saved_entry: candidate", "booted: candidate", "running: " + NEW)


WALKS = (("before", cut_early, "rach2-generation rollback", "g2", "own"),
         ("before", cut_early, "rach2-bootctl kernel", "g1", "fallback"),
         ("armed", unplanned), ("armed", no_load), ("armed", back, "power"),
         ("armed", back, "cut"), ("armed", back, "commit"))


def main(args):
    """Returns the exit status."""
    work = os.path.join(REPO, "build/tmp/6799")
    trial, bootctl = args[0], args[1] if len(args) > 1 else None

    def one(n, walk, *more, disk=None):
        """Run a walk on a machine of its own; returns whether it passed, and
        its record."""
        m = Machine(os.path.join(work, str(n)), trial, bootctl, disk)
        try:
            walk(m, *more)
            return True, "\n".join(m.said)
        except c.Failed as e:
            return False, "\n".join(m.said + ["", "FAIL: %s %s: %s" % (walk.__name__, more, e)])
        finally:
            m.cut()

    os.makedirs(work)
    done = [one(0, prepare)]
    if done[0][0]:
        with ThreadPoolExecutor(len(WALKS)) as pool:
            done += pool.map(lambda w: one(w[0], w[1][1], *w[1][2:], disk="%s/0/%s" % (work, w[1][0])),
                             enumerate(WALKS, 1))
    print("\n".join(text for _, text in done))
    good = all(ok for ok, _ in done) and len(done) == len(WALKS) + 1
    print("\nprove: pass" if good else "\nprove: fail\nkept: " + work)
    if good:
        shutil.rmtree(work)
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
