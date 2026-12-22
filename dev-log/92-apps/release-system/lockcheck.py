#!/usr/bin/env python3
"""lockcheck.py: lock a remote desktop on a machine that runs a LENOVO system,
and see what a client of another size gets.

Usage: python3 -I dev-log/92-apps/release-system/lockcheck.py --lenovo DIR
       python3 -I dev-log/92-apps/release-system/lockcheck.py DIR PROBE \\
           SSH-ARGUMENT...

With --lenovo the machine is the LENOVO, by the address and the key that
tools/flow/lenovo_lock.sh reads: the check makes the client, takes the LENOVO's
lock for CARD, and ends unless KERNEL and SYSTEM run there. Otherwise PROBE is
the client, rdp-probe, and SSH-ARGUMENTs are ssh(1)'s for a login as root:
options, then root@MACHINE. DIR is a new directory of this host for the
pictures, the client's output and the listener's log.

The machine gets an account of its own for the check, `test`, and a second
listener with the installed one's program and options on its loopback, made and
removed by lockguard.sh beside this file through tools/lenovo/memaccept's
target.sh, so that /var/lib/rdp and every other account stay as they are. The
remote desktop has a screen of its own: the machine's shows nothing of it, and
the check plays no sound. The account's two passwords are made for one run and
go to the machine through ssh alone. The client writes what it types, so its
output is kept without that, and the check ends by looking for both passwords in
DIR. While a client types, they are in its arguments on this host.

The steps, each with a picture in DIR:

  1  a client of 1366x768 signs in and sees the desktop;
  2  the saver's own command locks it, and that client sees it go black;
  3  it leaves, and one of 1280x720 sees the prompt within 3 s of its start,
     with no key pressed;
  4  one of 1600x900 sees it as fast, types a wrong password and is refused;
  5  one of 1366x768 types the right one and sees the desktop;
  6  the saver is the process that it was in step 2.

The session then ends with the account. The check stops at once when somebody
signs in on the machine or uses its keyboard or pointer, when it gets a signal,
and after LIMIT seconds. When it is killed or its connection is lost,
lockguard.sh cleans up by itself.

Status 0 when all is as it should be; 1 when a step failed, with the machine as
it was; 2 for a wrong usage; 3 when the check was stopped; 4 when it did not
start; 5 when something of it is left on the machine. The LENOVO's lock stays
taken after 3 and 5, for whoever looks at the machine next.
"""

import hashlib
import os
from pathlib import Path
import re
import secrets
import select
import shlex
import signal
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tests/system/rdp/clients"))
import check  # noqa: E402  pylint: disable=wrong-import-position
import lock  # noqa: E402  pylint: disable=wrong-import-position
from sessions import Desk  # noqa: E402  pylint: disable=wrong-import-position

CARD = "#6807"
KERNEL = "fb5712b9756a589d3d2264204f72eca4610df93f3a139f1b35254cc45811dbb9"
SYSTEM = "/nix/store/hvzy0x0dhl5c0nfddsg7p7gfcgvacc1k-nixos-system-rach2-27.05pre-git"
TARGET = ROOT / "tools/lenovo/memaccept/target.sh"
# What the check has on the machine, and its listener's port there.
PLACE, PORT, USER = "/data/trial/lockcheck", 3390, "test"
# Seconds: the whole check here, the machine's half, which ends by itself some
# time later, a client, the first one, whose desktop starts, and the most from a
# client's start to the prompt.
LIMIT, GUARD_LIMIT, VISIT_LIMIT, FIRST_LIMIT, PROMPT_LIMIT = 200, 230, 30, 90, 3.0
BEGIN = time.monotonic()


class Stopped(Exception):
    """The check has to end now."""


def say(what):
    """Print a line with the seconds since the start."""
    print("lockcheck: %3d s: %s" % (time.monotonic() - BEGIN, what), flush=True)


def png(ppm):
    """Put a PNG file in the place of a picture that rdp-probe saved."""
    data = ppm.read_bytes()
    head = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    width, height = int(head[1]), int(head[2])
    lines = b"".join(b"\0" + data[at:at + 3 * width] for at in
                     range(head.end(), head.end() + 3 * width * height, 3 * width))
    out = b"\x89PNG\r\n\x1a\n"
    for kind, body in ((b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)),
                       (b"IDAT", zlib.compress(lines)), (b"IEND", b"")):
        out += struct.pack(">I", len(body)) + kind + body
        out += struct.pack(">I", zlib.crc32(kind + body))
    ppm.with_suffix(".png").write_bytes(out)
    ppm.unlink()


