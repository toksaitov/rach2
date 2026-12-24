#!/usr/bin/env python3
"""installprove.py: walk install.sh in QEMU, by UEFI, with its ways back.

Usage: python3 -I dev-log/92-apps/release-system/installprove.py disk DIR INSTALLED KERNEL
       python3 -I dev-log/92-apps/release-system/installprove.py menu DIR
       python3 -I dev-log/92-apps/release-system/installprove.py states DIR
       python3 -I dev-log/92-apps/release-system/installprove.py walk DIR WALK...

INSTALLED and KERNEL are the files of the two kernels whose digests install.sh
names; it names the three systems too.

disk    makes DIR/base.disk by tryprove.py, with INSTALLED in both slots, the old
        system kept over its fallback and made the system profile, a release's
        record that names it, and KERNEL in /data/trial/kernel. Then it does
        `menu`.
menu    puts rach2.noncq twice on each line of DIR/base.disk's grub.cfg that
        starts the root, as the LENOVO has it, one of them across the end of a
        sector, and keeps in DIR/state what undo must bring back.
states  goes through the install with the power off in place of each restart, and
        keeps the disk after each part: DIR/armed.qcow2, committed.qcow2,
        kept.qcow2 and accepted.qcow2, from which the walks start.
walk    runs the WALKs side by side, RACH2_WORKERS of them at once or 12, each
        on an overlay of its own, and prints what each step and each start
        showed, with its seconds. A walk that fails keeps its directory.

With RACH2_NONCQ=1, which `states` and `walk` then both need, each install leaves
rach2.noncq on the lines, every start must have it twice, and grub.cfg must be
the old one on the disk at the end of each walk but `pieces` and `torn-words`,
which are for the word's removal.

forward   the install, both restarts, accept and the volumes' check by recovery,
          and what of /etc and /var is another than before
sectors   which sectors of the boot partition commit, accept and undo write
noncq     the same up to the committed system with rach2.noncq left on the lines
pieces    a start by a line of grub.cfg with a half of the word, which a cut may
          leave where the word crosses the end of a sector
wayback   undo of the accepted install, and the install again up to the trial
early     undo of an armed install before its restart, and on its trial
late      undo of a committed install before its restart
fails     a trial that fails its checks and restarts by itself
refused   the same with check and commit run on it, whose ssh keeps it up
resets    the committed system reset before its checks, then the old one on the
          new kernel, twice, with partition 3 after each two, and undo from there
lower     undo from partition 3 behind a trial
lowest    undo from partition 3 once the new system was kept
third     after accept, one start of partition 3, whose kernel is now the new one
gone      the caller of the install, the commit and accept killed amid each, and
          amid the reading before the install
gone-trial, gone-back, gone-third
          the caller of undo killed on the trial, on the accepted system and on
          the old one after it, and on partition 3
gone-recovery
          the caller of volumes killed before recovery started, and amid e2fsck
cable-PART
          the network taken away for 75 s amid the install, commit, accept, undo
half      a step.sh of which only the first half arrived, and a second step
          begun while one runs
struck    the power cut amid a step whose caller is gone
signed    somebody signed in between the arming of the trial and its restart
install-N, commit-N, accept-N, take-N, quit-N, undo-N, home-N
          the power cut before the Nth write of the part; take is the undo of an
          armed install, quit that of its trial, undo that of the kept system,
          and home the part after its restart
torn-words-K
          the commit's writes of grub.cfg, of which only the first K arrived
torn-menu-K, torn-clear-K, torn-net-1
          the write of the menu by the install, the commit and undo, of which
          only the first K sectors arrived
torn-kernel, torn-fallback
          the write of a kernel slot that ended halfway

The kernel of a start is read from the machine's memory, where its commit's name
is. install.sh runs by the shell RACH2_SH, sh by default. Status 0 when all passed, 1 when a step failed, 2 for a wrong usage.
"""

import hashlib
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
import tryprove as t  # noqa: E402  pylint: disable=wrong-import-position

b, g, Failed = t.b, t.g, t.Failed
INSTALL = os.path.join(HERE, "install.sh")
with open(INSTALL, encoding="ascii") as script:
    SAID = dict(re.findall(r"(?m)^([A-Z_]+)=(\S+)$", script.read()))
OLD, NEW, PREVIOUS = SAID["OLD"], SAID["NEW"], SAID["PREVIOUS"]
HELD, WANT = SAID["OLD_KERNEL"], SAID["NEW_KERNEL"]
KEPT = "/data/nixos/" + SAID["NAME"]
FILE = "/data/trial/kernel"
COMMIT = SAID["COMMIT"]
RECORD = "commit 5abdd7f231\nmilestone 92\nfull 1\nroot %s\nsystem %s\n" % ("0" * 64, OLD)
# The commit that each kernel names in its crash record.
NAMES = {}
WORD = "rach2.noncq"
# Whether the installs leave the word on the lines, and install.sh's word for it.
LEAVE = os.environ.get("RACH2_NONCQ") == "1"
ON = ("noncq",) if LEAVE else ()
TRY = "try %s %s %s %s%s" % (NEW, FILE, WANT, HELD, "" if LEAVE else " -" + WORD)
DROP = "commit %s %s %s %s" % (NEW, WANT, HELD, KEPT)
UNDO = "undo %s %s %s %s" % (OLD, HELD, NEW, KEPT)
# What a program of the machine is run through, so that the CUTth write of
# step.sh does not happen and the script ends there.
SHIM = r"""#!/bin/sh
me=${0##*/}
real=$(PATH=${PATH#/run/cut:} command -v "$me")
case "$me $1" in
    "rach2-bootctl status" | "rach2-bootctl check-config" | "rach2-generation status") exec "$real" "$@" ;;
    "python3 -I") case $3 in show | save) exec "$real" "$@" ;; esac ;;
esac
n=$(($(cat /run/cut/n) + 1))
echo $n > /run/cut/n
[ $n -ne "$CUT" ] || { echo "CUT before: $me $*" >&2; exit 7; }
exec "$real" "$@"
"""
# Files of /etc and /var with their kind, mode, owner, size or target.
FILES = (r"find /etc /var -xdev \( -path /var/log -o -path /var/cache -o -path /var/tmp \) -prune -o "
         r"\( -type l -printf '%p %y %l\n' -o -type f -printf '%p %y %m %U %s\n' -o -printf '%p %y %m %U\n' \) | sort")


