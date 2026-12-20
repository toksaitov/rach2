"""sessions.py: two remote users at once on the installed system in QEMU, the
case `sessions` of check.py.

Each user has a client of its own, at the same time, and the checks look from
inside the guest at what one desktop can see of the other and at what a session
leaves.
"""

from pathlib import Path
import signal

from check import COPY, editor, tone

FIRST, SECOND = "rdptest", "rdptest2"
SELECT = "chord 0x1d 0x1e"
OPTIONS = ("/size:1366x768", "/kbd:unicode", "/sound:sys:probe")
# The xfconf channel of a setting saved in each account's ~/.config before its
# desktop starts, whose one property names the account.
CHANNEL = "rach2-sessions"


class Desk:
    """One user of the guest, with a client's shared directory on this host."""

    def __init__(self, guest, user, password):
        self.guest = guest
        self.user = user
        self.password = password
        self.drive = guest.state / f"drive-{user}"
        self.drive.mkdir()
        self.steps = 0
        self.held = None

    def options(self):
        """FreeRDP's options for this user's client."""
        return (*OPTIONS, f"/drive:home,{self.drive}")

    def client(self, *commands, **how):
        """Run a client to its end."""
        self.guest.client(*commands, user=self.user, password=self.password,
                          options=self.options(), **how)

    def hold(self, *commands, quiet=False):
        """Connect a client that stays until release(), once it did commands.
        With quiet, the client fails at its release if any sound reached it
        while it was held."""
        self.steps += 1
        stem = self.guest.state / f"{self.user}-{self.steps}"
        self.held = (self.guest.start_client(
            *commands, f"run touch {stem}.ready {stem}.go",
            f"{'quiet' if quiet else 'until'} {stem}.go go",
            user=self.user, password=self.password, options=self.options()), stem)
        while not Path(f"{stem}.ready").exists():
            if self.held[0].poll() is not None:
                raise RuntimeError(f"the client of {self.user} ended early")
            signal.sigtimedwait((), 0.1)

    def release(self, ended=False):
        """Let the held client go, or require that the server ended it."""
        client, stem = self.held
        if not ended:
            Path(f"{stem}.go").write_text("go\n")
        if (client.wait() != 0) != ended:
            raise RuntimeError(f"the held client of {self.user} went wrong")

    def run(self, command):
        """Run a shell command in this user's desktop and return its output. It
        stops at its first failure, so that each line of a script is a check."""
        return self.guest.command(f"/run/as {self.user} sh -ec {quote(command)}")

    def fails(self, command, reason):
        """Require a shell command in this user's desktop to fail, saying why."""
        self.run(f"if out=$({{ {command}; }} 2>&1); then echo it worked; exit 1; fi; "
                 f"case $out in *{quote(reason)}*) ;; *) echo \"$out\"; exit 1 ;; esac")

    def runtime(self):
        """The session's own runtime directory."""
        return self.run("echo $XDG_RUNTIME_DIR")

    def session(self):
        """The logind session of the desktop, by its number."""
        return self.guest.command(
            f"p=$(pgrep -u {self.user} -x rdp-session); "
            "sed -n 's/.*session-\\([a-z0-9]*\\)[.]scope$/\\1/p' /proc/$p/cgroup")


def quote(text):
    """Quote a word for the shell."""
    return "'" + text.replace("'", "'\\''") + "'"


def passed(what):
    """Name a group of checks that passed."""
    print(f"rdp-sessions: pass: {what}", flush=True)


def separate(guest, one, two):
    """Two logind sessions, each with its own directories, bus and rights."""
    numbers = [desk.session() for desk in (one, two)]
    if not all(numbers) or numbers[0] == numbers[1]:
        raise RuntimeError(f"the logind sessions are {numbers}")
    for desk, number in zip((one, two), numbers):
        shown = guest.command(f"loginctl show-session {number} -p Name -p Remote -p Service "
                              "-p Type -p Class -p Seat -p Active")
        for line in (f"Name={desk.user}", "Remote=yes", "Service=rdp-session", "Type=wayland",
                     "Class=user", "Active=yes"):
            if line not in shown.splitlines():
                raise RuntimeError(f"session {number} has no {line}:\n{shown}")
        if "Seat=seat0" in shown:
            raise RuntimeError("a remote session took the seat")
        guest.command(f"""
            set -e
            d={desk.runtime()}
            test "$(stat -c '%U %a' "$d")" = "{desk.user} 700"
            for p in $(pgrep -u {desk.user} -f labwc); do
                grep -q 'session-{number}[.]scope$' "/proc/$p/cgroup"
                grep -q '^CapEff:[[:space:]]*0*$' "/proc/$p/status"
                grep -q '^CapAmb:[[:space:]]*0*$' "/proc/$p/status"
            done
            test -z "$(tr '\\000' '\\n' < /proc/$(pgrep -u {desk.user} -x rdp-session)/environ |
                grep -i 'pass\\|cred')"
        """)
    if one.run("echo $DBUS_SESSION_BUS_ADDRESS") == two.run("echo $DBUS_SESSION_BUS_ADDRESS"):
        raise RuntimeError("the two desktops share a bus")
    for a, b in ((one, two), (two, one)):
        d = b.runtime()
        b.run("test -S $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY && test -S $XDG_RUNTIME_DIR/rdp-pulse")
        a.fails(f"ls {d}", "Permission denied")
        a.fails(f"WAYLAND_DISPLAY={d}/wayland-0 wl-paste -l", "ailed to connect")
        a.fails(f"PULSE_SERVER=unix:{d}/rdp-pulse pactl info", "Connection failure")
        bus = b.run("echo $DBUS_SESSION_BUS_ADDRESS")
        a.fails(f"DBUS_SESSION_BUS_ADDRESS='{bus}' dbus-send --session --print-reply "
                "--dest=org.freedesktop.DBus / org.freedesktop.DBus.GetId",
                "Failed to open connection")
        a.run(f"! cat /proc/$(pgrep -u {b.user} -x rdp-session)/environ 2> /dev/null")
    guest.serving()
    passed("two sessions, two desktops, each closed to the other")