class Remote(check.Guest):
    """A machine that somebody else started, reached by `ssh` arguments."""

    def __init__(self, probe, state, target):
        super().__init__(probe, state)
        self.target = target
        self.password = secrets.token_hex(12)
        self.own = secrets.token_hex(12)
        self.why = None  # why the machine's half ended the check, or refused it
        self.left = []
        self.ready = threading.Event()  # the listener runs, or never will
        self.ended = False  # the machine's half is over
        self.fingerprint = None  # the listener's certificate, once it runs
        self.reader = None
        self.running = None  # the client that runs

    def open(self, kernel, system):
        """Start lockguard.sh over the connection that every other command and
        the client share, and wait until it has made the desktop's listener."""
        ssh = ["ssh", "-F", "none", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
               "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
               "-o", "LogLevel=ERROR", "-o", "ServerAliveInterval=5",
               "-o", "ServerAliveCountMax=6", "-S", "./ssh"]
        self.ssh = [*ssh, *self.target]
        guard = shlex.join(["sh", "-c", (HERE / "lockguard.sh").read_text(), "lockguard.sh",
                            PLACE, USER, str(PORT), str(GUARD_LIMIT), kernel, system])
        self.master = subprocess.Popen(
            [*ssh, "-M", "-o", "ExitOnForwardFailure=yes",
             "-L", f"127.0.0.1:{self.port}:127.0.0.1:{PORT}", *self.target, guard],
            cwd=self.state, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.reader = threading.Thread(target=self.listen, daemon=True)
        self.reader.start()
        try:
            self.master.stdin.write(TARGET.read_text() + "end of target.sh\n"
                                    f"{self.password}\n{self.own}\n")
            self.master.stdin.flush()
        except BrokenPipeError:
            pass
        self.ready.wait()
        if self.why or self.ended:
            raise Stopped(self.why or "the machine's half did not start")
        self.certificate()
        self.install_as()

    def listen(self):
        """Take in what lockguard.sh says, on a thread of its own, and stop the
        check when it says so or when it ends."""
        with (self.state / "rdpd.log").open("w") as log:
            for line in self.master.stdout:
                kind, _, text = line.rstrip("\n").partition(": ")
                if kind == "rdpd":
                    log.write(text + "\n")
                elif kind == "ready":
                    self.ready.set()
                elif kind in ("stop", "refused"):
                    say(f"the machine's half: {kind}: {text}")
                    self.why = text
                    if self.ready.is_set():
                        signal.pthread_kill(threading.main_thread().ident, signal.SIGUSR1)
                else:
                    say(line.rstrip("\n").removeprefix("say: "))
                    if kind == "left":
                        self.left.append(text)
        self.ended = True
        self.ready.set()

    def certificate(self):
        """Read the fingerprint of the listener's certificate from the listener,
        since its file is in /var/lib/rdp: a client's first packet asks for
        TLS, and the certificate comes in the handshake."""
        with socket.create_connection(("127.0.0.1", self.port)) as line:
            line.sendall(bytes.fromhex("030000130ee000000000000100080003000000"))
            line.recv(19, socket.MSG_WAITALL)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            with context.wrap_socket(line) as tls:
                self.fingerprint = hashlib.sha256(tls.getpeercert(True)).hexdigest()

    def end_client(self):
        """Kill the client that runs, with the commands that it serves."""
        if self.running is not None and self.running.poll() is None:
            os.killpg(self.running.pid, signal.SIGKILL)

    def said(self):
        """The lines of the client's output, to its end. A command that it serves
        has given its output to the shared ssh, which may keep it open for longer
        than the client lives."""
        source, rest = self.running.stderr.fileno(), b""
        while True:
            if select.select([source], [], [], 0.2)[0]:
                data = os.read(source, 65536)
                if not data:
                    return
                *lines, rest = (rest + data).split(b"\n")
                yield from (line.decode(errors="replace") for line in lines)
            elif self.running.poll() is not None:
                return

    def visit(self, size, *commands, limit=VISIT_LIMIT):
        """Run a client of that size for at most `limit` seconds, and return
        those from its start to its first `save`, which comes once the checks
        before it have passed. Its output is kept without what it typed and
        without the machine's name."""
        begin, saved, last, count = time.monotonic(), None, "it did not connect", 0
        args = [str(self.probe)]
        for command in commands:
            args += ["-e", command]
        self.running = subprocess.Popen(
            [*args, "--", f"/v:127.0.0.1:{self.port}", f"/u:{USER}", "/sec:nla",
             f"/cert:fingerprint:sha256:{self.fingerprint}", f"/size:{size}", "/kbd:unicode",
             "/from-stdin:force"], cwd=self.state, stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            env={"PATH": "/usr/bin:/bin", "HOME": str(self.state)}, start_new_session=True)
        clock = threading.Timer(limit, self.end_client)
        clock.daemon = True
        clock.start()
        self.running.stdin.write(self.password.encode() + b"\n")
        self.running.stdin.close()
        with (self.state / "client.log").open("a") as log:
            log.write(f"a client of {size}\n")
            for line in self.said():
                after = time.monotonic() - begin
                line = re.sub(r"^(rdp-probe: unicode) .*", r"\1 ...", line)
                line = line.replace(shlex.join(self.ssh), "MACHINE")
                log.write(f"{after:7.2f} {line}\n")
                if line.startswith("rdp-probe: "):
                    last = line.removeprefix("rdp-probe: ")
                    count += last.split()[0] not in ("connected", "fail:")
                    if saved is None and last.startswith("save "):
                        saved = after
        status = self.running.wait()
        clock.cancel()
        self.running = None
        for picture in self.state.glob("*.ppm"):
            png(picture)
        if status == -signal.SIGKILL:
            raise RuntimeError(f"the client of {size} was not done after {limit} s, at its command "
                               f"{count} of {len(commands)}: {last[:100]}")
        if status:
            raise RuntimeError(f"the client of {size} ended with {status} at its command {count} "
                               f"of {len(commands)}: {last[:100]}")
        return saved

    def close(self):
        """End the client and then the machine's half, which removes all that
        the check made; returns whether it said that nothing is left."""
        self.end_client()
        if self.master is None:
            return True
        try:
            self.master.stdin.close()
        except BrokenPipeError:
            pass
        try:
            status = self.master.wait(timeout=90)
        except subprocess.TimeoutExpired:
            self.master.kill()
            status = self.master.wait()
        self.reader.join(timeout=10)
        # A refusal has made nothing, and ssh's own 255 before `ready` is a
        # connection that was never made.
        return status in (0, 4) or (status == 255 and self.fingerprint is None)


def saver(desk):
    """The process of the desktop's saver, or nothing."""
    return desk.run(f"pgrep -u \"$(id -u)\" -f '{lock.DAEMON}' || :")


def at(size, across, down):
    """A pixel's place on a screen of that size, from the place's distance to
    the screen's middle, where the prompt is."""
    width, height = map(int, size.split("x"))
    return f"{width // 2 + across} {height // 2 + down}"


def steps(guest):
    """The check's steps, by their numbers and what each asks. The first ones'
    pixels are those of lock.py: the desktop, the black of the saver, and the
    prompt's background and its bar for a wrong password."""
    desk = Desk(guest, USER, guest.password)
    first, second, third = "1366x768", "1280x720", "1600x900"
    found = {}

    def sign_in_and_lock():
        # The session asks the saver to show the desktop for each new client,
        # so the lock waits until it has.
        guest.visit(first, "frame 30000", f"{lock.DESKTOP} 60000",
                    f"save {guest.state}/1-desktop.ppm", lock.served(desk, """
            until busctl --user --auto-start=no status org.xfce.ScreenSaver > /dev/null 2>&1 &&
                ! pgrep -u "$(id -u)" -f '[r]dp-xfce show' > /dev/null; do sleep 0.2; done
            xfce4-screensaver-command --lock > /dev/null
            until hidden; do sleep 0.2; done"""), "pixel 1300 300 000000 10000",
                    f"save {guest.state}/2-locked.ppm", limit=FIRST_LIMIT)
        found["saver"] = saver(desk)
        if not found["saver"] or not lock.active(desk):
            raise RuntimeError("the desktop is not locked once its client has left")
        say(f"1, 2: a client of {first} saw the desktop, and then black once the saver had "
            f"locked it; the saver is process {found['saver']}")

    def prompt(size, name, *more):
        took = guest.visit(size, "frame", f"pixel {at(size, 500, -100)} 0e495b",
                           f"save {guest.state}/{name}.ppm", *more)
        if not lock.active(desk):
            raise RuntimeError("the desktop is open")
        if took > PROMPT_LIMIT:
            raise RuntimeError(f"the prompt came {took:.1f} s after the client's start")
        return took

    def another_size():
        took = prompt(second, "3-prompt", lock.prompted(desk))
        say(f"3: a client of {second} saw the prompt {took:.1f} s after its start, with no key")

    def wrong():
        lock.dismiss(desk)
        took = prompt(third, "4-prompt", lock.prompted(desk),
                      f"unicode {secrets.token_hex(12)}", "unicode \r",
                      f"pixel {at(third, -143, 24)} b14d30", lock.refused(desk), "wait 3000",
                      lock.served(desk, "hidden"), f"save {guest.state}/4-refused.ppm")
        say(f"4: a client of {third} saw the prompt after {took:.1f} s, and its wrong password "
            "was refused")

    def right():
        lock.dismiss(desk)
        guest.visit(first, "frame", lock.PROMPT, lock.prompted(desk), f"unicode {guest.own}",
                    "unicode \r", lock.opened(desk), lock.DESKTOP,
                    f"save {guest.state}/5-open.ppm")
        if lock.active(desk):
            raise RuntimeError("the saver still hides the desktop")
        say(f"5: a client of {first} typed the right password and saw the desktop")

    def same_saver():
        now = saver(desk)
        if now != found["saver"]:
            raise RuntimeError(f"the saver was process {found['saver']} and is {now or 'gone'}")
        say(f"6: the saver is still process {now}")

    return (("1, 2: sign in and lock", sign_in_and_lock),
            ("3: a client of another size", another_size), ("4: a wrong password", wrong),
            ("5: the right password", right),
            ("6: the saver runs on", same_saver))


def look(guest):
    """After a failed step, keep a picture of what a new client sees."""
    if guest.fingerprint is None:
        return
    try:
        guest.visit("1366x768", "frame", "wait 3000", f"save {guest.state}/failed.ppm")
        say("failed.png is what a new client saw 3 s later")
    except (OSError, RuntimeError) as why:
        say(f"no picture of the failure: {why}")


def kept(guest):
    """The files of DIR that hold one of the passwords."""
    return [path.name for path in guest.state.rglob("*") if path.is_file()
            and any(word.encode() in path.read_bytes() for word in (guest.password, guest.own))]


def run(guest, kernel="-", system="-"):
    """Run the check on the machine and leave it as it was; returns the status."""
    def on_signal(number, _frame):
        """Stop at a signal, the machine's half's or the clock's among them."""
        raise Stopped({signal.SIGUSR1: guest.why, signal.SIGALRM: f"{LIMIT} seconds are over"}
                      .get(number, f"signal {number}"))

    signals = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGUSR1, signal.SIGALRM)
    for number in signals:
        signal.signal(number, on_signal)
    signal.alarm(LIMIT)
    status, step = 1, "0: the account and the listener"
    try:
        guest.open(kernel, system)
        for step, work in steps(guest):
            work()
        status = 0
    except Stopped as why:
        status = 3 if guest.fingerprint else 4
        print(f"lockcheck: stopped at step {step}: {why}", file=sys.stderr)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as why:
        if isinstance(why, subprocess.CalledProcessError):
            why = f"a command on the machine ended with {why.returncode}"
        print(f"lockcheck: fail: step {step}: {why}", file=sys.stderr)
        try:
            look(guest)
        except Stopped as again:
            print(f"lockcheck: stopped after the failure: {again}", file=sys.stderr)
            status = 3
    finally:
        for number in signals:
            signal.signal(number, signal.SIG_IGN)
        clean = guest.close()
    if found := kept(guest):
        print(f"lockcheck: fail: a password is in {' '.join(found)}", file=sys.stderr)
        status = status or 1
    if not clean:
        print(f"lockcheck: fail: left on the machine: {'; '.join(guest.left) or 'not known'}",
              file=sys.stderr)
        status = 5
    say("pass" if status == 0 else f"ends with {status}")
    return status