class Machine(t.Machine):
    """tryprove.py's machine from one of the kept states."""

    uefi = True

    def __init__(self, top, walk, state="base.disk"):
        super().__init__(top, walk, (PREVIOUS, OLD, NEW))
        self.top = top
        if state != "base.disk":
            os.remove(self.at("disk.qcow2"))
            b.run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2", "-b",
                  os.path.join(top, state + ".qcow2"), self.at("disk.qcow2"))

    def install(self, *words, status=0):
        """Run install.sh on this computer; returns what it said."""
        begin = time.monotonic()
        done = self.call(words)
        said = done.communicate()[0].decode(errors="replace").strip()
        self.say("install.sh %s: %.1f s, status %d\n    %s" % (" ".join(words), time.monotonic() - begin,
                 done.returncode, said.replace("/nix/store/", "").replace("\n", "\n    ")))
        if done.returncode != status:
            raise Failed("install.sh %s ended with %d and not %d" % (words[0], done.returncode, status))
        return said

    def call(self, words):
        """Start install.sh on this computer; bin/ssh, if there, is its ssh."""
        env = dict(os.environ, RACH2_MACHINE_ADDRESS="127.0.0.1", RACH2_MACHINE_PORT=str(self.port),
                   RACH2_MACHINE_KEY=self.at("key"), PATH=self.at("bin") + ":" + os.environ["PATH"])
        return subprocess.Popen([os.environ.get("RACH2_SH", "sh"), INSTALL, *words], env=env,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                start_new_session=True)

    def amid(self, *words, at, where=KEPT):
        """Start install.sh, and return it once its step on the machine has said
        `at`."""
        last = "readlink %s/said.last" % where
        was = self.ask(last)[1]
        run = self.call(words)
        end = time.monotonic() + b.PATIENCE
        while True:
            status, said = self.ask("[ \"$(%s)\" != \"%s\" ] && cat %s/said.last" % (last, was, where), patience=2)
            if status == 0 and at in said:
                return run
            if run.poll() is not None or time.monotonic() > end:
                raise Failed("install.sh %s did not get to '%s': %s" % (words[0], at, run.communicate()[0][-900:]))
            time.sleep(0.05)

    def leave(self, *words, at, where=KEPT):
        """Kill install.sh and its ssh amid a step, or 3 s after its start when
        `at` is empty."""
        if at:
            run = self.amid(*words, at=at, where=where)
        else:
            run = self.call(words)
            time.sleep(3)
            if run.poll() is not None:
                raise Failed("install.sh %s had ended after 3 s" % words[0])
        os.killpg(run.pid, signal.SIGKILL)
        run.communicate()
        self.say("install.sh %s: killed %s" % (" ".join(words), "after: " + at if at else "after 3 s"))

    def home(self):
        """Run undo until all is back."""
        while "step: back: " not in self.install("undo"):
            self.now(self.up(), OLD, HELD)

    def armed(self):
        """Arm the trial as the install does, without its restart."""
        self.step("keep %s %s" % (HELD, KEPT))
        self.step(TRY)

    def part(self, *words):
        """Run a part of install.sh that must say it is done."""
        said = self.install(*words)
        return said.split("\n")[-1]

    def today(self):
        """The machine's day."""
        return self.do("date +%F")

    def kernel(self):
        """The digest of the kernel that runs, by the commit's name in it."""
        self.monitor("pmemsave", val=1 << 20, size=16 << 20, filename="memory")
        with open(self.at("memory"), "rb") as f:
            memory = f.read()
        found = [k for k, name in NAMES.items() if name in memory]
        if len(found) != 1:
            raise Failed("the memory names %d of the two kernels" % len(found))
        return found[0]

    def now(self, line, system, kernel, *words, word=None):
        """Fail unless this start is `system` on `kernel` by UEFI, its line with
        rach2.noncq `word` times: when none is given, twice with the installed
        kernel and never with the new one. An install that leaves the word on
        has it twice on every line."""
        begin = time.monotonic()
        runs = self.do("readlink -f /run/current-system")
        have = self.kernel()
        times = line.split().count(WORD)
        self.say("start: %s on %s, %s %d times: %s" % (runs[11:19], have[:12], WORD, times, b.words(line)))
        if times != (2 if LEAVE else word if word is not None else 2 if kernel == HELD else 0):
            raise Failed("the line is another: " + line)
        if (runs, have) != (system, kernel):
            raise Failed("this start is not %s on %s" % (system[11:19], kernel[:12]))
        for w in words:
            if w not in line.split():
                raise Failed("the line has no " + w)
        self.firmware()
        self.do("systemctl start rach2-health")
        self.say("    passed its checks %.1f s after it answered" % (time.monotonic() - begin))

    def again(self, reset=False):
        """Restart, or reset, and return the next start's line."""
        begin = time.monotonic()
        if reset:
            self.reset()
        else:
            self.reboot()
        line = self.up()
        self.say("%s: %.1f s to ssh" % ("a reset" if reset else "a restart", time.monotonic() - begin))
        return line

    def off(self):
        """Switch the machine off by itself."""
        self.ask("sync; setsid sh -c 'sleep 1; poweroff' > /dev/null 2>&1 < /dev/null &")
        self.qemu.wait(120)

    def end_at(self, words, n):
        """Run step.sh up to its Nth write."""
        self.do("mkdir -p /run/cut; cd /run/cut; cat > shim; chmod 755 shim; echo 0 > n; "
                "for p in rach2-bootctl rach2-generation nix-env mv python3; do ln -sf shim $p; done", SHIM.encode())
        with open(t.STEP, "rb") as f:
            status, said = self.ask("CUT=%d PATH=/run/cut:$PATH sh -s %s" % (n, words), f.read())
        at = re.search(r"CUT before: .*", said)
        if not at or not status:
            raise Failed("step.sh %s has no write %d: %s" % (words.split()[0], n, said[-500:]))
        self.say("%s ends at its write %d, %s" % (words.split()[0], n, at.group().replace("/nix/store/", "")))

    def cut(self, words, n):
        """Take the power away before step.sh's Nth write; returns the next
        start's line."""
        self.end_at(words, n)
        return self.again(reset=True)

    def left(self):
        """The slots, GRUB's block, the menu, the profile and the record."""
        said = self.do(t.STATE + "\nreadlink -f /nix/var/nix/profiles/system; cat /etc/rach2/release; " +
                       "(%s) | sha256sum" % "; ".join("dd if=/dev/bootpart bs=512 skip=%d count=1 2> /dev/null" % s
                                                     for s in menu_at(self.top)))
        return re.sub(r"(?m)^(# empty|next_entry=)$\n?", "", said + "\n").strip()

    def as_before(self, fallback):
        """Fail unless the machine is as the release left it, but for the
        fallback's record. A reset may leave the volumes for e2fsck, which the
        system then arms for its next restart: it is restarted first, through
        recovery."""
        have = self.left()
        if "rach2_fsck=armed" in have:
            self.say("    recovery's e2fsck is armed for the next restart")
            self.now(self.again(), OLD, HELD)
            have = self.left()
        if self.do(t.RECORDS).split() != [OLD, fallback]:
            raise Failed("the records are others")
        with open(os.path.join(self.top, "state"), encoding="utf-8") as f:
            was = f.read()
        if have != was:
            raise Failed("the state is another:\n%s\nand not\n%s" % (have, was))
        self.say("    the slots, the block, the menu, the profile and the record are as before")

    def same_menu(self):
        """Fail unless grub.cfg, read from its sectors, is the old one."""
        with open(os.path.join(self.top, "grub.cfg"), "rb") as f:
            was = f.read()
        have = self.do("(%s) | head -c %d | sha256sum" % ("; ".join(
            "dd if=/dev/bootpart bs=512 skip=%d count=1 2> /dev/null" % s for s in menu_at(self.top)), len(was)))
        if have.split()[0] != hashlib.sha256(was).hexdigest():
            raise Failed("grub.cfg is another on the disk")
        self.say("    grub.cfg is the old one on the disk, byte for byte")

    def written(self, words):
        """Run a step of step.sh, and say which sectors of the boot partition
        it changed. Fails when one is of no file, or grub.cfg's with the word
        left on."""
        sums = ("sync; python3 -I -c 'import hashlib\nf = open(\"/dev/bootpart\", \"rb\")\n"
                "while d := f.read(512):\n print(hashlib.md5(d).hexdigest())'")
        was = self.do(sums).split()
        self.step(words)
        now, files, seen = self.do(sums).split(), files_at(self.top), {}
        for n in range(len(was)):
            if was[n] != now[n]:
                name = files.get(n, "no file")
                seen[name] = seen.get(name, 0) + 1
        self.say("    of %d sectors of the boot partition it changed: %s" % (
            len(was), ", ".join("%d of %s" % (n, name) for name, n in sorted(seen.items()))))
        if "no file" in seen or LEAVE and "/boot/grub/grub.cfg" in seen:
            raise Failed("%s wrote grub.cfg or the file system" % words.split()[0])

    def type(self, line):
        """Type a line at the serial console."""
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(self.at("serial"))
            s.sendall(line.encode() + b"\n")
            time.sleep(0.5)

    def expect(self, want, seen):
        """Wait until the console says `want` after its first `seen` bytes."""
        end = time.monotonic() + b.PATIENCE
        while not (found := re.search(want, self.console()[seen:])):
            if time.monotonic() > end:
                raise Failed("the console does not say '%s': %s" % (want, self.console()[seen:][-1500:]))
            time.sleep(0.1)
        return found.group()

    def third(self, seen, kernel, line):
        """Wait for partition 3's root on `kernel` after the first `seen` bytes
        of the console, sign in there and type a line."""
        said = self.expect(t.SINGLE, seen)
        self.expect("init: sshd: started", seen)
        self.expect("login: ", seen)
        have = self.kernel()
        self.say("partition 3 on %s: %s" % (have[:12], said))
        if have != kernel:
            raise Failed("partition 3 is not on %s" % kernel[:12])
        self.type("root")
        self.expect("assword: ", seen)
        with open(g.PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())
        self.expect("[#] ", seen)
        self.type(line)


