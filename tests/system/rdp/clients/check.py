#!/usr/bin/env python3
"""Boot the installed RDP listener in QEMU and exercise one desktop.

Build the disk with memory.nix or xfce.nix, pass rdp-probe as the first
argument, and add xfce for the latter. The boot and the SSH forward are private.
"""

import json
import math
import os
from pathlib import Path
import shlex
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import wave


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
DRIVER = ROOT / "tests/system/installed-desktop/run.sh"
USER = "rdptest"
COPY = "chord 0x1d 0x2e"


def spare_port():
    """Return a free loopback port for the SSH forward."""
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


class Guest:
    """The guest, its SSH connection and the RDP test credentials."""

    def __init__(self, probe, state):
        self.probe = probe
        self.state = state
        self.env = dict(os.environ, RACH2_DESKTOP=str(state))
        self.master = None
        self.ssh = []
        self.port = spare_port()
        self.password = None

    def driver(self, *args):
        """Run a command of the installed desktop's driver."""
        subprocess.run(["sh", DRIVER, *args], env=self.env, stdin=subprocess.DEVNULL, check=True)

    def command(self, command):
        """Run a command in the guest over the retained SSH connection."""
        return subprocess.check_output([*self.ssh, command], cwd=self.state,
                                       stdin=subprocess.DEVNULL, text=True).strip()

    def start(self):
        """Boot to the local greeter and forward the guest's loopback RDP."""
        self.driver("start")
        ssh = ["ssh", "-F", "/dev/null", "-i", str(self.state / "key"), "-o", "BatchMode=yes",
               "-o", "StrictHostKeyChecking=no", "-o",
               f"UserKnownHostsFile={self.state / 'known_hosts'}", "-p",
               (self.state / "port").read_text().strip()]
        route = ["-S", "./ssh", "root@127.0.0.1"]
        self.ssh = [*ssh, *route]
        self.master = subprocess.Popen(
            [*ssh, "-MN", "-o", "ExitOnForwardFailure=yes", "-o",
             "PermitLocalCommand=yes", "-o", "LocalCommand=echo ready",
             "-L", f"127.0.0.1:{self.port}:127.0.0.1:3389", *route],
            cwd=self.state, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True)
        if self.master.stdout.readline().strip() != "ready":
            raise RuntimeError("the SSH port forward did not start")
        self.command("systemctl is-active rdpd desktop-greeter")
        if self.password is None:
            self.password = self.command("cat /run/rdp-fixture/password")
        self.fingerprint = self.command("cat /run/rdp-fixture/fingerprint").split("=", 1)[1]
        print("rdp-installed: listener ready before a local login")

    def stop(self):
        """Close the forward and power off the guest even after a failure."""
        try:
            self.shutdown()
        finally:
            if self.master is not None:
                self.master.terminate()
                self.master.wait()
                self.master = None

    def shutdown(self):
        """Wait for QEMU's monitor to close even if a subreaper owns its PID."""
        with socket.socket(socket.AF_UNIX) as monitor:
            try:
                monitor.connect(str(self.state / "qmp"))
            except (FileNotFoundError, ConnectionRefusedError):
                return
            with monitor.makefile("rwb") as qmp:
                if not qmp.readline():
                    return
                qmp.write(b'{"execute":"qmp_capabilities"}\n')
                qmp.flush()
                for line in qmp:
                    if "return" in json.loads(line):
                        break
                if self.master is not None and self.master.poll() is None:
                    result = subprocess.run([*self.ssh, "systemctl poweroff"], cwd=self.state,
                                            stdin=subprocess.DEVNULL, check=False)
                else:
                    result = None
                if result is None or result.returncode not in (0, 255):
                    qmp.write(b'{"execute":"quit"}\n')
                    qmp.flush()
                for _ in qmp:
                    pass
        (self.state / "pid").write_text("")

    def client(self, *commands, password=None, status=0, options=()):
        """Run the probe, checking its exit status after the requested actions."""
        args = [self.probe, "-p"]
        for command in commands:
            args += ["-e", command]
        args += ["--", f"/v:127.0.0.1:{self.port}", f"/u:{USER}", "/sec:nla",
                 f"/cert:fingerprint:sha256:{self.fingerprint}", *options,
                 "/from-stdin:force"]
        result = subprocess.run(args, cwd=self.state, input=(password or self.password) + "\n", text=True,
                                env=dict(os.environ, HOME=str(self.state)), check=False)
        if result.returncode != status:
            raise RuntimeError(f"rdp-probe exited {result.returncode}, expected {status}")

    def log(self, line):
        """Require a line in the listener's journal and return the journal."""
        journal = self.command("journalctl --sync; journalctl -b -u rdpd --no-pager -o cat")
        if line not in journal:
            print(journal, file=sys.stderr)
            raise RuntimeError(f"the journal did not say {line}")
        return journal


