#!/usr/bin/env python3
"""check.py: install the NixOS system, switch it, roll it back and cut its power.

The cases run the real system of default.nix, with systemd as process 1, on a
disposable installed machine in QEMU: a copy of the installer's test disk,
which has GRUB, the recovery system and the small metal root that stands in
for the GNU root, with a data partition after it that holds the store with the
generation g1, its profile, the homes and the root image. The three volumes are
ext4, but for the trial's, which are ext2. A case installs the
image from the metal root as nix/Readme.md tells a person to, fetches the other
generations from a binary cache that tools/nix/server.py serves on this host,
and switches, rolls back and cuts the power at the console, as a person would.
A power cut is the end of the QEMU process: what the guest had written is on
the disk, and what it had only in memory is gone.

Usage: python3 -I tests/system/generations/check.py --prepare DIR
       python3 -I tests/system/generations/check.py --list
       python3 -I tests/system/generations/check.py [--keep] [--patient] DIR [CASE ...]

The first form has Nix build the generations and makes in DIR the disks and
the cache that the cases start from, unless DIR has those of the same
generations; `make ARCH=x86_64 build/nix/generations/generations.json` runs it
with what it needs. The cases are the functions below named case_*, all by
default; `--list` names them. Each prints `generations: CASE: pass` or
`generations: CASE: fail: WHY`, and the status is 0 when all passed. A failed
case's directory is kept, with its console in `console`; `--keep` keeps the
others too. A machine that says nothing for SILENCE seconds fails its case,
unless `--patient` leaves the end of a stuck machine to whoever runs the
script. A TERM fails the case under way with the console text it last waited
for, prints the last lines of its console on stderr and ends the script with
status 143.

--prepare needs Nix, mke2fs, debugfs, sfdisk and unshare, which it finds
where ../../../tools/setup/e2fsprogs_path.py looks, /usr/sbin among them,
and the cases qemu-system-x86_64 and qemu-img. QEMU's accelerator is the one
RACH2_QEMU_ACCEL names, or else KVM when /dev/kvm is there and TCG when not.
"""

import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
# Nix copies nix/ into each generation, so nothing is compiled into it.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "tools/nix"))
sys.path.insert(1, os.path.join(REPO, "tools/setup"))
sys.path.insert(2, os.path.join(REPO, "tests/system"))
sys.path.append(os.path.join(REPO, "nix/boot"))  # last, since it has a check.py too
from console_reply import read_reply  # noqa: E402  pylint: disable=wrong-import-position
import guest_limit  # noqa: E402  pylint: disable=wrong-import-position
import e2fsprogs_path  # noqa: E402  pylint: disable=wrong-import-position
import powercut  # noqa: E402  pylint: disable=wrong-import-position
import server  # noqa: E402  pylint: disable=wrong-import-position

e2fsprogs_path.add()
BUILD = os.path.join(REPO, "build/x86_64")
BASE_DISK = os.path.join(BUILD, "images/installer-test.disk")
# The disk's metal root, which is ext2 there, as ext4.
METAL_ROOT = os.path.join(BUILD, "images/installer-root.ext4")
EXTPROFILE = os.path.join(REPO, "tools/image/extprofile.sh")
NIX_INIT = os.path.join(BUILD, "nix-init/nix-init")
E2FSCK = os.path.join(BUILD, "vendor/e2fsprogs/e2fsck")
E2FSCK_CONF = os.path.join(REPO, "vendor/e2fsprogs/e2fsck.conf")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")
HERE = os.path.dirname(os.path.abspath(__file__))
# The files that a disk is made from or by, beside its generation, and the
# file of a prepared directory, written last, that says what it holds.
INPUTS = (BASE_DISK, METAL_ROOT, NIX_INIT, E2FSCK, E2FSCK_CONF, os.path.join(REPO, "nix/boot/stage.sh"),
          os.path.join(REPO, "nix/boot/mkroot.sh"), EXTPROFILE, os.path.abspath(__file__))
RECORD = "generations.json"

# Seconds without a byte on the console after which a machine counts as
# stuck: more than the 90 that systemd gives a unit to start or to stop.
SILENCE = 150

MIB = 1024 * 1024
SPEC = "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001,5"
IMAGE = "/nixos/root.ext2"
# The blocks of the metal root and of the root image, which tell their volumes
# in the kernel's log from each other and from the data partition.
METAL_BLOCKS = 16384
IMAGE_BLOCKS = 262144
# The free space the data partition has beyond what the install puts there.
SPARE_MIB = 1024
NAMES = ("g1", "g2", "g3", "g4", "l1", "l3")
# The generations the cache serves; the Lenovo's are staged with l1.
SERVED = ("g2", "g3", "g4")
# A file of a user's, which no step of a switch may lose or change.
NOTES = "/home/alice/notes"
NOTES_TEXT = "what alice wrote before the switches\n"
# The time zone the image is built with, and what date(1) says of it.
ZONE = "Asia/Bishkek"
ZONE_SAID = "/etc/zoneinfo/Asia/Bishkek\n+0600"
# A line that waits for the last unit to start and fails, naming the units
# that failed, unless systemd says the system is running.
RUNNING = "systemctl is-system-running --wait || { systemctl --failed --no-legend; false; }"
# The units that a boot could not start or stop, by the journal, and
# umount.target, whose line comes after the last unmount. The console says it
# too, but the kernel's lines break systemd's there.
JOBS_FAILED = ("journalctl -q -o cat --output-fields=UNIT -b %s JOB_RESULT=failed + "
               "JOB_RESULT=timeout + UNIT=umount.target JOB_RESULT=done")
# The line of a kernel that has stopped. It restarts the machine by itself after
# 30 seconds, so the boot that a case waits for comes all the same.
PANIC = r"panic: stopped: .*"

# Typed once at a root shell: `cut N COMMAND...` runs COMMAND with the machine
# stopped before the N-th step that reaches the disk, a sync or a call of
# bootctl, which it names. Its functions of those names, exported, take the
# place of the programs in rach2-generation, a bash script, whose own PATH
# comes after them.
# A COMMAND that ends says UNCUT, and its status is cut's.
CUT = (
    "cut() { ( export STOP=$1; shift; rm -f /run/steps;"
    " step() { echo x >> /run/steps; [ \"$(wc -l < /run/steps)\" -ne \"$STOP\" ] ||"
    " { echo \"CUT $*\" > /dev/tty; sleep 1000; }; };"
    " sync() { step sync \"$@\"; command sync \"$@\"; };"
    " rach2-bootctl() { step bootctl \"$@\"; command rach2-bootctl \"$@\"; };"
    " export -f step sync rach2-bootctl; \"$@\" ); set -- $?; echo UNCUT; return $1; }"
)

