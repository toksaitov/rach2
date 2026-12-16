#!/usr/bin/env python3
"""check.py: install the NixOS system, switch it, roll it back and cut its power.

The cases run the real system of default.nix, with systemd as process 1, on a
disposable installed machine in QEMU: a copy of the installer's test disk,
which has GRUB, the recovery system and the small metal root that stands in
for the GNU root, with a data partition after it that holds the store with the
generation g1, its profile, the homes and the root image. A case installs the
image from the metal root as nix/Readme.md tells a person to, fetches the other
generations from a binary cache that tools/nix/server.py serves on this host,
and switches, rolls back and cuts the power at the console, as a person would.
A power cut is the end of the QEMU process: what the guest had written is on
the disk, and what it had only in memory is gone.

Usage: python3 -I tests/system/generations/check.py [--keep] [--list | CASE ...]

The cases are the functions below named case_*, all by default; `--list`
names them. Each prints `generations: CASE: pass` or `generations: CASE:
fail: WHY`, and the status is 0 when all passed. A failed case's directory is
kept, with its console in `console`; `--keep` keeps the others too. A machine
that says nothing for SILENCE seconds fails its case.

Needs Nix, `make ARCH=x86_64 rach2 nix-init utils
build/x86_64/vendor/e2fsprogs/e2fsck build/x86_64/images/installer-test.disk`,
and on the host qemu-system-x86_64, qemu-img, mke2fs, debugfs, sfdisk and
unshare. QEMU's accelerator is the one RACH2_QEMU_ACCEL names, or else KVM
when /dev/kvm is there and TCG when not.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "tools/nix"))
import server  # noqa: E402  pylint: disable=wrong-import-position

BUILD = os.path.join(REPO, "build/x86_64")
BASE_DISK = os.path.join(BUILD, "images/installer-test.disk")
NIX_INIT = os.path.join(BUILD, "nix-init/nix-init")
E2FSCK = os.path.join(BUILD, "vendor/e2fsprogs/e2fsck")
E2FSCK_CONF = os.path.join(REPO, "vendor/e2fsprogs/e2fsck.conf")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")
HERE = os.path.dirname(os.path.abspath(__file__))

# Seconds without a byte on the console after which a machine counts as
# stuck: more than the 90 that systemd gives a unit to start or to stop.
SILENCE = 150

MIB = 1024 * 1024
SPEC = "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001,5"
IMAGE = "/nixos/root.ext2"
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

# The features of the ext2 volumes this kernel writes (tools/image/mkext2.sh).
PROFILE = (
    "sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal,^extent,"
    "^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize"
)

# Typed once at a root shell: `cut N COMMAND...` runs COMMAND with the machine
# stopped before the N-th step that reaches the disk, a sync or a call of
# bootctl. Its functions of those names, exported, take the place of the
# programs in rach2-generation, a bash script, whose own PATH comes after them.
CUT = (
    "cut() { ( export STOP=$1; shift; rm -f /run/steps;"
    " step() { echo x >> /run/steps; [ \"$(wc -l < /run/steps)\" -ne \"$STOP\" ] ||"
    " { echo CUT > /dev/tty; sleep 1000; }; };"
    " sync() { step; command sync \"$@\"; };"
    " rach2-bootctl() { step; command rach2-bootctl \"$@\"; };"
    " export -f step sync rach2-bootctl; \"$@\" ); echo UNCUT; }"
)

class Failed(Exception):
    """A case met something other than what it expects."""


def run(*args, **more):
    """Run a host tool; its output is in the failure when it fails."""
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                          **more)
    if done.returncode != 0:
        raise Failed("%s: status %d: %s" % (args[0], done.returncode,
                                            done.stdout.decode(errors="replace")[-600:]))
    return done.stdout.decode(errors="replace")


class Cache:
    """A binary cache of the generations, signed with a key of this run's,
    served by the project's server on a port of this host's loopback, which
    QEMU's network gives the guest as 10.0.2.2."""

    def __init__(self, work, gens):
        self.dir = os.path.join(work, "cache")
        key = os.path.join(work, "cache.secret")
        with open(key, "w", encoding="ascii") as f:
            f.write(run("nix", "key", "generate-secret", "--key-name", "rach2-generations-1"))
        self.public = run("nix", "key", "convert-secret-to-public", stdin=open(key, "rb")).strip()
        run("nix", "--extra-experimental-features", "nix-command", "copy",
            "--to", "file://%s?compression=zstd&secret-key=%s" % (self.dir, key),
            *[gens[name] for name in SERVED])
        # What g1 has is on the disk; the guest fetches only the rest.
        have = set(run("nix-store", "-qR", gens["g1"]).split())
        self.missing = {}
        for name in SERVED:
            self.missing[name] = sorted(set(run("nix-store", "-qR", gens[name]).split()) - have)
        self.listener = None
        self.port = 0
        # cut(N) has the server stop the machine half-way through the N-th
        # archive it sends.
        self.cut_at = 0
        self.sent = 0
        self.on_cut = None

    def start(self):
        """Serve the cache."""
        cache = self

        class Handler(server.Handler):
            """The server's own, which can stop a machine during an archive."""

            def answer(self, body):
                if body and "/nar/" in self.path:
                    cache.sent += 1
                    if cache.sent == cache.cut_at and cache.on_cut:
                        size = os.path.getsize(os.path.join(cache.dir, self.path[1:]))
                        self.send_response(200)
                        self.send_header("Content-Length", str(size))
                        self.end_headers()
                        with open(os.path.join(cache.dir, self.path[1:]), "rb") as f:
                            self.wfile.write(f.read(size // 2))
                        self.wfile.flush()
                        cache.on_cut()
                        return None
                return super().answer(body)

        Handler.cache = Path(self.dir)
        Handler.clients = Path(os.path.join(self.dir, "clients"))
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

    def __init__(self, work, base, gens, cache):
        self.work = work
        self.gens = gens
        self.by_path = {path: name for name, path in gens.items()}
        self.cache = cache
        self.log = os.path.join(work, "console")
        self.text = ""
        self.seen = 0
        self.heard = 0.0
        self.qemu = None
        self.disk = os.path.join(work, "disk.qcow2")
        run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b", base, self.disk)

    def start(self):
        """Switch the machine on."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or (
            "kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", accel,
             "-cpu", "host" if accel == "kvm" else "max", "-m", "4G", "-smp", "4",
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
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before '%s'" % (SILENCE, want))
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
        self.expect("init: sshd: started")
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
        """Wait until a generation starts; returns its name."""
        path = self.expect(r"nix-init: starting (/nix/store/[^/\s]+)/init", never).group(1)
        if path not in self.by_path:
            raise Failed("an unknown generation started: " + path)
        return self.by_path[path]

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

    def checked(self):
        """Wait for this boot's checks to end; returns rach2-generation's
        status. A boot that did not pass them fails the case."""
        said = self.do("systemctl start rach2-health; rach2-generation status", None)
        if not re.search(r"(?m)^healthy ", said):
            raise Failed("the checks did not pass: " + said)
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
        said = self.do("readlink /etc/localtime; date +%z")
        if said != want:
            raise Failed("the clock shows '%s' and not '%s'" % (said, want))

    def mark(self):
        """Return the name the running generation gives itself."""
        return self.do("cat /etc/rach2-test").strip()

    def reboot(self):
        """Restart the NixOS system as systemd does."""
        self.type("systemctl reboot")

    def off(self):
        """Switch the NixOS system off and wait for the end."""
        self.type("systemctl poweroff")
        while self.qemu.poll() is None:
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before the power went off" % SILENCE)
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
        as they were written."""
        said = self.do("nix-store --verify 2>&1; cat %s" % NOTES)
        if not said.endswith(NOTES_TEXT.strip()) or "error" in said or "warning" in said:
            raise Failed("the store or the user's file is not whole: " + said)
        fetched = sorted(set(p for name in SERVED for p in self.cache.missing[name]))
        said = self.do("for p in %s; do nix-store --check-validity $p 2> /dev/null || continue;"
                       " nix-store --verify-path $p || echo BAD $p; done" % " ".join(fetched))
        if "BAD" in said:
            raise Failed("a store path differs from what was fetched: " + said)

    def ended(self):
        """Wait until the machine has stopped, by itself or by a cut."""
        while self.qemu.poll() is None:
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before the machine stopped" % SILENCE)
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

    def running(self):
        """Return the name of the generation the image's record names."""
        said = self.do("cat /etc/rach2/generation").strip()
        if said not in self.by_path:
            raise Failed("the record names " + said)
        return self.by_path[said]

    def cuts(self, command, prepare, least):
        """Cut the power before each step of `command` in turn, until it runs
        to its end, with g1 running and `prepare` done before each. After each
        cut, g1 or g2 must come up, pass its checks and stay, with the store
        and the user's file whole; g1 is then made the running one again.
        Fewer than `least` steps is a failure."""
        steps = 0
        while True:
            steps += 1
            prepare()
            self.type("cut %d %s; echo \"DONE $?\"" % (steps, command))
            if self.expect("(?m)^(CUT|UNCUT)$").group() == "UNCUT":
                self.expect(r"(?m)^DONE 0$")
                break
            self.cut()
            first = self.back(("g1", "g2"))
            self.reboot()
            again = self.up()
            self.login()
            self.checked()
            if again != self.running():
                raise Failed("step %d: %s started, and the record names another" % (steps, again))
            print("generations:   cut at step %d: %s, then %s" % (steps, first, again), flush=True)
            if again != "g1":
                self.do("rach2-generation publish " + self.gens["g1"])
                self.reboot()
                if self.up() != "g1":
                    raise Failed("step %d: g1 did not come back" % steps)
                self.login()
                self.checked()
            self.status(running="g1", candidate="none")
        if steps <= least:
            raise Failed("only %d steps were cut" % (steps - 1))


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
    # Nobody signs in, so the failed checks restart the machine.
    if m.up() != "g1":
        raise Failed("the machine did not go back to g1")
    m.login()
    said = m.checked()
    if "failed " + m.gens["g3"] not in said:
        raise Failed("the health record does not name g3: " + said)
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
    """A root in memory forgets at each boot what the configuration does not
    declare, and keeps what it declares and what it asks to keep, the time
    zone among it, which both kinds of root share."""
    m.install()
    m.zone(ZONE_SAID)
    m.do("mkdir -p /var/lib/rach2-test; echo image > /var/lib/rach2-test/image")
    m.switch("g4")
    m.reboot()
    m.expect("nix-init: root in memory, size=1G; the image is at /image")
    if m.up() != "g4":
        raise Failed("the candidate did not start")
    m.login()
    m.checked()
    m.status(running="g4", fallback="g1")
    said = m.do("stat -f -c %T /; cat /var/lib/rach2-test/image /etc/machine-id;"
                " ls /etc/nix/cache.conf 2>&1", None)
    if not said.startswith("tmpfs\nimage\n") or "No such" not in said:
        raise Failed("the root is not in memory with what the image keeps: " + said)
    machine_id = said.split("\n")[2]
    m.zone(ZONE_SAID)
    # The unit that keeps the zone has ended once the image has it.
    m.do("timedatectl set-timezone Asia/Kolkata;"
         " until readlink /image/etc/localtime | grep Kolkata; do sleep 1; done")
    m.do("echo a > /etc/undeclared; mkdir /opt; echo b > /opt/b; rm /etc/rach2-test;"
         " echo kept > /var/lib/rach2-test/kept")
    if "Read-only" not in m.do("touch /nix/store/x 2>&1", None):
        raise Failed("the store is writable")
    m.reboot()
    if m.up() != "g4":
        raise Failed("g4 did not stay")
    m.login()
    m.checked()
    said = m.do("ls /etc/undeclared /opt 2>&1; cat /etc/rach2-test /var/lib/rach2-test/kept"
                " /etc/machine-id", None)
    for want in ("'/etc/undeclared': No such", "'/opt': No such", "\ng4\nkept\n" + machine_id):
        if want not in said:
            raise Failed("no '%s' in: %s" % (want, said))
    m.zone("/etc/zoneinfo/Asia/Kolkata\n+0530")
    m.do("rach2-generation rollback")
    m.reboot()
    if m.up() != "g1":
        raise Failed("the rollback did not start g1")
    m.login()
    m.checked()
    # The image's own /etc kept what g4 removed only from memory.
    said = m.do("stat -f -c %T /; cat /var/lib/rach2-test/kept; ls /etc/nix/cache.conf")
    if not said.startswith("ext2"):
        raise Failed("g1's root is not the image: " + said)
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
        m.cache.cut_at, m.cache.sent = at, 0
        m.cache.on_cut = m.qemu.kill
        m.type("nix-store --realise %s" % m.gens["g2"])
        m.ended()
        m.cache.on_cut = None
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
    """Power lost before each step of publishing a generation."""
    m.install()
    m.fetch("g2")
    m.cuts("rach2-generation publish " + m.gens["g2"], lambda: None, 6)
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
        m.do("systemctl stop rach2-health; rm /var/lib/rach2-test/hold")

    m.cuts("rach2-generation healthy", prepare, 10)
    m.off()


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


def build_disk(work, gens, first="g1", more=()):
    """Build the installed machine's disk with generation `first` staged on it
    and the closures of `more` in its store; returns its file."""
    data = os.path.join(work, "data-" + first)
    disk = os.path.join(work, first + ".disk")
    os.makedirs(os.path.join(data, "home/alice"))
    run("sh", os.path.join(REPO, "nix/boot/stage.sh"), NIX_INIT, gens[first], data,
        "--no-check-sigs",
        env=dict(os.environ, TMPDIR=work, NIX_ROOT_SIZE="1G", NIX_ROOT_ZONE=ZONE))
    for name in more:
        run("nix", "--extra-experimental-features", "nix-command", "copy", "--no-check-sigs",
            "--to", "local?root=" + data, gens[name])
    used = int(run("du", "-sm", "--apparent-size", data).split()[0])
    size = used + used // 4 + SPARE_MIB
    shutil.copy(BASE_DISK, disk)
    start = os.path.getsize(disk)
    os.truncate(disk, start + (size + 1) * MIB)
    run("sfdisk", "-q", "--relocate", "gpt-bak-std", disk)
    run("sfdisk", "-q", "-N", "5", disk, input=b"start=%d, size=%d, type=linux\n"
        % (start // 512, size * 2048))
    run("unshare", "-r", "mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256",
        "-L", "Rach2 data", "-O", PROFILE, "-E", "root_owner=0:0,offset=%d" % start,
        "-d", data, disk, "%dM" % size)
    subprocess.run(["chmod", "-R", "u+w", data], check=False)
    shutil.rmtree(data)
    # The GNU root, which is the fallback of an installed machine, has
    # e2fsck and its configuration, and the small metal root that stands in
    # for it here not.
    root = re.search(r"(?m)^\S+disk3 : start= *(\d+)", run("sfdisk", "-d", disk))
    at = "%s?offset=%d" % (disk, int(root.group(1)) * 512)
    run("debugfs", "-w", "-R", "write %s /sbin/e2fsck" % E2FSCK, at)
    run("debugfs", "-w", "-R", "sif /sbin/e2fsck mode 0100755", at)
    run("debugfs", "-w", "-R", "write %s /etc/e2fsck.conf" % E2FSCK_CONF, at)
    for path in ("/sbin/e2fsck", "/etc/e2fsck.conf"):
        for field in ("uid", "gid"):
            run("debugfs", "-w", "-R", "sif %s %s 0" % (path, field), at)
    return disk


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    names = [a for a in args if a != "--keep"]
    if names == ["--list"]:
        for name, f in cases.items():
            print("%-16s %s" % (name, " ".join(f.__doc__.split())))
        return 0
    if [n for n in names if n not in cases]:
        print("usage: check.py [--keep] [--list | CASE ...]", file=sys.stderr)
        return 2
    for f in (BASE_DISK, NIX_INIT, E2FSCK, PASSWORD):
        if not os.path.exists(f):
            print("generations: %s: not built" % f, file=sys.stderr)
            return 2
    top = tempfile.mkdtemp(prefix="rach2-generations.", dir=os.environ.get("TMPDIR"))
    cache = None
    status = 0
    try:
        begun = time.monotonic()
        gens = build_generations(top)
        bases = {"g1": build_disk(top, gens)}
        cache = Cache(top, gens)
        cache.start()
        print("generations: the disk and the cache: %d s" % (time.monotonic() - begun),
              flush=True)
        for name in names or cases:
            work = os.path.join(top, name)
            os.mkdir(work)
            why = None
            m = None
            begun = time.monotonic()
            try:
                first = "l1" if name == "trial" else "g1"
                if first not in bases:
                    bases[first] = build_disk(top, gens, first, ("l3",))
                m = Machine(work, bases[first], gens, cache)
                cache.cut_at, cache.sent, cache.on_cut = 0, 0, None
                cases[name](m)
            except Failed as e:
                why = str(e)
            finally:
                if m:
                    m.cut()
                if not why and not keep:
                    shutil.rmtree(work)
            took = time.monotonic() - begun
            if why:
                status = 1
                keep = True
                print("generations: %s: fail: %s (%s)" % (name, why, work), flush=True)
            else:
                print("generations: %s: pass, %d s" % (name, took), flush=True)
    except Failed as e:
        print("generations: %s" % e, file=sys.stderr)
        status = 1
    finally:
        if cache:
            cache.stop()
        if not keep:
            subprocess.run(["chmod", "-R", "u+w", top], check=False)
            shutil.rmtree(top)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
