#!/usr/bin/env python3
"""check.py: serve a remote desktop from the installed system in QEMU and judge it.

Usage: python3 -I tests/system/rdp/clients/check.py [--patient] DIR [CASE ...]

`memory` and `xfce` boot an overlay of the disk DIR/CASE.disk, which has the
listener with the desktop of memory.nix or of xfce.nix, and connect DIR/rdp-probe
to it through a private SSH forward. `sessions` boots xfce.disk too and serves
two users at once, `idle` boots it and lets a screen's timer run out, and
`keyring` boots it and opens the login keyring over RDP and at the machine.
`blender` boots DIR/blender.disk, xfce.disk's system with Blender, and works
its default cube by the pointer. `lock` boots DIR/lock.disk, xfce.disk's system
with the screen saver, and lets it lock. `graphics` boots nothing: it runs
DIR/damage-case and DIR/encoder-case, the cases of ../graphics, on this host.
All eight run by default. Each prints `rdp-installed: CASE: pass` or
`rdp-installed: CASE: fail: WHY`, and the status is 0 when all passed; a
failure's journal, or the machine's log, goes to standard error. `--patient`,
which the suite's runner gives every such script, changes nothing here.

`make ARCH=x86_64 nix-rdp-check` has Nix make DIR and runs the cases. Needs
what ../../installed-desktop/run.sh needs.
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
import zlib


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
DRIVER = ROOT / "tests/system/installed-desktop/run.sh"
USER = "rdptest"
COPY = "chord 0x1d 0x2e"
# What the listener and the programs it starts have said. journald files a line
# under the unit of its writer's cgroup when it reads it, and rdp-login writes
# from the session's scope, where its PAM session has put it, so its lines are
# found by the identifier of the listener's output too.
LISTENER = ("journalctl -b --no-pager -o cat _SYSTEMD_UNIT=rdpd.service + "
            "SYSLOG_IDENTIFIER=rdpd-start")


def spare_port():
    """Return a free loopback port for the SSH forward."""
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


class Guest:
    """The guest, its SSH connection and the RDP test credentials."""

    def __init__(self, probe, state, disk=None):
        self.probe = probe
        self.state = state
        self.env = dict(os.environ, RACH2_DESKTOP=str(state), RACH2_DESKTOP_MEMORY="4G")
        if disk is not None:
            self.env["RACH2_DESKTOP_DISK"] = str(disk)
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
        print("rdp-installed: booting to the local greeter")
        self.driver("start")
        print("rdp-installed: opening the ssh forward")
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
        self.serving()
        if self.password is None:
            self.password = self.command("cat /run/rdp-fixture/password")
        self.fingerprint = self.command("cat /run/rdp-fixture/fingerprint").split("=", 1)[1]
        self.install_as()
        print("rdp-installed: listener ready before a local login")

    def serving(self):
        """Require the listener and the local greeter to be active, each by
        itself, since `systemctl is-active` with two units passes when either
        is."""
        for unit in ("rdpd", "desktop-greeter"):
            self.command(f"systemctl is-active {unit}")

    def stop(self):
        """Close the forward and power off the guest even after a failure."""
        try:
            print("rdp-installed: shutting down the guest")
            self.shutdown()
        finally:
            if self.master is not None:
                self.master.terminate()
                self.master.wait()
                self.master = None

    def shutdown(self):
        """Wait for QEMU's monitor to close even if a subreaper owns its PID."""
        with socket.socket(socket.AF_UNIX) as monitor:
            # The socket is named from a descriptor of its directory, since its
            # whole path may be too long for one.
            here = os.open(self.state, os.O_RDONLY)
            try:
                monitor.connect(f"/proc/self/fd/{here}/qmp")
            except (FileNotFoundError, ConnectionRefusedError):
                return
            finally:
                os.close(here)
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

    def start_client(self, *commands, user=USER, password=None, options=(), initial_text=None):
        """Start the probe with the requested actions."""
        args = [self.probe, "-p"]
        if initial_text is not None:
            args += ["-t", initial_text]
        for command in commands:
            args += ["-e", command]
        args += ["--", f"/v:127.0.0.1:{self.port}", f"/u:{user}", "/sec:nla",
                 f"/cert:fingerprint:sha256:{self.fingerprint}", *options,
                 "/from-stdin:force"]
        client = subprocess.Popen(args, cwd=self.state, stdin=subprocess.PIPE, text=True,
                                  env=dict(os.environ, HOME=str(self.state)))
        client.stdin.write((password or self.password) + "\n")
        client.stdin.close()
        return client

    def client(self, *commands, status=0, **how):
        """Run the probe, checking its exit status after the requested actions."""
        result = self.start_client(*commands, **how).wait()
        if result != status:
            raise RuntimeError(f"rdp-probe exited {result}, expected {status}")

    def install_as(self):
        """Give the guest /run/as [-m] USER COMMAND..., which runs a command in
        the user's remote desktop, with the environment and the group of its
        panel, so that it belongs to that login session. The panel is the one
        whose runtime directory is not the user's own, which a desktop at the
        machine has; with -m it is that desktop's, in the user's own."""
        script = """#!/bin/sh
            machine=
            [ "$1" != -m ] || { machine=1; shift; }
            user=$1 uid=$(id -u "$1") gid=$(id -g "$1") && shift || exit 1
            panel() {
                for p in $(pgrep -u "$uid" xfce4-panel); do
                    e=$(tr '\\000' '\\n' < "/proc/$p/environ") || continue
                    if printf '%s\\n' "$e" | grep -qx "XDG_RUNTIME_DIR=/run/user/$uid"; then
                        [ -z "$machine" ] || { echo "$p"; return 0; }
                    elif [ -z "$machine" ]; then
                        echo "$p"
                        return 0
                    fi
                done
                return 1
            }
            until p=$(panel); do
                if [ -n "$machine" ]; then
                    systemctl is-active -q "desktop-session@$user" || exit 1
                else
                    pgrep -u "$uid" -x rdp-session > /dev/null || exit 1
                fi
                sleep 1
            done
            while IFS= read -r v; do
                case $v in
                XDG_RUNTIME_DIR=* | WAYLAND_DISPLAY=* | DBUS_SESSION_BUS_ADDRESS=* | \\
                    PULSE_SERVER=* | XDG_CONFIG_HOME=* | HOME=* | PATH=*) export "$v" ;;
                esac
            done <<E
            $(tr '\\000' '\\n' < "/proc/$p/environ")
            E
            echo $$ > "/sys/fs/cgroup$(sed -n 's/^0:://p' "/proc/$p/cgroup")/cgroup.procs"
            exec setpriv --reuid "$uid" --regid "$gid" --init-groups "$@"
        """.replace("\n            ", "\n")
        subprocess.run([*self.ssh, "cat > /run/as; chmod 755 /run/as"], cwd=self.state,
                       input=script, text=True, check=True)

    def log(self, line):
        """Require a line in the listener's journal and return the journal."""
        journal = self.command(f"journalctl --sync; {LISTENER}")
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
    guest.serving()
    guest.driver("ssh", "true")
    guest.client("frame", COPY, f"expect-clip {text}")
    if guest.log("frames coded by software").count(f"started for {USER}") != 1:
        raise RuntimeError("the client reconnected to a different session")
    print("rdp-installed: text, clipboard, sound, SSH and reconnection passed")