def save_setting(guest, desk):
    """Save a setting in the account's ~/.config, where Xfce keeps those of a
    desktop at the machine, before the account's remote desktop starts."""
    xml = ('<?xml version="1.0" encoding="UTF-8"?>\n'
           f'<channel name="{CHANNEL}" version="1.0">\n'
           f'  <property name="account" type="string" value="{desk.user}"/>\n'
           '</channel>\n')
    path = "$HOME/.config/xfce4/xfconf/xfce-perchannel-xml"
    guest.command(f"runuser -u {desk.user} -- sh -ec "
                  + quote(f'mkdir -p "{path}"; printf %s {quote(xml)} > "{path}/{CHANNEL}.xml"'))


def settings(guest, one, two):
    """Each remote desktop reads and writes its account's ~/.config and
    ~/.cache, as a desktop at the machine does: its panel has them in its
    environment, and its xfconfd serves the setting saved there before the
    desktop started."""
    for desk in (one, two):
        home = guest.command(f"getent passwd {desk.user} | cut -d: -f6")
        found = guest.command(f"p=$(pgrep -o -u {desk.user} xfce4-panel); "
                              "tr '\\000' '\\n' < /proc/$p/environ | "
                              "grep '^XDG_CONFIG_HOME=\\|^XDG_CACHE_HOME=' | sort")
        want = f"XDG_CACHE_HOME={home}/.cache\nXDG_CONFIG_HOME={home}/.config"
        if found != want:
            raise RuntimeError(f"the desktop of {desk.user} has {found!r}, not {want!r}")
        saved = desk.run(f"xfconf-query -c {CHANNEL} -p /account")
        if saved != desk.user:
            raise RuntimeError(f"the desktop of {desk.user} reads {saved!r} from its saved setting")
    passed("each desktop has its account's ~/.config and ~/.cache, and the setting saved there")


def input_and_sound(guest, one, two):
    """Keys, text copied and a tone stay on the desktop that they were for.
    The second client is held, and listens, through the whole of the tone that
    the first one hears."""
    for desk in (one, two):
        editor(guest, desk.user)
    two.hold("frame", "pixel 550 375 ffffff", "click 550 375", "key 0x23 0x17", SELECT, COPY,
             "expect-clip hi", quiet=True)
    one.client("frame", "pixel 550 375 ffffff", "click 550 375", "unicode for one", SELECT, COPY,
               "expect-clip for one",
               "serve " + " ".join(map(quote, [*guest.ssh, f"/run/as {one.user} "
                                               "paplay /run/rdp-tone.wav"])) + " & true",
               "sound", "wait 1500")
    two.release()
    two.client("frame", SELECT, COPY, "expect-clip hi", "nosound 1000")
    if one.run("wl-paste -n") != "for one" or two.run("wl-paste -n") != "hi":
        raise RuntimeError("the desktops share a clipboard")
    passed("input, the clipboard's text and sound stay with their user")