def files_at(top):
    """The file that has each sector of the base disk's first partition."""
    names = b.run("mdir", "-b", "-/", "-i", top + "/base.disk@@1M", "::").split("\n")
    return {s: name[2:] for name in names if name and not name.endswith("/") for s in menu_at(top, name)}


def menu_at(top, name="::/boot/grub/grub.cfg"):
    """The sectors of a file, grub.cfg when none is named, on the base disk's
    first partition, by mtools."""
    said = b.run("mshowfat", "-i", top + "/base.disk@@1M", name)
    runs = re.findall(r"<(\d+)(?:-(\d+))?>", said)
    with open(top + "/base.disk", "rb") as f:
        f.seek(1 << 20)
        boot = f.read(512)
    if boot[13] != 1:
        raise Failed("a cluster is not a sector")
    data = int.from_bytes(boot[14:16], "little") + boot[16] * int.from_bytes(boot[36:40], "little")
    return [data + c - 2 for a, z in runs for c in range(int(a), int(z or a) + 1)]


def menu(top):
    """Give grub.cfg's lines the word, and keep the state of the machine."""
    at = os.path.join(top, "grub.cfg")
    b.run("mcopy", "-n", "-o", "-i", top + "/base.disk@@1M", "::/boot/grub/grub.cfg", at)
    with open(at, "rb") as f:
        text = f.read().split(b"\n")
    for i, line in enumerate(text):
        if re.match(rb"\s*multiboot2 .* rach2\.slot=(candidate|fallback) ", line) and WORD.encode() not in line:
            head, tail = line.rstrip().split(b" ramoops.", 1)
            text[i] = b"%s %s ramoops.%s %s" % (head, WORD.encode(), tail, WORD.encode())
    for pad in range(1, 513):
        said = b"\n".join([b"#" + b"-" * pad] + text)
        if any(m.start() % 512 == 504 for m in re.finditer(rb" rach2\.noncq", said)):
            break
    with open(at, "wb") as f:
        f.write(said)
    b.run("mcopy", "-o", "-i", top + "/base.disk@@1M", at, "::/boot/grub/grub.cfg")
    m = Machine(top, "menu")
    try:
        m.start()
        m.now(m.up(), OLD, HELD)
        with open(os.path.join(top, "state"), "w", encoding="utf-8") as f:
            f.write(m.left())
    finally:
        m.stop()
        print("\n".join(m.said), flush=True)
    shutil.rmtree(m.state)


