#!/usr/bin/env python3
"""check.py: boot, switch, roll back and lose power on a made-up NixOS.

Each case copies the installer's test disk, which has GRUB, the recovery
system and the small metal root on it, gives it a data partition with a
root image and a store of made-up generations, and boots it in QEMU through
GRUB, as an installed machine starts. A made-up generation's /init is a
BusyBox shell that says its name and its record and then runs the lines this
program types at the console, so a case is a script of what is typed and what
must appear. A power cut is the end of the QEMU process: what the guest had
written is on the disk, and what it had only in memory is gone.

Usage: python3 -I nix/boot/check.py [--keep] [--patient] [CASE ...]

The cases are the functions below named case_*, all by default; `--list`
names them. Each prints `check: CASE: pass` or `check: CASE: fail: WHY`, and
the exit status is 0 when all passed. A failed case's directory is kept, with
its console in `console`; `--keep` keeps the others too. A machine that says
nothing for SILENCE seconds fails its case, unless `--patient` leaves the end
of a wait to the machine or to a runner with bounds of its own, as
`tests/run nix-boot` is.

Needs `make ARCH=x86_64 rach2 nix-init busybox utils
build/x86_64/images/installer-test.disk build/x86_64/images/installer-root.ext3
build/x86_64/images/installer-root.ext4`, and on the host qemu-system-x86_64,
mke2fs, tune2fs, debugfs, e2fsck and sfdisk. QEMU's accelerator is the one
RACH2_QEMU_ACCEL names, or else KVM when /dev/kvm is there and TCG when not.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# Nix copies this directory into each generation, so nothing is compiled into it.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "nix/boot"))
sys.path.insert(1, os.path.join(REPO, "tests/system"))
import guest_limit  # noqa: E402  pylint: disable=wrong-import-position
import powercut  # noqa: E402  pylint: disable=wrong-import-position

# sfdisk and e2fsprogs are in the sbin directories, which an account's PATH may
# lack; release_check.py and beside_check.py load this file and need them too.
os.environ["PATH"] = os.environ.get("PATH", "/usr/bin:/bin") + ":/usr/local/sbin:/usr/sbin:/sbin"

BUILD = os.path.join(REPO, "build/x86_64")
BASE_DISK = os.path.join(BUILD, "images/installer-test.disk")
# The disk's metal root, ext2, and the same as ext3 and ext4, less their ending.
METAL_ROOT = os.path.join(BUILD, "images/installer-root.")
NIX_INIT = os.path.join(BUILD, "nix-init/nix-init")
BUSYBOX = os.path.join(BUILD, "vendor/busybox/busybox")
E2FSCK = os.path.join(BUILD, "vendor/e2fsprogs/e2fsck")
E2FSCK_CONF = os.path.join(REPO, "vendor/e2fsprogs/e2fsck.conf")
BOOTCTL = os.path.join(BUILD, "utils/sbin/bootctl")
TOOL = os.path.join(REPO, "nix/activation/rach2-generation.sh")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")

# Seconds without a byte on the console after which a machine counts as stuck:
# more than the ten that the kernel and nix-init wait before a restart.
SILENCE = 90

MIB = 1024 * 1024
DATA_MIB = 192
DISK_ID = "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001"
SPEC = DISK_ID + ",5"
IMAGE = "/nixos/root.ext2"

# The made-up store paths: the tools' and four generations'.
TOOLS = "/nix/store/zyxwvsrqpnmlkjihgfdcba9876543210-tools"
GEN = {n: "/nix/store/%s123456789abcdfghijklmnpqrsvwxyz-nixos-system-%s" % (n[1], n)
       for n in ("g1", "g2", "g3", "g4")}

# The first lines of a generation's shell. `cut N CMD...` runs CMD with the
# machine stopped just before the N-th step that reaches the disk, a sync or
# a call of bootctl, which it names; it runs in the tool's own shell, whose
# commands of those names these functions take the place of. The steps are
# counted in a file, since some run in a shell below that one.
INIT = """#!@TOOLS@/bin/sh
export PATH=@TOOLS@/bin RACH2_BOOTCTL=@TOOLS@/bin/bootctl
mount -t proc proc /proc 2>/dev/null
word=$(tr ' ' '\\n' < /proc/cmdline | sed -n 's/^rach2.generation=//p')
tool() { sh @TOOLS@/rach2-generation.sh "$@"; }
step() {
    echo x >> /run/steps
    [ "$(wc -l < /run/steps)" -ne "$stop" ] || { echo "CUT $*" > /dev/console; sleep 1000; }
}
cut() {
    ( stop=$1; shift; rm -f /run/steps
      sync() { step sync "$@"; busybox sync "$@"; }
      bootctl_step() { step bootctl "$@"; @TOOLS@/bin/bootctl "$@"; }
      RACH2_BOOTCTL=bootctl_step
      . @TOOLS@/rach2-generation.sh; echo "UNCUT" )
}
mkdir -p /nix/var/nix/gcroots
echo "generation @NAME@ up, pid $$, record ${word:-own}"
while read -r line; do eval "$line"; echo "DONE"; done
"""


class Failed(Exception):
    """A case met something other than what it expects."""


def run(*args, **more):
    """Run a host tool; its output is in the failure when it fails."""
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                          **more)
    if done.returncode != 0:
        raise Failed("%s: status %d: %s" % (args[0], done.returncode,
                                            done.stdout.decode(errors="replace")[-400:]))
    return done.stdout.decode(errors="replace")


def profile(kind):
    """mke2fs's arguments for a volume of `kind`, ext2, ext3 or ext4."""
    return run("sh", "-c", '. "$1" && ext_profile "$2"', "sh",
               os.path.join(REPO, "tools/image/extprofile.sh"), kind).split()


