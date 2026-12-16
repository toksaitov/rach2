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
NAMES = ("g1", "g2", "g3", "g4")
# A file of a user's, which no step of a switch may lose or change.
NOTES = "/home/alice/notes"
NOTES_TEXT = "what alice wrote before the switches\n"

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
            *[gens[name] for name in NAMES[1:]])
        # What g1 has is on the disk; the guest fetches only the rest.
        have = set(run("nix-store", "-qR", gens["g1"]).split())
        self.missing = {}
        for name in NAMES[1:]:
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
        """Log in to the metal root, the fallback system, as root."""
        self.expect("login: ")
        self.type("root")
        self.password()
        self.expect("[#] ")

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
        nix/Readme.md says, and leave g1 up, proved and the default."""
        self.start()
        self.metal()
        self.type("bootctl commit; bootctl fallback; bootctl env saved_entry fallback; "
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
        valid = [p for name in NAMES[1:] for p in self.cache.missing[name]]
        said = self.do("for p in %s; do [ ! -e $p ] || nix-store --verify-path $p || echo BAD $p;"
                       " done; true" % " ".join(sorted(set(valid))))
        if "BAD" in said:
            raise Failed("a store path differs from what was fetched: " + said)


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


def build_generations(work):
    """Build the generations of default.nix; returns their store paths."""
    gens = {}
    for name in NAMES:
        link = os.path.join(work, name)
        run("nix-build", HERE, "-A", name, "-o", link)
        gens[name] = os.readlink(link)
    return gens


def build_disk(work, gens):
    """Build the installed machine's disk with g1 on it; returns its file."""
    data = os.path.join(work, "data")
    for d in ("nixos", "home/alice", "nix/var/nix/profiles"):
        os.makedirs(os.path.join(data, d))
    run("nix", "--extra-experimental-features", "nix-command", "copy", "--no-check-sigs",
        "--to", "local?root=" + data, gens["g1"])
    profiles = os.path.join(data, "nix/var/nix/profiles")
    os.symlink(gens["g1"], os.path.join(profiles, "system-1-link"))
    os.symlink("system-1-link", os.path.join(profiles, "system"))
    run("sh", os.path.join(REPO, "nix/boot/mkroot.sh"), NIX_INIT, gens["g1"],
        data + IMAGE, "1G", env=dict(os.environ, TMPDIR=work))
    os.chmod(os.path.join(data, "nix/store"), 0o1775)
    used = int(run("du", "-sm", "--apparent-size", data).split()[0])
    size = used + used // 4 + SPARE_MIB
    disk = os.path.join(work, "base.disk")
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
    # e2fsck, and the small metal root that stands in for it here not.
    root = re.search(r"(?m)^\S+disk3 : start= *(\d+)", run("sfdisk", "-d", disk))
    at = "%s?offset=%d" % (disk, int(root.group(1)) * 512)
    run("debugfs", "-w", "-R", "write %s /sbin/e2fsck" % E2FSCK, at)
    run("debugfs", "-w", "-R", "sif /sbin/e2fsck mode 0100755", at)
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
        base = build_disk(top, gens)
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
                m = Machine(work, base, gens, cache)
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
