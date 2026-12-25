#!/usr/bin/env python3
"""check.py: run Nix's daemon on Rach2 for two accounts and judge what it does.

Each case boots an overlay of one disk, which --prepare makes from the system
of default.nix, in QEMU on the x86-64 kernel, logs in at the console as root,
points the daemon at a binary cache that tools/nix/server.py serves on this
host, and works Nix as root and as the accounts `test` and `second`, as
nix/profiles/Readme.md tells a person to. A case judges what Nix and the
kernel's files answer, never the time they took; a console that stays silent
for SILENCE seconds ends it as stuck, unless `--patient` leaves the end of a
stuck machine to whoever runs the script.

Usage: python3 -I tests/system/nix/check.py --prepare DIR
       python3 -I tests/system/nix/check.py --list
       python3 -I tests/system/nix/check.py [--keep] [--patient] DIR [CASE ...]

The first form has Nix build the system and the packages of default.nix and
makes in DIR the disk and the caches that the cases start from, unless DIR
has those of the same builds; `make ARCH=x86_64 build/nix/packages/record.json`
runs it with what it needs. The cases are the functions below named case_*,
all by default but `shell`, which boots and runs each line of standard input
as root; `--list` names them. Each prints `nix: CASE: pass` or
`nix: CASE: fail: WHY`, and the status is 0 when all passed. A failed case's
directory is kept, with its console in `console`; `--keep` keeps the others
too.

--prepare needs Nix and what tests/system/systemd/mkdisk.sh needs, and the
cases qemu-system-x86_64 and qemu-img. QEMU's accelerator is the one
RACH2_QEMU_ACCEL names, or else KVM when /dev/kvm is there and TCG when not.
"""

import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "tools/nix"))
sys.path.insert(1, os.path.dirname(HERE))
from console_reply import read_reply  # noqa: E402  pylint: disable=wrong-import-position
import guest_limit  # noqa: E402  pylint: disable=wrong-import-position
import server  # noqa: E402  pylint: disable=wrong-import-position

KERNEL = os.path.join(REPO, "build/x86_64/rach2/kernel")
NIX_INIT = os.path.join(REPO, "build/x86_64/nix-init/nix-init")
MKDISK = os.path.join(REPO, "tests/system/systemd/mkdisk.sh")
PASSWORD = os.path.join(REPO, "krffs/rach2_demo_password")
ROOT = "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2"
RECORD = "record.json"
# The files a prepared directory is made from or by, beside its builds.
INPUTS = (NIX_INIT, MKDISK, os.path.join(REPO, "nix/boot/mkroot.sh"),
          os.path.join(REPO, "tools/image/extprofile.sh"), os.path.abspath(__file__))
# What default.nix serves, by name; greet-3 goes to a cache of its own,
# unsigned.
SERVED = ("bc", "figlet", "hello", "libev", "tree", "greet-1", "greet-2", "stdenv")
UNSIGNED = "greet-3"
NIX = ("nix", "--extra-experimental-features", "nix-command")