def ready(m):
    """The last writes on the base disk."""
    with open(os.path.join(m.top, "trial.kernel"), "rb") as f:
        m.do("mkdir -p /data/trial; cat > %s" % FILE, f.read())
    m.do("nix-env -p /nix/var/nix/profiles/system --set %s; cat > /etc/rach2/release; sync" % OLD, RECORD.encode())


def forward(m):
    """The way of the morning."""
    m.start()
    m.now(m.up(), OLD, HELD)
    was = m.do(FILES)
    m.install("before", FILE, "2026-01-01", status=1)
    m.part("before", FILE, m.today())
    m.part("install", FILE, m.today(), *ON)
    m.part("check", "trial")
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.part("commit")
    m.part("check", "new")
    m.now(m.up(), NEW, WANT, "rach2.slot=candidate", "rach2.generation=candidate")
    m.part("accept")
    m.say("    " + m.do(t.RECORDS + "; cat /etc/rach2/release; " + t.STATE).replace("\n", "\n    "))
    m.part("volumes")
    line = m.up()
    m.now(line, NEW, WANT, "rach2.slot=candidate")
    if "rach2.generation=" in line:
        raise Failed("the start names a record")
    now = m.do(FILES)
    changed = sorted(set(was.split("\n")) ^ set(now.split("\n")))
    m.say("/etc and /var, - before and + after:\n    " + "\n    ".join(
        ("- " if x in set(was.split("\n")) else "+ ") + x for x in changed))
    m.install("commit", status=1)
    m.install("install", FILE, m.today(), status=1)


def noncq(m):
    """The way with the word left on the lines."""
    m.start()
    m.now(m.up(), OLD, HELD)
    m.part("install", FILE, m.today(), "noncq")
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot", word=2)
    m.part("check", "trial")
    m.part("commit")
    m.now(m.up(), NEW, WANT, "rach2.slot=candidate", word=2)
    m.part("check", "new")
    m.home()
    m.as_before(NEW)


def sectors(m):
    """What the steps from the trial on write on the boot partition."""
    m.start()
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.written(DROP)
    m.now(m.again(), NEW, WANT, "rach2.slot=candidate")
    m.written("accept %s %s %s %s %s" % (NEW, OLD, WANT, COMMIT, SAID["NAME"]))
    m.written(UNDO)
    m.now(m.again(), OLD, HELD)
    m.written(UNDO)
    m.as_before(NEW)