def editor(guest, user=USER):
    """Start Mousepad on the user's private desktop."""
    guest.command(f"GTK_THEME=Adwaita setsid -f /run/as {user} mousepad > /dev/null 2>&1 < /dev/null")


def dark(guest, user=USER):
    """Require the portals of the user's private desktop to give programs the
    dark colour scheme of its dark theme, as at the machine."""
    answer = guest.command(f"/run/as {user} dbus-send --session --print-reply=literal "
                           "--dest=org.freedesktop.portal.Desktop "
                           "/org/freedesktop/portal/desktop "
                           "org.freedesktop.portal.Settings.ReadOne "
                           "string:org.freedesktop.appearance string:color-scheme")
    if answer.split()[-2:] != ["uint32", "1"]:
        raise RuntimeError(f"the private desktop's colour scheme is {answer!r}, not dark")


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


def desktop_command(guest, script):
    """Run a shell command in the private desktop while serving RDP."""
    return "serve " + shlex.join([*guest.ssh, f"/run/as {USER} sh -ec {shlex.quote(script)}"])


def wait_clipboard(guest, text):
    """Wait for a Wayland application to read the client's exact text."""
    wait = f"""until [ "$(wl-paste -n 2>/dev/null)" = {shlex.quote(text)} ]
        do pgrep -u "$(id -u)" -x rdp-session > /dev/null || exit 1; sleep 0.2; done"""
    return desktop_command(guest, wait)


def selected(guest, text, held=True):
    """Wait until the text selected in the private desktop, its primary
    selection, is `text`, or with `held` false is no longer it. A program's
    paste lands after the keys that follow it may, and a paste over selected
    text leaves nothing selected, so this tells when a paste has landed."""
    test = "=" if held else "!="
    wait = f"""until [ "$(wl-paste -p -n 2>/dev/null)" {test} {shlex.quote(text)} ]
        do pgrep -u "$(id -u)" -x rdp-session > /dev/null || exit 1; sleep 0.2; done"""
    return desktop_command(guest, wait)


def text_copies(guest, connection):
    """Copy two different texts from each side and read each on the other."""
    steps = []
    for order in ("one", "two"):
        text = f"{connection} client copy {order}"
        steps.extend((f"clip {text}", wait_clipboard(guest, text)))
    for order in ("one", "two"):
        text = f"{connection} desktop copy {order}"
        steps.extend((desktop_command(guest, f"printf %s {shlex.quote(text)} | wl-copy > /dev/null 2>&1"),
                      f"expect-clip {text}"))
    return steps


