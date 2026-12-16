# The login window of the installed system: the GNU root's window, from its
# loginwindow module, with this system's socket, wallpaper and power service.
"""rach2-greeter: ask a name and a password, and log that account in."""

import os
import sys

import loginwindow
from loginwindow import Gio, GLib, Gtk

# desktop-login.socket, whose service checks the password through PAM.
loginwindow.CONTROL = "/run/rach2-login/control"
loginwindow.BACKGROUND = os.environ.get("RACH2_GREETER_BACKGROUND", loginwindow.BACKGROUND)
# The last account that logged in, so that the next login starts at the
# password.
LAST = os.path.expanduser("~/.cache/rach2-greeter/last")


def power(method):
    """Ask logind to `PowerOff` or `Reboot`, and return None, or the line to
    show; the GNU root asks ConsoleKit, which this system does not have."""
    try:
        bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        bus.call_sync("org.freedesktop.login1", "/org/freedesktop/login1",
                      "org.freedesktop.login1.Manager", method, GLib.Variant("(b)", (False,)),
                      None, Gio.DBusCallFlags.NONE, 15000, None)
    except GLib.Error:
        return "The power service does not answer."
    return None


def submit(name, password):
    """Ask the login service to log `name` in with `password`."""
    return loginwindow.check("login " + name, password, lambda: loginwindow.last_name(LAST, name))


def mark_shown(window):
    """Leave, once `window` has drawn itself, the mark by which the boot's
    check of the desktop knows that seat0 shows it: a file named by this
    logind session in the account's runtime directory (default.nix)."""
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    session = os.environ.get("XDG_SESSION_ID")

    def drawn(widget, _cr):
        widget.disconnect_by_func(drawn)
        try:
            with open(os.path.join(runtime, "rach2-shown." + session), "w", encoding="ascii"):
                pass
        except OSError as e:
            print("rach2-greeter: shown: %s" % e, file=sys.stderr, flush=True)
        return False

    if runtime and session:
        window.connect_after("draw", drawn)


def main():
    """Show the window on the whole screen until the account's session takes
    the seat, which stops the greeter."""
    loginwindow.power = power
    loginwindow.style()
    window = loginwindow.Window("Log In", submit, power_buttons=True)
    window.name.set_text(loginwindow.last_name(LAST))
    window.fullscreen()
    mark_shown(window)
    window.show_all()
    window.focus()
    Gtk.main()
    return 0


if __name__ == "__main__":
    sys.exit(main())