def pieces(m):
    """The accepted system's lines with what is left of a word whose first
    sector alone was written."""
    m.start()
    m.now(m.up(), NEW, WANT)
    with open(os.path.join(m.top, "grub.cfg"), "rb") as f:
        text = f.read()
    # The line that starts by itself is the first with the word.
    at = text.index(WORD.encode()) + 8
    bare = bytearray(re.sub(rb" rach2\.noncq(?= |$)", b" " * 12, text, flags=re.M))
    bare[at:at + 3] = b"ncq"
    i = at // 512
    m.do("dd of=/dev/bootpart bs=512 seek=%d conv=notrunc 2> /dev/null && sync" % menu_at(m.top)[i],
         bytes(bare[i * 512:i * 512 + 512]))
    line = m.again()
    m.now(line, NEW, WANT, "ncq")


def wayback(m):
    """From the accepted install to the release and forward again."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.part("undo")
    m.now(m.up(), OLD, HELD, "rach2.generation=fallback")
    m.part("undo")
    m.as_before(NEW)
    m.now(m.again(), OLD, HELD)
    m.part("check", "old")
    m.part("install", FILE, m.today(), *ON)
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.part("check", "trial")
    m.part("commit")
    m.now(m.up(), NEW, WANT, "rach2.generation=candidate")
    m.part("accept")


def early(m):
    """undo before the commit."""
    m.start()
    m.now(m.up(), OLD, HELD)
    m.armed()
    m.part("undo")
    m.as_before(PREVIOUS)
    m.part("install", FILE, m.today(), *ON)
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.part("undo")
    m.now(m.up(), OLD, HELD)
    m.install("check", "trial", status=1)
    m.part("check", "old")
    m.part("undo")
    m.as_before(PREVIOUS)


def late(m):
    """undo after the commit, before its restart."""
    m.start()
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.step(DROP)
    m.home()
    m.as_before(PREVIOUS)
    m.now(m.again(), OLD, HELD)


def failing(m):
    """Start a trial by install.sh's own steps, with a word that has its checks
    fail."""
    m.start()
    m.up()
    m.step("keep %s %s" % (HELD, KEPT))
    m.step("try %s %s %s %s systemd.mask=nix-daemon.socket" % (NEW, FILE, WANT, HELD))
    m.again()


def fails(m):
    """A trial whose checks fail with nobody signed in."""
    failing(m)
    starts = m.console().count("nix-init: starting ")
    begin = time.monotonic()
    while m.console().count("nix-init: starting ") == starts:
        if time.monotonic() - begin > b.PATIENCE:
            raise Failed("the trial did not restart")
        time.sleep(1)
    m.say("it restarted by itself after %d s" % (time.monotonic() - begin))
    m.now(m.up(), OLD, HELD)
    m.part("undo")
    m.as_before(PREVIOUS)


def refused(m):
    """A trial whose checks fail while install.sh waits for them."""
    failing(m)
    m.install("check", "trial", status=1)
    m.install("commit", status=1)
    m.now(m.again(), OLD, HELD)
    m.part("undo")
    m.as_before(PREVIOUS)


def resets(m):
    """A committed system that never gets to its checks. Partition 3 mends the
    image once and starts the new system again, and the second time it stays."""
    m.start()
    seen = 0
    for again in (True, False):
        for system in (NEW, OLD):
            said = m.expect(r"nix-init: starting \S+", seen)
            if system not in said:
                raise Failed("another system started: " + said)
            m.say("%s, and a reset 1 s later" % said.replace("/nix/store/", ""))
            time.sleep(1)
            seen = len(m.console())
            m.reset()
        if again:
            m.say("partition 3: %s; %s" % (m.expect(t.SINGLE, seen), m.expect("init: return: .*", seen)))
            seen = len(m.console())
    m.expect(t.SINGLE, seen)
    below(m, PREVIOUS, 0)


def third(m):
    """Partition 3 on the new kernel, which accept put in the fallback slot, and
    the installed system after it."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.do("rach2-bootctl trial fallback")
    seen = len(m.console())
    m.reboot()
    m.third(seen, WANT, "reboot")
    m.now(m.up(), NEW, WANT)
    m.part("check", "new")


def below(m, fallback, word, caller=True):
    """undo from partition 3, by ssh, with its caller or without."""
    line = m.up()
    m.say("start: partition 3 on %s: %s" % (m.kernel()[:12], b.words(line)))
    if "rach2.slot=fallback" not in line or m.kernel() != HELD:
        raise Failed("this is not partition 3 on the installed kernel")
    m.install("check", "new", status=1)
    if caller:
        m.part("undo")
    else:
        m.leave("undo", at="step: begin: undo")
        m.part("last")
    m.now(m.up(), OLD, HELD, word=word)
    m.part("undo")
    m.as_before(fallback)
    m.now(m.again(), OLD, HELD)


def lower(m):
    """Partition 3 behind a trial, whose lines are in the menu."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    below(m, PREVIOUS, 2)


def lowest(m):
    """Partition 3 once the new system was kept."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    below(m, NEW, 0)


