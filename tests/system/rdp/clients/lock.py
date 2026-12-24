"""lock.py: a locked remote desktop on the installed system in QEMU, the case
`lock` of check.py.

Two accounts have a desktop each, whose screen saver starts after an idle
minute. The first one's lock comes with the saver and the second one's a
minute after it. A client that takes a locked desktop must see the prompt with
no key pressed, whatever its size, and one that takes a desktop hidden by the
saver alone must see the desktop. Clients that come and go without input must
not put the lock off. Text goes to the prompt and to a terminal by its
characters' codes, as a client with an on-screen keyboard sends it.
"""

import shlex

from check import USER
from sessions import Desk

OTHER = "rdptest2"
PASSWORDS = {USER: "\u0441\u044b\u0440 Lock-1", OTHER: "Lock-2"}
SETTINGS = """<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfce4-screensaver" version="1.0">
  <property name="saver" type="empty">
    <property name="idle-activation" type="empty">
      <property name="delay" type="int" value="1"/>
    </property>
  </property>
  <property name="lock" type="empty">
    <property name="saver-activation" type="empty">
      <property name="delay" type="int" value="{delay}"/>
    </property>
  </property>
</channel>
"""
SAVER = "org.xfce.ScreenSaver /org/xfce/ScreenSaver org.xfce.ScreenSaver"


def box(width, height, scale=1):
    """The upper left corner of the prompt's box, in the middle of a screen."""
    return f"pixel {width // 2 - 148 * scale} {height // 2 - 89 * scale} 2d2e30"


# What a client of 1366x768 sees: the prompt's box, and the Home icon of a
# desktop with nothing over it. Both have the desktop's wallpaper behind them,
# and the screen is black under the saver.
PROMPT = box(1366, 768)
DESKTOP = "pixel 63 60 a4caee"
WALLPAPER = "pixel 1300 300 a75220"
# The prompt says that a password was wrong in a bar across its middle, which
# has the same colour before, while it checks the password.
WRONG = "pixel 540 408 b14d30"
# The saver and its prompt by their command lines, as patterns that do not match
# the shell that looks for them.
DAEMON = "[x]fce4-screensaver$"
DIALOG = "[x]fce4-screensaver-dialog"
# Clients come and go ten seconds apart, at most this many: more than a minute
# of the first saver, its lock's minute and as much again.
VISITS = 18


def save_settings(guest, desk, delay):
    """Give the saver of the account's next desktop its times in minutes."""
    path = ".config/xfce4/xfconf/xfce-perchannel-xml"
    guest.command(f"runuser -u {desk.user} -- sh -ec " + shlex.quote(f"""
        mkdir -p ~/{path}
        printf %s {shlex.quote(SETTINGS.format(delay=delay))} > ~/{path}/xfce4-screensaver.xml"""))


def active(desk):
    """Whether the saver hides the desktop. The call starts no saver, so one
    that ended fails it."""
    return desk.run(f"busctl --user --auto-start=no call {SAVER} GetActive") == "b true"


def served(desk, script):
    """The probe's `serve` of a script in the desktop, whose functions tell
    whether the saver hides the desktop and whether the prompt is up."""
    head = f"""hidden() {{
            state=$(busctl --user --auto-start=no call {SAVER} GetActive) || exit 1
            [ "$state" = 'b true' ]
        }}
        prompt() {{ pgrep -u "$(id -u)" -f '{DIALOG}' > /dev/null; }}
        """
    return "serve " + shlex.join([*desk.guest.ssh,
                                  f"/run/as {desk.user} sh -ec {shlex.quote(head + script)}"])


def prompted(desk):
    """Wait for the prompt of a locked desktop, which must stay locked."""
    return served(desk, """until prompt; do
            hidden || { echo 'lock: a client opened the desktop' >&2; exit 1; }
            sleep 0.2; done""")


def opened(desk):
    """Wait until the saver hides the desktop no more."""
    return served(desk, "while hidden; do sleep 0.2; done")


def refused(desk):
    """Wait until PAM has refused a password at the prompt that is up, by the
    journal's line of the prompt's own process."""
    return "serve " + shlex.join([*desk.guest.ssh, f"""
        p=$(pgrep -n -u {desk.user} -f '{DIALOG}') || exit 1
        until journalctl -q -b --no-pager -o cat _PID=$p SYSLOG_IDENTIFIER=xfce4-screensaver-dialog |
                grep -q 'authentication failure'; do
            kill -0 $p || exit 1
            sleep 0.2; done"""])


def shown(desk):
    """Wait until a desktop that is not locked is seen, with no prompt."""
    return served(desk, """while hidden; do
            ! prompt || { echo 'lock: locked before its time' >&2; exit 1; }
            sleep 0.2; done""")


def end(desk, pattern):
    """End the desktop's programs whose command lines match, and wait for it."""
    desk.run(f"""pkill -u "$(id -u)" -f '{pattern}' || :
        while pgrep -u "$(id -u)" -f '{pattern}' > /dev/null; do sleep 0.2; done""")