def xfce(guest, encoder="software"):
    """Check the headless desktop, its input, sound and reconnectable windows,
    whose pictures the encoder of that name must have coded."""
    text = "\u0420\u0443\u0441\u0441\u043a\u0438\u0439 \u04e9\u04a3\u04af"
    select = "chord 0x1d 0x1e"
    paste = "chord 0x1d 0x2f"
    options = ("/size:1366x768", "/kbd:unicode", "/sound:sys:probe")
    guest.client("frame", *text_copies(guest, "first"), options=options)
    print("rdp-installed: a private desktop reached the client and copied text both ways")
    dark(guest)
    editor(guest)
    tone(guest)
    play = f"/run/as {USER} paplay /run/rdp-tone.wav"
    kill = ('p=$(journalctl -b -u rdpd --no-pager -o cat | '
            "sed -n 's/^rdpd: connection \\([0-9]*\\): from.*/\\1/p' | tail -1); "
            'test "$(cat /proc/$p/comm)" = rdp-connection && kill -9 "$p"')
    guest.client("frame", "pixel 550 375 ffffff", "click 550 375", "key 0x23 0x17",
                 select, COPY, "expect-clip hi",
                 select, f"unicode {text}", select, COPY, f"expect-clip {text}",
                 "run " + shlex.join([*guest.ssh, play]), "sound",
                 "run " + shlex.join([*guest.ssh, kill]), "end", options=options)
    guest.serving()
    guest.driver("ssh", "true")
    # The clipboard offered at logon can already contain the old text.
    # Give the editor a new text so only its fresh copy can satisfy the check.
    witness = "a fresh copy after reconnection"
    pasted = "copied from the client"
    guest.client("frame", f"expect-clip {text}", select, f"unicode {witness}", select, COPY,
                 f"expect-clip {witness}", f"clip {pasted}", "clip-read", select, paste,
                 selected(guest, witness, held=False), select, selected(guest, pasted), COPY,
                 f"expect-clip {pasted}", *text_copies(guest, "reconnected"),
                 "run " + shlex.join([*guest.ssh, kill]), "end", options=options)
    offline = "copied while the connection was down"
    guest.client("frame", wait_clipboard(guest, offline), "clip-read",
                 options=options, initial_text=offline)
    if guest.log(f"frames coded by {encoder}").count(f"started for {USER}") != 1:
        raise RuntimeError("the client reconnected to a different session")
    guest.client("frame", options=("/gfx:progressive",))
    guest.log(", progressive")
    guest.client("frame", options=("/bpp:32",))
    guest.log("the client has no graphics pipeline; bitmaps")
    guest.client("frame", "resize 1280 720", "size 1280 720", options=options)
    print("rdp-installed: private desktop input, clipboard, sound, resize and reconnection passed")


def keyboard(guest):
    """Type by scan codes in each of the system's keyboards, which Alt+Shift
    and a click on the panel's mark switch, and require the file the mark
    reads to name the one in use, and the mark to show EN, RU and KG: after
    a client's lock sync, which keeps the layout, after a reconnection, and
    for clients of each layout, one of which the system lacks and the keymap
    adds. Each connection leaves its text selected, and the next types over
    it."""
    select = "chord 0x1d 0x1e"
    switch = "chord 0x38 0x2a"
    witness = 0

    def mark(name):
        """Copy a fresh character typed independently of the layout, read the
        layout once, and remove the character. The copy confirms the desktop
        handled input after the switch even when the layout stayed the same."""
        nonlocal witness
        char = chr(ord("A") + witness)
        witness += 1
        script = ('n=$(cat "$XDG_RUNTIME_DIR/rdp-keyboard") && '
                  f'[ "$n" = {name} ] || '
                  f'{{ echo "keyboard: expected {name}, found $n" >&2; exit 1; }}')
        read = "serve " + shlex.join([*guest.ssh, f"/run/as {USER} sh -c {shlex.quote(script)}"])
        return ("key e0x4f", f"unicode {char}", "chord 0x2a e0x4b", COPY,
                f"expect-clip {char}", read, "key 0x0e")

    def client(layout, *commands):
        """Connect a client of the Windows layout `layout`, which also sends
        characters, as the marks' do, and run `commands`."""
        guest.client("frame", *commands,
                     options=("/size:1366x768", f"/kbd:layout:{layout},unicode:on"))

    # The mark lies between the volume and the clock, left of the user's
    # name. Each word lights a pixel of it at 1366x768 that the others leave
    # dark: the foot of EN's E, the bowl of RU's R and the arm of KG's K.
    panel_mark = "click 1231 13"
    shows = {"us": "pixel 1226 17 d4d8d9", "ru": "pixel 1229 11 c8cccd",
             "kg": "pixel 1228 11 a4a8a9"}
    # qwe, then Russian and Kyrgyz after Alt+Shift and Shift+Alt, with Caps
    # Lock on from the client for one key, then the next after a click.
    client("0x0409", "pixel 550 375 ffffff", "click 550 375", select,
           "key 0x10 0x11 0x12", *mark("us"), switch, *mark("ru"),
           "key 0x10 0x11 0x12", "locks caps", "key 0x10", "locks", *mark("ru"),
           "chord 0x2a 0x38", *mark("kg"),
           "key 0x0c 0x0d 0x2b", switch, *mark("us"), "key 0x10", select, COPY,
           "expect-clip qwe\u0439\u0446\u0443\u0419\u04e9\u04a3\u04afq",
           shows["us"], panel_mark, *mark("ru"), shows["ru"], select)
    print("rdp-installed: Alt+Shift and the panel's mark switch the keyboards, a lock sync not")
    # A client of the same layout finds Russian in use, and one of another
    # layout begins on its own, the keymap adding German.
    client("0x0409", *mark("ru"), shows["ru"], select, "key 0x10", switch, *mark("kg"),
           shows["kg"], switch, *mark("us"), select, COPY, "expect-clip \u0439")
    client("0x0407", *mark("de"), select, "key 0x15", switch, *mark("us"), "key 0x15", select, COPY,
           "expect-clip zy")
    client("0x0440", *mark("kg"), select, "key 0x0c", switch, *mark("us"), select, COPY,
           "expect-clip \u04e9")
    print("rdp-installed: the keyboards follow a reconnection and the client's layout")


