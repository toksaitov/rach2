#!/usr/bin/env python3
"""tryprove.py: walk step.sh's try, tried and untry in QEMU.

Usage: python3 -I dev-log/92-apps/release-system/tryprove.py disk DIR FALLBACK RUNNING NEW KERNEL
       python3 -I dev-log/92-apps/release-system/tryprove.py walk|uefi DIR FALLBACK RUNNING NEW [WALK...]
       python3 -I dev-log/92-apps/release-system/tryprove.py kernels DIR FALLBACK RUNNING NEW KERNEL...

FALLBACK, RUNNING and NEW are the store paths of three systems of the LENOVO's:
the one that its fallback record names, the one that runs, and the one to try.
KERNEL is the trial's kernel; the installed one is the same with another digit
in the version that `uname -v` prints, so that each start shows its kernel.

disk  makes DIR/base.disk: GRUB with the menu of a root that has Xfce, the
      installed kernel in both slots, RUNNING kept by its checks over FALLBACK,
      and NEW in the store and nowhere else, without the programs of disk.py's
      LEFT_OUT. Its table and its first two partitions are those of the image
      that rach2-install writes, with GRUB's EFI image in the first.
walk  runs the WALKs, or all of those below, side by side, each on an overlay
      of that disk, and prints what each start showed. A walk that fails keeps
      its directory.
uefi  does the same on a machine that starts by UEFI, OVMF, as the LENOVO does,
      with a variable store of its own for each walk. Every start's own log must
      say so and name the framebuffer. DIR/WALK.log keeps the serial line, and
      DIR/WALK-trial.png the screen of the walk's first judged trial.
kernels  tries each KERNEL once with NEW by UEFI, side by side, and restarts. Its
      walk has the first 12 digits of the kernel's digest for a name.

plain  try, the trial, try again from it, the trial again, a plain restart,
       untry, and a restart by the disk's own menu
reset  a reset amid the trial's start, and one amid its work
fails  a trial whose checks fail, which restarts by itself after three minutes
load   a trial kernel that GRUB cannot load
cut    a power cut between the writes of try
single the first of try's two blocks alone, after which a plain restart starts
       partition 3 and not the running system

It needs what disk.py and release-boot/boot.py need. Status 0 when all passed,
1 when a step failed, 2 for a wrong usage.
"""

import os
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "release-boot"))
import boot as b  # noqa: E402  pylint: disable=wrong-import-position

d, g, Failed = b.d, b.g, b.Failed
STEP = os.path.join(HERE, "step.sh")
VERSION = b"#1 Rach2 1.0.0"
WORDS = ("ramoops.mem_address=0x30000000 ramoops.mem_size=0x100000 ramoops.record_size=0x10000 "
         "ramoops.console_size=0x10000 ramoops.ecc=1")
# What the kernel says when its root is partition 3, not the root image on 5.
SINGLE = r"ext2: root: /dev/disk0p3\b.*"
# What must not change while a trial stands, and the block, the slots and the
# menu, which untry must bring back.
RECORDS = "cat /etc/rach2/generation; echo; cat /etc/rach2/generation.fallback"
STATE = r"""at() { rach2-bootctl status | awk -v n="$1:" '$2 == n && $3 == "first" { sub(",", "", $5); print $5, $6 }'; }
for f in candidate fallback; do set -- $(at $f); echo "$f $(dd if=/dev/bootpart bs=512 skip=$1 count=$2 2>/dev/null | sha256sum)"; done
set -- $(at grubenv); dd if=/dev/bootpart bs=512 skip=$1 count=2 2>/dev/null | tr -d '#' | grep =
set -- $(at boot.cfg); dd if=/dev/bootpart bs=512 skip=$1 count=$2 2>/dev/null | tr -d '#' | grep -v '^ *$' || :"""


