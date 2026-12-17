# rach2-wifi-helper: the Wi-Fi window's helper of root's on the installed
# system's bus, which runs wifi(1) for the account at the machine's screen.
"""rach2-wifi-helper: wifi(1) for the session in front on seat0."""

import os
import subprocess
import sys
import threading

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

NAME = "org.rach2.Desktop"
PATH = "/org/rach2/Desktop"
XML = """<node><interface name="org.rach2.Desktop.Wifi">
<method name="Scan"><arg type="b" direction="out"/><arg type="s" direction="out"/></method>
<method name="List"><arg type="b" direction="out"/><arg type="s" direction="out"/></method>
<method name="Status"><arg type="b" direction="out"/><arg type="s" direction="out"/></method>
<method name="Connect"><arg type="s" direction="in"/><arg type="s" direction="in"/>
<arg type="b" direction="out"/><arg type="s" direction="out"/></method>
<method name="Forget"><arg type="s" direction="in"/>
<arg type="b" direction="out"/><arg type="s" direction="out"/></method>
</interface></node>"""
LOGIN = "org.freedesktop.login1"
# wifi(1), which the module's build puts here.
WIFI = os.environ.get("RACH2_WIFI", "wifi")
# Seconds a wifi command may take: a join waits a minute for its answer.
WIFI_WAIT = {"connect": 100, "scan": 40}


def ask(bus, name, path, iface, method, args, reply):
    """Call `method` of `iface` at `path` of `name` and return its answer."""
    return bus.call_sync(name, path, iface, method, args, GLib.VariantType(reply), Gio.DBusCallFlags.NONE, 5000,
                         None).unpack()


def prop(bus, path, iface, name):
    """Return the property `name` of logind's object `path`."""
    return ask(bus, LOGIN, path, "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", (iface, name)),
               "(v)")[0]


def session_of(bus, uid, pid):
    """Return the logind session of process `pid` of `uid`: the session it
    runs in, or for a process in none, such as a service of the user's, the
    user's graphical session, as polkit takes it. None when there is none."""
    try:
        return ask(bus, LOGIN, "/org/freedesktop/login1", LOGIN + ".Manager", "GetSessionByPID",
                   GLib.Variant("(u)", (pid,)), "(o)")[0]
    except GLib.Error:
        pass
    try:
        user = ask(bus, LOGIN, "/org/freedesktop/login1", LOGIN + ".Manager", "GetUser", GLib.Variant("(u)", (uid,)),
                   "(o)")[0]
        path = prop(bus, user, LOGIN + ".User", "Display")[1]
    except GLib.Error:
        return None
    return None if path == "/" else path


def at_screen(bus, uid, pid):
    """Return whether process `pid` of `uid` is at the machine's screen: in
    the active session on seat0, a user's and local, of the same account."""
    path = session_of(bus, uid, pid)
    if path is None:
        return False
    iface = LOGIN + ".Session"
    try:
        return (prop(bus, path, iface, "Seat")[0] == "seat0" and prop(bus, path, iface, "Active")
                and not prop(bus, path, iface, "Remote") and prop(bus, path, iface, "Class") == "user"
                and prop(bus, path, iface, "User")[0] == uid)
    except GLib.Error:
        return False


def allowed(bus, invocation):
    """Return whether the caller is root or at the screen, and refuse it if
    not."""
    try:
        uid = ask(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                  "GetConnectionUnixUser", GLib.Variant("(s)", (invocation.get_sender(),)), "(u)")[0]
        pid = ask(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                  "GetConnectionUnixProcessID", GLib.Variant("(s)", (invocation.get_sender(),)), "(u)")[0]
    except GLib.Error:
        uid = pid = None
    if uid == 0 or (uid is not None and at_screen(bus, uid, pid)):
        return True
    print("rach2-wifi-helper: refused: uid %s, pid %s, not at the screen" % (uid, pid), file=sys.stderr, flush=True)
    invocation.return_dbus_error("org.freedesktop.DBus.Error.AccessDenied", "the caller is not at the screen")
    return False


def wifi(words, answers=""):
    """Run wifi(1) with `words`, its questions answered by `answers`, and
    return whether it succeeded and what it printed."""
    try:
        done = subprocess.run([WIFI] + words, input=answers, capture_output=True, text=True, errors="replace",
                              timeout=WIFI_WAIT.get(words[0], 20))
    except subprocess.TimeoutExpired:
        return False, "wifi: no answer in time"
    except OSError as e:
        return False, "wifi: %s" % e.strerror
    return done.returncode == 0, (done.stdout + done.stderr).strip()


def network(bus, _sender, _path, _iface, method, args, invocation):
    """Answer the Wi-Fi window off the main loop, since a join takes long.
    Nothing the caller sent is printed: a passphrase goes to wifi(1)'s
    standard input alone."""
    if not allowed(bus, invocation):
        return
    args = args.unpack()
    if any("\n" in a or "\0" in a for a in args) or (args and args[0].startswith("-")):
        invocation.return_value(GLib.Variant("(bs)", (False, "wifi: a name or passphrase is not valid")))
        return
    if method == "Connect":
        words, answers = ["connect", args[0]], args[1] + "\n" if args[1] else ""
    elif method == "Forget":
        words, answers = ["forget", args[0]], ""
    else:
        words, answers = [method.lower()], ""

    def work():
        invocation.return_value(GLib.Variant("(bs)", wifi(words, answers)))

    threading.Thread(target=work, daemon=True).start()


def acquired(bus, _name):
    """Serve the window's object once the name is ours."""
    info = Gio.DBusNodeInfo.new_for_xml(XML).interfaces[0]
    bus.register_object(PATH, info, network, None, None)


def lost(_bus, name):
    """End when the name cannot be had: the bus is gone or another owns it."""
    print("rach2-wifi-helper: %s: the name cannot be owned" % name, file=sys.stderr, flush=True)
    LOOP.quit()


LOOP = GLib.MainLoop()


def main():
    """Own the name on the system bus and serve until the bus ends."""
    Gio.bus_own_name(Gio.BusType.SYSTEM, NAME, Gio.BusNameOwnerFlags.NONE, acquired, None, lost)
    LOOP.run()
    return 1


if __name__ == "__main__":
    sys.exit(main())