# The keys of navigation() by scan code, each with the Linux key code plus 8
# that the desktop's programs read and the keysym they read for it. The
# extended codes are what Windows App and Jump Desktop on a Mac send for
# Fn+Left, Fn+Right, Fn+Up, Fn+Down and Fn+Delete, and a compact keyboard's
# Fn layer for its navigation keys; the plain codes are the keypad's.
NAVIGATION = (("e0x47", 110, "Home", 0xff50), ("e0x4f", 115, "End", 0xff57),
              ("e0x49", 112, "Prior", 0xff55), ("e0x51", 117, "Next", 0xff56),
              ("e0x52", 118, "Insert", 0xff63), ("e0x53", 119, "Delete", 0xffff))
KEYPAD_NUM = (("0x47", 79, "KP_7", 0xffb7), ("0x4f", 87, "KP_1", 0xffb1),
              ("0x49", 81, "KP_9", 0xffb9), ("0x51", 89, "KP_3", 0xffb3),
              ("0x52", 90, "KP_0", 0xffb0), ("0x53", 91, "KP_Decimal", 0xffae))
KEYPAD = (("0x47", 79, "KP_Home", 0xff95), ("0x4f", 87, "KP_End", 0xff9c),
          ("0x49", 81, "KP_Prior", 0xff9a), ("0x51", 89, "KP_Next", 0xff9b),
          ("0x52", 90, "KP_Insert", 0xff9e), ("0x53", 91, "KP_Delete", 0xff9f))
# Option and right Option, as Alt, and right Command, as Super; the left
# Command's Super_L is labwc's key for the menu alone and is read by the
# modifier it holds over x.
MODIFIERS = (("0x38", 64, "Alt_L", 0xffe9), ("e0x38", 108, "Alt_R", 0xffea),
             ("e0x5c", 134, "Super_R", 0xffec))


def wev_events(log):
    """The events of a wev log as (name, header, lines below it)."""
    events = []
    for line in log.splitlines():
        if line.startswith("["):
            name = line.split("] ", 1)[-1].split(":", 1)[0]
            events.append((name, line, []))
        elif events:
            events[-1][2].append(line.strip())
    return events