class Machine(b.Machine):
    """boot.py's machine, whose starts are judged by kernel, record and root."""

    uefi = False

    def __init__(self, top, walk, names):
        super().__init__(top, walk)
        self.said = []
        self.shot = os.path.join(top, walk + "-trial.png")
        self.back, self.runs, self.new = names
        self.trial = os.path.join(top, "trial.kernel")
        self.held = b.digest(os.path.join(top, "installed.kernel"))

    def start(self, *more):
        """Switch the machine on, by OVMF when the walks are UEFI's. The store
        of the firmware's variables stays with the disk."""
        if self.uefi:
            code, store = b.run("sh", "-c", '. "$0"; echo "$OVMF_CODE"; echo "$OVMF_VARS"',
                                b.REPO + "/tools/setup/ovmf_path.sh").split()
            shutil.copy(store, self.at("vars.fd"))
            more = ("-drive", "if=pflash,format=raw,readonly=on,file=" + code,
                    "-drive", "if=pflash,format=raw,file=vars.fd") + more
        super().start(*more)

    def firmware(self):
        """What this start's kernel says of its loader and its screen; fails
        when a walk of UEFI's was not started by it with a framebuffer."""
        said = self.do("dmesg | grep -E ' (boot: (loader|screen)|console: framebuffer): '")
        self.say("    " + said.replace("\n", "\n    "))
        for want in (r"boot: loader: GRUB .* on " + ("UEFI" if self.uefi else "BIOS") + "$",
                     r"boot: screen: framebuffer, rgb, ", r"console: framebuffer: "):
            if not re.search("(?m)" + want, said):
                raise Failed("this start's log has no '%s'" % want)

    def say(self, text):
        """Keep a line of the record."""
        self.said.append(text)

    def step(self, words):
        """Run step.sh; returns what it said. When it fails, the record gets
        what the units that failed have said."""
        try:
            said = self.script(STEP, words)
        except Failed:
            self.say(self.ask("for u in $(systemctl --failed --no-legend --plain | cut -d ' ' -f 1); do "
                              "journalctl -b -u $u -o short-monotonic --no-pager; done")[1])
            raise
        self.say("step.sh %s\n    %s" % (words.replace("/nix/store/", ""), said.replace("\n", "\n    ")))
        return said

    def arm(self, *words):
        """Run `step.sh try`."""
        self.step(" ".join(("try", self.new, "/data/trial/kernel", b.digest(self.trial), self.held)
                           + words))

    def is_trial(self, line, judged=True):
        """Fail unless NEW runs on the trial's kernel, with the records as before."""
        self.look(line, self.new, "1.0.0", "rach2.slot=trialroot", "rach2.generation=candidate")
        if judged:
            self.step("tried %s %s %s" % (self.new, self.runs, self.back))
            if self.uefi and not os.path.exists(self.shot):
                self.monitor("screendump", filename=self.shot, format="png")

    def is_own(self, line, *want):
        """Fail unless RUNNING runs on the installed kernel by the image's own
        record, passed, with no candidate and no mark."""
        self.look(line, self.runs, "1.0.1", "rach2.slot=candidate", *want)
        if "rach2.generation=" in line:
            raise Failed("the start names a record: " + line)
        self.step("judge %s %s" % (self.runs, self.back))
        self.say("    " + self.do("rach2-bootctl status | grep -x 'bootctl: recordfail: absent'"))

    def look(self, line, system, version, *want):
        """Compare a start with what it should be."""
        have = self.do("uname -v; readlink -f /run/current-system").split("\n")
        self.say("start: %s, %s: %s" % (have[0], have[1][11:19], line.strip()))
        if not have[0].endswith(version) or have[1] != system:
            raise Failed("this start is %s with %s" % (system, version))
        for w in want + tuple(WORDS.split()):
            if w not in line.split():
                raise Failed("the line has no " + w)
        self.firmware()
        if self.do(RECORDS).split() != [self.runs, self.back]:
            raise Failed("the records changed")

    def begin(self):
        """The first start; returns the state before the trial."""
        self.start()
        self.is_own(self.up())
        with open(self.trial, "rb") as f:
            self.do("mkdir -p /data/trial; cat > /data/trial/kernel; sync", f.read())
        return self.do(STATE)


def plain(m):
    """The way that the trials of a night go."""
    was = m.begin()
    m.arm("ramoops.dump_oops=1")
    m.is_trial(m.restart())
    m.arm()
    m.is_trial(m.restart())
    m.is_own(m.restart())
    m.step("untry " + m.held)
    now = re.sub("(?m)^# empty$\n?", "", m.do(STATE) + "\n").strip()
    if now != re.sub("(?m)^next_entry=$\n?", "", was + "\n").strip():
        raise Failed("untry left another state:\n%s\nand not\n%s" % (now, was))
    m.say("the slots, the block and the menu are as before try")
    m.is_own(m.restart())
    if "saved_entry: candidate" not in m.do("rach2-bootctl status"):
        raise Failed("the candidate is not the saved default")


