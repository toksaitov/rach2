"""idle.py: a remote desktop whose screen's timer ran out, on the installed
system in QEMU, the case `idle` of check.py.

The same power manager's settings, a screen off after one idle minute, are
given to a remote desktop and to a desktop at the machine. The first must keep
its picture and the second lose its own until a key wakes it, and neither may
lose its programs. Then the remote desktop's output is switched off and
removed, and the compositor drops the session, with a client and without.
"""

import shlex

from check import COPY, USER, editor, png_read
from sessions import SELECT, Desk

LOCAL = "test"
# Idle seconds after which the timer of a minute has run out too, though the
# desktop starts its power manager some seconds after its panel.
IDLE = 90
SETTINGS = """<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfce4-power-manager" version="1.0">
  <property name="xfce4-power-manager" type="empty">
    <property name="dpms-enabled" type="bool" value="true"/>
    <property name="dpms-on-ac-sleep" type="uint" value="0"/>
    <property name="dpms-on-ac-off" type="uint" value="1"/>
  </property>
</channel>
"""
SAYS = "journalctl -b --no-pager -o cat | grep '^rdp-session: '"
# Shut down each of the session's connections to the compositor, by copies of
# their descriptors, as the compositor does to a client it gives up.
DROP = """
import ctypes, os, socket, sys
pid, cut = int(sys.argv[1]), 0
libc = ctypes.CDLL(None, use_errno=True)
process = os.pidfd_open(pid)
for name in os.listdir(f"/proc/{pid}/fd"):
    if not os.readlink(f"/proc/{pid}/fd/{name}").startswith("socket:"):
        continue
    fd = libc.syscall(438, process, int(name), 0)  # pidfd_getfd
    if fd < 0:
        sys.exit(os.strerror(ctypes.get_errno()))
    with socket.socket(fileno=fd) as s:
        try:
            peer = s.getpeername()
        except OSError:
            continue
        if isinstance(peer, str) and "/wayland-" in peer:
            s.shutdown(socket.SHUT_RDWR)
            cut += 1
sys.exit(0 if cut == 2 else f"{cut} connections to the compositor, not 2")
"""


