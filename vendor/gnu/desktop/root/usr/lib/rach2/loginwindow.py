#!/usr/bin/python3
# The window that asks a password, shared by the login window, rach2-greeter,
# and the screen's lock, rach2-lock: its look, the check of the password
# through rach2-desktop's control socket, and the power buttons.
"""The password window of rach2-greeter and rach2-lock."""

import os
import re
import socket
import threading
import time

import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gio, GLib, Gtk  # noqa: E402

CONTROL = "/run/rach2-desktop/control"
BACKGROUND = "/usr/share/backgrounds/rach2/4-night.jpg"
# An account's name, as adduser(8) takes one.
NAME = re.compile(r"^[a-z_][a-z0-9_-]{0,31}$")
WRONG = "The name or the password is wrong."
# The wallpaper behind the window, which the style sheet scales to cover the
# screen: the root has no cairo binding for a window to draw with.
PICTURE = """
.rach2-login {
    background-image: url("file://%s");
    background-size: cover;
    background-position: center;
}
"""
CSS = """
.rach2-login { background-color: #121729; }
.rach2-card {
    background-color: rgba(16, 18, 28, 0.80);
    border-radius: 14px;
    padding: 30px 36px;
}
.rach2-card label, .rach2-corner label { color: #f4f0e8; }
.rach2-title { font-size: 32px; font-weight: bold; }
.rach2-clock { font-size: 15px; }
.rach2-note { font-size: 13px; }
.rach2-card entry { min-height: 34px; }
.rach2-card button { min-height: 34px; }
.rach2-corner button {
    background-image: none;
    background-color: rgba(16, 18, 28, 0.70);
    border: none;
    border-radius: 8px;
    padding: 6px 16px;
}
"""


def check(request, password, authenticated=None):
    """Send `request`, `login NAME` or `check`, and then `password` to the
    supervisor, and return None when the password is right, else the line
    to show: the supervisor answers `accepted N` to the request and `ok` or
    `denied` to the password. The installed system first answers
    `authenticated`; call the given function and send `start` in reply."""
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(20)
            sock.connect(CONTROL)
            f = sock.makefile("rw", encoding="utf-8", newline="\n")
            f.write(request + "\n")
            f.flush()
            if not f.readline().startswith("accepted"):
                return "The login service refused the request."
            f.write(password + "\n")
            f.flush()
            answer = f.readline().strip()
            if answer == "authenticated" and authenticated is not None:
                authenticated()
                f.write("start\n")
                f.flush()
                answer = f.readline().strip()
    except OSError:
        return "The login service does not answer."
    if answer == "failed":
        return "The desktop session could not start."
    if not answer:
        return "The login service closed the connection."
    return None if answer == "ok" else WRONG


def power(method):
    """Ask the system's power service to `PowerOff` or `Reboot`, as Xfce's
    log-out window does, and return None, or the line to show."""
    try:
        bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        bus.call_sync("org.freedesktop.ConsoleKit", "/org/freedesktop/ConsoleKit/Manager",
                      "org.freedesktop.ConsoleKit.Manager", method, GLib.Variant("(b)", (False,)),
                      None, Gio.DBusCallFlags.NONE, 15000, None)
    except GLib.Error:
        return "The power service does not answer."
    return None