def navigation(guest):
    """Send Home, End, Page Up, Page Down, Insert and Delete by their extended
    scan codes, the keypad's 7, 1, 9, 3, 0 and period by theirs with Num Lock
    on and off, and Option and Command, as a Mac's Windows App sends them.
    Require Mousepad to move, overwrite and delete as each key says, and
    wev, a program of the desktop, to read each key's code and keysym.

    Characters come by their codes between the keys, as from a Mac's client
    in its Unicode mode. Mousepad is stopped while they are sent, so that it
    reads them all at once: GTK finds a key's binding by its code in the
    keymap it holds when it gets to the key, which is then the keymap of the
    characters' keyboard, and a key whose code means nothing there is lost."""
    select = "chord 0x1d 0x1e"
    options = ("/size:1366x768", "/kbd:layout:0x0409,unicode:on")
    top = guest.state

    def held(*commands):
        """`commands` with Mousepad stopped, and a second for the server to
        take them all before it goes on; the check needs none of the
        second, which makes the loss certain where it would happen."""
        stop, cont = ("run " + shlex.join([*guest.ssh, f"pkill -{how} -u {USER} -f ^mousepad"])
                      for how in ("STOP", "CONT"))
        return (stop, *commands, "wait 1000", cont)

    def text(mark, name):
        """Wait until Mousepad's text, selected whole, holds `mark`, and
        write it to the file `name` here."""
        script = (f"until s=$(wl-paste -p -n 2>/dev/null) && case $s in *{mark}*) true ;; "
                  "*) false ;; esac; do pgrep -u \"$(id -u)\" -x rdp-session > /dev/null || "
                  "exit 1; sleep 0.2; done; printf %s \"$s\"")
        return desktop_command(guest, script) + f" > {shlex.quote(str(top / name))}"

    def edited(name, want):
        """Require the text that text() wrote to the file `name` to be `want`."""
        got = (top / name).read_text()
        if got != want:
            raise RuntimeError(f"navigation: Mousepad holds {got!r}, not {want!r}")

    # With Num Lock on, as Windows App on a Mac sets it: the extended keys
    # move and delete, Insert overwrites, and the keypad types digits. Page
    # Up and Page Down go to the start and the end of a text too short to
    # scroll.
    guest.client("frame", "click 550 375", "locks num", select, *held(
                 "unicode bc", "key e0x47", "unicode a", "key e0x4f", "unicode d",
                 "key e0x47 e0x53", "key e0x52", "unicode B", "key e0x52", "key e0x4f",
                 "key 0x47 0x4f 0x49 0x51 0x52 0x53", "key 0x1c", "unicode two", "key 0x1c",
                 "unicode three", "key e0x49", "unicode P", "key e0x51", "unicode N\u2713"),
                 select, text("\u2713", "num-on"), options=options)
    edited("num-on", "PBcd71930.\ntwo\nthreeN\u2713")
    # With Num Lock off the keypad's keys move, overwrite and delete.
    guest.client("frame", "click 550 375", "locks", select, *held(
                 "unicode 12345", "key 0x47", "unicode a", "key 0x4f", "unicode z",
                 "key 0x47 0x53", "key 0x52", "unicode X", "key 0x52", "key 0x4f 0x1c",
                 "unicode two", "key 0x49", "unicode P", "key 0x51", "unicode N\u2714"),
                 select, text("\u2714", "num-off"), options=options)
    edited("num-off", "PX2345z\ntwoN\u2714")
    print("rdp-installed: Home, End, Page Up, Page Down, Insert, Delete and the keypad edit text")

    log = "/run/rdp-wev.log"
    guest.command(f"rm -f {log}; setsid -f /run/as {USER} stdbuf -oL wev -f wl_keyboard "
                  f"> {log} 2>&1 < /dev/null")
    focused = f"until grep -q 'wl_keyboard] enter' {log}; do sleep 0.2; done"
    ended = f"until grep -q 'sym: space ' {log}; do sleep 0.2; done"
    keys = (*NAVIGATION, *KEYPAD_NUM, *NAVIGATION, *KEYPAD, *MODIFIERS)
    try:
        guest.client("frame", "serve " + shlex.join([*guest.ssh, focused]), "locks num",
                     "key " + " ".join(k[0] for k in (*NAVIGATION, *KEYPAD_NUM)), "locks",
                     "key " + " ".join(k[0] for k in (*NAVIGATION, *KEYPAD, *MODIFIERS)),
                     "chord e0x5b 0x2d", "key 0x39",
                     "serve " + shlex.join([*guest.ssh, ended]), options=options)
        events = wev_events(guest.command(f"cat {log}"))
    finally:
        guest.command(f"pkill -u {USER} -x wev; rm -f {log}; true")
    pressed = []
    held = ""
    for name, header, lines in events:
        if name == "modifiers":
            held = next((l for l in lines if l.startswith("depressed:")), "")
        elif name == "key" and header.endswith("(pressed)"):
            code = int(header.split("; key: ", 1)[1].split(";", 1)[0])
            sym = lines[0].split()
            pressed.append((code, sym[1], int(sym[2].strip("(),")), held))
    # xkb may name a keysym by another of its names, as Page_Up for Prior,
    # so the codes and keysyms are compared by number.
    want = [(k[1], k[3]) for k in keys] + [(53, ord("x")), (65, ord(" "))]
    if [(p[0], p[2]) for p in pressed] != want:
        raise RuntimeError("navigation: wev read " +
                           " ".join(f"{p[0]}:{p[1]}" for p in pressed) + ", not " +
                           " ".join(f"{k[1]}:{k[2]}" for k in keys) + " 53:x 65:space")
    if not {"Mod4", "Super"} & set(pressed[-2][3].split()):
        raise RuntimeError(f"navigation: x was typed with {pressed[-2][3]!r} held, not Super")
    print("rdp-installed: wev reads each navigation key, the keypad's by Num Lock, "
          "Alt and Super")


def png_make(width, height, rows):
    """A PNG file of 8-bit RGB `rows`, each of width * 3 bytes, stored with
    little compression, so that noise makes it as large as its pixels."""
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data)))
    raw = b"".join(b"\0" + row for row in rows)
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b""))


