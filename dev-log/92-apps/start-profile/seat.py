#!/usr/bin/env python3
"""seat.py: a refused login and a good one of the account startbench at the
login window.

Usage: seat.py

Gives the account a password made for this run, types its name and another
password at the window as a person does, with the machine's keyboard and a
pointer of its own, and waits until PAM has written that it refused it, with
no session begun. Then it types the right one and waits for the desktop on
seat0. It prints the seconds
from Enter to the loaded panel, keeps a picture of the desktop, out/seat.png,
and logs the account out, after which the login window must be back.

The panel shows all of it, so announce it first. The window keeps the name of
the last login: that file is set aside unread and put back before the window
starts again, and no picture is taken of the window. The password is locked
again. Runs as root on Rach2 and exits 0 when all is as it should be.
"""

import glob
import os
import pwd
import re
import secrets
import signal
import struct
import subprocess
import sys
import time

import login
import start
import zoom
from dialog import until

KEEPER = pwd.getpwnam("greeter")
LAST = KEEPER.pw_dir + "/.cache/rach2-greeter/last"
LIGHT = "/sys/class/backlight/intel_backlight/brightness"
SCREEN = (1366, 768)
NAME, PASSWORD = (683, 365), (683, 413)  # the window's two fields
DIGITS = dict(zip("1234567890", range(2, 12)))
KEY_CTRL = 29


def chord(device, first, second):
    """Press `second` while `first` is held."""
    with open(device, "wb", buffering=0) as f:
        for code, value in ((first, 1), (second, 1), (second, 0), (first, 0)):
            f.write(struct.pack("=qqHHi", 0, 0, zoom.EV_KEY, code, value) + struct.pack("=qqHHi", 0, 0, zoom.EV_SYN, 0, 0))
            time.sleep(0.05)


def front():
    """The account whose session has the seat."""
    session = login.sh("loginctl", "show-seat", "seat0", "-P", "ActiveSession").strip()
    return login.sh("loginctl", "show-session", session, "-P", "Name").strip() if session else ""


def window():
    """Whether the login window has drawn itself on the seat."""
    return front() == KEEPER.pw_name and glob.glob("/run/user/%d/rach2-shown.*" % KEEPER.pw_uid)


def enter(password):
    """Type the name and `password` and press Enter; returns the time of it."""
    keys = dict(zoom.KEYS, **DIGITS)
    device = zoom.keyboard()
    desk = zoom.Desktop({"XDG_RUNTIME_DIR": "/run/user/%d" % KEEPER.pw_uid, "WAYLAND_DISPLAY": "wayland-0"})
    for place, words in ((NAME, start.USER), (PASSWORD, password)):
        login.alone()
        desk.click(*place, SCREEN)
        time.sleep(0.3)
        chord(device, KEY_CTRL, zoom.KEYS["a"])
        zoom.press(device, [keys[c] for c in words])
    began = time.monotonic()
    zoom.press(device, [zoom.KEY_ENTER])
    return began


def refused():
    """Type a password that is not the account's, and see it refused."""
    cursor = login.sh("journalctl", "-b", "-q", "-n", "1", "-o", "cat", "--show-cursor").split("-- cursor: ")[-1].strip()

    def said():
        """PAM's line on the account since then."""
        lines = login.sh("journalctl", "-b", "-q", "-o", "cat", "--after-cursor", cursor)
        return re.search(r"authentication failure;.*\buser=%s\b" % start.USER, lines)

    began = enter(secrets.token_hex(8))
    until("refusal by PAM", 15, said)
    print("seat: a wrong password is refused %.1f s after Enter" % (time.monotonic() - began))
    time.sleep(4)  # PAM's delay after a failure, and the window's answer
    if front() != KEEPER.pw_name or login.sh("loginctl", "list-sessions", "--no-legend").find(start.USER) >= 0:
        sys.exit("seat: a session began on a wrong password")


def log_in():
    """Try a wrong password, log in, and take a picture of the desktop."""
    password = secrets.token_hex(8)
    subprocess.run(["chpasswd"], input="%s:%s\n" % (start.USER, password), text=True, check=True)
    refused()
    began = enter(password)
    until("session of the account on the seat", 30, lambda: front() == start.USER)
    until("panel", 30, lambda: glob.glob("/run/user/%d/rach2-shown.*" % start.UID))
    print("seat: the panel has loaded %.1f s after Enter" % (time.monotonic() - began))
    if os.path.exists(LIGHT):
        print("seat: the light is at " + start.text(LIGHT).strip())
        with open(LIGHT, "w", encoding="ascii") as f:
            f.write("1")
    time.sleep(3)
    desk = zoom.Desktop({"XDG_RUNTIME_DIR": "/run/user/%d" % start.UID, "WAYLAND_DISPLAY": "wayland-0"})
    with open(start.OUT + "seat.png", "wb") as f:
        f.write(desk.capture().png())


def main():
    """Log in and out, and leave the window and the account as they were."""
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    aside = LAST + ".aside"
    until("login window", 10, window)
    had = os.path.exists(LAST)
    if had:
        subprocess.run(["cp", "-p", LAST, aside], check=True)
    good = False
    try:
        log_in()
        good = True
    finally:
        login.sh("usermod", "-L", start.USER)
        if had:
            os.replace(aside, LAST)
        elif os.path.exists(LAST):
            os.remove(LAST)
        login.logout()
        if not good:  # the window that took the name still shows it
            login.sh("systemctl", "restart", "desktop-greeter")
    until("login window after the logout", 30, window)
    print("seat: the login window is back")
    print("seat: %s" % ("PASS" if good else "FAIL"))
    return 0


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    sys.exit(main())