def files(guest, one, two):
    """Files and drives need their permissions, and only their user sees them."""
    (one.drive / "letter.txt").write_text("from the client\n")
    (two.drive / "other.txt").write_text("another's\n")
    one.hold("frame")
    one.run("test ! -e $XDG_RUNTIME_DIR/client/drives")
    one.release()
    guest.command(f"rdp-cred -p /run/rdpd.pid allow {one.user} files")
    for desk in (one, two):
        guest.command(f"rdp-cred -p /run/rdpd.pid allow {desk.user} drives")
    one.hold("frame", f"clip-files {one.drive / 'letter.txt'}")
    two.hold("frame", f"clip-files {two.drive / 'other.txt'}")
    for desk, name in ((one, "letter.txt"), (two, "other.txt")):
        desk.run(f"""d=$XDG_RUNTIME_DIR/client/drives/home
            until test -e $d/{name}; do pgrep -u {desk.user} -x rdp-files > /dev/null || exit 1
                sleep 0.2; done
            echo "from $USER" > $d/made && mkdir $d/sub && mv $d/made $d/sub/kept""")
        if not (desk.drive / "sub/kept").is_file():
            raise RuntimeError("the client has no file that the desktop made")
    # A desktop without the permission is offered no files.
    two.run("! wl-paste -l 2> /dev/null | grep -q uri-list")
    one.run("""until wl-paste -l 2> /dev/null | grep -q uri-list; do sleep 0.2; done
        f=$(wl-paste -t text/uri-list | tr -d '\\r' | sed 's,^file://,,')
        test "$(cat "$f")" = 'from the client'
        grep -q "^file://$XDG_RUNTIME_DIR/client Client$" $XDG_CONFIG_HOME/gtk-3.0/bookmarks""")
    d = one.runtime()
    two.fails(f"ls {d}/client", "Permission denied")
    guest.command(f"! ls {d}/client/drives 2> /dev/null")
    # A permission taken back ends the connection and what it had mounted.
    guest.command(f"rdp-cred -p /run/rdpd.pid deny {one.user} drives")
    one.release(ended=True)
    guest.command(f"until ! grep -q ' {d}/client ' /proc/mounts; do sleep 0.2; done")
    one.run("! wl-paste -l 2> /dev/null | grep -q uri-list")
    two.run("cat $XDG_RUNTIME_DIR/client/drives/home/other.txt")
    two.release()
    guest.command("until ! grep -q rdp-client /proc/mounts; do sleep 0.2; done; "
                  "! pgrep -x rdp-files")
    passed("files and drives by permission, for their user alone, gone with the connection")


def restart(guest, one, two):
    """A restart of the listener ends the connections and keeps the desktops."""
    before = [desk.session() for desk in (one, two)]
    one.hold("frame")
    guest.command("systemctl restart rdpd")
    one.release(ended=True)
    one.client("frame", SELECT, COPY, "expect-clip for one")
    if [desk.session() for desk in (one, two)] != before:
        raise RuntimeError("a restart of rdpd lost a desktop")
    passed("a restart of the listener keeps both desktops")


def log_out(guest, desk):
    """Log the user out of the desktop and require that nothing is left."""
    d, number = desk.runtime(), desk.session()
    uid = guest.command(f"id -u {desk.user}")
    desk.run("setsid -f sh -c 'trap \"\" TERM HUP; while :; do sleep 1; done' > /dev/null 2>&1; "
             "echo secret > $XDG_RUNTIME_DIR/left")
    desk.hold("frame")
    # Xfce refuses a logout until it is idle, its state 1.
    desk.run("""until dbus-send --session --print-reply --dest=org.xfce.SessionManager \\
            /org/xfce/SessionManager org.xfce.Session.Manager.GetState | grep -q 'uint32 1$'
        do sleep 0.5; done""")
    desk.run("setsid -f xfce4-session-logout --logout --fast > /dev/null 2>&1")
    desk.release(ended=True)
    guest.command(f"""
        while loginctl show-session {number} > /dev/null 2>&1; do sleep 0.5; done
        while test -e /run/user/{uid}; do sleep 0.5; done
        test ! -e {d} && ! pgrep -u {desk.user} && ! grep -q {d} /proc/mounts
    """)
    return number


def logout(guest, one, two):
    """A logout leaves nothing of one session and all of the other."""
    number = log_out(guest, one)
    two.client("frame", SELECT, COPY, "expect-clip hi")
    one.client("frame")
    if one.session() in ("", number):
        raise RuntimeError("the next logon did not get a new session")
    guest.serving()
    passed("a logout leaves no process, mount or directory, and the other desktop stays")


def local(guest, one, two):
    """A login at the machine and the remote desktops leave each other alone."""
    guest.driver("login")
    seat = guest.command("loginctl show-seat seat0 -p ActiveSession --value")
    two.client("frame", SELECT, COPY, "expect-clip hi")
    log_out(guest, one)
    if guest.command(f"loginctl show-session {seat} -p Name -p Active --value") != "test\nyes":
        raise RuntimeError("the local session is no longer the seat's")
    guest.command("pgrep -u test xfce4-panel")
    two.client("frame", SELECT, COPY, "expect-clip hi")
    passed("a local login beside two remote ones, and a remote logout beside it")


def both(guest):
    """Run every group of checks on the guest, which has started."""
    one = Desk(guest, FIRST, guest.password)
    two = Desk(guest, SECOND, guest.command("cat /run/rdp-fixture/password2"))
    for desk in (one, two):
        save_setting(guest, desk)
    two.hold("frame")
    one.client("frame")
    separate(guest, one, two)
    settings(guest, one, two)
    two.release()
    tone(guest)
    input_and_sound(guest, one, two)
    files(guest, one, two)
    restart(guest, one, two)
    logout(guest, one, two)
    local(guest, one, two)