def cuts(part, n):
    """The walk that cuts a part's Nth write."""
    words = {"install": TRY, "commit": DROP, "quit": UNDO, "undo": UNDO, "home": UNDO, "take": UNDO,
             "accept": "accept %s %s %s %s %s" % (NEW, OLD, WANT, COMMIT, SAID["NAME"])}

    def once(m):
        m.start()
        line = m.up()
        # undo refuses a boot that has not passed its checks yet.
        m.do("systemctl start rach2-health")
        if part == "home":
            m.part("undo")
            line = m.up()
            m.do("systemctl start rach2-health")
        if part in ("install", "take"):
            m.step("keep %s %s" % (HELD, KEPT))
        if part == "take":
            m.step(TRY)
        line = m.cut(words[part], n)
        runs = m.do("readlink -f /run/current-system")
        if part in ("install", "commit", "quit", "home") and runs != OLD or part == "accept" and runs != NEW:
            raise Failed("%s starts" % runs)
        m.now(line, runs, m.kernel(), word=line.split().count(WORD))
        if part == "accept":
            m.part("accept")
            return
        m.home()
        m.as_before(NEW if part in ("undo", "home") else PREVIOUS)

    once.__name__ = "%s-%d" % (part, n)
    return once


# Shell for the torn writes: the first sector of a file of the boot partition.
AT = """at() { rach2-bootctl status | awk -v n="$1:" '$2 == n && $3 == "first" { sub(",", "", $5); print $5 }'; }
"""


def torn(what, k=1):
    """The walk whose write of `what` ended halfway, a menu's after K sectors."""
    words = {"menu": TRY, "words": DROP, "net": UNDO, "kernel": TRY}
    # The write of step.sh that comes after the menu's.
    after = {"menu": 2, "net": 2, "kernel": 4}
    slot = "rach2-bootctl status | awk '$2 == \"boot.cfg:\" && $3 == \"first\" { sub(\",\", \"\", $5); print $5 }'"

    def once(m):
        m.start()
        m.up()
        m.do("systemctl start rach2-health")
        if what in ("menu", "kernel"):
            m.step("keep %s %s" % (HELD, KEPT))
        if what in ("menu", "clear", "net"):
            m.do("dd if=/dev/bootpart of=/run/was bs=512 skip=$(%s) count=16 2> /dev/null" % slot)
            if what == "clear":
                m.step(DROP)
            else:
                m.end_at(words[what], after[what])
            # What was in the sectors that the cut write did not get to.
            m.do("dd if=/run/was of=/dev/bootpart bs=512 skip=%d seek=$(($(%s) + %d)) conv=notrunc 2> /dev/null; sync"
                 % (k, slot, k))
            m.say("only the first %d sectors of the menu's write arrived" % k)
        elif what == "words":
            m.end_at(words[what], 2)
            with open(os.path.join(m.top, "grub.cfg"), "rb") as f:
                text = f.read()
            changed = sorted({at // 512 for w in re.finditer(rb" rach2\.noncq", text)
                              for at in (w.start() + 1, w.end() - 1)})
            where = menu_at(m.top)
            for i in changed[k:]:
                m.do("dd if=%s/grub.cfg of=/dev/bootpart bs=512 skip=%d seek=%d count=1 conv=notrunc 2> /dev/null"
                     % (KEPT, i, where[i]))
            m.do("sync")
            m.say("only the first %d of %d sectors of grub.cfg arrived" % (k, len(changed)))
        elif what == "kernel":
            # The candidate slot halfway to the new kernel, as `bootctl kernel` leaves it.
            m.end_at(words[what], after[what])
            m.do(AT + "rach2-bootctl env saved_entry fallback; rach2-bootctl cancel; dd if=%s of=/dev/bootpart "
                 "bs=512 seek=$(at candidate) count=4000 conv=notrunc 2> /dev/null; sync" % FILE)
        else:
            # The fallback slot as `bootctl fallback` leaves it.
            m.do(AT + "dd if=/dev/zero of=/dev/bootpart bs=512 seek=$(at fallback) count=1 conv=notrunc 2> /dev/null; "
                 "dd if=%s of=/dev/bootpart bs=512 seek=$(($(at fallback) + 1)) skip=1 count=4000 conv=notrunc "
                 "2> /dev/null; sync" % FILE)
        line = m.again(reset=True)
        runs = m.do("readlink -f /run/current-system")
        m.now(line, runs, m.kernel(), word=line.split().count(WORD))
        if what == "fallback":
            m.install("undo", status=1)
            m.part("accept")
            return
        m.home()
        m.as_before(PREVIOUS if what in ("menu", "kernel", "words") or runs == OLD and what == "clear" else NEW)

    once.__name__ = "torn-" + what + ("-%d" % k if what in ("menu", "clear", "net", "words") else "")
    return once


def gone(m):
    """The install to its end, though every caller is killed."""
    m.start()
    m.now(m.up(), OLD, HELD)
    m.leave("install", FILE, m.today(), *ON, at="")
    m.install("last", status=1)
    m.part("before", FILE, m.today())
    m.leave("install", FILE, m.today(), *ON, at="step: begin: try")
    m.part("last")
    m.part("check", "trial")
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.install("before", FILE, m.today(), status=1)
    m.leave("commit", at="step: begin: commit")
    m.part("last")
    m.part("check", "new")
    m.now(m.up(), NEW, WANT, "rach2.generation=candidate")
    m.leave("accept", at="step: begin: accept")
    m.part("last")
    m.part("check", "new")
    m.now(m.again(), NEW, WANT)


def gone_trial(m):
    """undo on the trial without its caller."""
    m.start()
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.leave("undo", at="step: begin: undo")
    m.part("last")
    m.now(m.up(), OLD, HELD)
    m.part("check", "old")
    m.leave("undo", at="step: begin: undo")
    m.part("last")
    m.as_before(PREVIOUS)
    m.part("before", FILE, m.today())