def reset(m):
    """Resets of a trial."""
    m.begin()
    m.arm()
    before = m.console().count("nix-init: starting ")
    m.reboot()
    end = time.monotonic() + b.PATIENCE
    while m.console().count("nix-init: starting ") == before:
        if time.monotonic() > end:
            raise Failed("the trial did not start")
        time.sleep(0.05)
    time.sleep(1)
    m.reset()
    m.say("reset 1 s after: " + re.findall(r"nix-init: starting \S+", m.console())[-1])
    m.is_own(m.up())
    m.arm()
    m.is_trial(m.restart(), judged=False)
    m.ask("setsid sh -c 'while :; do cp /etc/services /home/x; cp /etc/services /root/x; sync; done' "
          "> /dev/null 2>&1 < /dev/null &")
    time.sleep(3)
    m.reset()
    m.say("reset while the trial writes")
    m.is_own(m.up())
    m.is_own(m.restart())


def fails(m):
    """A trial that does not pass. Nobody may be signed in when it is judged."""
    m.begin()
    m.arm("systemd.mask=nix-daemon.socket")
    m.is_trial(m.restart(), judged=False)
    starts = m.console().count("nix-init: starting ")
    end = time.monotonic() + b.PATIENCE
    while m.console().count("nix-init: starting ") == starts:
        if time.monotonic() > end:
            raise Failed("the trial did not restart")
        time.sleep(1)
    m.is_own(m.up())
    m.say("    " + m.do("journalctl -b -1 -u rach2-health -o cat --no-pager | grep '^rach2-'")
          .replace("\n", "\n    "))


def load(m):
    """A kernel in the candidate slot that is none."""
    m.begin()
    m.arm()
    m.do("set -- $(rach2-bootctl status | awk '$2 == \"candidate:\" && $3 == \"first\" { sub(\",\", \"\", $5); print $5 }'); "
         "dd if=/dev/zero of=/dev/bootpart bs=512 seek=$1 count=32 conv=notrunc 2> /dev/null; sync")
    m.say("the candidate slot's first 16 KiB are zeros")
    m.is_own(m.restart())


def cut(m):
    """The machine stops before each of try's writes but the first."""
    m.begin()
    with open(STEP, encoding="ascii") as f:
        text = f.read()
    head, arm = text.split("        stage $f\n", 1)
    for at in ("rach2-generation publish", "rach2-bootctl generation none", 'rach2-bootctl kernel "$file"'):
        part = head + "        stage $f\n" + arm.replace("        " + at, "        exit 7\n        " + at, 1)
        if part == text:
            raise Failed("step.sh has no line " + at)
        status, said = m.ask("sh -s try %s /data/trial/kernel %s %s" % (m.new, b.digest(m.trial), m.held),
                             part.encode())
        if status != 7:
            raise Failed("try up to '%s': %d: %s" % (at, status, said))
        m.reset()
        m.say("a reset in try before `%s`" % at)
        line = m.up()
        m.look(line, m.runs, "1.0.1", "rach2.slot=candidate")
        m.do("systemctl start rach2-health")
    m.arm()
    m.is_trial(m.restart())
    m.is_own(m.restart())


def single(m):
    """The menu with the first block alone, which is why try writes two."""
    m.begin()
    m.arm()
    m.do("""set -- $(rach2-bootctl status | awk '$2 == "boot.cfg:" && $3 == "first" { sub(",", "", $5); print $5, $6 }')
dd if=/dev/bootpart bs=512 skip=$1 count=$2 2> /dev/null | tr -d '#' | awk '/-z "[$]{next_entry}"/ { exit } { print }' > /run/one
grep -c multiboot2 /run/one | grep -qx 1 && rach2-bootctl config /run/one""")
    m.say("the menu slot has the first block alone")
    m.is_trial(m.restart(), judged=False)
    seen = len(m.console())
    m.reboot()
    end = time.monotonic() + b.PATIENCE
    while not re.search(SINGLE, m.console()[seen:]):
        if "nix-init: starting " in m.console()[seen:]:
            raise Failed("the restart started a root image")
        if time.monotonic() > end:
            raise Failed("the restart started nothing known: " + m.console()[seen:][-1500:])
        time.sleep(0.5)
    m.say("the restart started partition 3: " + re.search(SINGLE, m.console()[seen:]).group(0))


WALKS = (plain, reset, fails, load, cut, single)


def of_kernel(path):
    """The walk that tries the kernel in the file `path` once."""
    def once(m):
        m.trial = path
        m.begin()
        m.arm()
        m.is_trial(m.restart())
        m.is_own(m.restart())

    once.__name__ = b.digest(path)[:12]
    return once