# Seconds without a byte on the console after which a machine counts as
# stuck: more than the 90 that systemd gives a unit to start or to stop, and
# than Nix takes to evaluate nixpkgs there, which prints nothing.
SILENCE = 600
# A line of the kernel's log on the console, which a command's output may
# have among its lines.
KERNEL_LINE = re.compile(r"(?m)^<[0-9]+>\[ *[0-9]+\.[0-9]+\] .*\n?")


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
    """A binary cache of a prepared directory, served by the project's server
    on a port of this host's loopback, which QEMU's network gives the guest
    as 10.0.2.2. It records the files asked for, and can hold an archive
    half-way: hold() names it, held is set when it is half sent, and the rest
    goes once let_go() is called, or on_hold() is called in place of the
    wait. A hold that nobody lets go within a machine's silence ends with
    the rest unsent, and let_go() then fails; with no silence it waits."""

    def __init__(self, directory):
        self.dir = directory
        self.asked = []
        self.pattern = None
        self.held = threading.Event()
        self.release = threading.Event()
        self.expired = False
        self.on_hold = None
        self.listener = None
        self.port = 0

    def hold(self, name):
        """Hold the next archive of the store path `name`, its base name."""
        with open(os.path.join(self.dir, name[:32] + ".narinfo"), encoding="ascii") as f:
            self.pattern = "/" + re.search(r"(?m)^URL: (.*)$", f.read()).group(1)
        self.held.clear()
        self.release.clear()
        self.expired = False

    def let_go(self):
        """Send the rest of the held archive; fails if the server stopped
        waiting for this first."""
        if self.expired:
            raise Failed("the held archive was given up before the case let it go")
        self.release.set()

    def start(self):
        """Serve the cache."""
        cache = self

        class Handler(server.Handler):
            """The server's own, which records and can hold an archive."""

            def answer(self, body):
                cache.asked.append(self.path)
                if not (body and cache.pattern and self.path == cache.pattern):
                    return super().answer(body)
                cache.pattern = None
                file = os.path.join(cache.dir, self.path[1:])
                size = os.path.getsize(file)
                self.send_response(200)
                self.send_header("Content-Length", str(size))
                self.end_headers()
                with open(file, "rb") as f:
                    self.wfile.write(f.read(size // 2))
                    self.wfile.flush()
                    cache.held.set()
                    if cache.on_hold:
                        cache.on_hold()
                        return None
                    if not cache.release.wait(Machine.silence):
                        cache.expired = True
                        return None
                    try:
                        self.wfile.write(f.read())
                        self.wfile.flush()
                    except OSError:
                        pass
                return None

        Handler.cache = Path(self.dir)
        Handler.clients = Path(self.dir) / "clients"
        self.listener = server.Server(("127.0.0.1", 0), Handler)
        self.port = self.listener.server_address[1]
        threading.Thread(target=self.listener.serve_forever, daemon=True).start()

    def archives(self):
        """The archives asked for so far."""
        return [a for a in self.asked if "/nar/" in a]

    def stop(self):
        """Stop serving, and let a held archive go."""
        self.release.set()
        if self.listener:
            self.listener.shutdown()
            self.listener.server_close()
            self.listener = None


class Machine:
    """An overlay of the disk, the QEMU that boots it and the caches."""

    # The seconds of silence that end a machine as stuck, None for no end.
    silence = SILENCE

    def __init__(self, work, top, made):
        self.work = work
        self.made = made
        self.log = os.path.join(work, "console")
        self.text = ""
        self.seen = 0
        self.heard = 0.0
        self.qemu = None
        self.disk = os.path.join(work, "disk.qcow2")
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b",
                        os.path.join(top, "nix.disk"), self.disk], check=True)
        self.cache = Cache(os.path.join(top, "cache"))
        self.unsigned = Cache(os.path.join(top, "unsigned"))
        self.cache.start()
        self.unsigned.start()

    def path(self, name):
        """The store path of a package that the cache serves."""
        return self.made["served"][name]

    def start(self):
        """Boot."""
        accel = os.environ.get("RACH2_QEMU_ACCEL") or \
            ("kvm" if os.access("/dev/kvm", os.W_OK) else "tcg")
        self.qemu = guest_limit.start(
            ["qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none",
             "-accel", accel, "-cpu", "host" if accel == "kvm" else "max", "-m", "6G",
             "-smp", "4", "-kernel", KERNEL, "-append", ROOT,
             "-drive", "file=%s,format=qcow2,if=virtio" % self.disk,
             "-nic", "user,model=virtio-net-pci", "-device", "virtio-rng-pci",
             "-serial", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            cwd=self.work)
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

    def gave_up(self, before):
        """The failure of a machine that was silent before `before`: read it
        first, into `stopped` beside the console, and say what was found."""
        found = guest_limit.stopped(self.qemu, os.path.join(self.work, "stopped"),
                                    lambda: len(self.text))
        return Failed("%d s of silence before %s; %s" % (self.silence, before, found))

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
            if self.stuck():
                raise self.gave_up("'%s'" % want)
            time.sleep(0.05)

    def type(self, line):
        """Type a line at the console."""
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def login(self):
        """Log in as root at the console, make its shell a plain one, and give
        the daemon the caches."""
        self.expect("login: ")
        self.type("root")
        self.expect("assword: ")
        with open(PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())
        self.expect(r"\]#")
        self.type("exec env -i PATH=$PATH TERM=dumb HOME=$HOME PS1= bash --norc --noediting")
        self.type("stty -echo; export SYSTEMD_PAGER=cat SYSTEMD_COLORS=0; echo REA''DY")
        self.expect("READY\n")
        self.checked("systemctl is-system-running --wait")
        self.checked("printf 'substituters = http://10.0.2.2:%d\\nextra-trusted-public-keys = %s\\n'"
                     " > /etc/nix/cache.conf && systemctl restart nix-daemon.service"
                     % (self.cache.port, self.made["public"]))

    def do(self, line):
        """Run a line in the shell; returns what it printed and its status.
        It is all one line of input, since systemd drops what is typed ahead
        when it resets the console."""
        begin = self.seen
        self.type("eval %s; echo \"DONE $?\"" % shlex.quote(line))
        done = self.expect(r"(?m)^DONE ([0-9]+)$")
        said = KERNEL_LINE.sub("", self.text[begin:self.seen - len(done.group())])
        return said.strip("\n"), int(done.group(1))

    def checked(self, line, capture=False):
        """Run a line that must succeed. Capture its reply when asked."""
        said, status = read_reply(self, line) if capture else self.do(line)
        if status:
            raise Failed("%s: status %d: %s" % (line, status, said[-1500:]))
        return said

    def user(self, name, line, capture=False):
        """Run a line in a login shell of the account `name`, its errors
        with its output; returns both and the status. Capture the reply when
        asked."""
        command = "runuser -l %s -c %s 2>&1" % (name, shlex.quote(line))
        return read_reply(self, command) if capture else self.do(command)

    def as_user(self, name, line, capture=False):
        """Run a line as `name` that must succeed. Capture its reply when asked."""
        said, status = self.user(name, line, capture=capture)
        if status:
            raise Failed("%s: %s: status %d: %s" % (name, line, status, said[-1500:]))
        return said

    def reboot(self):
        """Restart the machine as root would, and log in again."""
        self.type("systemctl reboot")
        self.ended()
        self.seen = len(self.text)
        self.start()
        self.login()

    def ended(self):
        """Wait until the machine has switched itself off."""
        while self.qemu.poll() is None:
            if self.stuck():
                raise self.gave_up("the power went off")
            time.sleep(0.05)

    def cut(self):
        """Take the power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()

    def close(self):
        """Take the power away and stop the caches."""
        self.cut()
        self.cache.stop()
        self.unsigned.stop()


def want(said, expected, what):
    """Fail unless the regular expression `expected` is in `said`."""
    if not re.search(expected, said):
        raise Failed("%s: no '%s' in: %s" % (what, expected, said[-1500:]))


# What nix-store --verify says of a store that holds together.
VERIFIED = ("reading the Nix store...", "checking path existence...")


def sound(m, *paths):
    """The store and its database hold together: every path the database has
    is there with the references it records, the files of `paths` have the
    hash it records, and SQLite finds the database whole."""
    said = m.checked("nix-store --verify", capture=True)
    if [line for line in said.splitlines() if line not in VERIFIED]:
        raise Failed("nix-store --verify: " + said[-1500:])
    if paths:
        m.checked("nix-store --verify-path " + " ".join(paths))
    said = m.checked("sqlite3 -list -noheader /nix/var/nix/db/db.sqlite 'pragma integrity_check'",
                     capture=True)
    if said.strip() != "ok":
        raise Failed("the database: " + said[-1500:])


def case_access(m):
    """The daemon takes the accounts of people and root alone, by the uid the
    socket gives, and keeps its settings, its caches and its signatures
    from them."""
    m.start()
    m.login()
    said, status = m.do("runuser -u outsider -- env HOME=/tmp nix store info --store daemon 2>&1")
    if status == 0:
        raise Failed("the system account outsider reached the daemon: " + said)
    want(m.checked("journalctl -q -b -u nix-daemon.service -o cat"),
         "user 'outsider' is not allowed to connect", "the daemon's journal")
    want(m.as_user("test", "nix store info --store daemon"), r"(?m)^Trusted: 0$", "test")
    want(m.checked("nix store info --store daemon"), r"(?m)^Trusted: 1$", "root")

    # A cache with an unsigned path, which root names and an account asks
    # for, with settings the daemon must ignore.
    unsigned = m.made["served"][UNSIGNED]
    m.checked("printf 'substituters = http://10.0.2.2:%d http://10.0.2.2:%d\\n"
              "extra-trusted-public-keys = %s\\n' > /etc/nix/cache.conf && "
              "systemctl restart nix-daemon.service"
              % (m.cache.port, m.unsigned.port, m.made["public"]))
    said, status = m.user("test", "nix-store --realise %s --option require-sigs false "
                          "--option substituters http://10.0.2.2:%d" % (unsigned, m.unsigned.port))
    if status == 0:
        raise Failed("an unsigned path was installed: " + said)
    want(said, "ignoring the client-specified setting 'require-sigs'", "test's require-sigs")
    m.checked("! nix-store --check-validity %s" % unsigned)
    said, status = m.user("test", "nix-store --realise %s" % m.path("hello"))
    if status:
        raise Failed("a signed path: " + said)


def case_profiles(m):
    """Two accounts install the same package at once from the cache, each into
    its own profile, and one updates, returns, and removes a program the other
    keeps, with a restart of the machine in the middle."""
    m.start()
    m.login()
    hello = m.path("hello")
    m.checked("for u in test second; do (runuser -l $u -c 'nix profile add nixpkgs#hello' "
              "> /run/add-$u 2>&1; echo $? > /run/status-$u) & done; wait")
    for u in ("test", "second"):
        said = m.checked("cat /run/add-%s /run/status-%s" % (u, u), capture=True)
        if not said.endswith("\n0"):
            raise Failed("%s's install: %s" % (u, said))
        want(m.as_user(u, "hello"), "Hello, world!", u + "'s hello")
        want(m.as_user(u, "readlink -f $(command -v hello)"), re.escape(hello), u + "'s hello")
    fetched = [a for a in m.cache.archives()
               if a in m.made["archives"].get(os.path.basename(hello), [])]
    if len(fetched) != 1:
        raise Failed("hello's archive was fetched %d times" % len(fetched))

    m.as_user("test", "nix registry add catalogue path:$(readlink -f /etc/rach2-test/catalogue-1) && "
              "nix profile add catalogue#greet")
    want(m.as_user("test", "greet", capture=True), "^greet 1$", "the first catalogue")
    m.as_user("test", "nix registry add catalogue path:$(readlink -f /etc/rach2-test/catalogue-2) && "
              "nix profile upgrade greet")
    want(m.as_user("test", "greet", capture=True), "^greet 2$", "the upgrade")
    said, status = m.user("second", "command -v greet")
    if status == 0:
        raise Failed("second has test's greet: " + said)

    m.reboot()
    want(m.as_user("test", "greet", capture=True), "^greet 2$", "the upgrade after the restart")
    m.as_user("test", "nix profile rollback")
    want(m.as_user("test", "greet", capture=True), "^greet 1$", "the rollback")
    m.as_user("second", "nix registry add catalogue path:$(readlink -f /etc/rach2-test/catalogue-2) && "
              "nix profile add catalogue#greet")
    want(m.as_user("second", "greet", capture=True), "^greet 2$", "second's greet")
    m.as_user("test", "nix profile remove greet")
    said, status = m.user("test", "command -v greet")
    if status == 0:
        raise Failed("test's greet is still there: " + said)
    want(m.as_user("second", "greet", capture=True), "^greet 2$", "second's greet after test's removal")
    want(m.as_user("test", "nix profile history"), "greet", "test's history")
    sound(m, hello, m.path("greet-1"), m.path("greet-2"))


def case_restart(m):
    """The daemon restarts while two accounts fetch the same package: what
    they install afterwards is whole, and so are the store and its
    database."""
    m.start()
    m.login()
    bc = m.path("bc")
    m.cache.hold(os.path.basename(bc))
    m.checked("for u in test second; do (runuser -l $u -c 'nix profile add %s' "
              "> /run/add-$u 2>&1; echo $? > /run/status-$u) & done" % bc)
    if not m.cache.held.wait(SILENCE):
        raise Failed("bc's archive was not asked for")
    m.checked("systemctl restart nix-daemon.service")
    m.cache.let_go()
    m.checked("wait")
    for u in ("test", "second"):
        said = m.checked("cat /run/add-%s /run/status-%s" % (u, u), capture=True)
        if not said.endswith("\n0"):
            m.as_user(u, "nix profile add %s" % bc)
        want(m.as_user(u, "echo 6*7 | bc", capture=True), "^42$", u + "'s bc")
    sound(m, bc)


def case_interrupt(m):
    """An install stops in the middle of an archive, once by the end of the
    daemon's process that fetches it and once by Ctrl-C to the client: the
    path is not installed half, the profile and the store stay whole, and
    the next install of it goes in."""
    m.start()
    m.login()
    tree = m.path("tree")
    for stop in ("pkill -KILL -P $(systemctl show -P MainPID nix-daemon.service)",
                 "pkill -INT -u test -x nix"):
        m.cache.hold(os.path.basename(tree))
        m.checked("(runuser -l test -c 'nix profile add %s' > /run/add 2>&1; "
                  "echo $? > /run/status) &" % tree)
        if not m.cache.held.wait(SILENCE):
            raise Failed("tree's archive was not asked for")
        m.checked(stop)
        m.cache.let_go()
        m.do("wait")
        said = m.checked("cat /run/add /run/status", capture=True)
        if said.endswith("\n0"):
            raise Failed("%s: the install went on: %s" % (stop, said))
        m.checked("! nix-store --check-validity %s 2>/dev/null" % tree)
        said, status = m.user("test", "command -v tree")
        if status == 0:
            raise Failed("%s: tree is in the profile: %s" % (stop, said))
        sound(m)
    m.as_user("test", "nix profile add %s" % tree)
    want(m.as_user("test", "tree -d /etc/rach2-test"), "catalogue-1", "tree")
    sound(m, tree)


# Processes of test's that keep packages in use, each in another way, and the
# root the collector must see for each.
HOLDERS = (
    ("bc", "sleep 100000 | {bc}/bin/bc -q", "exe"),
    ("libev", "LD_PRELOAD={libev}/lib/libev.so.4 sleep 100000", "maps"),
    ("figlet", "sleep 100000 3< {figlet}/share/figlet/standard.flf", "fd/3"),
    ("tree", "env RACH2_HOLD={tree}/bin sleep 100000", "environ"),
    ("hello", "cd {hello}/share && exec sleep 100000", "cwd"),
)


def case_collect(m):
    """The collector keeps what running programs use: their executables,
    mapped libraries, open files, environments and directories, and the
    running system; it takes the rest, and those once the programs end."""
    m.start()
    m.login()
    paths = {name: m.path(name) for name in ("bc", "libev", "figlet", "tree", "hello",
                                             "greet-1")}
    m.as_user("test", "nix profile add " + " ".join(paths.values()))
    for name, line, _ in HOLDERS:
        m.checked("runuser -u test -- setsid -f sh -c %s < /dev/null > /dev/null 2>&1"
                  % shlex.quote(line.format(**paths)))
    m.checked("(for i in $(seq 100); do [ $(pgrep -c -u test -x sleep) -ge 5 ] && "
              "pgrep -u test -x bc > /dev/null && exit 0; sleep 0.1; done; exit 1)")
    m.as_user("test", "nix profile remove --all && nix profile wipe-history")

    roots = m.checked("nix-store --gc --print-roots")
    for name, _, kind in HOLDERS:
        want(roots, r'(?m)^"?/proc/[0-9]+/%s"? -> %s$' % (re.escape(kind), re.escape(paths[name])),
             "the roots of " + name)
    # An account collects through the daemon, root in the store itself.
    for who in ("second", "root"):
        said = (m.checked("nix-collect-garbage 2>&1") if who == "root"
                else m.as_user(who, "nix-collect-garbage"))
        want(said, r"store paths deleted", "the collection of " + who)
        for name in paths:
            if name == "greet-1":
                m.checked("! test -e %s" % paths[name])
            else:
                m.checked("nix-store --verify-path %s" % paths[name])
    m.checked("[ $(pgrep -c -u test -x sleep) -ge 5 ] && pgrep -u test -x bc > /dev/null")
    m.checked("nix-store --verify-path $(nix-store -qR /run/current-system)")
    m.checked("systemctl is-system-running")
    want(m.as_user("second", "echo ok", capture=True), "^ok$", "a login after the collection")

    m.checked("pkill -u test -x sleep; (for i in $(seq 100); do "
              "pgrep -u test -x bc > /dev/null || exit 0; sleep 0.1; done; exit 1)")
    m.checked("nix-collect-garbage > /dev/null 2>&1")
    for name in paths:
        m.checked("! test -e %s" % paths[name])
    sound(m)


def case_busy(m):
    """The collector runs while an install fetches: it takes neither the path
    being fetched nor waits for it, and the install ends whole."""
    m.start()
    m.login()
    figlet = m.path("figlet")
    m.cache.hold(os.path.basename(figlet))
    m.checked("(runuser -l test -c 'nix profile add %s' > /run/add 2>&1; echo $? > /run/status) &"
              % figlet)
    if not m.cache.held.wait(SILENCE):
        raise Failed("figlet's archive was not asked for")
    said = m.checked("nix-collect-garbage 2>&1")
    want(said, r"store paths deleted", "the collection")
    # The install still waits for the rest of the archive.
    said, status = m.do("cat /run/status")
    if status == 0:
        raise Failed("the install ended before its archive was let go: " + said)
    m.cache.let_go()
    m.checked("wait; cat /run/status | grep -qx 0 || { cat /run/add; false; }")
    want(m.as_user("test", "figlet -f standard rach2"), r"_", "figlet")
    sound(m, figlet)


def report(said):
    """The probe's report as a mapping of each word to its values."""
    facts = {}
    for line in said.splitlines():
        word, _, value = line.partition(" ")
        facts.setdefault(word, []).append(" ".join(value.split()))
    return facts


def build(m, attr, *options):
    """Build the sandbox's derivation `attr` as test, anew; returns what Nix
    said and its status."""
    tag = "%s-%d" % (attr, time.monotonic_ns())
    return m.user("test", "nix-build /etc/rach2-test/sandbox.nix -A %s --argstr tag %s "
                  "--argstr cache http://10.0.2.2:%d --no-out-link %s"
                  % (attr, tag, m.cache.port, " ".join(options)))


def built_path(said):
    """Return the last complete store path printed by a build."""
    paths = re.findall(r"(?m)^/nix/store/[0-9a-z]{32}-[^/\s]+$", said)
    if not paths:
        raise Failed("the build gave no store path: " + said[-1500:])
    return paths[-1]


def probe(m, attr, *options):
    """Build `attr` and return its report, after checking what holds for
    every build in its sandbox."""
    said, status = build(m, attr, *options)
    if status:
        raise Failed("%s: status %d: %s" % (attr, status, said[-1500:]))
    out = built_path(said)
    facts = report(m.checked("cat %s/report" % shlex.quote(out), capture=True))
    for word, value in (("host", ["localhost"]), ("links", ["lo"]), ("network", ["none"]),
                        ("end", [""])):
        if facts.get(word) != value:
            raise Failed("%s: %s is %s" % (attr, word, facts.get(word)))
    if "sees" in facts:
        raise Failed("%s: the build sees %s" % (attr, ", ".join(facts["sees"])))
    mounts = {line.split()[0] for line in facts.get("mount", [])}
    for point in ("/", "/proc", "/dev/pts", "/dev/shm", "/nix/store", "/build"):
        if point not in mounts and not (point == "/build" and "/tmp" in mounts):
            raise Failed("%s: no %s among the mounts %s" % (attr, point, sorted(mounts)))
    for word in ("output", "pty"):
        if not re.fullmatch(r"/dev/pts/[0-9]+", (facts.get(word) or [""])[0]):
            raise Failed("%s: %s is no terminal of its own: %s" % (attr, word, facts.get(word)))
    return facts


def clean(m):
    """No build has left a process, a mount, a build directory or a group of
    the control tree behind."""
    m.checked("! pgrep -f '^sleep 1000$'")
    m.checked("! ps -eo uid= | awk '$1 >= 872415232' | grep -q .")
    m.checked("! grep -e '[.]chroot' -e /nix/var/nix/builds /proc/1/mountinfo")
    said = m.checked("for p in /nix/var/nix/builds/* /tmp/nix-build-* "
                     "/sys/fs/cgroup/system.slice/nix-daemon.service/nix-build-*; do "
                     "if [ -e \"$p\" ] || [ -L \"$p\" ]; then echo \"LEFT $p\"; fi; done")
    left = re.findall(r"(?m)^LEFT (.*)$", said)
    if left:
        raise Failed("the builds left %s" % ", ".join(left))


def mapped(attr, facts, inside, count):
    """Fail unless the build `attr` maps the user and the group `inside`,
    each an ID of its namespace, and `count` IDs from one start in the
    daemon's range for both, and runs in a control group of its own, which
    its cgroup namespace shows as its root; returns that start."""
    maps = []
    for word, first in zip(("uid_map", "gid_map"), inside):
        lines = facts.get(word) or []
        fields = lines[0].split() if len(lines) == 1 else []
        if len(fields) != 3 or not all(f.isdigit() for f in fields) \
                or int(fields[0]) != first or int(fields[2]) != count \
                or int(fields[1]) < 872415232 or (int(fields[1]) - 872415232) % 65536:
            raise Failed("%s: %s is %s" % (attr, word, lines))
        maps.append(int(fields[1]))
    if maps[0] != maps[1]:
        raise Failed("%s: the users start at %d and the groups at %d" % (attr, maps[0], maps[1]))
    if facts.get("cgroup") != ["0::/"]:
        raise Failed("%s: the control group is %s" % (attr, facts.get("cgroup")))
    return maps[0]


def case_sandbox(m):
    """A build that no cache has runs in a sandbox of its own, whatever it or
    the account asks: one ID mapped, a terminal of its own, no network,
    nothing of the machine's but the store; and leaves nothing behind."""
    m.start()
    m.login()
    facts = probe(m, "one")
    if facts["uid"] != ["1000"] or facts["gid"] != ["100"] or facts["setgroups"] != ["deny"]:
        raise Failed("one: %s" % facts)
    mapped("one", facts, (1000, 100), 1)
    probe(m, "local")
    mapped("one without its sandbox", probe(m, "one", "--option", "sandbox", "false"),
           (1000, 100), 1)
    said, status = build(m, "unsandboxed")
    if status == 0:
        raise Failed("a build without its sandbox ran: " + said)
    want(said, "__noChroot", "the unsandboxed build")
    said, status = build(m, "unsandboxed", "--option", "sandbox", "relaxed")
    if status == 0:
        raise Failed("an account relaxed the sandbox: " + said)
    said, status = build(m, "failing")
    if status == 0:
        raise Failed("the failing build passed: " + said)
    m.checked("for a in one local; do (runuser -l test -c 'nix-build /etc/rach2-test/sandbox.nix "
              "-A '$a' --argstr tag '$a'-twice-$$ --no-out-link' > /run/build-$a 2>&1; "
              "echo $? > /run/status-$a) & done; wait; grep -x 0 /run/status-one /run/status-local "
              "| wc -l | grep -qx 2 || { cat /run/build-*; false; }")
    clean(m)


def case_many(m):
    """A build that asks for a range of IDs is root in its namespace, with the
    range mapped, groups it may set, a group of the control tree and a sysfs
    of its own, and leaves nothing behind."""
    m.start()
    m.login()
    facts = probe(m, "many")
    if facts["uid"] != ["0"] or facts["gid"] != ["0"] or facts["setgroups"] != ["allow"] \
            or mapped("many", facts, (0, 0), 65536) != 872415232:
        raise Failed("many: %s" % facts)
    if "/sys" not in {line.split()[0] for line in facts["mount"]}:
        raise Failed("many: no sysfs of its own")
    clean(m)


def case_cc(m):
    """A C program is built by the standard environment, which the cache
    gives, in the sandbox."""
    m.start()
    m.login()
    said, status = build(m, "cc")
    if status:
        raise Failed("cc: status %d: %s" % (status, said[-1500:]))
    want(m.checked("cat %s/report" % shlex.quote(built_path(said)), capture=True),
         "^status 42$", "cc")


def case_space(m):
    """An installation or an update that would not leave the volume its
    reserve is refused before anything is downloaded, with the volume, what
    is needed and what is free; one that fits goes in."""
    m.start()
    m.login()
    catalogue = "nix registry add catalogue path:$(readlink -f /etc/rach2-test/catalogue-%d)"
    m.as_user("test", catalogue % 1 + " && rach2-profile add catalogue#greet")
    want(m.as_user("test", "greet", capture=True), "^greet 1$", "the first catalogue")
    m.as_user("test", catalogue % 2)
    asked = len(m.cache.asked)
    for what in ("add nixpkgs#figlet", "add " + m.path("tree"), "upgrade greet"):
        said, status = m.user("test", "rach2-profile -r 1000000 " + what)
        if status != 1:
            raise Failed("%s: status %d: %s" % (what, status, said[-1500:]))
        want(said, r"space: /\S*: needs [0-9]+ MiB and a reserve of 1000000, [0-9]+ MiB free"
             r"; [0-9]+ files, [0-9]+ free: refused", what)
    if [a for a in m.cache.asked[asked:] if "/nar/" in a]:
        raise Failed("a refused install downloaded %s" % m.cache.asked[asked:])
    want(m.as_user("test", "greet", capture=True), "^greet 1$", "greet after the refused update")
    m.as_user("test", "rach2-profile upgrade --all")
    want(m.as_user("test", "greet", capture=True), "^greet 2$", "the update")
    want(m.as_user("test", "rach2-profile check nixpkgs#figlet"),
         r"(?m)MiB free; [0-9]+ files, [0-9]+ free$", "the check")
    m.as_user("test", "rach2-profile add nixpkgs#figlet")
    want(m.as_user("test", "figlet -f standard rach2"), r"_", "figlet")


def case_outer(m):
    """On the testing host, whose Nix store is in WSL's disk, an install is
    refused when the Windows volume that holds that disk would be left less
    than the reserve, and the check names that volume. Nothing boots."""
    outer = os.environ.get("RACH2_OUTER", "/mnt/d")
    if not os.path.isdir(outer):
        raise Failed("no outer volume %s; RACH2_OUTER names another" % outer)
    # Nix refuses a store below a symbolic link, as `build` is when in memory.
    root = os.path.join(os.path.realpath(m.work), "root")
    os.makedirs(root)
    space = ("sh", os.path.join(REPO, "tools/nix/space.sh"), "-u",
             "http://127.0.0.1:%d" % m.cache.port, "-R", root, "-o", outer)
    said = run(*space, "-r", "1", m.path("hello"))
    want(said, r"space: %s: needs [0-9]+ MiB and a reserve of 1, [0-9]+ MiB free\n"
         % re.escape(outer), "the outer volume")
    free = os.statvfs(outer)
    reserve = str(free.f_bavail * free.f_frsize // 1048576 + 1)
    done = subprocess.run(space + ("-r", reserve, m.path("hello")), stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, check=False)
    said = done.stdout.decode(errors="replace")
    if done.returncode != 1:
        raise Failed("a reserve beyond %s: status %d: %s" % (outer, done.returncode, said))
    want(said, r"space: %s: needs [0-9]+ MiB and a reserve of %s, [0-9]+ MiB free: refused"
         % (re.escape(outer), reserve), "the outer volume")
    if [a for a in m.cache.asked if "/nar/" in a]:
        raise Failed("a refused install downloaded %s" % m.cache.asked)


def case_shell(m):
    """Runs the lines of standard input as root."""
    m.start()
    m.login()
    print("cache: http://10.0.2.2:%d, unsigned: http://10.0.2.2:%d"
          % (m.cache.port, m.unsigned.port), flush=True)
    for line in sys.stdin:
        said, status = m.do(line.rstrip("\n"))
        print("$ %s%s\n[%d]" % (line, said, status), flush=True)


def digest(files):
    """A digest of the contents of `files`."""
    return run("sh", "-c", 'cat "$@" | cksum', "-", *files).strip()


def prepare(top):
    """Build what the cases start from in `top`, unless it holds that
    already."""
    top = os.path.abspath(top)
    os.makedirs(top, exist_ok=True)
    nix_file = os.path.join(HERE, "default.nix")
    system = run("nix-build", nix_file, "-A", "system", "-o",
                 os.path.join(top, "system")).split()[-1]
    served = {}
    for name in SERVED + (UNSIGNED,):
        served[name] = run("nix-build", nix_file, "-A", "served." + name, "-o",
                           os.path.join(top, "served-" + name)).split()[-1]
    made = {"system": system, "served": served, "inputs": digest(INPUTS)}
    record = os.path.join(top, RECORD)
    try:
        with open(record, encoding="utf-8") as f:
            old = json.load(f)
        if all(old.get(k) == v for k, v in made.items()) and \
                os.path.exists(os.path.join(top, "nix.disk")):
            print("nix: %s: up to date" % top)
            return 0
    except (FileNotFoundError, ValueError):
        pass
    if os.path.exists(record):
        os.unlink(record)

    have = set(run("nix-store", "-qR", system).split())
    inside = [name for name, path in served.items() if path in have]
    if inside:
        raise Failed("the system already has %s" % ", ".join(inside))
    for name in ("cache", "unsigned"):
        shutil.rmtree(os.path.join(top, name), ignore_errors=True)
    key = os.path.join(top, "cache.secret")
    try:
        with open(key, "w", encoding="ascii") as f:
            f.write(run(*NIX, "key", "generate-secret", "--key-name", "rach2-packages-1"))
        with open(key, "rb") as f:
            made["public"] = run(*NIX, "key", "convert-secret-to-public", stdin=f).strip()
        run(*NIX, "copy", "--to", "file://%s?compression=zstd&write-nar-listing=true&"
            "secret-key=%s" % (os.path.join(top, "cache"), key),
            *[served[name] for name in SERVED])
    finally:
        os.unlink(key)
    # The unsigned path, with only what the system lacks of it.
    run(*NIX, "copy", "--to", "file://%s?compression=zstd" % os.path.join(top, "unsigned"),
        served[UNSIGNED])
    for f in Path(top, "unsigned").glob("*.narinfo"):
        text = f.read_text(encoding="ascii")
        f.write_text(re.sub(r"(?m)^Sig: .*\n", "", text), encoding="ascii")
    # Each path's archive, by its base name, so that a case can count its
    # fetches.
    archives = {}
    for f in Path(top, "cache").glob("*.narinfo"):
        text = f.read_text(encoding="ascii")
        name = re.search(r"(?m)^StorePath: /nix/store/(.*)$", text).group(1)
        archives[name] = ["/" + re.search(r"(?m)^URL: (.*)$", text).group(1)]
    made["archives"] = archives
    run("sh", MKDISK, NIX_INIT, system, os.path.join(top, "nix.disk"))
    with open(record + ".new", "w", encoding="utf-8") as f:
        json.dump(made, f, indent=1)
    os.rename(record + ".new", record)
    print("nix: %s: prepared" % top)
    return 0


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    if args[:1] == ["--list"]:
        for name, f in cases.items():
            print("%s: %s" % (name, " ".join(f.__doc__.split())))
        return 0
    if args[:1] == ["--prepare"] and len(args) == 2:
        try:
            return prepare(args[1])
        except Failed as e:
            print("nix: prepare: %s" % e, file=sys.stderr)
            return 1
    keep = "--keep" in args
    if "--patient" in args:
        Machine.silence = None
    args = [a for a in args if a not in ("--keep", "--patient")]
    if not args or [a for a in args[1:] if a not in cases]:
        print("usage: check.py [--keep] [--patient] DIR [CASE ...]", file=sys.stderr)
        return 2
    top = os.path.abspath(args[0])
    try:
        with open(os.path.join(top, RECORD), encoding="utf-8") as f:
            made = json.load(f)
    except FileNotFoundError:
        print("nix: %s: not prepared; check.py --prepare %s" % (top, top), file=sys.stderr)
        return 2
    for f in (KERNEL, PASSWORD):
        if not os.path.exists(f):
            print("nix: %s: not built" % f, file=sys.stderr)
            return 2
    status = 0
    for name in args[1:] or [c for c in cases if c != "shell"]:
        work = tempfile.mkdtemp(prefix="rach2-nix.", dir=os.environ.get("TMPDIR"))
        why = None
        m = None
        try:
            m = Machine(work, top, made)
            cases[name](m)
        except Failed as e:
            why = str(e)
        except Exception:
            why = "an error of this program"
            print("check: %s: %s (%s)" % (name, why, work), flush=True)
            raise
        finally:
            if m:
                m.close()
            if not why and not keep:
                # A store that a case made under it has read-only directories.
                subprocess.run(["chmod", "-R", "u+w", work], check=False)
                shutil.rmtree(work)
        if why:
            status = 1
            print("nix: %s: fail: %s (%s)" % (name, why, work), flush=True)
        else:
            print("nix: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