class Failed(Exception):
    """A case met something other than what it expects."""


STOPPED = "stopped by a signal"


def stop(*_):
    """End the case under way as a failure, which keeps its directory."""
    raise Failed("%s; the last wait was for '%s'" % (STOPPED, Machine.waiting))


def run(*args, **more):
    """Run a host tool; its output is in the failure when it fails."""
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                          **more)
    if done.returncode != 0:
        raise Failed("%s: status %d: %s" % (args[0], done.returncode,
                                            done.stdout.decode(errors="replace")[-600:]))
    return done.stdout.decode(errors="replace")


def build_cache(work, gens):
    """Make in `work` the binary cache of the generations the guest fetches,
    signed with a key that is then removed; returns the key's public part and,
    for each, the store paths that g1 lacks, which the guest fetches."""
    key = os.path.join(work, "cache.secret")
    nix = ("nix", "--extra-experimental-features", "nix-command")
    try:
        with open(key, "w", encoding="ascii") as f:
            f.write(run(*nix, "key", "generate-secret", "--key-name", "rach2-generations-1"))
        with open(key, "rb") as f:
            public = run(*nix, "key", "convert-secret-to-public", stdin=f).strip()
        run(*nix, "copy", "--to", "file://%s?compression=zstd&secret-key=%s"
            % (os.path.join(work, "cache"), key), *[gens[name] for name in SERVED])
    finally:
        os.unlink(key)
    have = set(run("nix-store", "-qR", gens["g1"]).split())
    return public, {name: sorted(set(run("nix-store", "-qR", gens[name]).split()) - have)
                    for name in SERVED}


