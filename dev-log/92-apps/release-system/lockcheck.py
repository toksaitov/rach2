#!/usr/bin/env python3
"""lockcheck.py: lock a remote desktop on a machine that runs a LENOVO system,
and see what clients of other sizes get.

Usage: python3 -I dev-log/92-apps/release-system/lockcheck.py DIR PROBE \\
           SSH-ARGUMENT...

SSH-ARGUMENTs are ssh(1)'s for a login as root: options, then root@MACHINE.
PROBE is rdp-probe, which `make ARCH=x86_64 nix-rdp-check` puts in
build/nix/rdp, and DIR a new directory of this host for the pictures. The
machine gets an account of its own for the run, rdptest, and a second listener
with the installed one's program and options on its loopback, both made and
removed by tools/lenovo/memaccept/target.sh, so that /var/lib/rdp and every
other account stay as they are. The remote desktop has a screen of its own: the
machine's shows nothing of it, and the run plays no sound. With somebody signed
in it ends at once.

A client of 1366x768 opens the desktop, which is then locked by the saver's own
command. The checks are lock.py's of tests/system/rdp/clients: clients of
1280x720, of 1600x900 that becomes 1024x768, and of 800x1400 at twice the scale
must each see the prompt with no key pressed; the saver must be the same process
after them; a wrong password is refused, and the right one opens the desktop.

Status 0 when all is as it should be, 1 when not, 2 for a wrong usage.
"""

import hashlib
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tests/system/rdp/clients"))
import check  # noqa: E402  pylint: disable=wrong-import-position
import lock  # noqa: E402  pylint: disable=wrong-import-position
from sessions import Desk  # noqa: E402  pylint: disable=wrong-import-position

TARGET = ROOT / "tools/lenovo/memaccept/target.sh"
# What the run has on the machine, and its listener's port there.
PLACE, PORT = "/data/trial/lockcheck", 3390
USER, PASSWORD = check.USER, lock.PASSWORDS[check.USER]
SIZE = ("/size:1280x720", "/kbd:unicode")
BEGIN = time.monotonic()


def say(what):
    """Print a line with the seconds since the start."""
    print("lockcheck: %3d s: %s" % (time.monotonic() - BEGIN, what), flush=True)


class Remote(check.Guest):
    """A machine that somebody else started, reached by `ssh` arguments."""

    def __init__(self, probe, state, target):
        super().__init__(probe, state)
        self.target = target
        self.password = PASSWORD

    def open(self):
        """Open the shared connection, with the run's listener forwarded."""
        ssh = ["ssh", "-F", "none", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
               "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
               "-o", "LogLevel=ERROR", "-S", "./ssh"]
        self.ssh = [*ssh, *self.target]
        self.master = subprocess.Popen(
            [*ssh, "-MN", "-o", "ExitOnForwardFailure=yes", "-o", "PermitLocalCommand=yes",
             "-o", "LocalCommand=echo ready", "-L", f"127.0.0.1:{self.port}:127.0.0.1:{PORT}",
             *self.target], cwd=self.state, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            text=True)
        if self.master.stdout.readline().strip() != "ready":
            raise RuntimeError("no connection to the machine")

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

    def close(self):
        """End the shared connection."""
        if self.master is not None:
            self.master.terminate()
            self.master.wait()
            self.master = None

    def give(self, path, data):
        """Write a root's file of the machine."""
        subprocess.run([*self.ssh, f"umask 077; cat > {path}"], cwd=self.state, input=data,
                       check=True)

    def idle(self):
        """End unless nobody is signed in and nothing of an earlier run is
        there, which clean() would otherwise remove."""
        if self.command("loginctl list-sessions --no-legend --no-pager | "
                        "awk '$2 >= 1000 && $2 < 60000' | wc -l") != "0":
            raise RuntimeError("somebody is signed in")
        if self.command(f"id {USER} 2> /dev/null; ls -d {PLACE} 2> /dev/null; :"):
            raise RuntimeError(f"the machine has {USER} or {PLACE} already")

    def enrol(self):
        """Make the account and the listener."""
        self.command(f"mkdir -p {PLACE} && chmod 700 {PLACE}")
        self.give(f"{PLACE}/target.sh", TARGET.read_bytes())
        self.give(f"{PLACE}/password", (PASSWORD + "\n").encode())
        say(self.command(f"cd {PLACE} && sh target.sh {PLACE} enrol {USER} {PORT} < password"))
        # The desktop has the system's own settings of the saver, which target.sh
        # turns off.
        self.command(f"rm -f ~{USER}/.config/xfce4/xfconf/xfce-perchannel-xml/"
                     f"xfce4-screensaver.xml; chpasswd < /dev/stdin << 'E'\n{USER}:{PASSWORD}\nE")
        self.certificate()
        self.install_as()

    def clean(self):
        """Remove all that the run made on the machine."""
        said = subprocess.run([*self.ssh, f"rm -f /run/as; cp {PLACE}/target.sh /run/target.sh && "
                               f"sh /run/target.sh {PLACE} clean; rm -f /run/target.sh; "
                               f"! id {USER} 2> /dev/null && [ ! -e {PLACE} ]"], cwd=self.state,
                              stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False)
        for line in said.stdout.splitlines():
            say(line)
        if said.returncode:
            raise RuntimeError("the machine is not as it was: " + said.stderr)