def png_read(data):
    """The width, the height and the rows of RGB pixels of an 8-bit PNG file
    of RGB or RGBA without interlacing, as libpng writes the server's."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise RuntimeError(f"the pasted picture is no PNG: {len(data)} bytes")
    at, idat = 8, b""
    while at < len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + size]
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        at += 12 + size
    if depth != 8 or colour not in (2, 6) or interlace:
        raise RuntimeError(f"the pasted PNG is of depth {depth} and colour type {colour}")
    step = 3 if colour == 2 else 4
    raw, rows, above = zlib.decompress(idat), [], bytearray(width * step)
    for y in range(height):
        line = raw[y * (width * step + 1):(y + 1) * (width * step + 1)]
        kind, row = line[0], bytearray(line[1:])
        for i, value in enumerate(row):
            a = row[i - step] if i >= step else 0
            b = above[i]
            c = above[i - step] if i >= step else 0
            if kind == 1:
                value += a
            elif kind == 2:
                value += b
            elif kind == 3:
                value += (a + b) // 2
            elif kind == 4:
                p = a + b - c
                value += a if abs(p - a) <= min(abs(p - b), abs(p - c)) else \
                    b if abs(p - b) <= abs(p - c) else c
            row[i] = value & 0xff
        rows.append(b"".join(bytes(row[i:i + 3]) for i in range(0, len(row), step)))
        above = row
    return width, height, rows


def clipboard(guest):
    """Copy a picture and files each way, and require a picture over 32 MiB
    and a list of over 10000 files each way to be refused whole."""
    options = ("/size:1366x768",)
    top = guest.state

    def desktop(script, out=None):
        """The probe's `serve` of a script in the user's desktop, which stops
        at its first failure, with its output in the file `out`."""
        return desktop_command(guest, script) + (f" > {shlex.quote(str(out))}" if out else "")

    def copy(path, mime):
        """Have a program of the user's desktop copy the guest's file `path`."""
        guest.command(f"/run/as {USER} sh -ec 'wl-copy -t {mime} < {path} > /dev/null 2>&1'")

    def put(path, data):
        """Write a file of the guest that its users may read."""
        subprocess.run([*guest.ssh, f"cat > {path}; chmod 644 {path}"], cwd=top, input=data,
                       check=True)

    paste_png = ("until wl-paste -l | grep -qx image/png; do sleep 0.2; done; "
                 "wl-paste -t image/png")
    guest.command(f"rdp-cred -p /run/rdpd.pid allow {USER} files")

    guest.client("frame", "clip-image 64 48 c03020",
                 desktop(paste_png, top / "pasted.png"), options=options)
    width, height, rows = png_read((top / "pasted.png").read_bytes())
    if (width, height, rows[10][30:33], rows[40][30:33]) != (64, 48, b"\xc0\x30\x20", b"\0\0\0"):
        raise RuntimeError(f"the client's picture was pasted as {width}x{height}, "
                           f"{rows[10][30:33].hex()} above and {rows[40][30:33].hex()} below")
    guest.client("frame", "clip-image 4000 3000 noise",
                 desktop(paste_png + " | wc -c", top / "refused"), options=options)
    if (top / "refused").read_text().strip() != "0":
        raise RuntimeError("the desktop pasted a picture of the client's over 32 MiB")
    guest.log("the client's picture is too large")
    print("rdp-installed: a picture from the client, and one over 32 MiB refused")

    put("/run/rdp-picture.png", png_make(80, 60, [
        (b"\x20\x50\xa0" if y < 30 else b"\0\0\0") * 80 for y in range(60)]))
    copy("/run/rdp-picture.png", "image/png")
    guest.client("frame", "expect-image 80 60 10 10 2050a0", "expect-image 80 60 10 50 000000",
                 options=options)
    put("/run/rdp-noise.png", png_make(3500, 3500, [os.urandom(3500 * 3) for _ in range(3500)]))
    copy("/run/rdp-noise.png", "image/png")
    guest.client("frame", "expect-refusal image", options=options)
    print("rdp-installed: a picture from the desktop, and one over 32 MiB refused")

    (top / "letter.txt").write_text("from the client\n")
    guest.client("frame", f"clip-files {top / 'letter.txt'}", desktop(
        "until wl-paste -l | grep -qx text/uri-list; do sleep 0.2; done\n"
        "f=$(wl-paste -t text/uri-list | tr -d '\\r' | sed 's,^file://,,')\n"
        "cat \"$f\"", top / "letter.pasted"), options=options)
    if (top / "letter.pasted").read_text() != "from the client\n":
        raise RuntimeError("the desktop pasted the client's file with other contents")
    many = top / "many"
    many.mkdir()
    for i in range(10001):
        (many / str(i)).touch()
    guest.client("frame", f"clip-files {many}", "clip-read",
                 "serve " + shlex.join([*guest.ssh, "until journalctl -b -u rdpd -o cat | "
                                        "grep -q \"the client's list of files cannot be taken\"; "
                                        "do sleep 0.2; done"]), options=options)
    print("rdp-installed: files from the client, and a list of 10001 refused")

    guest.command(f"""/run/as {USER} sh -ec 'mkdir -p "$HOME/out/d" "$HOME/many"
        echo from the desktop > "$HOME/out/a.txt"
        echo below > "$HOME/out/d/b.txt"
        cd "$HOME/many" && seq 10001 | xargs touch'""")
    guest.command(f"""/run/as {USER} sh -ec 'printf "file://%s/out/a.txt\\r\\nfile://%s/out/d\\r\\n" \\
        "$HOME" "$HOME" | wl-copy -t text/uri-list > /dev/null 2>&1'""")
    pasted = top / "from-desktop"
    pasted.mkdir()
    guest.client("frame", f"paste-files {pasted}", options=options)
    if ((pasted / "a.txt").read_text(), (pasted / "d/b.txt").read_text()) != (
            "from the desktop\n", "below\n"):
        raise RuntimeError("the client pasted the desktop's files with other contents")
    guest.command(f"""/run/as {USER} sh -ec 'printf "file://%s/many\\r\\n" "$HOME" |
        wl-copy -t text/uri-list > /dev/null 2>&1'""")
    guest.client("frame", "expect-refusal files", options=options)
    print("rdp-installed: files from the desktop, and a list of 10002 refused")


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