class Machine:
    """One disk and the QEMU that boots it. Its data partition, which is the
    entry `entry` of the table, and the root image there have file systems of
    `kind`, and its metal root has one of `root_kind`, `kind` too unless
    given."""

    def __init__(self, work, silence, kind="ext2", root_kind=None, entry=5):
        self.work = work
        self.kind = kind
        self.root_kind = root_kind or kind
        self.entry = entry
        self.spec = "%s,%d" % (DISK_ID, entry)
        # QEMU's bound on the disk's writes, in bytes a second, or None.
        self.slow = None
        self.silence = silence
        self.disk = os.path.join(work, "disk")
        self.log = os.path.join(work, "console")
        self.qemu = None
        self.text = ""
        self.seen = 0
        self.heard = 0.0
        self.build()

    def build(self):
        """Make the disk, with a root image and four generations on it."""
        data = os.path.join(self.work, "data")
        bin_dir = data + TOOLS + "/bin"
        os.makedirs(bin_dir)
        for d in ("/home/alice", "/nixos", "/nix/var/nix"):
            os.makedirs(data + d)
        shutil.copy(BUSYBOX, bin_dir + "/busybox")
        shutil.copy(BOOTCTL, bin_dir + "/bootctl")
        shutil.copy(TOOL, data + TOOLS)
        for name in run(BUSYBOX, "--list").split() if os.uname().machine == "x86_64" else []:
            if name not in ("busybox", "bootctl"):
                os.symlink("busybox", os.path.join(bin_dir, name))
        for name, path in GEN.items():
            os.makedirs(data + path)
            with open(data + path + "/init", "w", encoding="ascii") as f:
                f.write(INIT.replace("@TOOLS@", TOOLS).replace("@NAME@", name))
            os.chmod(data + path + "/init", 0o755)
        with open(data + GEN["g4"] + "/rach2-root", "w", encoding="ascii") as f:
            f.write("size=64M\ndir /var/lib/kept\nfile /etc/machine-id\n")
        run("sh", os.path.join(REPO, "nix/boot/mkroot.sh"), NIX_INIT, GEN["g1"],
            data + IMAGE, "48M", env=dict(os.environ, NIX_ROOT_TYPE=self.kind))
        self.lay(data)

    def lay(self, data):
        """Make the disk: the installer's, with a data partition after it that
        holds the directory `data`, which is removed."""
        part = os.path.join(self.work, "data.ext2")
        run("mke2fs", "-q", "-F", *profile(self.kind), "-L", "Rach2 data",
            "-E", "root_owner=0:0", "-d", data, part, "%dM" % DATA_MIB)
        shutil.rmtree(data)
        shutil.copy(BASE_DISK, self.disk)
        start = os.path.getsize(self.disk)
        os.truncate(self.disk, start + (DATA_MIB + 1) * MIB)
        run("sfdisk", "-q", "--relocate", "gpt-bak-std", self.disk)
        run("sfdisk", "-q", "--append", self.disk, input=b"disk%d : start=%d, size=%d, type=linux\n"
            % (self.entry, start // 512, DATA_MIB * 2048))
        self.data_at = start
        if self.root_kind != "ext2":
            with open(METAL_ROOT + self.root_kind, "rb") as f, open(self.disk, "r+b") as out:
                out.seek(self.root_at())
                shutil.copyfileobj(f, out)
        # The GNU root, which is the fallback of an installed machine, has
        # e2fsck, and the small metal root that stands in for it here not.
        run("debugfs", "-w", "-R", "write %s /sbin/e2fsck" % E2FSCK, self.root())
        run("debugfs", "-w", "-R", "sif /sbin/e2fsck mode 0100755", self.root())
        self.put_data(part)

    def root_at(self):
        """The byte of the disk where the metal root's partition begins."""
        start = re.search(r"(?m)^\S+disk3 : start= *(\d+)", run("sfdisk", "-d", self.disk))
        return int(start.group(1)) * 512

    def root(self):
        """The metal root on the disk, as e2fsprogs' programs take it."""
        return "%s?offset=%d" % (self.disk, self.root_at())

    def wiring(self):
        """QEMU's options for the machine's disk and what else it has."""
        return ["-drive", "file=%s,format=raw,if=ide" % self.disk + (
            ",throttling.bps-write=%d" % self.slow if self.slow else "")]

    def get_data(self):
        """Copy the data partition out; returns the file."""
        part = os.path.join(self.work, "data.ext2")
        with open(self.disk, "rb") as f, open(part, "wb") as out:
            f.seek(self.data_at)
            out.write(f.read(DATA_MIB * MIB))
        return part

    def put_data(self, part):
        """Write the data partition from `part`, which is removed."""
        with open(part, "rb") as f, open(self.disk, "r+b") as out:
            out.seek(self.data_at)
            out.write(f.read())
        os.remove(part)

    def start(self):
        """Switch the machine on."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or (
            "kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = guest_limit.start(
            ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", accel,
             "-cpu", "host" if accel == "kvm" else "max", "-m", "1G", "-smp", "2",
             *self.wiring(), "-serial", "stdio"],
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

    def gave_up(self, before):
        """The failure of a machine that was silent before `before`: read it
        first, into `stopped` beside the console, and say what was found."""
        found = guest_limit.stopped(self.qemu, os.path.join(self.work, "stopped"),
                                    lambda: len(self.text))
        return Failed("%d s of silence before %s; %s" % (self.silence, before, found))

    def expect(self, want, never=None):
        """Wait for the regular expression `want` past what was matched before,
        and return its match; fail if `never` comes first."""
        while True:
            ended = self.qemu.poll() is not None
            text = self.text[self.seen:]
            found = re.search(want, text)
            bad = re.search(never, text) if never else None
            if bad and (not found or bad.start() < found.start()):
                raise Failed("'%s' came before '%s'" % (bad.group(), want))
            if found:
                self.seen += found.end()
                return found
            if ended:
                raise Failed("the machine ended before '%s'" % want)
            if self.silence and time.monotonic() - self.heard > self.silence:
                raise self.gave_up("'%s'" % want)
            time.sleep(0.05)

    def type(self, line):
        """Type a line at the console."""
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def do(self, line):
        """Type a line at a generation's shell and return what it printed."""
        begin = self.seen
        self.type(line)
        self.expect(r"(?m)^DONE$")
        return self.text[begin:self.seen]

    def up(self, name, record="own", never=None):
        """Wait until generation `name` runs, started from `record`."""
        self.expect("generation %s up, pid 1, record %s\n" % (name, record), never)

    def healthy(self, running):
        """Have the boot pass its checks, with `running` the record after it."""
        said = self.do("tool healthy")
        if "healthy: " + GEN[running] not in said:
            raise Failed("healthy said: " + said)

    def status(self, **want):
        """Compare rach2-generation's records with `want`."""
        said = self.do("tool status")
        for name, value in want.items():
            line = "%s: %s" % (name.replace("_", " "), GEN.get(value, value))
            if line not in said.split("\n"):
                raise Failed("no '%s' in: %s" % (line, said))

    def reboot(self):
        """Restart from a generation's shell, with everything written."""
        self.type("sync; reboot -f")

    def off(self):
        """Switch off from a generation's shell and wait for the end."""
        self.type("sync; poweroff -f")
        self.qemu.wait()

    def cut(self):
        """Take the power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()
        time.sleep(0.2)
        self.seen = len(self.text)

    def login(self, never=None):
        """Log in to the metal root at the console as root; fail if `never`
        comes before the prompt."""
        self.expect("login: ", never)
        self.type("root")
        self.expect("assword: ")
        with open(PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())
        self.expect("[#] ")

    def install(self):
        """Name the root image from the installed metal root, and leave the
        machine with generation g1 up and proved on it."""
        self.start()
        self.login()
        self.type("bootctl commit; bootctl image %s:%s; bootctl status" % (self.spec, IMAGE))
        self.expect("root image: %s; the candidate boots it" % (self.spec + ":" + IMAGE))
        self.expect("slot size")
        self.type("reboot")
        self.up("g1")
        self.healthy("g1")
        self.status(running="g1", candidate="none", fallback="none")


def damage(part, path):
    """Free the inode of `path` in the ext2 volume `part` while its name stays:
    a fault the kernel's check stops at and `e2fsck -p` mends."""
    run("debugfs", "-w", "-R", "freei " + path, part)


def case_switch(m):
    """Switch to a generation, keep it once it passed, and roll back."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.status(running="g1", candidate="g2", next_boot="candidate")
    m.reboot()
    m.up("g2", "candidate")
    m.healthy("g2")
    m.status(running="g2", candidate="none", fallback="g1", booted="candidate")
    m.healthy("g2")
    m.status(running="g2", candidate="none", fallback="g1", next_boot="running")
    m.reboot()
    m.up("g2")
    m.healthy("g2")
    m.do("tool rollback")
    m.reboot()
    m.up("g1", "fallback")
    m.healthy("g1")
    m.status(running="g1", fallback="g2")
    # To publish what runs already takes the candidate back.
    m.do("tool publish " + GEN["g3"])
    m.do("tool publish " + GEN["g1"])
    m.status(running="g1", candidate="none", next_boot="running")
    m.reboot()
    m.up("g1")
    m.off()


def case_commands(m):
    """The entry survives a kernel trial and an emptied menu."""
    m.install()
    m.do("printf '# empty\\n' > /menu; bootctl config /menu")
    m.do("mkdir /b; mount -t vfat -o ro /dev/disk0p1 /b && cp /b/boot/kernel /k; umount /b")
    said = m.do("bootctl kernel /k")
    if "installed: " not in said:
        raise Failed("bootctl kernel said: " + said)
    m.reboot()
    m.up("g1")
    m.healthy("g1")
    said = m.do("bootctl commit; bootctl fallback; bootctl cancel; bootctl status")
    for want in ("committed: ", "fallback: ", "root image: %s:%s" % (SPEC, IMAGE),
                 "recordfail: absent"):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    m.reboot()
    m.up("g1")
    m.off()


def case_textentry(m):
    """The submenu's entry in text mode boots the image and its candidate."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.do("echo 'set next_entry=text' > /menu; bootctl config /menu")
    m.reboot()
    # GRUB's menu on the serial line, with the submenu chosen; the text mode's
    # entry is the one in it that boots the candidate.
    m.expect(r"\*Advan")
    m.up("g2", "candidate")
    said = m.do("cat /proc/cmdline; bootctl status")
    for want in ("rach2.rootimage=%s:%s " % (SPEC, IMAGE), "rach2.slot=candidate",
                 "rach2_generation: empty", "recordfail: generation"):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    m.healthy("g2")
    m.reboot()
    m.up("g2")
    if "recordfail: 1" not in m.do("bootctl status"):
        raise Failed("the text entry set no mark")
    m.off()


def case_badcandidate(m):
    """A candidate that does not come up gives way to the running one."""
    m.install()
    m.do("tool publish " + GEN["g3"])
    m.reboot()
    m.up("g3", "candidate")
    m.reboot()
    m.up("g1")
    if "did not come up" not in m.do("tool healthy"):
        raise Failed("nothing was said of the candidate")
    m.status(running="g1", candidate="none", next_boot="running")
    if "failed " + GEN["g3"] not in m.do("cat /etc/rach2/health"):
        raise Failed("the health record does not name the candidate")
    m.off()


def case_failedmark(m):
    """A running generation that fails leads to the fallback, which stays."""
    m.install()
    m.reboot()
    m.up("g1")
    m.reboot()
    m.expect("root image did not come up; its mark stays", never="generation g. up")
    m.login()
    m.type("bootctl status | grep booted:; reboot")
    m.expect("booted: fallback")
    m.login()
    m.type("bootctl status | grep booted:; bootctl trial candidate; reboot")
    m.expect("booted: fallback")
    m.up("g1")
    m.healthy("g1")
    m.reboot()
    m.up("g1")
    m.off()


def case_busy(m):
    """Commands of bootctl that meet: one that writes waits for another, and
    a status neither holds one up nor prints a half-made change."""
    m.install()
    m.reboot()
    m.up("g1")
    # The shell has the disk's one writer; `booted` waits until it lets go.
    said = m.do("exec 9<>/dev/bootpart; bootctl booted 9>&- > /run/booted 2>&1 & sleep 1; "
                "bootctl status 9>&- | grep recordfail; kill -0 $! && echo WAITS; exec 9>&-; "
                "wait $!; echo ENDED $?; cat /run/booted; bootctl status | grep recordfail")
    if not re.search(r"(?m)^bootctl: recordfail: 1\nWAITS\nENDED 0\n(.*\n)*"
                     r"bootctl: recordfail: absent$", said):
        raise Failed("booted beside a writer said: " + said)
    said = m.do("exec 9<>/dev/bootpart; bootctl booted 9>&-; echo ENDED $?; exec 9>&-")
    if "bootctl: cannot open /dev/bootpart: Resource busy\nENDED 1\n" not in said:
        raise Failed("booted beside a writer that stays said: " + said)
    # Two loops of status hold up no `booted`.
    m.do("s=; for l in 1 2; do while :; do bootctl status > /dev/null 2>&1; done & "
         "s=\"$s $!\"; done")
    said = m.do("n=0; bad=0; while [ $n -lt 100 ]; do n=$((n + 1)); "
                "bootctl booted > /run/booted 2>&1 || bad=$((bad + 1)); done; "
                "kill $s; wait $s 2> /dev/null; echo FAILED $bad of $n")
    if "\nFAILED 0 of 100\n" not in said:
        raise Failed("booted beside two loops of status: " + said)
    # `rootimage` writes the trial's entry and then arms it, `config` takes the
    # entry away and `cancel` disarms it, so an entry with nothing armed is
    # half a change.
    m.do("echo '# empty' > /run/menu; : > /run/failed; while :; do "
         "for c in 'rootimage %s:/p' 'config /run/menu' cancel; do "
         "bootctl $c > /run/said 2>&1 || cat /run/said >> /run/failed; sleep 0.1; done; "
         "done & w=$!" % SPEC)
    said = m.do("n=0; told=0; armed=0; half=0; while [ $n -lt 120 ]; do n=$((n + 1)); "
                "s=$(bootctl status 2>&1); case $s in *'slot size'*) told=$((told + 1));; esac; "
                "case $s in *'trial root:'*) armed=$((armed + 1)); "
                "case $s in *'next_entry: absent'*) half=$((half + 1));; esac;; esac; done; "
                "kill $w; wait $w 2> /dev/null; cat /run/failed; "
                "echo TOLD $told ARMED $armed HALF $half")
    found = re.search(r"(?m)^TOLD (\d+) ARMED (\d+) HALF (\d+)$", said)
    print("check: busy: of 120 states beside a writer: " + found.group().lower(), flush=True)
    if int(found.group(3)) or not int(found.group(2)) or re.search(r"(?m)^bootctl: ", said):
        raise Failed("status beside a writer: " + said)
    m.off()


def unfit(m):
    """Cut the power and leave the data partition unfit to mount writable."""
    m.cut()
    part = m.get_data()
    damage(part, "/home/alice")
    m.put_data(part)
    m.start()


def returned(m, record="own", name="g1", tried=True):
    """See the machine go through the fallback and recovery and come back. A
    boot that had not passed its checks leaves its mark, and the menu then
    starts the fallback without trying the image: `tried` is false for it."""
    if tried:
        m.expect("root image did not come up; restarting")
    m.expect("restarting into recovery's e2fsck -p")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.up(name, record)


def case_powercut(m):
    """A cut that leaves /data unfit is mended, twice, with nobody there."""
    m.install()
    unfit(m)
    returned(m)
    unfit(m)
    returned(m, tried=False)
    m.healthy("g1")
    if "rach2_returns: absent" not in m.do("bootctl status"):
        raise Failed("the count of returns stayed")
    unfit(m)
    returned(m)
    m.healthy("g1")
    m.off()


def case_powercut_candidate(m):
    """A cut before a candidate's only boot does not lose the candidate."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    unfit(m)
    returned(m, "candidate", "g2")
    m.healthy("g2")
    m.status(running="g2", fallback="g1")
    m.off()


def change_image(m, part, change):
    """Have `change` work on the root image in the data partition `part`."""
    image = os.path.join(m.work, "image")
    run("debugfs", "-R", "dump %s %s" % (IMAGE, image), part)
    change(image)
    run("debugfs", "-w", "-R", "rm " + IMAGE, part)
    run("debugfs", "-w", "-R", "write %s %s" % (image, IMAGE), part)
    # debugfs leaves the counts of the volume as they were.
    subprocess.run(["e2fsck", "-fp", part], check=False, stdout=subprocess.DEVNULL)


def damage_image(m, part):
    """Give the root image in the data partition `part` a fault of its own."""
    change_image(m, part, lambda image: damage(image, "/etc/rach2"))


def case_powercut_rollback(m):
    """A cut before a rollback's only boot comes back to the rollback, and not
    to a candidate published before it."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.reboot()
    m.up("g2", "candidate")
    m.healthy("g2")
    m.do("tool publish " + GEN["g3"])
    m.do("tool rollback")
    m.status(running="g2", candidate="g3", fallback="g1", next_boot="fallback")
    unfit(m)
    returned(m, "fallback", "g1")
    m.healthy("g1")
    # The candidate that the rollback took the place of goes with its pin.
    m.status(running="g1", candidate="none", fallback="g2")
    if look(m)[1]["pin candidate"]:
        raise Failed("the candidate's pin stayed")
    m.off()


def case_badrollback(m):
    """A rollback that does not come up is named as failed, and a candidate
    that was never tried is not."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.reboot()
    m.up("g2", "candidate")
    m.healthy("g2")
    m.do("tool publish " + GEN["g3"])
    m.do("tool rollback")
    m.reboot()
    m.up("g1", "fallback")
    m.reboot()
    m.up("g2")
    said = m.do("tool healthy")
    if GEN["g1"] + " did not come up" not in said or GEN["g3"] in said:
        raise Failed("healthy said: " + said)
    m.status(running="g2", candidate="none", fallback="g1", next_boot="running")
    if "failed " + GEN["g1"] not in m.do("cat /etc/rach2/health"):
        raise Failed("the health record does not name the rollback")
    m.off()


def case_powercut_both(m):
    """Faults in the data partition and in the image on it are both mended, and
    the candidate published before the cut starts."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.cut()
    part = m.get_data()
    damage_image(m, part)
    damage(part, "/home/alice")
    # The host's e2fsck left the volume clean, which no mount checks.
    run("debugfs", "-w", "-R", "ssv state 0", part)
    m.put_data(part)
    m.start()
    m.expect("restarting into recovery's e2fsck -p")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.expect("nix-init: no root: /: Read-only file system; restarting")
    m.expect("bootctl: return: /data%s is mended" % re.escape(IMAGE), never="login: ")
    m.up("g2", "candidate")
    m.healthy("g2")
    m.status(running="g2", fallback="g1")
    said = m.do("bootctl status")
    for line in ("rach2_returns: absent", "rach2_repairs: absent", "recordfail: absent"):
        if line not in said:
            raise Failed("no '%s' in: %s" % (line, said))
    m.off()


def case_powercut_image(m):
    """A fault in the image's own file system is mended from the fallback."""
    m.install()
    m.cut()
    part = m.get_data()
    damage_image(m, part)
    m.put_data(part)
    m.start()
    m.expect("nix-init: no root: /: Read-only file system; restarting")
    m.expect("bootctl: return: /data%s is mended" % re.escape(IMAGE))
    m.up("g1")
    m.healthy("g1")
    m.off()


SAVED = "/home/alice/saved"
KEPT = r"ext2: check: \d+ lost blocks, \d+ orphan inodes, kept for e2fsck"
AGAIN = "the next restart runs recovery's e2fsck -p first"


def hold(m, do, data, count=1):
    """Save a file on the data partition, whose mount is `data`, and one on
    the root, and hold open `count` removed files on each, all on the disk."""
    do("for i in $(seq 2000); do echo \"line $i\"; done > %s%s; "
       "cp %s%s /etc/saved; md5sum < /etc/saved" % (data, SAVED, data, SAVED))
    do("for i in $(seq %d); do for d in %s/home /etc; do ( exec 7> $d/held$i; "
       "dd if=/dev/zero bs=1k count=100 >&7 2> /dev/null; rm $d/held$i; exec sleep 100000 ) & "
       "done; done; sleep 3; sync" % (count, data))


def mended(m, wait, volumes, status="1"):
    """See recovery check `volumes` once, mend them and restart, and the
    system, which `wait` waits for, start with no check. e2fsck ends with
    `status`, which is 0 when nothing but an error bit was wrong."""
    m.expect("init: e2fsck: .*: checking after an unclean stop, then restarting")
    for v in volumes:
        m.expect("init: e2fsck: %s: status %s\n" % (v, status))
    m.expect("bootctl: checked: every volume is mended")
    m.expect("init: e2fsck: .*: checked; restarting")
    wait()


def whole(m, do, data, armed=False):
    """The saved files have their bytes, no check is armed unless `armed` lets
    one be, and nothing of the last one is left in GRUB's block."""
    said = do("cmp %s%s /etc/saved && wc -l < /etc/saved; bootctl status" % (data, SAVED))
    if not re.search("(?m)^2000$", said):
        raise Failed("the saved files changed: " + said)
    if "rach2_fsck" in said and not armed:
        raise Failed("the check is still armed: " + said)


def fsck_clean(m, image=True, mend=False):
    """The data partition, and the root image in it, pass e2fsck, with nothing
    to mend unless `mend` is given, and then what recovery's e2fsck -p mends."""
    def check(volume):
        if mend:
            subprocess.run(["e2fsck", "-fp", volume], check=False, stdout=subprocess.DEVNULL,
                           env=dict(os.environ, E2FSCK_CONFIG=E2FSCK_CONF))
        run("e2fsck", "-fn", volume)

    part = m.get_data()
    check(part)
    if image:
        out = os.path.join(m.work, "image")
        run("debugfs", "-R", "dump %s %s" % (IMAGE, out), part)
        check(out)
    os.remove(part)


def kept_start(m, record="own", name="g1"):
    """Switch on after a cut that left removed files on the data partition and
    in the image, and see the system start with no detour and arm the check."""
    m.start()
    m.expect(KEPT, never="init: e2fsck")
    m.expect(KEPT, never="init: e2fsck")
    m.up(name, record, never="init: e2fsck")
    if AGAIN not in m.do("tool healthy"):
        raise Failed("the check was not armed")


VOLUMES = ["/dev/disk0p5", "/tmp/data" + re.escape(IMAGE)]


def case_kept(m):
    """What a cut leaves for e2fsck is mended by the next restart, once."""
    m.install()
    hold(m, m.do, "/data")
    m.cut()
    kept_start(m)
    # The restart takes the published generation, after the check.
    m.do("tool publish " + GEN["g2"])
    m.reboot()
    mended(m, lambda: m.up("g2", "candidate", never="ext2: check"), VOLUMES)
    if AGAIN in m.do("tool healthy"):
        raise Failed("the check was armed for a mended volume")
    whole(m, m.do, "/data")
    m.reboot()
    m.up("g2", never="ext2: check|init: e2fsck")
    m.healthy("g2")
    m.off()
    fsck_clean(m)


def shell(m, line):
    """Type `line` at the metal root's prompt and return what it printed."""
    begin = m.seen
    m.type(line + "; echo DO''NE")
    m.expect("(?m)^DONE$")
    return m.text[begin:m.seen]


def case_kept_metal(m):
    """The same on the installed metal root, whose init arms the check."""
    m.start()
    m.login()
    shell(m, "bootctl commit")
    hold(m, lambda line: shell(m, line), "/data")
    m.cut()
    m.start()
    m.expect(KEPT, never="init: e2fsck")
    m.expect(KEPT, never="init: e2fsck")
    m.expect(AGAIN, never="init: e2fsck")
    m.login()
    m.type("reboot")
    mended(m, lambda: m.expect("login: ", never="ext2: check"),
           ["/dev/disk0p3", "/dev/disk0p5"])
    m.type("root")
    m.expect("assword: ")
    with open(PASSWORD, encoding="ascii") as f:
        m.type(f.read().strip())
    m.expect("[#] ")
    whole(m, lambda line: shell(m, line), "/data")
    m.type("poweroff")
    m.qemu.wait()
    fsck_clean(m, image=False)


def case_kept_cut(m):
    """A repair that the power cuts off is armed again, three times at most."""
    m.install()
    hold(m, m.do, "/data", 40)
    m.cut()
    kept_start(m)
    for at in ("checking after an unclean stop", "FIXED"):
        m.reboot()
        m.expect(at)
        m.cut()
        m.start()
        m.up("g1", never="init: e2fsck")
        if AGAIN not in m.do("tool healthy"):
            raise Failed("the check was not armed again")
    m.reboot()
    mended(m, lambda: m.up("g1", never="ext2: check"), ["/dev/disk0p5"])
    m.healthy("g1")
    whole(m, m.do, "/data")
    hold(m, m.do, "/data", 40)
    m.cut()
    kept_start(m)
    for n in (1, 2, 3):
        m.reboot()
        m.expect("checking after an unclean stop")
        m.cut()
        m.start()
        m.up("g1", never="init: e2fsck")
        said = m.do("tool healthy")
        if (AGAIN in said) != (n < 3):
            raise Failed("after %d cuts healthy said: %s" % (n, said))
    m.reboot()
    m.up("g1", never="init: e2fsck")
    m.off()


def case_kept_refused(m):
    """A volume e2fsck -p refuses costs one run, and the machine starts."""
    m.install()
    hold(m, m.do, "/data")
    m.cut()
    part = m.get_data()
    # Only a person may have e2fsck make the resize inode again.
    run("debugfs", "-w", "-R", "clri <7>", part)
    m.put_data(part)
    kept_start(m)
    m.reboot()
    m.expect("init: e2fsck: /dev/disk0p5: status 4")
    m.expect("bootctl: checked: e2fsck -p left faults on ")
    m.expect("not every volume mended; restarting all the same")
    for _ in range(2):
        m.up("g1", never="init: e2fsck")
        said = m.do("tool healthy")
        if AGAIN in said or "recovery's check left faults on it" not in said:
            raise Failed("healthy said: " + said)
        m.reboot()
    m.up("g1", never="init: e2fsck")
    m.off()
    part = m.get_data()
    subprocess.run(["e2fsck", "-fy", part], check=False, stdout=subprocess.DEVNULL)
    m.put_data(part)
    m.start()
    m.up("g1")
    m.do("tool healthy")
    whole(m, m.do, "/data")
    m.off()


def case_fsck_again(m):
    """A second fault within the hour restarts the machine no more, though
    another volume has a check armed for the next restart."""
    m.start()
    m.login()
    shell(m, "bootctl commit")
    hold(m, lambda line: shell(m, line), "/data")
    unfit(m)
    # The root has kept files and the data partition is unfit, so this start
    # arms both checks.
    m.expect(AGAIN)
    m.expect("restarting into recovery's e2fsck -p")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.expect(AGAIN, never="restarting into recovery's")
    m.expect("login: ")
    # The start after a cut runs the root's check first, and the one after it
    # finds the data partition unfit again.
    unfit(m)
    m.expect("bootctl: checked: every volume is mended")
    m.expect("it is not armed again within 3600 seconds", never="restarting into recovery's")
    m.login()
    m.off()


def case_refused(m):
    """A volume whose journal the kernel does not replay is refused, goes to
    recovery's check once and is mounted by the start after it."""
    part = m.get_data()
    run("tune2fs", "-O", "has_journal", part)
    block, script = os.path.join(m.work, "block"), os.path.join(m.work, "script")
    with open(block, "wb") as f:
        f.write(b"J" * 4096)
    # A transaction for a free block, then a machine's fstab of the time
    # before ext3, whose word `ext2` names a type that has no journal.
    with open(script, "w", encoding="ascii") as f:
        f.write("jo\njw -b 40000 %s\njc\n" % block)
    run("debugfs", "-w", "-f", script, part)
    m.put_data(part)
    with open(block, "w", encoding="ascii") as f:
        f.write("LABEL=rach2 / ext2 defaults 0 1\nLABEL=Rach2\\040data /data ext2 defaults 0 2\n")
    with open(script, "w", encoding="ascii") as f:
        f.write("rm /etc/fstab\nwrite %s /etc/fstab\n" % block)
    run("debugfs", "-w", "-f", script, m.root())
    m.start()
    m.expect("init: fsck: /dev/disk0p5 for /data: refused and with its journal not replayed")
    m.expect("init: fsck: restarting into recovery's e2fsck -p")
    m.expect("recovering journal")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.expect("init: fstab: /data: .* is /dev/disk0p5, mounted", never="init: fsck")
    m.login()
    m.off()
    part = m.get_data()
    run("e2fsck", "-fn", part)
    with open(part, "rb") as f:
        f.seek(40000 * 4096)
        if f.read(4096) != b"J" * 4096:
            raise Failed("the journal's block did not reach its place")


def volumes_of(kind, root_kind=None, entry=5):
    """Have a case's machine made with volumes of `kind`, with a metal root of
    `root_kind` when that is given, and with its data partition the entry
    `entry` of the table."""
    def mark(case):
        case.kinds = (kind, root_kind or kind, entry)
        return case
    return mark


# A load that changes names and lengths on both volumes until the power goes.
CHURN = ("for d in %s/home /etc; do ( i=0; while :; do i=$((i + 1)); "
         "dd if=/dev/zero of=$d/churn$((i %% 8)) bs=1k count=$((i %% 90)) 2> /dev/null; "
         "mv $d/churn$((i %% 8)) $d/moved$((i %% 5)); rm -f $d/moved$((i %% 3)); done ) & "
         "done; sleep 2")


def save(m, do, data, root):
    """Save a file on the data partition, mounted on `data`, and one on the
    root, which is of the type `root`, and cut the power under a load on both."""
    said = do("cat /proc/mounts")
    for at, want in (("/", root), (data, m.kind)):
        kinds = re.findall(r"(?m)^\S+ %s (ext[234]) " % at, said)
        if kinds != [want]:
            raise Failed("%s is mounted as %s and not %s: %s" % (at, kinds, want, said))
    do("rm -f %s%s /etc/saved; for i in $(seq 2000); do echo \"line $i\"; done > %s%s; "
       "cp %s%s /etc/saved; sync" % ((data, SAVED) * 3))
    do(CHURN % data)
    m.cut()


def starts(m):
    """Recovery's check, the installed root and a system from its image each
    start after a power cut from volumes of the machine's kinds, and lose none
    of what was synced."""
    def metal(line):
        return shell(m, line)

    m.start()
    m.login()
    metal("bootctl commit")
    # The check is armed first, so that recovery finds the volumes as the cut
    # left them.
    said = metal("for p in 3 5; do blkid /dev/disk0p$p; done")
    ids = re.findall(' UUID="([0-9a-f-]{36})"', said)
    said = metal("bootctl fsck %s; echo status=$?" % ",".join(ids))
    if len(ids) != 2 or "status=0" not in said:
        raise Failed("the check of %s was not armed: %s" % (ids, said))
    save(m, metal, "/data", m.root_kind)
    m.start()
    m.expect("init: e2fsck: .*: checking after an unclean stop, then restarting")
    for v in ("/dev/disk0p3", "/dev/disk0p5"):
        m.expect("init: e2fsck: %s: status [01]\n" % v)
    m.expect("init: e2fsck: .*: checked; restarting")
    m.login()
    whole(m, metal, "/data")
    save(m, metal, "/data", m.root_kind)
    m.start()
    m.login(never="init: e2fsck")
    # An ext2 volume keeps the blocks a cut lost until e2fsck runs, before the
    # next start.
    whole(m, metal, "/data", armed="ext2" in (m.kind, m.root_kind))
    m.type("bootctl image %s:%s; reboot" % (SPEC, IMAGE))
    m.up("g1")
    m.healthy("g1")
    save(m, m.do, "/data", m.kind)
    m.start()
    m.up("g1", never="init: e2fsck")
    whole(m, m.do, "/data")
    m.off()
    fsck_clean(m, mend=m.kind == "ext2")


@volumes_of("ext2")
def case_starts_ext2(m):
    """The three starts, each after a power cut, with volumes of ext2."""
    starts(m)


@volumes_of("ext3")
def case_starts_ext3(m):
    """The three starts, each after a power cut, with volumes of ext3."""
    starts(m)


@volumes_of("ext4")
def case_starts_ext4(m):
    """The three starts, each after a power cut, with volumes of ext4."""
    starts(m)


@volumes_of("ext2", "ext4")
def case_starts_root4(m):
    """The three starts, each after a power cut, with a metal root of ext4
    beside a data partition and an image of ext2."""
    starts(m)


@volumes_of("ext4", "ext2")
def case_starts_data4(m):
    """The three starts, each after a power cut, with a metal root of ext2
    beside a data partition and an image of ext4."""
    starts(m)


def in_recovery(m):
    """Wait for the recovery system's shell and copy the new root from the data
    partition into its memory, where a release puts it."""
    m.expect("recovery image")
    m.expect("[#] ")
    said = shell(m, "mkdir -p /mnt/d && mount -t ext4,ext3,ext2 -o ro /dev/disk0p6 /mnt/d && "
                    "cp /mnt/d/new/* /tmp && umount /mnt/d; ls /tmp; cat /proc/cmdline")
    for want in ("root.ext2.gz", "root.ext2.sha256", "rach2.slot=recovery"):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))