def dismiss(desk):
    """End the prompt, as its own minute without a key does."""
    end(desk, DIALOG)
    if not active(desk):
        raise RuntimeError("the end of the prompt opened the desktop")


def terminal(guest, desk):
    """Type into a terminal of the open desktop by characters' codes, each of
    the two that a client may send for its Enter among them."""
    guest.command(f"setsid -f /run/as {desk.user} xfce4-terminal --geometry 60x20 "
                  "-x sh -c 'exec cat > /tmp/typed' > /dev/null 2>&1 < /dev/null")
    desk.run("wlrctl toplevel waitfor app_id:xfce4-terminal state:active")
    typed(desk, "\u0441\u044b\u0440 \u04e9\u04a3\u04af a-Z", 1, "\r")
    typed(desk, "line feed", 2, "\n")
    print("rdp-installed: lock: a terminal takes text and Enter by their characters' codes")


def typed(desk, text, count, enter):
    """Type a line and require it as the terminal's line number `count`."""
    desk.client("frame", DESKTOP, f"unicode {text}", f"unicode {enter}", served(
        desk, f"until [ $(wc -l < /tmp/typed) -ge {count} ]; do sleep 0.2; done"))
    if (got := desk.run(f"sed -n {count}p /tmp/typed")) != text:
        raise RuntimeError(f"the terminal read {got!r}, not {text!r}")


def visits(guest, one, two):
    """Have clients come and go without input until both desktops are locked,
    the first with its saver and the second a minute after it. A client that
    takes a desktop hidden by the saver sees the prompt, or the desktop when
    it is not locked, which must not put the lock off."""
    seen = locked = first = False
    for _ in range(VISITS):
        guest.command("sleep 10")
        if active(one):
            one.client("frame", prompted(one), PROMPT)
            first = True
        else:
            one.client("frame")
        if not active(two):
            two.client("frame")
        elif not seen:
            two.client("frame", shown(two), DESKTOP)
            seen = True
            print("rdp-installed: lock: a client saw the desktop behind a saver not yet locked")
        else:
            two.client("frame", prompted(two), PROMPT, WALLPAPER)
            locked = True
        if first and locked:
            print("rdp-installed: lock: clients that came and went without input saw the "
                  "prompt, over the desktop's wallpaper, and did not put the lock off")
            return
    raise RuntimeError(f"clients without input put a lock off: with the saver {first}, "
                       f"a minute after it {locked}")


def sizes(guest, desk):
    """A client of any size sees the prompt of a locked desktop at once, and
    one that makes its screen smaller keeps it, in the place it had."""
    def client(size, *commands, scale=100):
        guest.client("frame", *commands, user=desk.user, password=desk.password,
                     options=(f"/size:{size}", f"/scale-desktop:{scale}", "/kbd:unicode"))

    dismiss(desk)
    client("1280x720", prompted(desk), box(1280, 720))
    client("1600x900", prompted(desk), box(1600, 900), "resize 1024 768",
           "size 1024 768", box(1600, 900))
    dismiss(desk)
    client("800x1400", prompted(desk), box(800, 1400, 2), scale=200)
    print("rdp-installed: lock: clients of other sizes saw the prompt")


def unlock(desk, enter):
    """A wrong password is refused, and the right one opens the desktop, both
    typed by characters' codes."""
    dismiss(desk)
    desk.client("frame", prompted(desk), PROMPT, "unicode not-it", f"unicode {enter}", WRONG,
                refused(desk), served(desk, "hidden"))
    if not active(desk):
        raise RuntimeError("a wrong password opened the desktop")
    dismiss(desk)
    desk.client("frame", prompted(desk), PROMPT, f"unicode {PASSWORDS[desk.user]}",
                f"unicode {enter}", opened(desk), DESKTOP)


def stopped(desk):
    """A client starts no saver in a desktop whose saver was ended."""
    end(desk, DAEMON)
    desk.client("frame", served(desk, f"""
        while pgrep -u "$(id -u)" -f '[r]dp-xfce show' > /dev/null; do sleep 0.2; done
        ! pgrep -u "$(id -u)" -f '{DAEMON}'"""), DESKTOP)


def both(guest):
    """Run every group of checks on the guest, which has started."""
    one = Desk(guest, USER, guest.password)
    two = Desk(guest, OTHER, guest.command("cat /run/rdp-fixture/password2"))
    lines = "\n".join(f"{user}:{password}" for user, password in PASSWORDS.items())
    guest.command(f"printf '%s\n' {shlex.quote(lines)} | chpasswd")
    for desk, delay in ((one, 0), (two, 1)):
        save_settings(guest, desk, delay)
        desk.client("frame", DESKTOP)
    terminal(guest, one)
    visits(guest, one, two)
    sizes(guest, one)
    unlock(one, "\n")
    unlock(two, "\r")
    print("rdp-installed: lock: a wrong password was refused and the right one opened "
          "the desktop, typed by their characters' codes")
    typed(one, "after the lock", 3, "\r")
    stopped(two)
