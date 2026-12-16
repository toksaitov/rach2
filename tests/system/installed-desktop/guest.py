"""guest.py: ask the session's services what a program of the desktop asks.

check.py runs it inside an account's session, as that account.

Usage: guest-python guest.py documents
       guest-python guest.py choose FILE
       guest-python guest.py dark
       guest-python guest.py keep TEXT
       guest-python guest.py kept

`documents` gives a file and a directory to the document portal and works on
both through its FUSE mount. `choose` opens the portal's file chooser and
waits until a user picks FILE there. `dark` says whether the settings portal
tells programs of a dark desktop. `keep` stores TEXT as a secret in the
account's login keyring, and `kept` prints it. The exit status is 0 when the
answer is the one a user wants, and otherwise 1, with what was wrong on
standard error.
"""

import os
import sys

from gi.repository import Gio, GLib

PORTAL = "org.freedesktop.portal."
SECRET = "org.freedesktop.Secret."
KEYRING = "/org/freedesktop/secrets"
LABEL = {"rach2": "installed-desktop"}

bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)


def want(what, got, wanted):
    """End with status 1 unless `got` is `wanted`."""
    if got != wanted:
        sys.exit("%s: got %r, want %r" % (what, got, wanted))


def read(path):
    """The whole text of a file."""
    with open(path, encoding="utf-8") as f:
        return f.read()


def write(path, text, mode="w"):
    """Write a text to a file, which `mode` "w" cuts first."""
    with open(path, mode, encoding="utf-8") as f:
        f.write(text)


def add(method, signature, path, *rest):
    """Give `path` to the document portal and return its directory there."""
    files = Gio.UnixFDList.new()
    fd = os.open(path, os.O_PATH)
    files.append(fd)
    os.close(fd)
    answer = bus.call_with_unix_fd_list_sync(
        PORTAL + "Documents", "/org/freedesktop/portal/documents", PORTAL + "Documents",
        method, GLib.Variant(signature, (0, *rest, False, False)), None, 0, -1, files, None)
    return "%s/doc/%s" % (os.environ["XDG_RUNTIME_DIR"], answer[0].unpack()[0])


def documents():
    """Use a file and a directory through the document portal."""
    home = os.path.expanduser("~/Documents")
    os.makedirs(home, exist_ok=True)
    write(home + "/one.txt", "first\n")
    given = add("Add", "(hbb)", home + "/one.txt")
    want("the file given", os.listdir(given), ["one.txt"])
    want("its text", read(given + "/one.txt"), "first\n")
    write(given + "/one.txt", "cut\n")
    write(given + "/one.txt", "more\n", "a")
    want("the file written through the portal", read(home + "/one.txt"), "cut\nmore\n")

    given = add("AddNamed", "(haybb)", home, b"new.txt\0")
    want("a directory with no file yet", os.listdir(given), [])
    write(given + "/new.txt", "made\n", "x")
    want("the file made through the portal", read(home + "/new.txt"), "made\n")
    write(given + "/.new.txt.part", "saved\n", "x")
    os.rename(given + "/.new.txt.part", given + "/new.txt")
    want("the file renamed over it", read(home + "/new.txt"), "saved\n")
    os.unlink(given + "/new.txt")
    want("the file removed", os.path.exists(home + "/new.txt"), False)


def choose(path):
    """Ask for a file as a program does and wait for the user's choice."""
    loop = GLib.MainLoop()
    chosen = []

    def answered(_bus, _sender, _path, _interface, _signal, answer):
        chosen.extend(answer.unpack())
        loop.quit()

    request = "/org/freedesktop/portal/desktop/request/%s/installed_desktop" % \
        bus.get_unique_name()[1:].replace(".", "_")
    bus.signal_subscribe(PORTAL + "Desktop", PORTAL + "Request", "Response", request, None, 0,
                         answered)
    bus.call_sync(PORTAL + "Desktop", "/org/freedesktop/portal/desktop", PORTAL + "FileChooser",
                  "OpenFile", GLib.Variant("(ssa{sv})", ("", "Installed desktop", {
                      "handle_token": GLib.Variant("s", "installed_desktop")})),
                  None, 0, -1, None)
    loop.run()
    want("the portal's answer", chosen[0], 0)
    name = GLib.filename_from_uri(chosen[1]["uris"][0])[0]
    want("the name of the file chosen", os.path.basename(name), os.path.basename(path))
    want("its text", read(name), read(path))


def dark():
    """Whether programs are told that the desktop is dark."""
    answer = bus.call_sync(PORTAL + "Desktop", "/org/freedesktop/portal/desktop",
                           PORTAL + "Settings", "ReadOne", GLib.Variant(
                               "(ss)", ("org.freedesktop.appearance", "color-scheme")),
                           None, 0, -1, None)
    want("the colour scheme", answer.unpack()[0], 1)


def secrets(path, interface, method, args):
    """Call a method of the Secret Service."""
    return bus.call_sync("org.freedesktop.secrets", path, SECRET + interface, method, args,
                         None, 0, -1, None).unpack()


def opened():
    """A session of the Secret Service that sends secrets as they are."""
    return secrets(KEYRING, "Service", "OpenSession",
                   GLib.Variant("(sv)", ("plain", GLib.Variant("s", ""))))[1]


def keep(text):
    """Store a secret in the default keyring, which must ask nothing."""
    item = {SECRET + "Item.Label": GLib.Variant("s", "installed desktop"),
            SECRET + "Item.Attributes": GLib.Variant("a{ss}", LABEL)}
    _, prompt = secrets(KEYRING + "/aliases/default", "Collection", "CreateItem", GLib.Variant(
        "(a{sv}(oayays)b)", (item, (opened(), b"", text.encode(), "text/plain"), True)))
    want("the keyring's prompt", prompt, "/")


def kept():
    """Print the secret that `keep` stored, from an unlocked keyring."""
    unlocked, _ = secrets(KEYRING, "Service", "SearchItems", GLib.Variant("(a{ss})", (LABEL,)))
    want("the number of unlocked secrets", len(unlocked), 1)
    secret = secrets(unlocked[0], "Item", "GetSecret", GLib.Variant("(o)", (opened(),)))[0]
    print(bytes(secret[2]).decode())


if __name__ == "__main__":
    {"documents": documents, "choose": choose, "dark": dark, "keep": keep,
     "kept": kept}[sys.argv[1]](*sys.argv[2:])