def update(m, *lines):
    """Run rach2-install --update in recovery and wait for each of `lines`."""
    m.type("rach2-install --update /tmp/root.ext2.gz /dev/disk0; echo DO''NE")
    for line in lines:
        m.expect("rach2-install: .*" + line, never="(?m)^DONE$")


def cut_half(m, new):
    """Update the root and cut the power once half of `new`, the new root's
    bytes, is on partition 3: of the blocks that were others before, the first
    in the image's second half has come and the last, 4 MiB or more behind it,
    not."""
    at = m.root_at()
    with open(m.disk, "rb", buffering=0) as f:
        def there(b):
            f.seek(at + b)
            return f.read(4096) == new[b:b + 4096]

        others = [b for b in range(len(new) // 2, len(new), 4096) if not there(b)]
        if not others or others[0] > len(new) * 5 // 8 or others[-1] - others[0] < 4 * MIB:
            raise Failed("the old root is too like the new one to tell a cut by")
        update(m, "writing %d bytes into /dev/disk0p3" % len(new))
        while not there(others[0]):
            if m.qemu.poll() is not None or "what reached the root" in m.text[m.seen:]:
                raise Failed("the write ended before the cut")
            if m.silence and time.monotonic() - m.heard > m.silence:
                raise m.gave_up("half of the new root was written")
            time.sleep(0.02)
        m.cut()
        if there(others[-1]):
            raise Failed("the new root was written before the cut")


def updates(m, after=False):
    """rach2-install --update writes a root of ext4 over the one there, on a
    machine whose system runs from its image. After a cut in the middle of the
    write recovery starts by itself, the system starts from its image, and the
    update run again takes up the copy it kept and ends; `after` cuts that one
    too, with the root written and not yet grown, and runs a third. The new
    root then starts with the machine's own files, names the image, and starts
    again as the fallback."""
    with open(METAL_ROOT + "ext4", "rb") as f:
        new = f.read()
    files = [os.path.join(m.work, name) for name in ("root.ext2.gz", "root.ext2.sha256")]
    run("sh", "-c", 'gzip -1 < "$1" > "$2" && sha256sum < "$1" > "$3"', "sh", METAL_ROOT + "ext4",
        *files)
    part = m.get_data()
    debugfs(m, part, "mkdir /new", *("write %s /new/%s" % (f, os.path.basename(f)) for f in files))
    m.put_data(part)
    # Slow enough for a cut between two of the write's requests.
    m.slow = 16 * MIB
    m.start()
    m.login()
    # A used root: its files have moved to other blocks than the new root's, and
    # its free blocks have bytes of their own.
    shell(m, "find / -xdev -type f -links 1 -size +7 -size -4000 | while read -r f; do "
             "cp -p $f /moved && mv /moved $f || rm -f /moved; done; "
             "dd if=/dev/urandom of=/fill bs=64k; rm /fill; "
             "echo mine > /root/mine; echo old > /etc/old; sync")
    if not re.search(r"(?m)^\S+ / %s rw" % m.root_kind, shell(m, "cat /proc/mounts")):
        raise Failed("the old root is not " + m.root_kind)
    m.type("bootctl commit; bootctl image %s:%s; reboot" % (m.spec, IMAGE))
    m.up("g1")
    m.healthy("g1")
    m.do("bootctl trial recovery")
    m.reboot()
    in_recovery(m)
    cut_half(m, new)
    m.start()
    in_recovery(m)
    m.type("bootctl --target /dev/disk0p1 trial candidate; sync; reboot -f")
    m.up("g1", never="init: e2fsck")
    m.healthy("g1")
    m.reboot()
    again = ("an update stopped after it began to write /dev/disk0p3; taking the copy of the old root "
             "kept on /dev/disk0p6")
    in_recovery(m)
    if after:
        update(m, again, "what reached the root is the image")
        m.cut()
        m.start()
        in_recovery(m)
    update(m, again, "what reached the root is the image", "writing the accounts",
           "the candidate boots the new root and no longer the root image",
           "the new root is armed for one trial boot", "updated: /dev/disk0p3 carries the new root")
    m.reboot()
    m.login(never="init: e2fsck")
    said = shell(m, "cat /proc/mounts /root/mine; ls /etc/old")
    if not re.search(r"(?m)^\S+ / ext4 rw", said) or "\nmine\n" not in said or \
            "/etc/old: No such" not in said:
        raise Failed("the new root is not the image with the machine's files: " + said)
    m.type("bootctl commit; bootctl image %s:%s; reboot" % (m.spec, IMAGE))
    m.up("g1")
    m.healthy("g1")
    m.do("bootctl trial fallback")
    m.reboot()
    m.login(never="init: e2fsck")
    if "rach2.slot=fallback" not in shell(m, "cat /proc/cmdline"):
        raise Failed("the new root is not the fallback")
    m.type("poweroff")
    m.qemu.wait()
    run("e2fsck", "-fn", m.root())
    fsck_clean(m)


@volumes_of("ext4", "ext2", 6)
def case_update_ext2(m):
    """A root of ext4 is written over one of ext2 by rach2-install --update,
    through a power cut in the middle of the write and one after it."""
    updates(m, after=True)


@volumes_of("ext4", "ext4", 6)
def case_update_ext4(m):
    """A root of ext4 is written over one of ext4 by rach2-install --update,
    through a power cut in the middle of the write."""
    updates(m)


def debugfs(m, volume, *lines, write=True):
    """Have debugfs do `lines` on `volume`; returns what it printed."""
    script = os.path.join(m.work, "script")
    with open(script, "w", encoding="ascii") as f:
        f.write("\n".join(lines) + "\n")
    return run("debugfs", *(["-w"] if write else []), "-f", script, volume)


def unreplayed(m, volume, kind):
    """Leave in the journal of `volume`, of the type `kind`, whose file may
    have an offset as e2fsprogs' programs take it, a transaction for a free
    block, and a fault that no replay gets past: a wrong byte in the block's
    copy, which the journal of an ext4 volume has a checksum of, or on ext3,
    which has none, no magic number in the journal's superblock."""
    block, log = os.path.join(m.work, "block"), os.path.join(m.work, "log")
    copy = b"Journal " * 512
    with open(block, "wb") as f:
        f.write(copy)
    free = re.search(r"Free blocks found: (\d+)", debugfs(m, volume, "ffb 1 9000", write=False))
    debugfs(m, volume, "jo -c -v 3" if kind == "ext4" else "jo",
            "jw -b %s %s" % (free.group(1), block), "jc")
    at = 0
    if kind == "ext4":
        debugfs(m, volume, "dump <8> " + log, write=False)
        with open(log, "rb") as f:
            at = f.read().index(copy)
        os.remove(log)
    place = re.search(r"(?m)^(\d+)$", debugfs(m, volume, "bmap <8> %d" % (at // 4096), write=False))
    name, _, offset = volume.partition("?offset=")
    with open(name, "r+b") as f:
        f.seek(int(offset or 0) + int(place.group(1)) * 4096)
        f.write(b"\0" * 4)


def erred(volume):
    """Set the error bit of `volume`."""
    run("tune2fs", "-E", "force_fsck", volume)


def spoil(m, volume, path):
    """Make the directory `path` of the ext4 volume `volume`, of one block, fail
    its checksum, which e2fsck mends by itself with every name in it."""
    block = int(debugfs(m, volume, "blocks " + path, write=False).split()[-1])
    with open(volume, "r+b") as f:
        f.seek(block * 4096 + 4092)
        f.write(b"cold")


def misread(m, volume):
    """Make a directory /etc/cold on the ext4 volume `volume` that cannot be
    read."""
    debugfs(m, volume, "mkdir /etc/cold")
    spoil(m, volume, "/etc/cold")


def faults(m):
    """The error bit, and then a journal that does not replay, on the data
    partition, on the root image and on the metal root: recovery's e2fsck, or
    the fallback's for an image that is refused, mends each once, with nobody
    there, and no saved file is lost. The image of ext4 gets its bit from the
    running system, whose shell meets a directory that cannot be read."""
    def metal(line):
        return shell(m, line)

    def fallback():
        """Switch off, with the metal root to start next."""
        m.do("bootctl trial fallback")
        m.off()

    m.install()
    m.do("for i in $(seq 2000); do echo \"line $i\"; done > /data%s; "
         "cp /data%s /etc/saved" % (SAVED, SAVED))
    m.off()
    # The bit on both of the system's volumes: they are written all the same,
    # and the next restart goes through recovery.
    part = m.get_data()
    met = m.kind == "ext4"
    change_image(m, part, (lambda image: misread(m, image)) if met else erred)
    erred(part)
    m.put_data(part)
    m.start()
    m.up("g1", never="init: e2fsck")
    if met:
        # The cache is emptied first, so that the bit's store, a worker's, has
        # to read the superblock from the image's loop device.
        said = m.do("mount -t debugfs none /sys/kernel/debug; "
                    "echo cold > /sys/kernel/debug/vfs/walk_gate; ls /etc/cold; sync")
        if "a block of it cannot be used" not in said:
            raise Failed("the damaged directory was read: " + said)
    if AGAIN not in m.do("tool healthy"):
        raise Failed("the check was not armed")
    m.reboot()
    mended(m, lambda: m.up("g1", never="ext2: check|init: e2fsck"), VOLUMES, "[01]")
    if AGAIN in m.do("tool healthy"):
        raise Failed("the check was armed for a mended volume")
    whole(m, m.do, "/data")
    # The bit on the metal root, whose init arms the check.
    fallback()
    erred(m.root())
    m.start()
    m.expect(AGAIN, never="init: e2fsck")
    m.login()
    m.type("reboot")
    mended(m, lambda: m.up("g1", never="ext2: check|init: e2fsck"), ["/dev/disk0p3"], "[01]")
    m.healthy("g1")
    m.off()
    # A journal that does not replay, on the data partition, which is refused.
    part = m.get_data()
    unreplayed(m, part, m.kind)
    m.put_data(part)
    m.start()
    m.expect("root image did not come up; restarting")
    m.expect("init: fsck: /dev/disk0p5 for /data: refused and with its journal not replayed")
    m.expect("init: fsck: restarting into recovery's e2fsck -p")
    m.expect("init: e2fsck: /dev/disk0p5: status 1\n")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.up("g1", never="init: e2fsck")
    m.healthy("g1")
    whole(m, m.do, "/data")
    m.off()
    # On the image, which the kernel refuses and the fallback mends.
    part = m.get_data()
    change_image(m, part, lambda image: unreplayed(m, image, m.kind))
    m.put_data(part)
    m.start()
    m.expect("root image did not come up; restarting", never="nix-init: ")
    m.expect("bootctl: return: /data%s is mended" % re.escape(IMAGE), never="init: e2fsck")
    m.up("g1")
    m.healthy("g1")
    whole(m, m.do, "/data")
    # On the metal root, which is then mounted without it and only read.
    fallback()
    unreplayed(m, m.root(), m.root_kind)
    m.start()
    m.expect("root: /dev/disk0p3: refused: -[0-9]+, with a journal to replay; read-only without it")
    m.expect("init: fsck: /dev/disk0p3 on /: read-only and with its journal not replayed")
    m.expect("init: fsck: restarting into recovery's e2fsck -p", never="login: ")
    m.expect("init: e2fsck: /dev/disk0p3: status 1\n")
    m.expect("init: e2fsck: .*: checked; restarting")
    m.up("g1", never="init: e2fsck")
    m.healthy("g1")
    m.do("bootctl trial fallback")
    m.reboot()
    m.login(never="init: fsck|init: e2fsck")
    if not re.search(r"(?m)^\S+ / %s rw" % m.root_kind, metal("cat /proc/mounts")):
        raise Failed("the metal root is not writable")
    m.type("poweroff")
    m.qemu.wait()
    run("e2fsck", "-fn", m.root())
    fsck_clean(m)


@volumes_of("ext3")
def case_faults_ext3(m):
    """Volumes of ext3 with the error bit set or an unusable journal are
    mended with nobody there."""
    faults(m)


@volumes_of("ext4")
def case_faults_ext4(m):
    """Volumes of ext4 with the error bit set, a journal of a wrong checksum or
    a superblock torn in its write are mended with nobody there."""
    faults(m)
    torn(m)


def tear(m, volumes):
    """Leave the superblock of each ext4 volume that begins at a byte of
    `volumes` on the disk as a power cut between the two sectors of its write
    does: the first new and the second, whose last word is the checksum, an
    older one's."""
    with open(m.disk, "r+b") as f:
        for start in volumes:
            f.seek(start + 1024 + 1020)
            old = bytes(b ^ 0x5A for b in f.read(4))
            f.seek(start + 1024 + 1020)
            f.write(old)


def torn(m):
    """A superblock torn between its two sectors on each of the three volumes
    at once, first with a journal to replay on each and then with none: the
    kernel refuses the data partition, recovery mends it and the metal root,
    which is only read until then, the fallback the image, and the system comes
    back with nobody there and with every saved file."""
    place = debugfs(m, "%s?offset=%d" % (m.disk, m.data_at), "bmap %s 0" % IMAGE, write=False)
    image = m.data_at + int(re.search(r"(?m)^(\d+)$", place).group(1)) * 4096
    volumes = (m.data_at, image, m.root_at())
    m.start()
    m.up("g1")
    m.healthy("g1")
    m.do("bootctl trial fallback")
    save(m, m.do, "/data", m.kind)
    m.start()
    m.login()
    save(m, lambda line: shell(m, line), "/data", m.root_kind)
    for replays in (True, False):
        with open(m.disk, "rb") as f:
            for start in volumes:
                f.seek(start + 1024 + 96)
                if bool(f.read(1)[0] & 4) != replays:
                    raise Failed("a journal to replay: %s expected" % replays)
        tear(m, volumes)
        m.start()
        m.expect("ext2: refused: the superblock's checksum")
        m.expect("root image did not come up; restarting", never="nix-init: ")
        m.expect("root: /dev/disk0p3: refused: -[0-9]+, with a wrong checksum in its superblock")
        m.expect("init: fsck: /dev/disk0p5 for /data: refused and with a wrong checksum")
        m.expect("init: fsck: /dev/disk0p3 on /: read-only and with a wrong checksum")
        m.expect("init: fsck: restarting into recovery's e2fsck -p", never="login: ")
        for v in ("/dev/disk0p3", "/dev/disk0p5"):
            m.expect("init: e2fsck: %s: status 1\n" % v)
        m.expect("init: e2fsck: .*: checked; restarting")
        m.expect("root image did not come up; restarting", never="nix-init: ")
        m.expect("bootctl: return: /data%s is mended" % re.escape(IMAGE), never="init: e2fsck")
        m.up("g1", never="ext2: refused|init: e2fsck")
        m.healthy("g1")
        whole(m, m.do, "/data")
        m.off()
        fsck_clean(m)
        run("e2fsck", "-fn", m.root())
        said = debugfs(m, m.root(), "cat /etc/saved", write=False)
        if len(re.findall(r"(?m)^line \d+$", said)) != 2000:
            raise Failed("the metal root's saved file changed")


def hidden(m, *more):
    """With the machine off, make the directory of the data partition that has
    the root image fail its checksum, have debugfs do the lines `more` there,
    and switch on."""
    m.cut()
    part = m.get_data()
    if more:
        debugfs(m, part, *more)
    spoil(m, part, os.path.dirname(IMAGE))
    m.put_data(part)
    m.start()


def sent_back(m, time):
    """See the image not come up for a fault of the data partition, which the
    kernel mounts writable all the same, and the fallback restart through
    recovery's check for the `time`-th time."""
    m.expect("root image did not come up; restarting", never="nix-init: ")
    m.expect("the candidate's root image did not come up; its mark stays")
    m.expect(AGAIN, never="init: fsck|login: ")
    m.expect("bootctl: return: the candidate boots its root image again after the check, "
             "time %d of 3\n" % time, never="login: ")
    m.expect("init: return: restarting", never="login: ")


def stays(m, armed):
    """See the image not come up once more and the fallback stay, for a person,
    with recovery's check armed for the next restart or not."""
    m.expect("root image did not come up; restarting", never="nix-init: ")
    if armed:
        m.expect(AGAIN)
    m.expect("bootctl: return: the root image did not come up, and .*; the fallback stays",
             never="init: return" if armed else "init: return|" + AGAIN)
    m.login()


def by_hand(m):
    """Start the image from the fallback's prompt, as a person does once the
    data partition is mended, and see it judged as any boot that came up."""
    m.type("bootctl trial candidate; reboot")
    m.up("g1", never="init: e2fsck")
    m.healthy("g1")
    said = m.do("bootctl status")
    for line in ("rach2_returns: absent", "recordfail: absent"):
        if line not in said:
            raise Failed("no '%s' in: %s" % (line, said))
    if "rach2_fsck" in said or "left faults" in said:
        raise Failed("something of the check stayed: " + said)
    whole(m, m.do, "/data")


def install_saved(m):
    """Install the image, save a file on each volume and switch off."""
    m.install()
    m.do("for i in $(seq 2000); do echo \"line $i\"; done > /data%s; "
         "cp /data%s /etc/saved" % (SAVED, SAVED))
    m.off()


@volumes_of("ext4")
def case_return(m):
    """A fault of a data partition with a journal, mounted writable, that keeps
    the root image from coming up is mended by the fallback's restart through
    recovery's check, with nobody there."""
    install_saved(m)
    hidden(m)
    sent_back(m, 1)
    mended(m, lambda: m.up("g1", never="ext2: check|init: e2fsck"), ["/dev/disk0p5"])
    m.healthy("g1")
    said = m.do("bootctl status")
    if "rach2_returns: absent" not in said or "recordfail: absent" not in said:
        raise Failed("the count of returns or the mark stayed: " + said)
    whole(m, m.do, "/data")
    m.off()
    fsck_clean(m)


@volumes_of("ext4")
def case_return_again(m):
    """Such a fault that comes back after each check leaves the machine on the
    fallback after three."""
    install_saved(m)
    for time_ in (1, 2, 3):
        hidden(m)
        sent_back(m, time_)
        m.expect("init: e2fsck: .*: checked; restarting")
    hidden(m)
    stays(m, armed=True)
    m.type("reboot")
    mended(m, m.login, ["/dev/disk0p5"])
    by_hand(m)
    m.off()
    fsck_clean(m)


def recovery_e2fsck(m, broken):
    """Have a signal end recovery's e2fsck at its first instruction, one that
    no processor has, or give it back its own."""
    with open(E2FSCK, "rb") as f:
        program = f.read()
    entry = int.from_bytes(program[24:32], "little")
    for i in range(int.from_bytes(program[56:58], "little")):
        head = program[64 + 56 * i:64 + 56 * (i + 1)]
        offset, address = (int.from_bytes(head[n:n + 8], "little") for n in (8, 16))
        size = int.from_bytes(head[32:40], "little")
        if head[:4] == b"\1\0\0\0" and address <= entry < address + size:
            place = offset + entry - address
    with open(m.disk, "r+b") as f:
        at = f.read(m.root_at()).index(program[:4096])
        f.seek(at + place)
        f.write(b"\x0f\x0b" if broken else program[place:place + 2])


def by_e2fsck(m):
    """Have a person's e2fsck -f -y mend the data partition, and start the
    fallback and then the image from it."""
    m.cut()
    part = m.get_data()
    subprocess.run(["e2fsck", "-fy", part], check=False, stdout=subprocess.DEVNULL)
    m.put_data(part)
    m.start()
    m.login(never="left faults|%s|init: e2fsck" % AGAIN)
    by_hand(m)
    m.off()
    fsck_clean(m)


@volumes_of("ext4")
def case_return_killed(m):
    """Three runs of recovery's check that a signal ends leave the machine on
    the fallback, and none of them takes the volume for one left with faults."""
    install_saved(m)
    recovery_e2fsck(m, True)
    hidden(m)
    for time_ in (1, 2, 3):
        sent_back(m, time_)
        m.expect("init: e2fsck: /dev/disk0p5: ended by signal", never="disk0p5: status")
        m.expect("init: e2fsck: .*: not every volume mended; restarting all the same",
                 never="bootctl: checked")
    m.expect("bootctl: recovery's check of .* did not end 3 times; it is not armed again",
             never="init: return")
    m.expect("the fallback stays", never="init: return|" + AGAIN)
    m.login()
    recovery_e2fsck(m, False)
    by_e2fsck(m)


@volumes_of("ext4")
def case_return_refused(m):
    """A fault that e2fsck -p leaves for a person costs one run of the check,
    and the machine stays on the fallback."""
    install_saved(m)
    # Only a person may have e2fsck make the resize inode again.
    hidden(m, "clri <7>")
    sent_back(m, 1)
    m.expect("init: e2fsck: /dev/disk0p5: status 4\n")
    m.expect("bootctl: checked: e2fsck -p left faults on ")
    m.expect("init: e2fsck: .*: not every volume mended; restarting all the same")
    stays(m, armed=False)
    by_e2fsck(m)


def env_block(m):
    """GRUB's environment block, as the disk has it."""
    with open(m.disk, "rb") as f:
        disk = f.read(m.data_at)
    at = disk.index(b"# GRUB Environment Block\n")
    return disk[at:at + 1024]


def case_left_many(m):
    """Nine volumes that recovery's check left are all recorded, outside GRUB's
    block; more than there is room for leave the check's state as it was."""
    m.install()
    hold(m, m.do, "/data")
    m.cut()
    kept_start(m)
    m.do("uuids() { for i in $(seq $1); do printf '%08x-0000-0000-0000-000000000000,' $i; done"
         " | sed 's/,$//'; }")
    said = m.do("bootctl checked $(uuids 300); echo status=$?; bootctl status")
    if "status=1" not in said or "rach2_fsck: armed-1" not in said or "check left" in said:
        raise Failed("more than there is room for: " + said[-600:])
    said = m.do("bootctl checked $(uuids 9); echo status=$?; bootctl status")
    want = ",".join("%08x-0000-0000-0000-000000000000" % i for i in range(1, 10))
    if ("status=0" not in said or "rach2_fsck:" in said or
            "bootctl: recovery's check left faults on: %s\n" % want not in said):
        raise Failed("nine volumes: " + said)
    m.do("bootctl image %s:/%s; bootctl env rach2_kiosk %s" % (SPEC, "i" * 40, "k" * 64))
    m.off()
    block = env_block(m)
    if block[512:] != b"#" * 512 or b"00000009-" in block:
        raise Failed("GRUB's block goes past its first sector: " + repr(block))


def unwritten_health(m, record):
    """Have `tool healthy` fail with the health record an empty directory,
    which a file is not moved into, and the mark of a failed boot stay, `record`
    being the mark's value."""
    m.do("rm -f /etc/rach2/health; mkdir /etc/rach2/health")
    said = m.do("tool healthy; echo status=$?; bootctl status")
    if ("health could not be written" not in said or "status=1" not in said or
            "recordfail: %s\n" % record not in said):
        raise Failed("healthy with the health record a directory said: " + said)
    m.do("rmdir /etc/rach2/health")


def case_unwritten(m):
    """A record that cannot be written ends its command before the next step."""
    m.install()
    m.do("mkdir /etc/rach2/.new")
    said = m.do("tool publish %s; echo status=$?" % GEN["g2"])
    if "generation.candidate could not be written" not in said or "status=1" not in said:
        raise Failed("publish said: " + said)
    m.status(running="g1", candidate="none", next_boot="running")
    # A directory in a record's place is neither read as the record nor
    # written into, and the candidate is not armed.
    m.do("rmdir /etc/rach2/.new; mkdir /etc/rach2/generation.candidate")
    said = m.do("tool publish %s; echo status=$?; bootctl generation" % GEN["g2"])
    if "status=1" not in said or "rach2_generation: absent" not in said:
        raise Failed("publish over a directory said: " + said)
    m.do("rmdir /etc/rach2/generation.candidate; tool publish " + GEN["g2"])
    m.reboot()
    m.up("g2", "candidate")
    # First no record is written, and then all but the last, of the health.
    m.do("mkdir /etc/rach2/.new")
    said = m.do("tool healthy; echo status=$?; bootctl status")
    if ("could not be written" not in said or "status=1" not in said or
            "recordfail: generation" not in said):
        raise Failed("healthy said: " + said)
    m.status(running="g1", candidate="g2")
    m.do("rmdir /etc/rach2/.new")
    unwritten_health(m, "generation")
    m.status(running="g2", candidate="g2", fallback="g1")
    m.healthy("g2")
    m.status(running="g2", candidate="none", fallback="g1")
    # The same judgement again, of a rollback, whose two records change places
    # once.
    m.do("tool rollback")
    m.reboot()
    m.up("g1", "fallback")
    unwritten_health(m, "generation")
    m.healthy("g1")
    m.status(running="g1", fallback="g2", next_boot="running")
    m.reboot()
    m.up("g1")
    m.healthy("g1")
    # A candidate that did not come up is named as failed by a judgement whose
    # first try could not write the health record.
    m.do("tool publish " + GEN["g3"])
    m.reboot()
    m.up("g3", "candidate")
    m.reboot()
    m.up("g1")
    m.do("mkdir /etc/rach2/.new")
    said = m.do("tool healthy; echo status=$?")
    if "health could not be written" not in said or "status=1" not in said:
        raise Failed("healthy said: " + said)
    m.do("rmdir /etc/rach2/.new")
    m.healthy("g1")
    if "failed " + GEN["g3"] not in m.do("cat /etc/rach2/health"):
        raise Failed("the health record does not name the candidate")
    m.status(running="g1", candidate="none", fallback="g2")
    m.off()


def case_unread_line(m):
    """A boot line that does not read, or not whole, starts and records
    nothing."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.reboot()
    m.up("g2", "candidate")
    # Memory at the address 0 reads as an I/O error, a file that is empty, has
    # only a newline or has no newline as a line cut short: this boot's own,
    # cut before its generation and slot, which whole would name a boot of the
    # image's own record that is not the candidate's.
    m.do("sed 's/ rach2.generation=.*//' /proc/cmdline | tr -d '\\n' > /etc/short;"
         " : > /etc/empty; echo > /etc/newline")
    for path in ("/proc/1/mem", "/etc/empty", "/etc/newline", "/etc/short"):
        m.type("unshare -m -p -f sh -c 'mount -o bind %s /proc/cmdline && exec /sbin/init' &"
               % path)
        m.expect("nix-init: no record: /proc/cmdline: [^\\n]*; restarting",
                 never="nix-init: (starting|cannot|no generation|no store)")
    over = "unshare -m sh -c 'mount -o bind %s /proc/cmdline && %s'"
    for path in ("/proc/1/mem", "/etc/empty", "/etc/newline", "/etc/short"):
        for command in ("sh %s/rach2-generation.sh healthy" % TOOLS, "bootctl booted"):
            said = m.do(over % (path, command + "; echo status=$?"))
            if "status=1" not in said:
                raise Failed("%s with the line from %s said: %s" % (command, path, said))
        m.status(running="g1", candidate="g2", booted="candidate")
        if "recordfail: generation\n" not in m.do("bootctl status"):
            raise Failed("the mark went with the line from " + path)
    m.cut()
    m.start()
    m.up("g1")
    m.off()


def look(m):
    """Return the record this boot took and the records and pins it has."""
    return powercut.look(m.do(powercut.LOOK), {path: name for name, path in GEN.items()})


def cuts(m, command, plan, prepare=()):
    """Cut the power before each step of `command`, whose steps are `plan`, and
    once more after the last. Before each round g1 runs, and the lines `prepare`
    are typed, whose "reboot TAKEN" starts g2 from the record TAKEN. After each
    cut the boot must take the generation, and find the records and pins, that
    the plan allows there; it passes its checks, and the boot after it must
    start the same generation."""
    for step in range(1, len(plan) + 2):
        for line in prepare:
            if line.startswith("reboot "):
                m.reboot()
                m.up("g2", line.split()[1])
            else:
                m.do(line)
        before = look(m)[1]
        m.do("sync")
        m.type("set -- %s; cut %d \"$@\"" % (command, step))
        # A command that fails ends its shell with neither word.
        at = m.expect("(?m)^(?:CUT (.*)|UNCUT)\n", never="(?m)^DONE$").group(1)
        want = plan[step - 1][0] if step <= len(plan) else None
        if at != want:
            raise Failed("step %d of '%s' is '%s' and not '%s'" % (step, command, at, want))
        m.cut()
        m.start()
        # A record armed before it is there ends in a restart, which hides it.
        name = m.expect("generation (g[0-9]) up, pid 1, record .*\n", never="restarting").group(1)
        taken, found = look(m)
        why = powercut.judge(before, plan, step, name, taken, found)
        if not why:
            m.healthy(name)
            why = powercut.settled(before, name, look(m)[1])
        if why:
            raise Failed("'%s' cut at step %d, '%s': %s" % (command, step, at, why))
        m.reboot()
        m.up(name)
        m.healthy(name)
        print("check:   %s: cut at step %d, %s: %s" % (command.split()[0], step, at or "its end",
                                                       name), flush=True)
        # Back to g1 for the next round.
        if name != "g1":
            m.do("tool publish " + GEN["g1"])
            m.reboot()
            m.up("g1", "candidate")
            m.healthy("g1")


def case_cut_publish(m):
    """Power lost at each step of publishing a generation, which starts only
    when the last one, that arms it, has ended."""
    m.install()
    cuts(m, "publish " + GEN["g2"], powercut.publish("g2"))
    m.off()


def case_cut_healthy(m):
    """Power lost at each step of recording that a candidate passed."""
    m.install()
    cuts(m, "healthy", powercut.healthy("g2", "g1", "candidate"),
         ["tool publish " + GEN["g2"], "reboot candidate"])
    m.off()


def case_cut_rollback(m):
    """Power lost as a rollback is armed, and at each step of recording that it
    passed: neither of the two generations is lost."""
    m.install()
    for name in ("g2", "g1"):
        m.do("tool publish " + GEN[name])
        m.reboot()
        m.up(name, "candidate")
        m.healthy(name)
    cuts(m, "rollback", powercut.rollback())
    cuts(m, "healthy", powercut.healthy("g2", "g1", "fallback"),
         ["tool rollback", "reboot fallback"])
    m.off()


def case_cut_pinned(m):
    """A publish after a cut that left the running generation pinned only as
    the previous one, with no judgement between, keeps it pinned as running."""
    m.install()
    m.do("tool publish " + GEN["g2"])
    m.reboot()
    m.up("g2", "candidate")
    plan = powercut.healthy("g2", "g1", "candidate")
    # The step after the one that pins g2 as running, before its record.
    step = plan.index((powercut.PINS_STEP, {"pin running": "g2"})) + 2
    m.do("sync")
    m.type("set -- healthy; cut %d \"$@\"" % step)
    m.expect("(?m)^CUT %s\n" % re.escape(plan[step - 1][0]), never="(?m)^(DONE|UNCUT)$")
    m.cut()
    m.start()
    m.up("g1")
    said = m.do("tool publish %s; echo status=$?" % GEN["g3"])
    if "status=0" not in said:
        raise Failed("publish said: " + said)
    state = look(m)[1]
    if (state["pin running"] != "g1" or state["previous"] or state["pin previous"] or
            state["candidate"] != "g3" or state["pin candidate"] != "g3"):
        raise Failed("after the publish the records and pins are %s" % state)
    m.status(running="g1", candidate="g3", next_boot="candidate")
    m.off()


def case_memory(m):
    """A root in memory forgets what nothing declares and keeps the rest."""
    m.install()
    m.do("tool publish " + GEN["g4"])
    m.reboot()
    m.expect("nix-init: root in memory, size=64M; the image is at /image")
    m.up("g4", "candidate")
    m.healthy("g4")
    said = m.do("df -k / | tail -n 1; cat /proc/mounts")
    if not re.search(r"(?m)^\S+ +65536 ", said) or " / tmpfs " not in said:
        raise Failed("the root is not a tmpfs of 64 MiB: " + said)
    m.do("mkdir -p /etc/x; echo a > /etc/undeclared; echo b > /var/lib/kept/b")
    m.do("echo 0123 > /etc/machine-id")
    m.reboot()
    m.up("g4")
    said = m.do("ls /etc/undeclared /etc/x; cat /var/lib/kept/b /etc/machine-id; tool status")
    for want in ("/etc/undeclared: No such", "/etc/x: No such", "\nb\n", "\n0123\n",
                 "running: " + GEN["g4"]):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    m.healthy("g4")
    # It fills, and the machine goes on.
    if "No space left" not in m.do("dd if=/dev/zero of=/etc/fill bs=1M count=80"):
        raise Failed("the root in memory has no bound")
    m.do("rm /etc/fill; tool rollback")
    m.reboot()
    m.up("g1", "fallback")
    m.healthy("g1")
    if "\nb\n" not in m.do("cat /var/lib/kept/b"):
        raise Failed("what was kept is not on the image")
    m.off()


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    silence = None if "--patient" in args else SILENCE
    names = [a for a in args if a not in ("--keep", "--patient")]
    if names == ["--list"]:
        for name, f in cases.items():
            print("%-18s %s" % (name, " ".join(f.__doc__.split())))
        return 0
    if [n for n in names if n not in cases]:
        print("usage: check.py [--keep] [--patient] [--list | CASE ...]", file=sys.stderr)
        return 2
    plain = ("ext2", "ext2")
    kinds = {getattr(cases[name], "kinds", plain)[1] for name in names or cases}
    if [name for name in names or cases if name.startswith("update")]:
        kinds.add("ext4")
    kinds.discard("ext2")
    for f in (BASE_DISK, NIX_INIT, BUSYBOX, BOOTCTL, E2FSCK, PASSWORD,
              *(METAL_ROOT + kind for kind in kinds)):
        if not os.path.exists(f):
            print("check: %s: not built" % f, file=sys.stderr)
            return 2
    status = 0
    for name in names or cases:
        work = tempfile.mkdtemp(prefix="rach2-generations.", dir=os.environ.get("TMPDIR"))
        why = None
        m = None
        begun = time.monotonic()
        try:
            m = Machine(work, silence, *getattr(cases[name], "kinds", plain))
            cases[name](m)
        except Failed as e:
            why = str(e)
        except Exception:
            why = "an error of this program"
            print("check: %s: %s (%s)" % (name, why, work), flush=True)
            raise
        finally:
            if m:
                m.cut()
            if not why and not keep:
                shutil.rmtree(work)
        took = time.monotonic() - begun
        if why:
            status = 1
            print("check: %s: fail: %s (%s)" % (name, why, work), flush=True)
        else:
            print("check: %s: pass, %d s" % (name, took), flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