def gone_back(m):
    """undo of the accepted install without its caller."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.leave("undo", at="step: begin: undo")
    m.part("last")
    m.now(m.up(), OLD, HELD)
    m.leave("undo", at="step: begin: undo")
    m.part("last")
    m.part("check", "old")
    m.as_before(NEW)


def gone_third(m):
    """undo on partition 3 without its caller."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    below(m, NEW, 0, caller=False)


def gone_recovery(m):
    """volumes without its caller."""
    m.start()
    m.now(m.up(), NEW, WANT)
    m.leave("volumes", at="step: begin: recovery")
    if "rach2.slot=recovery" not in m.up():
        raise Failed("this is not recovery")
    m.install("last", status=1)
    m.part("restart")
    m.now(m.up(), NEW, WANT)
    m.leave("volumes", at="step: begin: volumes", where=SAID["RECOVERY"])
    line = m.up()
    while "rach2.slot=recovery" in line:
        line = m.up()
    m.now(line, NEW, WANT)
    m.part("check", "new")


def cable(part, system):
    """The walk that takes the network away amid a part."""
    words = {"install": ("step: begin: try", "trial"), "commit": ("step: begin: commit", "new"),
             "accept": ("step: begin: accept", "new"), "undo": ("step: begin: undo", "old")}[part]

    def once(m):
        m.start()
        m.up()
        m.do("systemctl start rach2-health")
        more = (FILE, m.today()) if part == "install" else ()
        run = m.amid(part, *more, at=words[0])
        m.monitor("set_link", name="virtio-net-pci.0", up=False)
        begin = time.monotonic()
        time.sleep(75)
        m.monitor("set_link", name="virtio-net-pci.0", up=True)
        said = run.communicate()[0].decode(errors="replace").strip().replace("/nix/store/", "")
        m.say("install.sh %s, without a network for 75 s, ended %.1f s after it came back, status %d\n    %s" % (
            part, time.monotonic() - begin - 75, run.returncode, said.replace("\n", "\n    ")))
        if run.returncode:
            raise Failed("install.sh did not end well")
        m.part("last")
        m.part("check", words[1])
        m.now(m.up() if part != "accept" else m.again(), *system)

    once.__name__ = "cable-" + part
    return once


def half(m):
    """What must not begin: a step.sh cut in the middle, and a second step."""
    m.start()
    m.now(m.up(), OLD, HELD)
    os.mkdir(m.at("bin"))
    with open(m.at("bin/ssh"), "w", encoding="ascii") as f:
        f.write("#!/bin/sh\ncase $* in *step.new*) head -c 20000 | %s \"$@\" ;; *) exec %s \"$@\" ;; esac\n"
                % ((shutil.which("ssh"),) * 2))
    os.chmod(m.at("bin/ssh"), 0o755)
    if "nothing was begun" not in m.install("install", FILE, m.today(), status=1):
        raise Failed("half of step.sh was taken")
    m.install("last", status=1)
    shutil.rmtree(m.at("bin"))
    m.part("before", FILE, m.today())
    run = m.amid("install", FILE, m.today(), *ON, at="step: begin: try")
    for words in (("undo",), ("check", "old")):
        if "a step still runs" not in m.install(*words, status=1):
            raise Failed("a second step was not refused")
    if run.communicate() and run.returncode:
        raise Failed("the first step failed")
    m.part("check", "trial")
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")


def struck(m):
    """A power cut amid a step that has no caller."""
    m.start()
    m.now(m.up(), OLD, HELD)
    m.leave("install", FILE, m.today(), *ON, at="step: begin: try")
    m.reset()
    m.now(m.up(), OLD, HELD)
    m.install("last", status=1)
    m.home()
    m.as_before(PREVIOUS)
    m.part("before", FILE, m.today())


def signed(m):
    """A step that does not restart, since somebody has signed in."""
    m.start()
    m.now(m.up(), OLD, HELD)
    # try has looked for a sign-in by then, and is held until there is one.
    run = m.amid("install", FILE, m.today(), *ON, at="rach2-generation: the next boot tries")
    m.do("pkill -STOP -f 'step.sh [t]ry '")
    m.do("useradd -u 1500 -M visitor; "
         "systemd-run --quiet --collect --unit=visitor --uid=1500 -p PAMName=login sleep 600")
    end = time.monotonic() + b.PATIENCE
    while " 1500 " not in (who := m.do("loginctl list-sessions --no-legend --no-pager")):
        if time.monotonic() > end:
            raise Failed("logind does not list the visitor: " + who)
        time.sleep(0.2)
    m.do("pkill -CONT -f 'step.sh [t]ry '")
    m.say("logind lists:\n    " + who.replace("\n", "\n    "))
    said = run.communicate()[0].decode(errors="replace")
    m.say("somebody signed in amid the install, status %d\n    %s" % (
        run.returncode, said.strip().replace("/nix/store/", "").replace("\n", "\n    ")))
    if not run.returncode or "step: armed: " not in said or "somebody is signed in" not in said:
        raise Failed("the install did not stop before its restart")
    m.install("last", status=1)
    m.install("restart", status=1)
    # logind keeps the account's own manager for some seconds more.
    m.do("systemctl stop visitor; while loginctl list-sessions --no-legend | grep -q ' 1500 '; do sleep 1; done")
    m.part("restart")
    m.now(m.up(), NEW, WANT, "rach2.slot=trialroot")
    m.part("check", "trial")