def lenovo(state):
    """Run the check on the LENOVO, under its lock."""
    where = subprocess.run(
        ["sh", "-c", '[ -n "${RACH2_MACHINE_ADDRESS:-}" ] || . "$HOME/.config/rach2/machine"\n'
         'printf "%s\\n" "${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}" '
         '"root@$RACH2_MACHINE_ADDRESS"'], stdout=subprocess.PIPE, text=True, check=True)
    key, machine = where.stdout.split()
    probe = subprocess.run(["nix-build", "--no-out-link", str(ROOT / "tools/lenovo/memaccept")],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, check=True)
    held = ["sh", str(ROOT / "tools/flow/lenovo_lock.sh")]
    if subprocess.run([*held, "take", CARD], check=False).returncode:
        return 4
    status = run(Remote(Path(probe.stdout.strip()) / "bin/rdp-probe", state, ["-i", key, machine]),
                 KERNEL, SYSTEM)
    if status in (3, 5):
        say(f"the LENOVO's lock stays taken for {CARD}")
    elif subprocess.run([*held, "free", CARD], check=False).returncode:
        say(f"the LENOVO's lock for {CARD} could not be freed")
    return status


def main(args):
    """Run the check as the usage says; returns the status."""
    on_lenovo = len(args) == 2 and args[0] == "--lenovo"
    if not on_lenovo and (len(args) < 3 or not args[-1].startswith("root@")):
        print("usage: lockcheck.py --lenovo DIR | DIR PROBE SSH-ARGUMENT...", file=sys.stderr)
        return 2
    state = Path(args[1 if on_lenovo else 0]).resolve()
    state.mkdir(mode=0o700, parents=True)
    if on_lenovo:
        return lenovo(state)
    return run(Remote(Path(args[1]).resolve(), state, args[2:]))


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
