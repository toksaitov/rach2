# The service that keeps the login window or the desktop in front of seat0
# when a login on the console takes the seat.
"""rach2-front: give seat0 back to the graphical session a text login took.

logind puts a login on /dev/console on seat0, as Linux's does, and on a seat
without virtual terminals makes each new session the active one at once.
Rach2's console is its screen, its keyboard and its serial line, and while
the login window or a desktop holds the screen only the serial line reaches
the console. A login there takes the screen, the keyboard and the pointer
from the session in front, which stays still even after that login has
ended, since logind brings no session forward when the active one ends.

This service follows seat0. Whenever the session in front of it is a text
session, or one that is closing, or there is none, it brings forward the
graphical session that was in front last, or else the login window, if
either is still on the seat and not closing. It brings forward no other: a
session behind the login window waits for its account's password, and a
desktop that ends is followed by the login window, which its own unit
starts. It runs as root, which may activate any session.
"""

import sys

from gi.repository import Gio, GLib

LOGIN1 = "org.freedesktop.login1"
MANAGER = "/org/freedesktop/login1"
SEAT = "/org/freedesktop/login1/seat/seat0"
PROPERTIES = "org.freedesktop.DBus.Properties"
# The session types that draw on the screen; logind's others, tty and
# unspecified, draw nothing.
GRAPHICAL = ("wayland", "x11", "mir")

bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
# The object path of the graphical session that was in front last, or None.
last = None


def log(text):
    """Say what happened, in the journal of the service."""
    print("rach2-front: " + text, file=sys.stderr, flush=True)


def properties(path, interface):
    """Return the properties of logind's object `path`, or None for one that
    has gone."""
    try:
        return bus.call_sync(LOGIN1, path, PROPERTIES, "GetAll", GLib.Variant("(s)", (interface,)),
                             None, Gio.DBusCallFlags.NONE, -1, None).unpack()[0]
    except GLib.Error:
        return None


def settle(*_):
    """Look at seat0 and bring the right session forward when a text session,
    a closing one or none is in front."""
    global last
    seat = properties(SEAT, LOGIN1 + ".Seat")
    if seat is None:
        return
    front = seat["ActiveSession"][1]
    live = {}
    for _, path in seat["Sessions"]:
        session = properties(path, LOGIN1 + ".Session")
        if session and session["Type"] in GRAPHICAL and session["State"] != "closing":
            live[path] = session
    if front in live:
        last = front
        return
    if last in live:
        chosen = last
    else:
        chosen = next((p for p, s in live.items() if s["Class"] == "greeter"), None)
    if chosen is None:
        return
    before = properties(front, LOGIN1 + ".Session") if front != "/" else None
    try:
        bus.call_sync(LOGIN1, chosen, LOGIN1 + ".Session", "Activate", None, None,
                      Gio.DBusCallFlags.NONE, -1, None)
    except GLib.Error as e:
        log("activate: %s: %s" % (live[chosen]["Id"], e.message))
        return
    log("brought forward: %s, in place of %s" % (live[chosen]["Id"],
                                                  before["Id"] if before else "none"))


def main():
    """Follow seat0 until the service is stopped."""
    bus.signal_subscribe(LOGIN1, PROPERTIES, "PropertiesChanged", SEAT, None,
                         Gio.DBusSignalFlags.NONE, settle)
    for signal in ("SessionNew", "SessionRemoved"):
        bus.signal_subscribe(LOGIN1, LOGIN1 + ".Manager", signal, MANAGER, None,
                             Gio.DBusSignalFlags.NONE, settle)
    settle()
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