class Cache:
    """The binary cache of a prepared directory, whose record is `made`, served
    by the project's server on a port of this host's loopback, which QEMU's
    network gives the guest as 10.0.2.2. `work` gets what the server writes."""

    def __init__(self, prepared, made, work):
        self.dir = os.path.join(prepared, "cache")
        self.clients = os.path.join(work, "clients")
        self.public = made["public"]
        self.missing = made["missing"]
        self.listener = None
        self.port = 0
        # Count requests while a cut is armed, until one thread claims it.
        self.cut_lock = threading.Lock()
        self.cut_at = 0
        self.sent = 0
        self.on_cut = None

    def start(self):
        """Serve the cache."""
        cache = self

        class Handler(server.Handler):
            """The server's own, which can stop a machine during an archive."""

            def answer(self, body):
                on_cut = None
                at = 0
                if body and "/nar/" in self.path:
                    with cache.cut_lock:
                        if cache.on_cut:
                            cache.sent += 1
                            if cache.sent == cache.cut_at:
                                at = cache.sent
                                on_cut = cache.on_cut
                                cache.on_cut = None
                if on_cut:
                    size = os.path.getsize(os.path.join(cache.dir, self.path[1:]))
                    self.send_response(200)
                    self.send_header("Content-Length", str(size))
                    self.end_headers()
                    with open(os.path.join(cache.dir, self.path[1:]), "rb") as f:
                        self.wfile.write(f.read(size // 2))
                    self.wfile.flush()
                    on_cut(at)
                    return None
                return super().answer(body)

        Handler.cache = Path(self.dir)
        Handler.clients = Path(self.clients)
        self.listener = server.Server(("127.0.0.1", 0), Handler)
        self.port = self.listener.server_address[1]
        threading.Thread(target=self.listener.serve_forever, daemon=True).start()

    def stop(self):
        """Stop serving."""
        if self.listener:
            self.listener.shutdown()
            self.listener.server_close()
            self.listener = None


class Machine:
    """An overlay of the installed disk and the QEMU that boots it."""

    # The seconds of silence that end a machine as stuck, None for no end.
    silence = SILENCE
    # What the newest expect() waits for, which a stop names.
    waiting = "nothing yet"

    def __init__(self, work, base, gens, cache):
        self.work = work
        self.gens = gens
        self.by_path = {path: name for name, path in gens.items()}
        self.started = None
        self.cache = cache
        self.log = os.path.join(work, "console")
        self.text = ""
        self.seen = 0
        self.heard = 0.0
        self.qemu = None
        self.disk = os.path.join(work, "disk.qcow2")
        run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b", base, self.disk)

    def network(self):
        """Return QEMU's options for the machine's one network card."""
        return "user,model=virtio-net-pci"

    def kernel(self):
        """Return QEMU's arguments for a kernel of its own, none for GRUB's."""
        return []

    def start(self, *more):
        """Switch the machine on, with QEMU's options `more` too."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or (
            "kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = guest_limit.start(
            ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", accel,
             "-cpu", "host" if accel == "kvm" else "max", "-m", "4G", "-smp", "4",
             *self.kernel(), "-drive", "file=%s,format=qcow2,if=virtio" % self.disk,
             "-nic", self.network(), "-device", "virtio-rng-pci",
             "-serial", "stdio", *more],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.heard = time.monotonic()
        threading.Thread(target=self.listen, args=(self.qemu,), daemon=True).start()

    def stuck(self):
        """Whether the console has been silent for longer than a live machine is."""
        return self.silence is not None and time.monotonic() - self.heard > self.silence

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

    def panicked(self):
        """Fail if the kernel has stopped with a panic, whichever boot it was."""
        found = re.search(PANIC, self.text)
        if found:
            raise Failed("the kernel stopped: " + found.group())

    def gave_up(self, before):
        """The failure of a machine that was silent before `before`: read it
        first, into `stopped` beside the console, and say what was found."""
        found = guest_limit.stopped(self.qemu, os.path.join(self.work, "stopped"),
                                    lambda: len(self.text))
        return Failed("%d s of silence before %s; %s" % (self.silence, before, found))

    def expect(self, want, never=None):
        """Wait for the regular expression `want` past what was matched before,
        and return its match; fail if `never` comes first."""
        Machine.waiting = want
        while True:
            ended = self.qemu.poll() is not None
            self.panicked()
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
            if self.stuck():
                raise self.gave_up("'%s'" % want)
            time.sleep(0.05)

    def type(self, line):
        """Type a line at the console."""
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def password(self):
        """Type root's password at its prompt."""
        self.expect("assword: ")
        with open(PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())

    def metal(self):
        """Log in to the metal root, the fallback system, as root, once it has
        started its services: NixOS prints the same prompt, and a login there
        would keep a generation whose checks failed from restarting."""
        begin = self.seen
        self.expect("init: sshd: started")
        if "login: " not in self.text[begin:self.seen]:
            self.expect("login: ")
        self.type("root")
        self.password()
        self.expect("[#] ")

    def do_metal(self, line):
        """Run a line at the metal root's shell; returns what it printed."""
        begin = self.seen
        self.type(line + "; echo DO''NE")
        self.expect(r"(?m)^DONE$")
        return self.text[begin:self.seen]

    def up(self, never=None):
        """Wait until a generation starts; returns its name, which `checked`
        then looks for in the health record."""
        path = self.expect(r"nix-init: starting (/nix/store/[^/\s]+)/init", never).group(1)
        if path not in self.by_path:
            raise Failed("an unknown generation started: " + path)
        self.started = self.by_path[path]
        return self.started

    def login(self):
        """Log in at the console of the NixOS system as root, in a plain bash
        that knows the functions of CUT."""
        self.expect("rach2 login: ")
        self.type("root")
        self.password()
        self.expect(r"\]#")
        self.type("exec env -i PATH=$PATH TERM=dumb HOME=/root PS1= bash --norc --noediting")
        self.type("stty -echo; export SYSTEMD_PAGER=cat SYSTEMD_COLORS=0; echo REA''DY")
        self.expect("READY\n")
        self.do(CUT)

    def do(self, line, status=0):
        """Run a line in the shell; returns what it printed. Fails when its
        status is not `status`, unless that is None."""
        begin = self.seen
        self.type(line + "\necho \"DONE $?\"")
        done = self.expect(r"(?m)^DONE ([0-9]+)$")
        said = self.text[begin:self.seen - len(done.group())].strip("\n")
        if status is not None and int(done.group(1)) != status:
            raise Failed("'%s' ended with %s: %s" % (line, done.group(1), said[-600:]))
        return said

    def reply(self, line):
        """Return the marked reply of a short command that must succeed."""
        said, status = read_reply(self, line)
        if status:
            raise Failed("'%s' ended with %d: %s" % (line, status, said[-600:]))
        return said

    def checked(self):
        """Wait for this boot's checks to end; returns rach2-generation's
        status. A boot that did not pass them fails the case: the unit must
        succeed, and the health record, which an earlier boot may have
        written, must name the generation that started."""
        self.do("systemctl start rach2-health")
        said = self.do("rach2-generation status")
        if "\nhealthy %s " % self.gens[self.started] not in said:
            raise Failed("no record that %s passed: %s" % (self.started, said))
        return said

    def status(self, **want):
        """Compare rach2-generation's records with `want`, whose values are
        names of generations or the words status prints."""
        said = self.do("rach2-generation status")
        for name, value in want.items():
            line = "%s: %s" % (name.replace("_", " "), self.gens.get(value, value))
            if line not in said.split("\n"):
                raise Failed("no '%s' in: %s" % (line, said))
        return said

    def zone(self, want):
        """Compare the zone the clock shows, and its offset, with `want`."""
        said = self.reply("readlink /etc/localtime && date +%z")
        if said != want:
            raise Failed("the clock shows '%s' and not '%s'" % (said, want))

    def mark(self):
        """Return the name the running generation gives itself."""
        return self.reply("cat /etc/rach2-test").strip()

    def reboot(self):
        """Restart the NixOS system as systemd does."""
        self.type("systemctl reboot")

    def off(self):
        """Switch the NixOS system off and wait for the end."""
        self.type("systemctl poweroff")
        while self.qemu.poll() is None:
            self.panicked()
            if self.stuck():
                raise self.gave_up("the power went off")
            time.sleep(0.05)

    def cut(self):
        """Take the power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()
        time.sleep(0.2)
        self.seen = len(self.text)

    def install(self):
        """Make the root image the candidate's from the metal root, as
        nix/Readme.md says once stage.sh has run, and leave g1 up, proved and
        the default."""
        self.start()
        self.metal()
        said = self.do_metal("readlink /data/nix/var/nix/gcroots/rach2/running")
        if self.gens["g1"] + "\n" not in said:
            raise Failed("the generation that stage.sh put there is not pinned: " + said)
        self.type("bootctl fallback; bootctl env saved_entry fallback; "
                  "bootctl image %s:%s; bootctl trial candidate; bootctl status" % (SPEC, IMAGE))
        self.expect("root image: %s; the candidate boots it" % re.escape(SPEC + ":" + IMAGE))
        self.expect("slot size")
        self.type("reboot")
        if self.up() != "g1":
            raise Failed("the image did not start g1")
        self.login()
        self.checked()
        said = self.do("rach2-bootctl commit")
        if "committed" not in said:
            raise Failed("rach2-bootctl commit said: " + said)
        self.do("echo '%s' > %s" % (NOTES_TEXT.strip(), NOTES))
        self.do("printf 'substituters = http://10.0.2.2:%d\\nextra-trusted-public-keys = %s\\n'"
                " > /etc/nix/cache.conf" % (self.cache.port, self.cache.public))
        # What a case cuts is its own step, not the writes of the install.
        self.do("sync")
        self.status(running="g1", candidate="none", fallback="none")

    def fetch(self, name, status=0):
        """Fetch generation `name` from the cache and make it the system
        profile's, as nixos-rebuild does once a generation is built."""
        return self.do("nix-store --realise %s > /dev/null && nix-env -p "
                       "/nix/var/nix/profiles/system --set %s"
                       % (self.gens[name], self.gens[name]), status)

    def switch(self, name):
        """Fetch generation `name` and have the next boot try it, by the step
        of NixOS's switch that a reboot completes."""
        self.fetch(name)
        said = self.do("/nix/var/nix/profiles/system/bin/switch-to-configuration boot")
        if "the next boot tries " + self.gens[name] not in said:
            raise Failed("the switch said: " + said)

    def whole(self):
        """Fail unless the store's database, its paths and the user's file are
        as they were written: the verifier must succeed and say nothing of
        a fault, and the file must hash to NOTES_TEXT's bytes."""
        said = self.reply("nix-store --verify")
        if "error" in said or "warning" in said:
            raise Failed("the store is not whole: " + said)
        said = self.reply("sha256sum < %s" % NOTES)
        if said.split()[:1] != [hashlib.sha256(NOTES_TEXT.encode()).hexdigest()]:
            raise Failed("the user's file is not what was written: " + said)
        fetched = sorted(set(p for name in SERVED for p in self.cache.missing[name]))
        said = self.do("for p in %s; do nix-store --check-validity $p 2> /dev/null || continue;"
                       " nix-store --verify-path $p || echo BAD $p; done" % " ".join(fetched))
        if "BAD" in said:
            raise Failed("a store path differs from what was fetched: " + said)

    def ended(self):
        """Wait until the machine has stopped, by itself or by a cut."""
        while self.qemu.poll() is None:
            self.panicked()
            if self.stuck():
                raise self.gave_up("the machine stopped")
            time.sleep(0.05)
        self.cut()

    def back(self, want=None):
        """Switch on after a cut and log in to the generation that starts,
        whose checks must pass; returns its name, which must be in `want`."""
        self.start()
        name = self.up()
        if want and name not in want:
            raise Failed("generation %s started" % name)
        self.login()
        self.do("rm -f /var/lib/rach2-test/hold")
        self.checked()
        self.whole()
        return name

    def look(self):
        """Return the record this boot took and the records and pins it has."""
        return powercut.look(self.do(powercut.LOOK), self.by_path)

    def cuts(self, command, plan, prepare=None):
        """Cut the power before each step of `command`, whose steps are `plan`,
        and once more after the last, with g1 running and `prepare` done before
        each. After each cut the boot must take the generation, and find the
        records and pins, that the plan allows there. Its checks, held back
        until it has been looked at, must pass, with the store and the user's
        file whole, and the boot after it must start the same generation; g1 is
        then made the running one again."""
        for step in range(1, len(plan) + 2):
            if prepare:
                prepare()
            self.do("mkdir -p /var/lib/rach2-test; touch /var/lib/rach2-test/hold; sync")
            before = self.look()[1]
            self.type("cut %d %s; echo \"DONE $?\"" % (step, command))
            at = self.expect(r"(?m)^(?:CUT (.*)|UNCUT)\n").group(1)
            want = plan[step - 1][0] if step <= len(plan) else None
            if at != want:
                raise Failed("step %d of '%s' is '%s' and not '%s'" % (step, command, at, want))
            if at is None:
                self.expect(r"(?m)^DONE 0$", never=r"(?m)^DONE [1-9]")
            self.cut()
            self.start()
            # A record armed before it is there ends in a restart, which
            # hides it.
            name = self.up(never="; restarting")
            self.login()
            taken, found = self.look()
            why = powercut.judge(before, plan, step, name, taken, found)
            if not why:
                self.do("rm -f /var/lib/rach2-test/hold")
                self.checked()
                self.whole()
                why = powercut.settled(before, name, self.look()[1])
            if why:
                raise Failed("'%s' cut at step %d, '%s': %s" % (command, step, at, why))
            self.reboot()
            again = self.up()
            self.login()
            self.checked()
            if again != name:
                raise Failed("step %d: %s passed, and then %s started" % (step, name, again))
            print("generations:   cut at step %d, %s: %s" % (step, at or "its end", name),
                  flush=True)
            if name != "g1":
                self.do("rach2-generation publish " + self.gens["g1"])
                self.reboot()
                if self.up() != "g1":
                    raise Failed("step %d: g1 did not come back" % step)
                self.login()
                self.checked()


def case_switch(m):
    """Install, switch to a generation fetched from the cache, keep it, and
    roll back."""
    m.install()
    m.switch("g2")
    m.status(running="g1", candidate="g2", next_boot="candidate")
    m.reboot()
    if m.up() != "g2":
        raise Failed("the candidate did not start")
    m.login()
    m.checked()
    m.status(running="g2", candidate="none", fallback="g1", booted="candidate")
    if "Hello, world!" not in m.do("hello"):
        raise Failed("g2's program does not run")
    m.reboot()
    if m.up() != "g2" or (m.login(), m.mark())[1] != "g2":
        raise Failed("g2 did not stay")
    m.checked()
    m.do("rach2-generation rollback")
    m.reboot()
    if m.up() != "g1":
        raise Failed("the rollback did not start g1")
    m.login()
    m.checked()
    m.status(running="g1", fallback="g2", booted="fallback")
    m.whole()
    m.off()


def case_badgeneration(m):
    """A generation that fails its checks restarts the machine, which goes
    back to the one before and says why."""
    m.install()
    m.switch("g3")
    m.reboot()
    if m.up() != "g3":
        raise Failed("the candidate did not start")
    # Nobody signs in, and the login window's session is nobody, so the
    # failed checks restart the machine.
    m.expect("rach2-health: nobody is signed in; restarting", "is signed in; the machine stays up")
    if m.up() != "g1":
        raise Failed("the machine did not go back to g1")
    m.login()
    said = m.checked()
    if "failed " + m.gens["g3"] not in said:
        raise Failed("the health record does not name g3: " + said)
    m.status(running="g1", candidate="none", fallback="none")
    m.whole()
    m.off()


def case_signedin(m):
    """A generation that fails its checks while somebody is signed in stays
    up for them, marked as failed, and the next boot goes back to the one
    before."""
    m.install()
    m.do("mkdir -p /var/lib/rach2-test && touch /var/lib/rach2-test/signed-in")
    m.switch("g3")
    m.reboot()
    if m.up() != "g3":
        raise Failed("the candidate did not start")
    m.expect("rach2-health: test is signed in; the machine stays up", "nobody is signed in")
    # The login prompt may have come before what the checks said.
    m.type("")
    m.login()
    m.status(running="g1", candidate="g3", booted="candidate", next_boot="running")
    m.reboot()
    if m.up() != "g1":
        raise Failed("the next boot did not go back to g1")
    m.login()
    said = m.checked()
    if "failed " + m.gens["g3"] not in said:
        raise Failed("the health record does not name g3: " + said)
    m.status(running="g1", candidate="none", fallback="none")
    m.whole()
    m.off()


def case_hungcheck(m):
    """A generation with a check that never ends fails once the checks' time
    is over, and the machine goes back to the one before."""
    m.install()
    m.do("mkdir -p /var/lib/rach2-test && touch /var/lib/rach2-test/hang")
    m.switch("g3")
    m.reboot()
    if m.up() != "g3":
        raise Failed("the candidate did not start")
    m.expect("rach2-health: extra_broken: did not end before the time was over\n")
    # The check after it has no time left.
    m.expect("rach2-health: this boot stays marked as failed: extra_broken extra_held\n")
    m.expect("rach2-health: nobody is signed in; restarting", "the machine stays up")
    if m.up() != "g1":
        raise Failed("the machine did not go back to g1")
    m.login()
    if "failed " + m.gens["g3"] not in m.checked():
        raise Failed("the health record does not name g3")
    m.status(running="g1", candidate="none", fallback="none")
    m.whole()
    m.off()


def case_nologind(m):
    """A generation that fails its checks with no logind to say who is signed
    in stays up, and the next boot goes back to the one before."""
    m.install()
    m.do("mkdir -p /var/lib/rach2-test && touch /var/lib/rach2-test/no-logind")
    m.switch("g3")
    m.reboot()
    if m.up() != "g3":
        raise Failed("the candidate did not start")
    m.expect("rach2-health: services: systemd-logind.service is not active\n")
    m.expect("rach2-health: who is signed in is not known, so the machine stays up: ",
             "nobody is signed in")
    # The login prompt may have come before what the checks said.
    m.type("")
    m.login()
    m.status(running="g1", candidate="g3", booted="candidate", next_boot="running")
    m.reboot()
    if m.up() != "g1":
        raise Failed("the next boot did not go back to g1")
    m.login()
    if "failed " + m.gens["g3"] not in m.checked():
        raise Failed("the health record does not name g3")
    m.status(running="g1", candidate="none", fallback="none")
    m.whole()
    m.off()


def case_damaged(m):
    """A candidate damaged on the disk does not start; Nix finds the damage
    and mends it from the cache, and the mended candidate starts."""
    m.install()
    m.fetch("g2")
    g2 = m.gens["g2"]
    # A fault of the disk's: init's bytes are no longer what Nix wrote.
    m.do("echo damaged > /data%s/init" % g2)
    m.do("/nix/var/nix/profiles/system/bin/switch-to-configuration boot")
    m.reboot()
    if m.up() != "g2":
        raise Failed("the candidate was not tried")
    m.expect("nix-init: cannot start: %s/init: " % g2)
    if m.up() != "g1":
        raise Failed("the machine did not go back to g1")
    m.login()
    if "failed " + g2 not in m.checked():
        raise Failed("the health record does not name g2")
    if "BAD" not in m.do("nix-store --verify-path %s || echo BAD" % g2):
        raise Failed("Nix did not find the damage")
    m.do("nix-store --repair-path %s" % g2)
    m.do("nix-store --verify-path %s" % g2)
    m.do("/nix/var/nix/profiles/system/bin/switch-to-configuration boot")
    m.reboot()
    if m.up() != "g2":
        raise Failed("the mended candidate did not start")
    m.login()
    m.checked()
    m.status(running="g2", fallback="g1")
    m.whole()
    m.off()


def case_nocache(m):
    """A fetch with the cache out of reach, or with too little space, fails
    and changes nothing; once the cause is gone it succeeds."""
    m.install()
    said = m.do("nix-store --realise %s --option substituters http://10.0.2.2:1 2>&1;"
                " echo status=$?" % m.gens["g2"])
    if "status=0" in said or "error" not in said:
        raise Failed("a fetch from no cache did not fail: " + said)
    m.status(running="g1", candidate="none")
    m.whole()
    # Leave 40 MiB, less than the 91 MiB g2 adds, counting the blocks that
    # ext2 keeps for root.
    m.do("set -- $(stat -f -c '%f %S' /data); dd if=/dev/zero of=/data/fill bs=1M"
         " count=$(( $1 / (1048576 / $2) - 40 )) 2> /dev/null; sync")
    said = m.do("nix-store --realise %s 2>&1; echo status=$?" % m.gens["g2"])
    if "status=0" in said or "No space left" not in said:
        raise Failed("a fetch to a full disk did not fail for the space: " + said)
    m.status(running="g1", candidate="none")
    m.do("rm /data/fill; sync")
    m.whole()
    m.switch("g2")
    m.reboot()
    if m.up() != "g2":
        raise Failed("the candidate did not start")
    m.login()
    m.checked()
    m.status(running="g2", fallback="g1")
    m.whole()
    m.off()


def case_memory(m):
    """A root in memory starts every unit, and stops each at a restart but the
    mounts of the image and its volume, which systemd's last stage closes. It
    forgets at each boot what the configuration does not declare, and keeps what
    it declares and what it asks to keep, the machine ID and the time zone among
    it, which both kinds of root share."""
    # Linux refuses these two unmounts too: the loop device of the image has its
    # file open on the volume, and the volume is mounted on the image.
    held = ("image-data.mount", "image.mount")

    def holds(path, want, when):
        """Fail unless the file `path` says `want`, and nothing else."""
        said = m.reply("cat " + path)
        if said != want:
            raise Failed("%s: %s says '%s' and not '%s'" % (when, path, said, want))

    def root(want, when):
        """Fail unless the root's file system is of the type `want`."""
        said = m.reply("stat -f -c %T /")
        if said != want:
            raise Failed("%s: the root is %s and not %s" % (when, said, want))

    def boot():
        """Return the ID of the running boot, as journalctl takes it."""
        return m.reply("tr -d - < /proc/sys/kernel/random/boot_id")

    def failed(before, want, when):
        """Fail unless the units that the boot `before` could not start or stop
        are those of `want`."""
        said = m.reply(JOBS_FAILED % before).split()
        if sorted(said) != sorted(("umount.target", *want)):
            raise Failed("%s: the jobs that failed, and umount.target: %s" % (when, said))

    m.install()
    m.zone(ZONE_SAID)
    m.do("mkdir -p /var/lib/rach2-test; echo image > /var/lib/rach2-test/image")
    # The machine's identity is the image's, which g4 must keep.
    machine_id = m.reply("cat /etc/machine-id")
    if not re.fullmatch("[0-9a-f]{32}", machine_id):
        raise Failed("g1's machine ID is '%s'" % machine_id)
    m.switch("g4")
    last = boot()
    m.off()
    # The restart out of g4 ends this QEMU, so that the disk can be read there.
    m.start("-no-reboot")
    m.expect("nix-init: root in memory, size=1G; the image is at /image")
    if m.up() != "g4":
        raise Failed("the candidate did not start")
    m.login()
    m.checked()
    failed(last, (), "g1")
    last = boot()
    m.status(running="g4", fallback="g1")
    m.do(RUNNING)
    root("tmpfs", "g4")
    holds("/var/lib/rach2-test/image", "image", "g4")
    holds("/etc/machine-id", machine_id, "g4")
    if "No such" not in m.do("ls /etc/nix/cache.conf 2>&1", 2):
        raise Failed("g4 has the image's /etc/nix/cache.conf")
    m.zone(ZONE_SAID)
    # The unit that keeps the zone has ended once the image has it.
    m.do("timedatectl set-timezone Asia/Kolkata;"
         " until readlink /image/etc/localtime | grep Kolkata; do sleep 1; done")
    m.do("echo a > /etc/undeclared; mkdir /opt; echo b > /opt/b; rm /etc/rach2-test;"
         " echo kept > /var/lib/rach2-test/kept;"
         " echo c > /etc/rach2/generation.old; mkdir /etc/rach2/generation.d")
    if "Read-only" not in m.do("touch /nix/store/x 2>&1", None):
        raise Failed("the store is writable")
    m.reboot()
    m.ended()
    clean(m)
    m.start()
    if m.up() != "g4":
        raise Failed("g4 did not stay")
    m.login()
    m.checked()
    failed(last, held, "g4")
    last = boot()
    m.do(RUNNING)
    root("tmpfs", "g4 again")
    m.status(running="g4", fallback="g1")
    gone = ("/etc/undeclared", "/opt", "/etc/rach2/generation.old", "/etc/rach2/generation.d")
    said = m.do("ls %s 2>&1" % " ".join(gone), 2)
    for want in ("'%s': No such" % path for path in gone):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    holds("/etc/rach2-test", "g4", "g4 again")
    holds("/var/lib/rach2-test/kept", "kept", "g4 again")
    holds("/etc/machine-id", machine_id, "g4 again")
    m.zone("/etc/zoneinfo/Asia/Kolkata\n+0530")
    m.do("rach2-generation rollback")
    m.reboot()
    if m.up() != "g1":
        raise Failed("the rollback did not start g1")
    m.login()
    m.checked()
    failed(last, held, "g4 again")
    root("ext2/ext3", "the rollback")
    holds("/var/lib/rach2-test/kept", "kept", "the rollback")
    holds("/etc/machine-id", machine_id, "the rollback")
    # The image's own /etc kept what g4 removed only from memory.
    m.do("ls /etc/nix/cache.conf")
    m.zone("/etc/zoneinfo/Asia/Kolkata\n+0530")
    m.whole()
    m.off()


def case_cut_transfer(m):
    """Power lost in the middle of fetching a generation: the running one
    stays, the store and the user's file are whole, and the fetch then ends."""
    m.install()
    for which in ("first", "middle", "last"):
        # The archives still to fetch, which the cuts before have made fewer.
        left = int(re.findall(r"(?m)^LEFT ([0-9]+)$", m.do(
            "n=0; for p in %s; do nix-store --check-validity $p 2> /dev/null || n=$((n + 1));"
            " done; echo LEFT $n" % " ".join(m.cache.missing["g2"])))[-1])
        at = {"first": 1, "middle": (left + 1) // 2, "last": left}[which]
        # The archives at which the server cut the power, which must be only
        # the one chosen: a machine that ended by itself is no cut.
        hit = []
        with m.cache.cut_lock:
            m.cache.cut_at, m.cache.sent = at, 0
            m.cache.on_cut = lambda count, qemu=m.qemu, hit=hit: (hit.append(count), qemu.kill())
        m.type("nix-store --realise %s" % m.gens["g2"])
        m.ended()
        with m.cache.cut_lock:
            m.cache.on_cut = None
        if hit != [at]:
            raise Failed("archive %d: the machine stopped with the cuts %s" % (at, hit))
        if m.qemu.returncode != -signal.SIGKILL:
            raise Failed("archive %d: the machine ended with status %d" % (at, m.qemu.returncode))
        if m.back(("g1",)) != "g1":
            raise Failed("archive %d: g1 did not start" % at)
        m.status(running="g1", candidate="none")
        print("generations:   cut in archive %d of %d" % (at, left), flush=True)
    m.switch("g2")
    m.reboot()
    if m.up() != "g2":
        raise Failed("the candidate did not start")
    m.login()
    m.checked()
    m.whole()
    m.off()


def case_cut_publish(m):
    """Power lost before each step of publishing a generation, which starts
    only when the last one, that arms it, has ended."""
    m.install()
    m.fetch("g2")
    m.cuts("rach2-generation publish " + m.gens["g2"], powercut.publish("g2"))
    m.off()


def case_cut_firstboot(m):
    """Power lost at points of a candidate's first boot: the machine goes back
    to the running generation, which drops the candidate as failed."""
    m.install()
    m.fetch("g2")
    # The checks are held back, so that no cut comes after they passed.
    m.do("mkdir -p /var/lib/rach2-test")
    points = ("nix-init: starting", "Reached target .*Basic System", "rach2 login: ",
              "Starting .*Checks of this boot")
    for point in points:
        m.do("touch /var/lib/rach2-test/hold; rach2-generation publish " + m.gens["g2"])
        m.reboot()
        m.expect(point)
        m.cut()
        if m.back(("g1",)) != "g1":
            raise Failed("%s: g1 did not start" % point)
        said = m.status(running="g1", candidate="none")
        if "failed " + m.gens["g2"] not in said:
            raise Failed("%s: the health record does not name g2: %s" % (point, said))
        print("generations:   cut at '%s'" % point, flush=True)
    m.do("rm /var/lib/rach2-test/hold; rach2-generation publish " + m.gens["g2"])
    m.reboot()
    if m.up() != "g2":
        raise Failed("the candidate did not start once more")
    m.login()
    m.checked()
    m.status(running="g2", fallback="g1")
    m.off()


def case_cut_healthy(m):
    """Power lost before each step of recording that a candidate passed."""
    m.install()
    m.fetch("g2")

    def prepare():
        """Boot g2 as the candidate, with its checks held back."""
        m.do("mkdir -p /var/lib/rach2-test; touch /var/lib/rach2-test/hold")
        m.do("rach2-generation publish " + m.gens["g2"])
        m.reboot()
        if m.up() != "g2":
            raise Failed("the candidate did not start")
        m.login()
        m.do("systemctl stop rach2-health")

    m.cuts("rach2-generation healthy", powercut.healthy("g2", "g1", "candidate"), prepare)
    m.off()


# A load that changes names and lengths in each directory of DIRS until the
# power goes.
CHURN = ("for d in DIRS; do ( i=0; while :; do i=$((i + 1)); "
         "dd if=/dev/zero of=$d/churn$((i % 8)) bs=1k count=$((i % 90)) 2> /dev/null; "
         "mv $d/churn$((i % 8)) $d/moved$((i % 5)); rm -f $d/moved$((i % 3)); done ) & "
         "done; sleep 2")


def churn(m, do, dirs):
    """Save a file in each of `dirs`, by `do`, and cut the power under a load
    that changes others there."""
    do("for d in %s; do seq 2000 > $d/saved; done; sync" % dirs)
    do(CHURN.replace("DIRS", dirs))
    m.cut()


def replayed(do, dirs):
    """Return the names of the volumes whose journals the running kernel has
    replayed something of, by its log, once the files that `churn` saved in
    `dirs` have their bytes."""
    want = hashlib.sha256("".join("%d\n" % i for i in range(1, 2001)).encode()).hexdigest()
    said = do("for d in %s; do sha256sum < $d/saved; done" % dirs)
    if len(re.findall("(?m)^" + want, said)) != len(dirs.split()):
        raise Failed("a saved file changed: " + said)
    found, last = set(), 0
    for line in do("dmesg | grep 'ext2: '").split("\n"):
        took = re.search(r"ext2: journal: replayed: (\d+) transactions", line)
        size = re.search(r"ext2: mounted: (\d+) blocks", line)
        if took:
            last = int(took.group(1))
        if size:
            if last:
                found.add({METAL_BLOCKS: "root", IMAGE_BLOCKS: "image"}.get(
                    int(size.group(1)), "data"))
            last = 0
    return found


def case_replay(m):
    """The system and the fallback start with a journal to replay on the
    image, on the data partition and on the fallback's root, on each alone and
    on all at once, and with no check, and lose none of what was synced."""
    def judge(do, dirs, *want):
        found = replayed(do, dirs)
        if found != set(want):
            raise Failed("the journals replayed are those of %s and not of %s"
                         % (sorted(found), sorted(want)))

    def fallback():
        m.start()
        m.metal()

    def system():
        if m.up(never="init: e2fsck") != "g1":
            raise Failed("the system did not start")
        m.login()
        m.checked()
        m.whole()

    m.install()
    # The cut leaves both of the system's volumes to replay. The fallback
    # replays the data partition, and leaves the image alone to the system.
    m.do("rach2-bootctl trial fallback")
    churn(m, m.do, "/etc /data/home")
    fallback()
    judge(m.do_metal, "/data/home", "data")
    m.type("reboot")
    system()
    judge(m.do, "/etc /data/home", "image")
    # The data partition alone, under a root that takes no write.
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    m.metal()
    m.do_metal("mount -o remount,ro /")
    churn(m, m.do_metal, "/data/home")
    m.start()
    system()
    judge(m.do, "/etc /data/home", "data")
    # The fallback's root alone.
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    m.metal()
    m.do_metal("bootctl trial fallback; umount /data")
    churn(m, m.do_metal, "/etc")
    fallback()
    judge(m.do_metal, "/etc", "root")
    m.type("reboot")
    system()
    judge(m.do, "/etc /data/home")
    # All three.
    m.do("mkdir -p /mnt && mount -t ext4 /dev/disk0p3 /mnt")
    churn(m, m.do, "/etc /data/home /mnt/etc")
    m.start()
    system()
    judge(m.do, "/etc /data/home", "image", "data")
    m.do("rach2-bootctl trial fallback")
    m.reboot()
    m.metal()
    judge(m.do_metal, "/etc /data/home", "root")
    m.type("poweroff")
    m.ended()
    clean(m)


def clean(m):
    """Fail unless e2fsck finds nothing to mend on the disk's three volumes and
    none has a journal to replay, which `e2fsck -n` passes over."""
    disk, image = os.path.join(m.work, "disk"), os.path.join(m.work, "image")
    run("qemu-img", "convert", "-O", "raw", m.disk, disk)
    data = re.search(r"(?m)^\S+disk5 : start= *(\d+)", run("sfdisk", "-d", disk))
    data = "%s?offset=%d" % (disk, int(data.group(1)) * 512)
    run("debugfs", "-R", "dump %s %s" % (IMAGE, image), data)
    for volume in ("%s?offset=%d" % (disk, metal_root(disk)), data, image):
        run("e2fsck", "-fn", volume)
        if "needs_recovery" in run("debugfs", "-R", "show_super_stats -h", volume):
            raise Failed("a journal to replay on " + volume)
    os.unlink(disk)
    os.unlink(image)


def case_trial(m):
    """The Lenovo's trial as its step runs it, with nothing committed and the
    fallback system the default: l1 boots once, passes and goes back by
    itself; l3, which it published, fails and goes back; l1 then names l3 as
    failed."""
    m.start()
    m.metal()
    l1, l3 = m.gens["l1"], m.gens["l3"]
    m.type("bootctl fallback; bootctl env saved_entry fallback; "
           "bootctl image %s:%s; mkdir -p /data/trial && echo %s > /data/trial/nixos-next && "
           "sync && bootctl trial candidate && reboot" % (SPEC, IMAGE, l3))
    if m.up() != "l1":
        raise Failed("the trial did not start l1")
    m.login()
    m.checked()
    # The trial's unit has started; it publishes l3 at once.
    said = m.do("for i in $(seq 60); do rach2-generation status | grep -q '^next boot: candidate'"
                " && break; sleep 1; done; cat /data/trial/nixos-result")
    for want in ("boot ", "running: " + l1, "MemTotal:", "the next boot tries " + l3):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    # The trial's unit restarts it, into the fallback system.
    m.metal()
    m.type("bootctl status | grep -E 'booted|saved_entry'; bootctl trial candidate && reboot")
    m.expect("booted: fallback")
    if m.up() != "l3":
        raise Failed("the second trial did not start l3")
    # Its checks fail, nobody is signed in, and it restarts.
    m.metal()
    m.type("bootctl trial candidate && reboot")
    if m.up() != "l1":
        raise Failed("the third trial did not start l1")
    m.login()
    said = m.checked()
    for want in ("running: " + l1, "candidate: none", "failed " + l3):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    # The fallback system reads what the two trials that passed wrote.
    m.metal()
    said = m.do_metal("bootctl status; cat /data/trial/nixos-result")
    for want in ("saved_entry: fallback", "booted: fallback", "recordfail: absent",
                 "failed " + l3, "candidate: none"):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    if said.count("\nboot ") != 2:
        raise Failed("not two records of a boot that passed: " + said)


def build_generations(work):
    """Build the generations of default.nix; returns their store paths."""
    gens = {}
    for name in NAMES:
        link = os.path.join(work, name)
        run("nix-build", HERE, "-A", name, "-o", link)
        gens[name] = os.readlink(link)
    return gens


def metal_root(disk):
    """The byte of `disk` where the metal root's partition begins."""
    start = re.search(r"(?m)^\S+disk3 : start= *(\d+)", run("sfdisk", "-d", disk))
    return int(start.group(1)) * 512


def build_disk(work, gens, first="g1", more=(), base=BASE_DISK, root="1G", size=None,
               kind="ext2"):
    """Build the installed machine's disk with generation `first` staged on it
    and the closures of `more` in its store; returns its file. `base` is the
    disk it copies, `root` the root image's size, and `size` the data
    partition's in MiB, without which it has SPARE_MIB free. The data partition
    and the image are of the type `kind`. With ext4 the metal root is too, and
    the image gets the blocks of its zeros, which it has on a machine
    (stage.sh) and mke2fs leaves out."""
    # Nix takes no store below a symbolic link.
    data = os.path.join(os.path.realpath(work), "data-" + first)
    disk = os.path.join(work, first + ".disk")
    os.makedirs(os.path.join(data, "home/alice"))
    run("sh", os.path.join(REPO, "nix/boot/stage.sh"), NIX_INIT, gens[first], data,
        "--no-check-sigs",
        env=dict(os.environ, TMPDIR=work, NIX_ROOT_SIZE=root, NIX_ROOT_ZONE=ZONE,
                 NIX_ROOT_TYPE=kind))
    for name in more:
        run("nix", "--extra-experimental-features", "nix-command", "copy", "--no-check-sigs",
            "--to", "local?root=" + data, gens[name])
    if size is None:
        used = int(run("du", "-sm", "--apparent-size", data).split()[0])
        size = used + used // 4 + SPARE_MIB
    shutil.copy(base, disk)
    start = os.path.getsize(disk)
    os.truncate(disk, start + (size + 1) * MIB)
    run("sfdisk", "-q", "--relocate", "gpt-bak-std", disk)
    run("sfdisk", "-q", "-N", "5", disk, input=b"start=%d, size=%d, type=linux\n"
        % (start // 512, size * 2048))
    profile = run("sh", "-c", '. "$1" && ext_profile "$2"', "sh", EXTPROFILE, kind).split()
    blocks = os.path.getsize(data + IMAGE) // 4096
    run("unshare", "-r", "mke2fs", "-q", "-F", *profile, "-L", "Rach2 data",
        "-E", "root_owner=0:0,offset=%d" % start, "-d", data, disk, "%dM" % size)
    subprocess.run(["chmod", "-R", "u+w", data], check=False)
    shutil.rmtree(data)
    if kind == "ext4":
        with open(METAL_ROOT, "rb") as f, open(disk, "r+b") as out:
            out.seek(metal_root(disk))
            shutil.copyfileobj(f, out)
        run("debugfs", "-w", "-R", "fallocate %s 0 %d" % (IMAGE, blocks - 1),
            "%s?offset=%d" % (disk, start))
    put_e2fsck(disk)
    return disk


def put_e2fsck(disk):
    """Give the metal root of `disk` e2fsck and its configuration, which the
    GNU root, the fallback of an installed machine, has, and the small root
    that stands in for it here not."""
    at = "%s?offset=%d" % (disk, metal_root(disk))
    run("debugfs", "-w", "-R", "write %s /sbin/e2fsck" % E2FSCK, at)
    run("debugfs", "-w", "-R", "sif /sbin/e2fsck mode 0100755", at)
    run("debugfs", "-w", "-R", "write %s /etc/e2fsck.conf" % E2FSCK_CONF, at)
    for path in ("/sbin/e2fsck", "/etc/e2fsck.conf"):
        for field in ("uid", "gid"):
            run("debugfs", "-w", "-R", "sif %s %s 0" % (path, field), at)


def prepared(top, made, disks):
    """Add to `made`, which names the generations of the directory `top`, the
    digest of INPUTS, and return whether `top` has its `disks` of the same; if
    not, what it has of them, or of a run that was stopped, is removed."""
    digest = hashlib.sha256()
    for path in INPUTS:
        with open(path, "rb") as f:
            digest.update(f.read())
    made["inputs"] = digest.hexdigest()
    record = os.path.join(top, RECORD)
    files = [os.path.join(top, name + ".disk") for name in disks]
    if os.path.exists(record) and all(os.path.exists(path) for path in files):
        with open(record, encoding="ascii") as f:
            have = json.load(f)
        if all(have.get(name) == value for name, value in made.items()):
            return True
    for path in (record, *files):
        if os.path.exists(path):
            os.unlink(path)
    # What a run that was stopped left of the store's copies is read-only.
    for name in ("cache", *("data-" + disk for disk in disks)):
        path = os.path.join(top, name)
        if os.path.exists(path):
            run("chmod", "-R", "u+w", path)
            shutil.rmtree(path)
    return False


def write_record(top, made):
    """Write the record of what `top` holds, whole or not at all."""
    record = os.path.join(top, RECORD)
    with open(record + ".new", "w", encoding="ascii") as f:
        json.dump(made, f, indent=1, sort_keys=True)
        f.write("\n")
    os.rename(record + ".new", record)


def prepare(top):
    """Build the generations, and in `top` the disks g1.disk and l1.disk and
    the cache, unless its record names the same generations and inputs."""
    os.makedirs(top, exist_ok=True)
    made = {"generations": build_generations(top)}
    if prepared(top, made, ("g1", "l1")):
        print("generations: prepared: unchanged")
        return
    build_disk(top, made["generations"], kind="ext4")
    build_disk(top, made["generations"], "l1", ("l3",))
    made["public"], made["missing"] = build_cache(top, made["generations"])
    write_record(top, made)
    print("generations: prepared: " + top)


def check(name, f, top, made, work):
    """Run the case `f`, called `name`, in the directory `work` on what
    `top` holds; returns why it failed, or None."""
    cache = Cache(top, made, work)
    m = None
    try:
        cache.start()
        base = os.path.join(top, "l1.disk" if name == "trial" else "g1.disk")
        m = Machine(work, base, made["generations"], cache)
        f(m)
        m.panicked()
    except Failed as e:
        return str(e)
    finally:
        if m:
            m.cut()
        cache.stop()
    return None


def tail(path):
    """Print on stderr the last lines of a console's record, which a runner
    that stops the script and removes its scratch would otherwise lose; stdout
    is left to the verdict, whose line a runner reads last."""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()[-60:]
    except OSError as e:
        lines = ["no record: %s" % e]
    for line in lines:
        print("generations: console: %s" % line, file=sys.stderr, flush=True)


def main(args):
    """Prepare a directory, or run the cases `args` names; returns the exit
    status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    if "--patient" in args:
        Machine.silence = None
    args = [a for a in args if a not in ("--keep", "--patient")]
    if args == ["--list"]:
        for name, f in cases.items():
            print("%-16s %s" % (name, " ".join(f.__doc__.split())))
        return 0
    if len(args) == 2 and args[0] == "--prepare":
        try:
            prepare(os.path.abspath(args[1]))
        except (Failed, OSError) as e:
            print("generations: %s" % e, file=sys.stderr)
            return 1
        return 0
    if not args or args[0].startswith("-") or [n for n in args[1:] if n not in cases]:
        print("usage: check.py --prepare DIR | --list | [--keep] [--patient] DIR [CASE ...]",
              file=sys.stderr)
        return 2
    top = os.path.abspath(args[0])
    for f in (os.path.join(top, RECORD), PASSWORD):
        if not os.path.exists(f):
            print("generations: %s: not built" % f, file=sys.stderr)
            return 2
    with open(os.path.join(top, RECORD), encoding="ascii") as f:
        made = json.load(f)
    signal.signal(signal.SIGTERM, stop)
    status = 0
    for name in args[1:] or cases:
        work = tempfile.mkdtemp(prefix="rach2-generations.", dir=os.environ.get("TMPDIR"))
        begun = time.monotonic()
        why = check(name, cases[name], top, made, work)
        if why:
            status = 1
            print("generations: %s: fail: %s (%s)" % (name, why, work), flush=True)
            if why.startswith(STOPPED):
                tail(os.path.join(work, "console"))
                return 143
            continue
        print("generations: %s: pass, %d s" % (name, time.monotonic() - begun), flush=True)
        if not keep:
            shutil.rmtree(work)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