def refused(guest, reason, password=None):
    """Check that authentication fails before any desktop starts."""
    guest.client(password=password, status=2)
    if f"started for {USER}" in guest.log(reason):
        raise RuntimeError("a refused connection started a desktop")
    print(f"rdp-installed: refused: {reason}")


def accounts(guest):
    """Require a bad password and each disabled form of account to be refused."""
    refused(guest, "a wrong password", "wrong-" + guest.password)
    for disable, enable, reason in (
        (f"usermod -L {USER}", f"usermod -U {USER}", "the account is locked"),
        (f"chage -E 0 {USER}", f"chage -E -1 {USER}", "the account has expired"),
        (f"usermod -s /run/current-system/sw/bin/nologin {USER}",
         f"usermod -s /run/current-system/sw/bin/bash {USER}", "the account's shell refuses logins"),
    ):
        guest.command(disable)
        try:
            refused(guest, reason)
        finally:
            guest.command(enable)


def desktop(guest):
    """Check input, clipboard, sound and recovery after the connection dies."""
    text = "\u0420\u0443\u0441\u0441\u043a\u0438\u0439 \u04e9\u04a3\u04af"
    kill = ("pid=$(journalctl -b -u rdpd --no-pager -o cat | "
            "sed -n 's/^rdpd: connection \\([0-9]*\\): from.*/\\1/p' | tail -1); "
            "test \"$(cat /proc/$pid/comm)\" = rdp-connection && kill -9 \"$pid\"")
    guest.client("frame", f"unicode {text}", COPY, f"expect-clip {text}",
                 "key 0x3f", "sound", "run " + shlex.join([*guest.ssh, kill]), "end",
                 options=("/sound:sys:probe", "/kbd:unicode"))
    guest.command("systemctl is-active rdpd desktop-greeter")
    guest.driver("ssh", "true")
    guest.client("frame", COPY, f"expect-clip {text}")
    if guest.log("frames coded by software").count(f"started for {USER}") != 1:
        raise RuntimeError("the client reconnected to a different session")
    print("rdp-installed: text, clipboard, sound, SSH and reconnection passed")


def editor(guest):
    """Start Mousepad on the private desktop from the fixture's SSH connection."""
    guest.command(f"""
        set -eu
        uid=$(id -u {USER})
        p=$(pgrep -u "$uid" -x labwc)
        until pgrep -u "$uid" xfce4-panel > /dev/null; do
            kill -0 "$p"
            sleep 1
        done
        bus=$(tr '\\000' '\\n' < "/proc/$p/environ" | sed -n 's/^DBUS_SESSION_BUS_ADDRESS=//p')
        test -n "$bus"
        systemd-run --quiet --uid={USER} --unit=rdp-test-editor \\
            -E "XDG_RUNTIME_DIR=/run/rdp/runtime-$uid" -E WAYLAND_DISPLAY=wayland-0 \\
            -E "DBUS_SESSION_BUS_ADDRESS=$bus" -E GTK_THEME=Adwaita /run/current-system/sw/bin/mousepad
    """)


def tone(guest):
    """Place a one-second test tone in the guest for its own audio sink."""
    path = guest.state / "tone.wav"
    with wave.open(str(path), "wb") as out:
        out.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
        for i in range(48000):
            sample = int(8000 * math.sin(2 * math.pi * 440 * i / 48000))
            out.writeframesraw(struct.pack("<hh", sample, sample))
    with path.open("rb") as data:
        subprocess.run([*guest.ssh, "cat > /run/rdp-tone.wav"], cwd=guest.state, stdin=data,
                       check=True)