def set_timer(guest, user, directory):
    """Give the power manager of the user's next desktop a timer of a minute."""
    path = f"{directory}/xfce4/xfconf/xfce-perchannel-xml"
    guest.command(f"runuser -u {user} -- sh -ec {shlex.quote(f'''
        mkdir -p ~/{path}
        printf %s {shlex.quote(SETTINGS)} > ~/{path}/xfce4-power-manager.xml''')}")


def changed(before, after):
    """The share of the pixels in which two pictures of the screen differ, 1
    when their sizes do."""
    (width, height, old), (w, h, new) = png_read(before), png_read(after)
    if (width, height) != (w, h):
        return 1
    count = sum(a[i:i + 3] != b[i:i + 3] for a, b in zip(old, new)
                for i in range(0, 3 * width, 3))
    return count / (width * height)


def same(before, after):
    """Whether two pictures of the screen differ in less than a twentieth of
    their pixels, as by a clock and a pointer."""
    return changed(before, after) < 1 / 20


def level(data):
    """The mean of a picture's red, green and blue, from 0 for black to 255."""
    width, height, rows = png_read(data)
    return sum(sum(row[:3 * width]) for row in rows) / (3 * width * height)


def dark(guest):
    """Whether the machine's own screen is off."""
    return guest.command("grep -qx Off /sys/class/drm/card*-*/dpms && echo off || :") == "off"


def picture(guest):
    """The machine's own screen, as a PNG file's bytes."""
    path = guest.state / "screen.png"
    guest.driver("shot", str(path))
    return path.read_bytes()


def says(guest):
    """What the remote session has said. It is in the session's scope, so that
    the journal of rdpd's unit lacks it."""
    return guest.command(f"journalctl --sync; {SAYS}")


def programs(guest, user):
    """The processes of the user's compositor, panel and editor."""
    return guest.command(f"pgrep -u {user} 'labwc|xfce4-panel|mousepad'")


def remote_timer(guest, desk):
    """An idle minute, which the compositor counts, passes over a remote
    desktop with a client."""
    desk.run(f"""
        idle_dir= timer=
        cleanup() {{
            if [ -n "$timer" ]; then
                kill "$timer" 2>/dev/null || :
                wait "$timer" 2>/dev/null || :
            fi
            [ -z "$idle_dir" ] || rm -rf "$idle_dir"
        }}
        trap cleanup EXIT
        trap 'exit 1' HUP INT TERM
        idle_dir=$(mktemp -d "$XDG_RUNTIME_DIR/check-idle.XXXXXX")
        export idle_mark="$idle_dir/idle"
        swayidle -w timeout {IDLE} 'touch "$idle_mark"' &
        timer=$!
        until test -f "$idle_mark"; do
            if ! pgrep -u "$(id -u)" -x rdp-session > /dev/null; then
                echo "rdp-installed: the desktop ended before the idle notification" >&2
                exit 1
            fi
            if ! kill -0 "$timer" 2>/dev/null; then
                status=0
                wait "$timer" || status=$?
                timer=
                test ! -f "$idle_mark" || break
                echo "rdp-installed: swayidle exited before the idle notification ($status)" >&2
                exit 1
            fi
            sleep 1
        done
    """)
    lines = says(guest)
    if "the output is off" in lines or f"the desktop of {USER} ends" in lines:
        raise RuntimeError("a timer switched the remote desktop's output off: "
                           + "; ".join(lines.splitlines()[-3:]))
    desk.run("wlopm | grep -q 'HEADLESS-1 on'")
    print("rdp-installed: a remote desktop idle for over a minute kept its output and client")


def wake(guest):
    """Wait for the machine's own screen to go dark, and wake it by a key."""
    guest.command(f"""until grep -qx Off /sys/class/drm/card*-*/dpms; do
        pgrep -u {LOCAL} xfce4-panel > /dev/null || exit 1; sleep 1; done""")
    guest.driver("keys", "shift")
    print("rdp-installed: waiting for the local screen to wake")
    guest.command("until grep -qx On /sys/class/drm/card*-*/dpms; do sleep 0.2; done")


def settled(guest):
    """The machine's own screen once two pictures of it in a row agree."""
    last = picture(guest)
    while True:
        guest.command("sleep 1")
        now = picture(guest)
        if dark(guest):
            raise RuntimeError("the machine's screen went dark again before its picture settled")
        if same(last, now):
            return now
        last = now


def local_timer(guest, running):
    """The machine's own screen went dark, and a key brings its desktop back.

    The picture to come back is taken after a first dark minute, since a
    desktop just logged in may still be drawing its background on a loaded
    host, and a second minute then runs out."""
    print("rdp-installed: waiting for the local screen to go dark")
    wake(guest)
    before = settled(guest)
    print("rdp-installed: waiting for the local screen to go dark again")
    wake(guest)
    print("rdp-installed: waiting for the local picture to return")
    while not same(before, after := picture(guest)):
        # The minute ran out again without the picture, which never returns
        # while the screen is off.
        if dark(guest):
            raise RuntimeError(
                "the machine's screen went dark again before its picture returned: "
                f"{changed(before, after):.0%} of it differs, at levels {level(before):.0f} "
                f"before and {level(after):.0f} after")
        guest.command("sleep 1")
    if programs(guest, LOCAL) != running:
        raise RuntimeError("the desktop at the machine lost a program")
    print("rdp-installed: the machine's own screen went dark and woke with its desktop")


def lose(guest, desk, how, line):
    """Break what the session shows its desktop by, with the guest's command
    `how`, under a connected client and then with none. The session says each
    time, with `line`, that it has it back, and the work is still there."""
    def said():
        return says(guest).count(line)

    count = said()
    wait = (f"{how}; until [ \"$({SAYS} | grep -c '{line}')\" -gt {count} ]; "
            f"do pgrep -u {USER} -x rdp-session > /dev/null || exit 1; sleep 0.2; done")
    desk.client("frame", "serve " + shlex.join([*guest.ssh, wait]), SELECT,
                f"unicode work-{count}", SELECT, COPY, f"expect-clip work-{count}")
    guest.command(how)
    desk.client("frame", "pixel 550 375 ffffff", SELECT, COPY, f"expect-clip work-{count}")
    if said() != count + 2:
        raise RuntimeError(f"the session said {said() - count} times, not twice, that {line}")


def both(guest):
    """Run every group of checks on the guest, which has started."""
    set_timer(guest, LOCAL, ".config")
    set_timer(guest, USER, ".config")
    print("rdp-installed: opening the local desktop")
    guest.driver("login")
    guest.driver("app", "mousepad")
    desk = Desk(guest, USER, guest.password)
    desk.client("frame")
    editor(guest)
    desk.hold("frame", "pixel 550 375 ffffff", "click 550 375", "unicode unsaved", SELECT, COPY,
              "expect-clip unsaved")
    guest.command(f"/run/as -m {LOCAL} sh -c 'until wlrctl toplevel list | grep -q mousepad; "
                  "do sleep 0.2; done'")
    local, remote = programs(guest, LOCAL), programs(guest, USER)
    print(f"rdp-installed: waiting for {IDLE} remote idle seconds")
    remote_timer(guest, desk)
    desk.release()
    desk.client("frame", SELECT, COPY, "expect-clip unsaved")
    local_timer(guest, local)

    as_user = f"/run/as {USER} "
    lose(guest, desk, as_user + "wlopm --off HEADLESS-1", "the output is on again")
    lose(guest, desk, as_user + "wlr-randr --output HEADLESS-1 --off", "the output is on again")
    lose(guest, desk, f"python3 -c {shlex.quote(DROP)} $(pgrep -u {USER} -x rdp-session)",
         "connected to the compositor again")
    if programs(guest, USER) != remote or says(guest).count(f"the desktop of {USER} is up") != 1:
        raise RuntimeError("the remote desktop lost a program")
    print("rdp-installed: a remote desktop outlived its output and its compositor's connections")