class Window(Gtk.Window):
    """A full-screen window over the wallpaper with one card: a title, the
    time, a name unless `name` gives it, a password and a button."""

    def __init__(self, action, submit, name=None, power_buttons=False, done=None):
        """`submit(name, password)` returns None or the line to show, and
        runs off the main loop; `action` is the button's label; `done()`
        runs on the main loop once a password was right."""
        super().__init__(title="Rach2")
        self.submit, self.fixed, self.done = submit, name, done
        self.set_decorated(False)
        self.get_style_context().add_class("rach2-login")
        self.connect("delete-event", lambda *_: True)

        card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        card.get_style_context().add_class("rach2-card")
        card.set_halign(Gtk.Align.CENTER)
        card.set_valign(Gtk.Align.CENTER)
        title = Gtk.Label(label="Rach2")
        title.get_style_context().add_class("rach2-title")
        self.clock = Gtk.Label()
        self.clock.get_style_context().add_class("rach2-clock")
        card.pack_start(title, False, False, 0)
        card.pack_start(self.clock, False, False, 0)
        self.name = Gtk.Entry(placeholder_text="Name", width_chars=28)
        if name is None:
            card.pack_start(self.name, False, False, 0)
        else:
            who = Gtk.Label(label=name)
            card.pack_start(who, False, False, 0)
        self.password = Gtk.Entry(placeholder_text="Password", visibility=False, width_chars=28)
        self.password.set_input_purpose(Gtk.InputPurpose.PASSWORD)
        self.button = Gtk.Button(label=action)
        self.note = Gtk.Label(label=" ")
        self.note.get_style_context().add_class("rach2-note")
        for w in (self.password, self.button, self.note):
            card.pack_start(w, False, False, 0)
        self.name.connect("activate", lambda *_: self.password.grab_focus())
        self.password.connect("activate", self.entered)
        self.button.connect("clicked", self.entered)

        over = Gtk.Overlay()
        over.add(card)
        if power_buttons:
            corner = Gtk.Box(spacing=10)
            corner.get_style_context().add_class("rach2-corner")
            corner.set_halign(Gtk.Align.END)
            corner.set_valign(Gtk.Align.END)
            corner.set_margin_end(24)
            corner.set_margin_bottom(20)
            for label, method in (("Restart", "Reboot"), ("Shut Down", "PowerOff")):
                b = Gtk.Button(label=label)
                b.connect("clicked", self.powered, method)
                corner.pack_start(b, False, False, 0)
            over.add_overlay(corner)
        self.add(over)
        self.tick()
        GLib.timeout_add_seconds(5, self.tick)

    def tick(self):
        """Show the day and the time."""
        self.clock.set_text(time.strftime("%A, %d %B  %H:%M"))
        return True

    def focus(self):
        """Put the cursor where the next key belongs."""
        if self.fixed is None and not self.name.get_text():
            self.name.grab_focus()
        else:
            self.password.grab_focus()

    def entered(self, *_):
        """Take the name and the password and check them off the main loop."""
        name = self.fixed if self.fixed is not None else self.name.get_text().strip()
        password = self.password.get_text()
        self.password.set_text("")
        if not name:
            self.name.grab_focus()
            return
        if not NAME.match(name) or "\n" in password or not password:
            self.note.set_text(WRONG)
            self.password.grab_focus()
            return
        self.set_sensitive(False)
        self.note.set_text("Checking...")

        def work():
            said = self.submit(name, password)
            GLib.idle_add(self.answered, said)

        threading.Thread(target=work, daemon=True).start()

    def answered(self, said):
        """Show what the check said; a right password leaves the window as
        it is until its caller closes it."""
        if said is None:
            self.note.set_text("Welcome.")
            if self.done is not None:
                self.done()
            return False
        self.set_sensitive(True)
        self.note.set_text(said)
        self.password.grab_focus()
        return False

    def powered(self, _button, method):
        """Restart or shut down, and show why not when the service refuses."""
        said = power(method)
        if said:
            self.note.set_text(said)


def style():
    """Give the screen the window's CSS, with the wallpaper when the root
    has it and GTK can read it."""
    for css in ((CSS + PICTURE % BACKGROUND) if os.path.exists(BACKGROUND) else None, CSS):
        if css is None:
            continue
        provider = Gtk.CssProvider()
        try:
            provider.load_from_data(css.encode("utf-8"))
        except GLib.Error:
            continue
        Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), provider,
                                                 Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        return


def last_name(path, name=None):
    """Return the name saved at `path`, or save `name` there."""
    if name is None:
        try:
            with open(path, encoding="utf-8") as f:
                found = f.readline().strip()
            return found if NAME.match(found) else ""
        except OSError:
            return ""
    try:
        os.makedirs(os.path.dirname(path), mode=0o700, exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(name + "\n")
    except OSError:
        pass
    return name