def saver(desk):
    """The process of the desktop's saver, or nothing."""
    return desk.run(f"pgrep -u \"$(id -u)\" -f '{lock.DAEMON}' || :")


def locked(guest):
    """Open the desktop by the first client and lock it."""
    desk = Desk(guest, USER, PASSWORD)
    desk.client("frame", lock.DESKTOP, f"save {guest.state}/open.ppm")
    desk.run("""until busctl --user --auto-start=no status org.xfce.ScreenSaver > /dev/null 2>&1
        do sleep 0.5; done
        xfce4-screensaver-command --lock > /dev/null""")
    end = time.monotonic() + 20
    while not lock.active(desk):
        if time.monotonic() > end:
            raise RuntimeError("the saver did not lock the desktop")
        time.sleep(0.5)
    say("a client of 1366x768 saw the desktop, and it is locked, the saver process "
        + saver(desk))
    return desk


def clients(guest, desk):
    """What clients of any size get of the locked desktop."""
    first = saver(desk)
    begin = time.monotonic()
    guest.client("frame", lock.prompted(desk), "pixel 1200 300 0e495b",
                 f"save {guest.state}/prompt-1280x720.ppm", options=SIZE)
    say("a client of 1280x720 had the prompt, %.1f s after it began to connect"
        % (time.monotonic() - begin))
    lock.sizes(guest, desk)
    if not first or saver(desk) != first:
        raise RuntimeError(f"the saver was {first or 'gone'} and is {saver(desk) or 'gone'}")
    say("clients of 1280x720, 1600x900 made 1024x768 and 800x1400 saw the prompt with no key, "
        "and the saver is still " + first)
    lock.unlock(desk, "\r")
    say("a wrong password was refused, and the right one opened the desktop")


def main(args):
    """Run the checks on the machine that `args` name; returns the status."""
    if len(args) < 3 or not args[-1].startswith("root@"):
        print("usage: lockcheck.py DIR PROBE SSH-ARGUMENT...", file=sys.stderr)
        return 2
    state = Path(args[0]).resolve()
    state.mkdir(parents=True)
    guest = Remote(Path(args[1]).resolve(), state, args[2:])
    status = 1
    try:
        guest.open()
        guest.idle()
        try:
            guest.enrol()
            desk = locked(guest)
            clients(guest, desk)
            status = 0
        finally:
            log = subprocess.run([*guest.ssh, f"cat {PLACE}/rdp/rdpd.log"], cwd=state,
                                 stdin=subprocess.DEVNULL, capture_output=True, check=False)
            (state / "rdpd.log").write_bytes(log.stdout)
            guest.clean()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as why:
        status = 1
        print(getattr(why, "output", None) or "", file=sys.stderr)
        print(f"lockcheck: fail: {why}", file=sys.stderr)
    finally:
        guest.close()
    if not status:
        say("pass")
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