def graphics(top):
    """Check the capture's damage and the encoders on this host."""
    for name in ("damage-case", "encoder-case"):
        subprocess.run([top / name], stdin=subprocess.DEVNULL, check=True)


def sessions(guest):
    """Serve two users at once, as sessions.py beside this file does."""
    sys.path.insert(0, str(HERE))
    from sessions import both  # pylint: disable=import-outside-toplevel
    both(guest)


def idle(guest):
    """Let screens' timers run out, as idle.py beside this file does."""
    sys.path.insert(0, str(HERE))
    from idle import both  # pylint: disable=import-outside-toplevel
    both(guest)


# Blender's transforms by their keys' scan codes and QEMU's names, and the
# operators they register.
TRANSFORMS = (("0x22", "g", "TRANSFORM_OT_translate"), ("0x13", "r", "TRANSFORM_OT_rotate"),
              ("0x1f", "s", "TRANSFORM_OT_resize"))
# Where the pointer starts each transform, in the 3D view of a window maximized
# on 1366x768, with the cube's centre at 563 by 390, and the ten steps of 20
# pixels it then moves by: right for the grab, which takes the cube 200
# pixels with it, up for the turn about the centre, and away from the centre
# for the scale.
STROKES = ((450, 350, 20, 0), (400, 350, 0, -20), (400, 350, -20, 0))


def blender(guest):
    """Grab, rotate and scale Blender's default cube with the pointer, as G, R
    and S with a mouse do, over the remote desktop and at the machine's own
    tablet, and read the cube from Blender after each.

    Each transform locks the pointer, and Blender then reads only relative
    motion, which the compositor makes of the virtual pointer's and the
    tablet's positions. Blender asks for the lock when it reads the key and
    takes motion that reaches it before the lock as positions, so the moves
    of each transform wait until the compositor has sent the lock's `locked`
    event, which libwayland logs under WAYLAND_DEBUG. The press of the left
    button that ends a transform registers its operator however far the
    pointer went, so the wait for it ends either way, and the cube's numbers
    judge it. Escape before each closes the Quick Setup splash that a first
    start shows over the view."""
    script = "/run/rdp-grab.py"
    with (HERE / "grab.py").open("rb") as data:
        subprocess.run([*guest.ssh, f"cat > {script}; chmod 644 {script}"], cwd=guest.state,
                       stdin=data, check=True)
    start = ("blender --factory-startup --window-maximized --python-exit-code 1 "
             f"--python {script} --")

    def done(user, operator):
        """A shell command that waits until Blender's last operator is
        `operator`, and fails when Blender has ended."""
        report = f"/tmp/rdp-grab.{user}"
        return (f'until [ "$(cut -d " " -f 1 {report} 2>/dev/null)" = {operator} ]; do '
                f"pgrep -u {user} -x blender > /dev/null || exit 1; sleep 0.2; done")

    def locked(user, count):
        """A shell command that waits until the compositor has locked the
        pointer for Blender `count` times, and fails when Blender has ended."""
        log = f"/tmp/rdp-blender.{user}.log"
        return (f"until [ \"$(grep -c 'zwp_locked_pointer_v1#[0-9]*[.]locked()' {log})\" "
                f"-ge {count} ]; do pgrep -u {user} -x blender > /dev/null || exit 1; "
                "sleep 0.2; done")

    def judge(user, where):
        """Require each transform to have changed the cube: the grab its
        location, the turn its rotation and the scale its size."""
        words = guest.command(f"cat /tmp/rdp-grab.{user}").split()
        if words[0] != TRANSFORMS[-1][2]:
            raise RuntimeError(f"blender: {where}: the last operator is {words[0]}")
        numbers = [float(w) for w in words[1:]]
        for (_, key, _), part, rest in zip(TRANSFORMS, (numbers[0:3], numbers[3:6], numbers[6:9]),
                                           (0, 0, 1)):
            if max(abs(n - rest) for n in part) < 0.05:
                raise RuntimeError(f"blender: {where}: {key.upper()} left the cube at {words[1:]}")
        print(f"rdp-installed: {where}: G, R and S moved, turned and scaled the cube: "
              + " ".join(words[1:]))

    options = ("/size:1366x768",)
    remote = ["frame", desktop_command(guest, f"WAYLAND_DEBUG=client setsid -f {start} "
                                     f"/tmp/rdp-grab.{USER} > /tmp/rdp-blender.{USER}.log "
                                     "2>&1 < /dev/null"),
              desktop_command(guest, f"until [ -s /tmp/rdp-grab.{USER} ]; do sleep 0.2; done")]
    for count, ((code, _, operator), (x, y, dx, dy)) in enumerate(zip(TRANSFORMS, STROKES), 1):
        remote += [f"move {x} {y}", "key 0x01", f"key {code}",
                   "serve " + shlex.join([*guest.ssh, locked(USER, count)])]
        remote += [f"move {x + dx * i} {y + dy * i}" for i in range(1, 11)]
        remote += [f"click {x + dx * 10} {y + dy * 10}",
                   "serve " + shlex.join([*guest.ssh, done(USER, operator)])]
    guest.client(*remote, options=options)
    judge(USER, "remote desktop")

    local = "test"
    guest.driver("login")
    guest.driver("app", "sh", "-c", f"WAYLAND_DEBUG=client exec {start} /tmp/rdp-grab.{local} "
                 f"> /tmp/rdp-blender.{local}.log 2>&1")
    guest.command(f"until [ -s /tmp/rdp-grab.{local} ]; do sleep 0.2; done")
    for count, ((_, key, operator), (x, y, dx, dy)) in enumerate(zip(TRANSFORMS, STROKES), 1):
        guest.driver("move", str(x), str(y))
        guest.driver("keys", "esc", key)
        guest.command(locked(local, count))
        for i in range(1, 11):
            guest.driver("move", str(x + dx * i), str(y + dy * i))
        guest.driver("click", str(x + dx * 10), str(y + dy * 10))
        guest.command(done(local, operator))
    judge(local, "the machine's tablet")


