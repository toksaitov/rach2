#!/usr/bin/env python3
"""dialog.py: whether the desktop draws the dialog that asks for a password.

Usage: dialog.py

Logs the account startbench in as login.py does, on an output that no panel
shows, and has polkit check an action for its session that wants the account's
own password: `settings.modify.own` of NetworkManager, which a session away
from the seat may do only with it. Nothing is changed, whatever the answer,
and no other account is named. The dialog has passed when its window is there,
polkit's helper waits for the password, and the check has not ended two
seconds later. Then the script closes the window, which cancels it, and the
check has to say so. It prints each of these and what polkit's helper wrote to
the journal. The picture is out/dialog.png.

The network applet stays out of the session, since its own request would open
a dialog for an administrator. Runs as root on Rach2, exits 0 when all is as
it should be, and ends the session however it ends.
"""

import os
import signal
import subprocess
import sys
import time

import login
import start
import zoom

ACTION = "org.freedesktop.NetworkManager.settings.modify.own"
AGENT = "polkit-gnome-authentication-agent-1"
APPLET = start.HOME + "/.config/autostart/nm-applet.desktop"


def until(what, seconds, found):
    """Wait until `found` gives something, and give it; end the run when it
    does not within `seconds` or somebody signs in."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        login.alone()
        got = found()
        if got:
            return got
        time.sleep(0.2)
    sys.exit("dialog: no %s after %d s" % (what, seconds))


def helpers():
    """The helpers of polkit that wait for a password."""
    return login.sh("pgrep", "-f", "polkit-agent-helper-1").split()


def ask():
    """Have the dialog drawn, and cancel it; returns whether all was well."""
    env = dict(x.split("=", 1) for x in start.text(start.RUN + "/env").split("\0") if "=" in x)
    desk = zoom.Desktop({k: env[k] for k in ("XDG_RUNTIME_DIR", "WAYLAND_DISPLAY")})
    until("agent of polkit", 20, lambda: login.sh("pgrep", "-u", start.USER, "-f", AGENT))
    time.sleep(2)  # the agent registers with polkit once it runs
    pid = login.sh("pgrep", "-o", "-u", start.USER, "xfce4-panel").strip()
    subject = "%s,%s,%d" % (pid, start.stat("/proc/%s/stat" % pid)[1][19], start.UID)
    desk.toplevels(0.5)
    cursor = login.sh("journalctl", "-b", "-q", "-n", "1", "-o", "cat", "--show-cursor").split("-- cursor: ")[-1].strip()
    before, t0 = dict(desk.tops), time.monotonic()

    def shown():
        """The windows that came after the question, which must stand."""
        if check.poll() is not None:
            sys.exit("dialog: pkcheck ended with %d and no window: %s" % (check.returncode, check.stdout.read().strip()))
        desk.wl.dispatch(0.1)
        return [h for h, top in desk.tops.items() if before.get(h) is not top and top["title"]]

    with subprocess.Popen(["pkcheck", "--action-id", ACTION, "--process", subject, "-u"], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as check:
        try:
            window = until("window of the dialog", 15, shown)[0]
            print("dialog: window %.2f s after the question: %s" % (time.monotonic() - t0, desk.tops[window]["title"]))
            time.sleep(2)
            desk.wl.roundtrip()
            waits = check.poll() is None and bool(helpers()) and window in desk.tops
            print("dialog: two seconds later the check %s" % ("still waits" if waits else "or its window has ended"))
            with open(start.OUT + "dialog.png", "wb") as f:
                f.write(desk.capture().png())
            if window in desk.tops:
                desk.wl.send(window, 5)
                desk.wl.roundtrip()
            said = check.communicate(timeout=10)[0].strip()
            print("dialog: closed: pkcheck ends with %d: %s" % (check.returncode, said))
        finally:
            check.kill()
    time.sleep(1)  # the helper ends after the check does
    login.sh("journalctl", "--sync")
    lines = login.sh("journalctl", "-b", "-q", "-o", "cat", "-t", "polkit-agent-helper-1", "--after-cursor", cursor)
    print("dialog: the helper wrote:\n  " + "\n  ".join(lines.splitlines()))
    return waits and check.returncode != 0 and "Pidfd not supported" not in lines


def main():
    """Log in, ask, and leave no session behind."""
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    good = False
    try:
        login.alone()
        login.sh("runuser", "-u", start.USER, "--", "mkdir", "-p", os.path.dirname(APPLET))
        with open(APPLET, "w", encoding="ascii") as f:
            f.write(login.HIDDEN)
        login.lists = list  # no program starts, so drop.py has no lists to follow
        login.login(False)
        good = ask()
    finally:
        login.logout()
        if os.path.exists(APPLET):
            os.remove(APPLET)
    print("dialog: %s" % ("PASS" if good else "FAIL"))
    return 0 if good else 1


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    sys.exit(main())