for walks in (gone_trial, gone_back, gone_third, gone_recovery):
    walks.__name__ = walks.__name__.replace("_", "-")
# Each walk and the state it starts from.
WALKS = [(forward, "base.disk"), (wayback, "accepted"), (early, "base.disk"), (late, "armed"),
         (fails, "base.disk"), (refused, "base.disk"), (resets, "committed"),
         (third, "accepted"), (noncq, "base.disk"), (sectors, "armed"), (pieces, "accepted"),
         (lower, "armed"), (lowest, "kept"),
         (gone, "base.disk"), (gone_trial, "armed"), (gone_back, "accepted"), (gone_third, "kept"),
         (gone_recovery, "accepted"), (half, "base.disk"), (struck, "base.disk"),
         (signed, "base.disk"),
         (cable("install", (NEW, WANT)), "base.disk"), (cable("commit", (NEW, WANT)), "armed"),
         (cable("accept", (NEW, WANT)), "kept"), (cable("undo", (OLD, HELD)), "accepted")]
WALKS += [(cuts("install", n), "base.disk") for n in range(2, 5)]
# With the word left on, commit does not write grub.cfg.
WALKS += [(cuts("commit", n), "armed") for n in range(1, 4 if LEAVE else 5)]
WALKS += [(cuts("accept", n), "kept") for n in range(1, 4)]
WALKS += [(cuts("quit", n), "armed") for n in range(1, 5)]
WALKS += [(cuts("undo", n), "kept") for n in range(1, 7)]
WALKS += [(cuts("home", n), "accepted") for n in range(1, 11)]
WALKS += [(cuts("take", n), "base.disk") for n in range(1, 10)]
WALKS += [(torn("words", n), "armed") for n in range(1, 8)]
WALKS += [(torn("menu", n), "base.disk") for n in (1, 2)]
WALKS += [(torn("clear", n), "armed") for n in (1, 2)]
WALKS += [(torn("net"), "kept"), (torn("kernel"), "base.disk"), (torn("fallback"), "kept")]


def states(top):
    """Make the disks that the walks start from."""
    m = Machine(top, "states")

    def keep(name):
        m.off()
        shutil.copy(m.at("disk.qcow2"), os.path.join(top, name + ".qcow2"))
        m.start()
        return m.up()

    try:
        m.start()
        m.now(m.up(), OLD, HELD)
        m.armed()
        m.now(keep("armed"), NEW, WANT, "rach2.slot=trialroot")
        m.step(DROP)
        m.now(keep("committed"), NEW, WANT, "rach2.generation=candidate")
        m.part("check", "new")
        m.now(keep("kept"), NEW, WANT)
        m.part("accept")
        m.now(keep("accepted"), NEW, WANT)
    finally:
        m.stop()
        print("\n".join(m.said), flush=True)
    shutil.rmtree(m.state)


def walk(top, chosen):
    """Run the walks side by side; returns whether all passed."""
    def one(item):
        way, state = item
        m = Machine(top, way.__name__, state)
        begin = time.monotonic()
        try:
            way(m)
            if LEAVE and "rach2.slot=candidate" in m.do("cat /proc/cmdline"):
                m.same_menu()
            m.say("%s: pass, %d s" % (way.__name__, time.monotonic() - begin))
            good = True
        except (Failed, OSError, subprocess.SubprocessError) as why:
            m.say("%s: fail: %s" % (way.__name__, why))
            good = False
        finally:
            m.stop()
        print("== %s\n%s\n" % (way.__name__, "\n".join(m.said)), flush=True)
        if good:
            shutil.rmtree(m.state)
        return good

    with ThreadPoolExecutor(int(os.environ.get("RACH2_WORKERS", "12"))) as pool:
        good = all(list(pool.map(one, chosen)))
    print("installprove: " + ("pass" if good else "fail"), flush=True)
    return good


def main(args):
    """Returns the exit status."""
    chosen = [w for w in WALKS if w[0].__name__ in args[2:]]
    if not (len(args) == 4 and args[0] == "disk" or len(args) == 2 and args[0] in ("menu", "states") or
            len(args) > 2 and args[0] == "walk" and len(chosen) == len(args[2:])):
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    top = os.path.abspath(args[1])
    os.makedirs(top, exist_ok=True)
    try:
        if args[0] == "disk":
            kernels = []
            for path, want in ((args[3], WANT), (args[2], HELD)):
                if b.digest(path) != want:
                    raise Failed("%s is not %s" % (path, want))
                with open(path, "rb") as f:
                    kernels.append(f.read())
            # The new system's own paths must be there to be hashed.
            t.d.LEFT_OUT = re.compile(t.d.LEFT_OUT.pattern.replace("blender|", ""))
            t.Machine = lambda top, walk, names: Machine(top, walk)
            t.make_disk(top, (PREVIOUS, OLD, NEW), kernels, ready)
        for name, digest in (("trial.kernel", WANT), ("installed.kernel", HELD)):
            with open(os.path.join(top, name), "rb") as f:
                NAMES[digest] = re.search(rb"build \0([0-9a-f]{12})\0", f.read()).group(1)
        if args[0] in ("disk", "menu"):
            menu(top)
            return 0
        if args[0] == "states":
            states(top)
            return 0
        return 0 if walk(top, chosen) else 1
    except (Failed, OSError, subprocess.SubprocessError) as why:
        print("installprove: fail: %s" % why, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