def kernels_of(path):
    """The bytes of the trial's kernel, in the file `path`, and of the installed
    one, which differs from it in its version."""
    with open(path, "rb") as f:
        trial = f.read()
    if VERSION not in trial:
        raise Failed("the kernel has no version " + VERSION.decode())
    return trial, trial.replace(VERSION, VERSION[:-1] + b"1")


def make_disk(top, names, kernels, ready=None):
    """Make TOP/base.disk with the bytes of the trial's and of the installed
    kernel. `ready`, when given, gets the machine for its last writes, once
    RUNNING runs."""
    back, runs, new = names
    for name, data in zip(("trial.kernel", "installed.kernel"), kernels):
        with open(os.path.join(top, name), "wb") as f:
            f.write(data)
    g.BASE_DISK = os.path.join(top, "grub.disk")
    env = dict(os.environ, RACH2_ARCH="x86_64", RACH2_DISK_BOOT_MB="64",
               RACH2_DISK_RECOVERY_MB="64", RACH2_DISK_EXT2_MB="64",
               RACH2_DISK_EXT2_IMAGE=g.BUILD + "/images/installer-root.ext2",
               RACH2_DISK_DESKTOPS="xfce", RACH2_DISK_APPEND=WORDS,
               RACH2_DISK_RECOVERY_KERNEL=g.BUILD + "/rach2-recovery/kernel",
               RACH2_DISK_RECOVERY_IMAGE=g.BUILD + "/images/rach2-recovery-with-key.krffs")
    b.run("sh", b.REPO + "/tools/image/mkdisk_grub.sh", top + "/installed.kernel", g.BASE_DISK, env=env,
          cwd=b.REPO)
    # disk.py's store takes the closure of one path; here, of all three.
    one = d.closure
    d.closure = lambda path: one(back) | one(runs) | one(new)
    if d.main([top, back, back]):
        raise Failed("disk.py made no disk")
    os.replace(top + "/installed.disk", top + "/base.disk")
    m = Machine(top, "make", names)
    try:
        m.start()
        m.up()
        m.do("systemctl start rach2-health && rach2-generation publish " + runs)
        m.restart()
        m.do("systemctl start rach2-health")
        if m.do(RECORDS).split() != [runs, back]:
            raise Failed("the records are not RUNNING and FALLBACK")
        if ready:
            ready(m)
        m.ask("poweroff")
        m.qemu.wait(120)
    finally:
        m.stop()
    b.run("qemu-img", "commit", "-q", m.at("disk.qcow2"))
    shutil.rmtree(m.state)
    os.remove(g.BASE_DISK)


def walk(top, names, walks):
    """Run some of the walks; returns whether all passed."""
    def one(way):
        m = Machine(top, way.__name__, names)
        begin = time.monotonic()
        try:
            way(m)
            m.say("%s: pass, %d s" % (way.__name__, time.monotonic() - begin))
            return True, m.said
        except (Failed, OSError, subprocess.SubprocessError) as why:
            return False, m.said + ["%s: fail: %s" % (way.__name__, why)]
        finally:
            m.stop()
            if m.uefi:
                shutil.copy(m.at("serial.log"), os.path.join(top, way.__name__ + ".log"))

    good = True
    with ThreadPoolExecutor(len(walks)) as pool:
        for way, (ok, said) in zip(walks, pool.map(one, walks)):
            good = good and ok
            print("== %s\n%s\n" % (way.__name__, "\n".join(said)), flush=True)
            if ok:
                shutil.rmtree(os.path.join(top, way.__name__))
    print("tryprove: " + ("pass" if good else "fail"))
    return good


def main(args):
    """Returns the exit status."""
    if args[:1] == ["kernels"]:
        walks = [of_kernel(os.path.abspath(path)) for path in args[5:]]
    else:
        walks = [w for w in WALKS if w.__name__ in args[5:] or not args[5:]]
    if not (len(args) == 6 and args[0] == "disk" or
            len(args) >= 6 and args[0] == "kernels" or
            len(args) >= 5 and args[0] in ("walk", "uefi") and len(walks) == len(args[5:] or WALKS)):
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    top = os.path.abspath(args[1])
    os.makedirs(top, exist_ok=True)
    try:
        if args[0] == "disk":
            make_disk(top, args[2:5], kernels_of(args[5]))
            return 0
        Machine.uefi = args[0] != "walk"
        return 0 if walk(top, args[2:5], walks) else 1
    except (Failed, OSError, subprocess.SubprocessError) as why:
        print("tryprove: fail: %s" % why, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