def xfce(guest):
    """Check the headless desktop, its input, sound and reconnectable windows."""
    text = "\u0420\u0443\u0441\u0441\u043a\u0438\u0439 \u04e9\u04a3\u04af"
    select = "chord 0x1d 0x1e"
    paste = "chord 0x1d 0x2f"
    options = ("/size:1366x768", "/kbd:unicode", "/sound:sys:probe")
    guest.client("frame", options=options)
    print("rdp-installed: a private desktop reached the client")
    editor(guest)
    tone(guest)
    play = (f"u=$(id -u {USER}); systemd-run --quiet --uid={USER} "
            "-E PULSE_SERVER=unix:/run/rdp/runtime-$u/rdp-pulse "
            "/run/current-system/sw/bin/paplay /run/rdp-tone.wav")
    kill = ('p=$(journalctl -b -u rdpd --no-pager -o cat | '
            "sed -n 's/^rdpd: connection \\([0-9]*\\): from.*/\\1/p' | tail -1); "
            'test "$(cat /proc/$p/comm)" = rdp-connection && kill -9 "$p"')
    guest.client("frame", "pixel 550 375 ffffff", "click 550 375", "key 0x23 0x17",
                 select, COPY, "expect-clip hi",
                 select, f"unicode {text}", select, COPY, f"expect-clip {text}",
                 "run " + shlex.join([*guest.ssh, play]), "sound",
                 "run " + shlex.join([*guest.ssh, kill]), "end", options=options)
    guest.command("systemctl is-active rdpd desktop-greeter")
    guest.driver("ssh", "true")
    guest.client("frame", select, COPY, f"expect-clip {text}",
                 "clip copied from the client", "clip-read", select, paste, "frame", select, COPY,
                 "expect-clip copied from the client", options=options)
    if guest.log("frames coded by software").count(f"started for {USER}") != 1:
        raise RuntimeError("the client reconnected to a different session")
    guest.client("frame", options=("/gfx:progressive",))
    guest.log(", progressive")
    guest.client("frame", options=("/bpp:32",))
    guest.log("the client has no graphics pipeline; bitmaps")
    guest.client("frame", "resize 1280 720", "size 1280 720", options=options)
    print("rdp-installed: private desktop input, clipboard, sound, resize and reconnection passed")


def fallback(guest):
    """Require pixels from both a non-AVC graphics client and a bitmap client."""
    guest.client("frame", "click 300 300", "pixel 300 300 e03030",
                 options=("/gfx:progressive",))
    guest.log(", progressive")
    guest.client("frame", "pixel 300 300 e03030", options=("/bpp:32",))
    guest.log("the client has no graphics pipeline; bitmaps")
    print("rdp-installed: progressive and bitmap fallbacks passed")


def reboot(guest):
    """Use the same password and certificate after a new memory root boots."""
    fingerprint = guest.fingerprint
    guest.stop()
    guest.start()
    guest.command('test "$(findmnt -no FSTYPE /)" = tmpfs && test ! -e /run/rdp-fixture/password')
    if guest.fingerprint != fingerprint:
        raise RuntimeError("the server certificate changed across the reboot")
    guest.client("frame")
    print("rdp-installed: certificate and enrolment survived a memory-root reboot")


def stop_on_signal(signum, _frame):
    """Unwind the case so its guest and forwarding process are stopped."""
    sys.exit(128 + signum)


def main():
    """Run the installed listener's case and shut down its guest on exit."""
    if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "xfce"):
        sys.exit(f"usage: {sys.argv[0]} RDP-PROBE [xfce]")
    probe = Path(sys.argv[1]).resolve()
    if not os.access(probe, os.X_OK):
        sys.exit(f"rdp-installed: cannot execute {probe}")
    signal.signal(signal.SIGHUP, stop_on_signal)
    signal.signal(signal.SIGTERM, stop_on_signal)
    scratch = ROOT / "build/tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="rdp-installed.", dir=scratch) as directory:
        guest = Guest(probe, Path(directory))
        try:
            guest.start()
            accounts(guest)
            if len(sys.argv) == 3:
                xfce(guest)
            else:
                desktop(guest)
                fallback(guest)
                reboot(guest)
        except (OSError, RuntimeError, subprocess.CalledProcessError):
            if guest.master is not None and guest.ssh:
                print(guest.command("journalctl -b -u rdpd --no-pager -o cat"),
                      file=sys.stderr)
            else:
                for name in ("qemu.log", "serial.log"):
                    log = guest.state / name
                    if log.is_file():
                        print(log.read_text(errors="replace"), file=sys.stderr)
            raise
        finally:
            guest.stop()


if __name__ == "__main__":
    main()