def keyring(guest):
    """Open the login keyring over RDP, as keyring.py beside this file does."""
    sys.path.insert(0, str(HERE))
    from keyring import both  # pylint: disable=import-outside-toplevel
    both(guest)


def lock(guest):
    """Let the screen saver lock remote desktops, as lock.py beside this file does."""
    sys.path.insert(0, str(HERE))
    from lock import both  # pylint: disable=import-outside-toplevel
    both(guest)


# The disk of each case that boots a machine, and its parts in order.
CASES = {
    "memory": ("memory.disk", (accounts, desktop, fallback, reboot)),
    "xfce": ("xfce.disk", (accounts, xfce, keyboard, navigation, clipboard)),
    "sessions": ("xfce.disk", (sessions,)),
    "idle": ("xfce.disk", (idle,)),
    "keyring": ("xfce.disk", (keyring,)),
    "blender": ("blender.disk", (blender,)),
    "lock": ("lock.disk", (lock,)),
}


def machine(top, name):
    """Run the parts of the case `name` on a machine of its own, and shut it
    down on every exit."""
    scratch = Path(os.environ.get("TMPDIR") or ROOT / "build/tmp")
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="rdp-installed.", dir=scratch) as directory:
        disk, parts = CASES[name]
        guest = Guest(top / "rdp-probe", Path(directory), top / disk)
        try:
            guest.start()
            for part in parts:
                print(f"rdp-installed: {name}: checking {part.__name__}")
                part(guest)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as why:
            print(getattr(why, "output", None) or "", file=sys.stderr)
            if guest.master is not None and guest.ssh:
                print(guest.command(f"{LISTENER}; "
                                    "journalctl -b --no-pager -o short-monotonic | tail -n 150"),
                      file=sys.stderr)
            else:
                for log in (guest.state / "qemu.log", guest.state / "serial.log"):
                    if log.is_file():
                        print(log.read_text(errors="replace"), file=sys.stderr)
            raise
        finally:
            guest.stop()


def main(args):
    """Run the cases `args` names; returns the exit status."""
    args = [a for a in args if a != "--patient"]
    names = (*CASES, "graphics")
    if not args or [a for a in args[1:] if a not in names]:
        print("usage: check.py [--patient] DIR [memory | xfce | sessions | idle | keyring | "
              "blender | lock | graphics ...]", file=sys.stderr)
        return 2
    top = Path(args[0]).resolve()
    signal.signal(signal.SIGHUP, stop_on_signal)
    signal.signal(signal.SIGTERM, stop_on_signal)
    status = 0
    for name in args[1:] or names:
        try:
            if name == "graphics":
                graphics(top)
            else:
                machine(top, name)
        except (OSError, RuntimeError, subprocess.CalledProcessError) as why:
            print(f"rdp-installed: {name}: fail: {why}", flush=True)
            status = 1
        else:
            print(f"rdp-installed: {name}: pass", flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
