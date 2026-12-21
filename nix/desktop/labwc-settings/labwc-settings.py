# The Settings Manager's dialogs of the keyboard, the mouse and touchpad, the
# window manager and the workspaces, which labwc takes from the account's files.
"""rach2-labwc-settings: show a dialog of the settings that labwc reads.

Usage: rach2-labwc-settings keyboard|mouse|windows|workspaces

Each change is written at once to the account's labwc files, which the
desktop's launcher keeps in ~/.config/xfce4/labwc: rc.xml for the keyboard's
repeat, the shortcuts, the pointers, the theme, the focus and the workspaces,
and environment for the keyboard's layouts. The program reads a file anew for
each change, changes that one setting and leaves the rest of the file as it
was, comments among it, and then has the session's labwc, LABWC_PID, read its
files again, as `labwc --reconfigure` does. A setting the file does not hold
shows labwc's default, or libinput's for a pointer.
"""

import gettext
import os
import signal
import sys
import tempfile
import xml.etree.ElementTree as ET

import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
gi.require_version("Pango", "1.0")
from gi.repository import Gdk, GLib, Gtk, Pango  # noqa: E402

try:
    gi.require_version("Libxfce4ui", "2.0")
    from gi.repository import Libxfce4ui  # noqa: E402
except (ImportError, ValueError):
    Libxfce4ui = None

PROGRAM = "rach2-labwc-settings"
# The directory that the desktop's launcher, rach2-xfce, gives labwc, and the
# system's defaults that it copies there.
CONFIG = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"),
                      "xfce4", "labwc")
DEFAULTS = "/etc/xdg/rach2-xfce/labwc"
# xkeyboard-config's share directory, whose rules list the layouts and the
# options, with their names in each language.
XKB = os.environ.get("RACH2_XKB", "/run/current-system/sw/share")

# labwc's own bindings, which <default/> in <keyboard> loads, by the keys of
# each and what it does: a shortcut on the same keys takes their place.
LABWC_BINDINGS = {
    "A-Tab": "switches to the next window",
    "A-S-Tab": "switches to the previous window",
    "W-Return": "opens a terminal",
    "A-F4": "closes the window",
    "W-a": "maximizes the window",
    "W-d": "shows the desktop",
    "W-Left": "snaps the window to the left",
    "W-Right": "snaps the window to the right",
    "W-Up": "snaps the window to the top",
    "W-Down": "snaps the window to the bottom",
    "A-Space": "opens the window's menu",
    "XF86AudioLowerVolume": "lowers the volume",
    "XF86AudioRaiseVolume": "raises the volume",
    "XF86AudioMute": "mutes the sound",
    "XF86MonBrightnessUp": "raises the brightness",
    "XF86MonBrightnessDown": "lowers the brightness",
}

# labwc's modifiers in a binding's keys, with GDK's masks for each.
MODIFIERS = (
    ("S", Gdk.ModifierType.SHIFT_MASK),
    ("C", Gdk.ModifierType.CONTROL_MASK),
    ("A", Gdk.ModifierType.MOD1_MASK),
    ("W", Gdk.ModifierType.SUPER_MASK),
)
# The keys that only modify another, which a shortcut cannot end with.
MODIFIER_KEYS = {
    "Shift_L", "Shift_R", "Control_L", "Control_R", "Alt_L", "Alt_R",
    "Meta_L", "Meta_R", "Super_L", "Super_R", "Hyper_L", "Hyper_R",
    "ISO_Level3_Shift", "ISO_Level5_Shift", "Caps_Lock", "Num_Lock",
}

# The keys that may make a shortcut alone or with Shift; any other needs Ctrl,
# Alt or Super, so that typing and moving the cursor keep their keys.
LONE_KEYS = {"Print", "Pause", "Scroll_Lock", "Sys_Req", "Break", "Menu"}

# The title bar's buttons other than the close button, by labwc's names, in
# their order when the buttons are on the left.
BUTTONS = (
    ("iconify", "Minimize"),
    ("max", "Maximize"),
    ("shade", "Shade"),
    ("desk", "Show on all workspaces"),
)


def local(tag):
    """Return an element's name in lower case, without its namespace, or
    None for a comment, as labwc compares most names without case."""
    if not isinstance(tag, str):
        return None
    return tag.rsplit("}", 1)[-1].lower()


def kids(elem, name):
    """Return the children of `elem` named `name`, in their order."""
    return [c for c in elem if local(c.tag) == name.lower()]


def write_file(path, text):
    """Replace the file `path` by `text`, written beside it and renamed over
    it, so that labwc never reads half of it."""
    path = os.path.realpath(path)
    folder = os.path.dirname(path)
    fd, temp = tempfile.mkstemp(dir=folder, prefix=".rach2-settings-")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.chmod(temp, 0o644)
        os.replace(temp, path)
    except BaseException:
        os.unlink(temp)
        raise


def config_file(name):
    """Return the account's labwc file `name`, copied from the system's
    defaults first when it is missing, as the desktop's launcher does."""
    path = os.path.join(CONFIG, name)
    if not os.path.lexists(path):
        os.makedirs(CONFIG, exist_ok=True)
        with open(os.path.join(DEFAULTS, name), encoding="utf-8") as f:
            write_file(path, f.read())
    return path


def split_document(text):
    """Split an XML document into what comes before its root element, the
    element, and what comes after it, so that the comments and declaration
    outside the root, which ElementTree drops, are kept as they are."""
    i = 0
    while True:
        j = text.find("<", i)
        if j < 0:
            raise ValueError("no root element")
        if text.startswith("<?", j):
            i = text.index("?>", j) + 2
        elif text.startswith("<!--", j):
            i = text.index("-->", j) + 3
        elif text.startswith("<!", j):
            i = text.index(">", j) + 1
        else:
            break
    end = len(text)
    while True:
        rest = text[:end].rstrip()
        if rest.endswith("-->"):
            end = rest.rindex("<!--")
        elif rest.endswith("?>"):
            end = rest.rindex("<?")
        else:
            end = len(rest)
            break
    return text[:j], text[j:end], text[end:]


class Rc:
    """The account's rc.xml, as labwc reads it: a value's place is an element
    or an attribute of its parent, and of several the last counts."""

    def __init__(self, path=None):
        self.path = path or config_file("rc.xml")
        with open(self.path, encoding="utf-8") as f:
            self.prolog, body, self.epilog = split_document(f.read())
        parser = ET.XMLParser(target=ET.TreeBuilder(insert_comments=True, insert_pis=True))
        self.root = ET.fromstring(body, parser=parser)
        tag = self.root.tag
        self.ns = tag[:tag.index("}") + 1] if tag.startswith("{") else ""

    def save(self):
        """Write the document back in place of the file."""
        if self.ns:
            body = ET.tostring(self.root, encoding="unicode", default_namespace=self.ns[1:-1])
        else:
            body = ET.tostring(self.root, encoding="unicode")
        write_file(self.path, self.prolog + body + self.epilog)

    def place(self, path, elem=None):
        """Return the place that labwc takes `path`, a tuple of names below
        `elem` or the root, from: (element, attribute name or None), or None."""
        elem = self.root if elem is None else elem
        found = None
        if len(path) == 1:
            for name in elem.attrib:
                if name.lower() == path[0].lower():
                    found = (elem, name)
        for child in kids(elem, path[0]):
            if len(path) == 1:
                found = (child, None)
            else:
                found = self.place(path[1:], child) or found
        return found

    def get(self, path, elem=None):
        """Return the text of `path`, or None when the file does not set it."""
        found = self.place(path, elem)
        if not found:
            return None
        node, attr = found
        return node.get(attr) if attr else (node.text or "").strip()

    def element(self, parent, name, first=False):
        """Make an element `name` in `parent`, at its end or at its start,
        indented as the elements around it."""
        depth = self.depth(parent)
        child = ET.Element(self.ns + name)
        pad = "\n" + "  " * (depth + 1)
        if not len(parent):
            parent.text = pad
            child.tail = "\n" + "  " * depth
            parent.append(child)
        elif first:
            child.tail = parent.text if parent.text and not parent.text.strip() else pad
            parent.text = pad
            parent.insert(0, child)
        else:
            last = parent[-1]
            child.tail = last.tail
            last.tail = pad
            parent.append(child)
        return child

    def depth(self, elem):
        """Return how many elements hold `elem`, the root's 0."""
        def walk(node, level):
            if node is elem:
                return level
            for child in node:
                found = walk(child, level + 1)
                if found is not None:
                    return found
            return None
        return walk(self.root, 0) or 0

    def remove(self, elem):
        """Take `elem` out of the document with the space before it."""
        for parent in self.root.iter():
            children = list(parent)
            if elem in children:
                i = children.index(elem)
                if i > 0:
                    children[i - 1].tail = elem.tail
                elif len(children) == 1:
                    parent.text = None
                parent.remove(elem)
                return

    def container(self, path, elem=None):
        """Return the last element of `path`, made where it is missing."""
        elem = self.root if elem is None else elem
        for name in path:
            found = kids(elem, name)
            elem = found[-1] if found else self.element(elem, name)
        return elem

    def set(self, path, text, elem=None):
        """Give `path` the value `text` where labwc reads it."""
        found = self.place(path, elem)
        if found:
            node, attr = found
            if attr:
                node.set(attr, text)
            else:
                node.text = text
            return
        parent = self.container(path[:-1], elem)
        self.element(parent, path[-1]).text = text

    # The pointers' settings, in <libinput><device category="...">.

    def device(self, category):
        """Return the last <device> of `category`, `default` taking one
        that names none, or None."""
        found = None
        for libinput in kids(self.root, "libinput"):
            for device in kids(libinput, "device"):
                name = self.get(("category",), device)
                if (name or "default").lower() == category:
                    found = device
        return found

    def pointer(self, category, key):
        """Return the value of `key` for a device of `category`: its own, or
        else the default device's, which labwc applies when no device of the
        category is set, or None."""
        device = self.device(category)
        if device is None:
            device = self.device("default")
        return None if device is None else self.get((key,), device)

    def set_pointer(self, category, key, value):
        """Set `key` for the devices of `category`. A device of the category
        made here first takes the settings of the default device, which
        labwc then no longer applies to that category."""
        device = self.device(category)
        if device is None:
            default = self.device("default")
            device = self.element(self.container(("libinput",)), "device")
            device.set("category", category)
            if default is not None:
                for child in default:
                    if local(child.tag) not in (None, "category"):
                        self.element(device, child.tag[len(self.ns):]).text = child.text
                for name, text in default.attrib.items():
                    if name.lower() != "category":
                        self.element(device, name).text = text
        self.set((key,), value, device)

    # The shortcuts: <keyboard><keybind key="..."> with one Execute action.

    def keybinds(self):
        """Return the shortcuts that run a command, as (element, keys,
        command), in the file's order."""
        found = []
        for keyboard in kids(self.root, "keyboard"):
            for bind in kids(keyboard, "keybind"):
                actions = kids(bind, "action")
                keys = self.get(("key",), bind)
                if len(actions) != 1 or not keys:
                    continue
                if (self.get(("name",), actions[0]) or "").lower() != "execute":
                    continue
                command = self.get(("command",), actions[0])
                if command is None:
                    command = self.get(("execute",), actions[0])
                if command is not None:
                    found.append((bind, keys, command))
        return found

    def add_keybind(self, keys, command):
        """Add a shortcut of `keys` that runs `command`. A file without
        bindings gets labwc's own first, which labwc would otherwise load only
        while the file has none."""
        keyboard = self.container(("keyboard",))
        has_default = any(kids(k, "default") for k in kids(self.root, "keyboard"))
        has_binds = any(kids(k, "keybind") for k in kids(self.root, "keyboard"))
        if not has_default and not has_binds:
            self.element(keyboard, "default", first=True)
        bind = self.element(keyboard, "keybind")
        bind.set("key", keys)
        action = self.element(bind, "action")
        action.set("name", "Execute")
        action.set("command", command)

    def add_copy(self, bind):
        """Add a copy of the binding `bind` of another file, its attributes
        and actions with it, at the end of <keyboard>."""
        keyboard = self.container(("keyboard",))
        new = self.element(keyboard, local(bind.tag))
        new.attrib.update(bind.attrib)

        def fill(source, target):
            for child in source:
                if local(child.tag) is None:
                    continue
                made = self.element(target, child.tag.rsplit("}", 1)[-1])
                made.attrib.update(child.attrib)
                if child.text and child.text.strip():
                    made.text = child.text
                fill(child, made)

        fill(bind, new)


def reconfigure():
    """Have the session's labwc read its files again, as `labwc
    --reconfigure` does, and return whether it was asked."""
    try:
        pid = int(os.environ.get("LABWC_PID", ""))
        with open("/proc/%d/comm" % pid, encoding="utf-8") as f:
            if f.read().strip() != "labwc":
                return False
        if os.stat("/proc/%d" % pid).st_uid != os.getuid():
            return False
        os.kill(pid, signal.SIGHUP)
        return True
    except (ValueError, OSError):
        return False


class Environment:
    """The account's labwc environment file: lines KEY=VALUE, which labwc
    sets in its own environment at the start and at each reconfigure, with
    no quotes taken away."""

    def __init__(self):
        self.path = config_file("environment")
        with open(self.path, encoding="utf-8") as f:
            self.lines = f.read().splitlines()

    def find(self, key):
        """Return the index of the last line that sets `key`, or -1."""
        found = -1
        for i, line in enumerate(self.lines):
            name, eq, _ = line.partition("=")
            if eq and not line.lstrip().startswith("#") and name.strip() == key:
                found = i
        return found

    def get(self, key):
        """Return the value the file gives `key`, or else the session's."""
        i = self.find(key)
        if i < 0:
            return os.environ.get(key)
        return self.lines[i].partition("=")[2].strip()

    def set(self, key, value):
        """Give `key` the value `value` in the file."""
        i = self.find(key)
        line = "%s=%s" % (key, value)
        if i < 0:
            self.lines.append(line)
        else:
            self.lines[i] = line

    def save(self):
        """Write the file back."""
        write_file(self.path, "\n".join(self.lines) + "\n")


def parse_keys(keys):
    """Return labwc's binding `keys`, such as W-S-s, as (modifiers, key)."""
    parts = keys.split("-")
    mods = set()
    while len(parts) > 1 and parts[0] in ("S", "C", "A", "W", "M", "H", "Mod1", "Mod3",
                                         "Mod4", "Mod5"):
        mods.add({"Mod1": "A", "Mod4": "W", "Mod5": "M", "Mod3": "H"}.get(parts[0], parts[0]))
        parts.pop(0)
    return mods, "-".join(parts) or "-"


def same_keys(a, b):
    """Return whether labwc takes the bindings `a` and `b` as the same keys:
    the same modifiers and the same key, whose name has no case."""
    ma, ka = parse_keys(a)
    mb, kb = parse_keys(b)
    return ma == mb and ka.lower() == kb.lower()


def keys_label(keys):
    """Return the keys of a binding as a person reads them, Super+Shift+S."""
    mods, key = parse_keys(keys)
    keyval = Gdk.keyval_from_name(key)
    if keyval in (0, 0xFFFFFF):
        keyval = Gdk.keyval_from_name(key.lower())
    mask = 0
    for name, bit in MODIFIERS:
        if name in mods:
            mask |= bit
    if keyval in (0, 0xFFFFFF) or "M" in mods or "H" in mods:
        return keys
    return Gtk.accelerator_get_label(keyval, Gdk.ModifierType(mask))


class Page:
    """What every dialog shares: its window, the line that reports a failed
    change, and the changes that wait for a slider to come to rest."""

    def __init__(self, title, subtitle, icon):
        if Libxfce4ui is not None:
            self.dialog = Libxfce4ui.TitledDialog(title=title, subtitle=subtitle)
        else:
            self.dialog = Gtk.Dialog(title=title)
        self.dialog.set_icon_name(icon)
        self.dialog.set_default_size(560, 520)
        close = self.dialog.add_button("_Close", Gtk.ResponseType.CLOSE)
        close.set_image(Gtk.Image.new_from_icon_name("window-close-symbolic",
                                                     Gtk.IconSize.BUTTON))
        self.dialog.connect("response", self.close)
        self.dialog.connect("delete-event", self.close)
        area = self.dialog.get_content_area()
        self.bar = Gtk.InfoBar()
        self.bar.set_no_show_all(True)
        self.message = Gtk.Label(xalign=0, wrap=True)
        self.bar.get_content_area().add(self.message)
        area.pack_start(self.bar, False, False, 0)
        if os.environ.get("RACH2_KEYBOARD"):
            self.say("Over the remote desktop these settings are saved for the desktop at "
                     "the machine, which takes them at its next login; the remote desktop "
                     "keeps the system's.", Gtk.MessageType.INFO)
        self.notebook = Gtk.Notebook(border_width=6)
        area.pack_start(self.notebook, True, True, 0)
        self.pending = {}

    def say(self, text, kind=Gtk.MessageType.ERROR):
        """Show `text` above the pages."""
        self.message.set_text(text)
        self.bar.set_message_type(kind)
        self.bar.show()
        self.message.show()

    def tab(self, title):
        """Add a page `title` and return its box."""
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12, border_width=12)
        self.notebook.append_page(box, Gtk.Label(label=title))
        return box

    def change_rc(self, edit):
        """Apply `edit` to rc.xml as it is on the disk now, write it, and
        have labwc read it."""
        try:
            rc = Rc()
            edit(rc)
            rc.save()
        except (OSError, ValueError, ET.ParseError) as e:
            self.say("rc.xml was not changed: %s" % e)
            return
        reconfigure()

    def change_environment(self, values):
        """Set the variables `values` in the environment file, and have labwc
        read it."""
        try:
            env = Environment()
            for key, value in values:
                env.set(key, value)
            env.save()
        except OSError as e:
            self.say("The environment file was not changed: %s" % e)
            return
        reconfigure()

    def later(self, key, run):
        """Run `run` once the control `key` has rested for a moment, so that a
        slider's drag writes the file once."""
        if key in self.pending:
            GLib.source_remove(self.pending[key][0])

        def now():
            del self.pending[key]
            run()
            return False

        self.pending[key] = (GLib.timeout_add(400, now), run)

    def close(self, *_args):
        """Write what still waits, and end."""
        for source, run in list(self.pending.values()):
            GLib.source_remove(source)
            run()
        self.pending.clear()
        Gtk.main_quit()
        return True


def frame(box, title):
    """Add a frame `title` to `box` and return the grid inside it."""
    outer = Gtk.Frame(label=title, shadow_type=Gtk.ShadowType.NONE)
    outer.get_label_widget().set_markup("<b>%s</b>" % GLib.markup_escape_text(title))
    grid = Gtk.Grid(row_spacing=6, column_spacing=12, margin_start=12, margin_top=6)
    outer.add(grid)
    # A frame with a list expands, and then fills its space with the list.
    box.pack_start(outer, False, True, 0)
    return grid


def scale(low, high, step, value, digits=0, marks=()):
    """Return a horizontal slider from `low` to `high` at `value`."""
    s = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, low, high, step)
    s.set_digits(digits)
    s.set_value(value)
    s.set_hexpand(True)
    s.set_value_pos(Gtk.PositionType.RIGHT)
    for at, text in marks:
        s.add_mark(at, Gtk.PositionType.BOTTOM, text)
    return s


def row(grid, line, text, widget):
    """Put `widget` on `line` of `grid` with the label `text` before it."""
    label = Gtk.Label(label=text, xalign=0, use_underline=True)
    label.set_mnemonic_widget(widget)
    grid.attach(label, 0, line, 1, 1)
    grid.attach(widget, 1, line, 1, 1)


def to_bool(text, default):
    """Return labwc's yes, no, true, false, on or off as a boolean."""
    if text is None:
        return default
    return text.strip().lower() in ("yes", "true", "on", "1")


def to_number(text, default, kind=int):
    """Return `text` as a number of `kind`, or `default`."""
    try:
        return kind(text)
    except (TypeError, ValueError):
        return default


def scrolled(view):
    """Return `view` in a scrolled window that fills its space."""
    window = Gtk.ScrolledWindow(shadow_type=Gtk.ShadowType.IN, vexpand=True, hexpand=True)
    window.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
    window.add(view)
    return window


def button_box(*buttons):
    """Return a row of the (label, handler) `buttons`, and the buttons."""
    box = Gtk.Box(spacing=6)
    made = []
    for label, handler in buttons:
        b = Gtk.Button.new_with_mnemonic(label)
        b.connect("clicked", lambda _b, h=handler: h())
        box.pack_start(b, False, False, 0)
        made.append(b)
    return box, made


def ask(parent, text, secondary, accept):
    """Ask whether to go on with `accept` as the yes, and return the answer."""
    d = Gtk.MessageDialog(transient_for=parent, modal=True, message_type=Gtk.MessageType.QUESTION,
                          buttons=Gtk.ButtonsType.NONE, text=text)
    d.format_secondary_text(secondary)
    d.add_button("_Cancel", Gtk.ResponseType.CANCEL)
    d.add_button(accept, Gtk.ResponseType.ACCEPT)
    answer = d.run()
    d.destroy()
    return answer == Gtk.ResponseType.ACCEPT


# The keyboard: typing, application shortcuts and layouts.

class Keyboard(Page):
    """The Keyboard dialog."""

    def __init__(self):
        super().__init__("Keyboard", "Typing, application shortcuts and layouts",
                         "org.xfce.settings.keyboard")
        rc = Rc()
        self.behavior(rc)
        self.shortcuts()
        self.layouts()

    def behavior(self, rc):
        """The page of the keyboard's repeat, labwc's <repeatDelay> and
        <repeatRate>, which labwc gives every window."""
        box = self.tab("Behavior")
        grid = frame(box, "Typing Settings")
        delay = scale(100, 2000, 10, to_number(rc.get(("keyboard", "repeatDelay")), 600))
        rate = scale(1, 100, 1, to_number(rc.get(("keyboard", "repeatRate")), 25))
        delay.connect("value-changed", lambda s: self.later("delay", lambda: self.change_rc(
            lambda r: r.set(("keyboard", "repeatDelay"), str(int(s.get_value()))))))
        rate.connect("value-changed", lambda s: self.later("rate", lambda: self.change_rc(
            lambda r: r.set(("keyboard", "repeatRate"), str(int(s.get_value()))))))
        row(grid, 0, "Repeat _delay (ms):", delay)
        row(grid, 1, "Repeat _speed (per second):", rate)
        test = Gtk.Entry(placeholder_text="Hold a key here to try the repeat")
        row(grid, 2, "_Test area:", test)

    def shortcuts(self):
        """The page of the shortcuts that run a command."""
        box = self.tab("Application Shortcuts")
        self.binds = Gtk.ListStore(str, str, str)  # command, label, labwc's keys
        view = Gtk.TreeView(model=self.binds)
        command = Gtk.CellRendererText(editable=True, ellipsize=Pango.EllipsizeMode.END)
        command.connect("edited", self.edit_command)
        column = Gtk.TreeViewColumn("Command", command, text=0)
        column.set_expand(True)
        view.append_column(column)
        view.append_column(Gtk.TreeViewColumn("Shortcut", Gtk.CellRendererText(), text=1))
        view.connect("row-activated", lambda v, path, col: self.edit_keys(path))
        view.set_tooltip_text("Double-click a command to change it, or a shortcut to give it "
                              "other keys.")
        self.bind_view = view
        box.pack_start(scrolled(view), True, True, 0)
        buttons, _ = button_box(("_Add", self.add_shortcut),
                                ("_Edit", lambda: self.edit_keys(self.selected_bind())),
                                ("_Remove", self.remove_shortcut),
                                ("Reset to _Defaults", self.reset_shortcuts))
        box.pack_start(buttons, False, False, 0)
        self.load_shortcuts()

    def load_shortcuts(self):
        """Fill the list from rc.xml."""
        self.binds.clear()
        try:
            binds = Rc().keybinds()
        except (OSError, ValueError, ET.ParseError) as e:
            self.say("rc.xml cannot be read: %s" % e)
            return
        for _elem, keys, command in binds:
            self.binds.append([command, keys_label(keys), keys])

    def selected_bind(self):
        """Return the path of the selected shortcut, or None."""
        model, it = self.bind_view.get_selection().get_selected()
        return model.get_path(it) if it else None

    def find_bind(self, rc, keys, command):
        """Return the element of the shortcut `keys` that runs `command`."""
        for elem, k, c in rc.keybinds():
            if k == keys and c == command:
                return elem
        raise ValueError("the shortcut %s is no longer in the file" % keys)

    def edit_command(self, _cell, path, text):
        """Give the shortcut on `path` the command `text`."""
        text = text.strip()
        command, _label, keys = self.binds[path]
        if not text or text == command:
            return

        def edit(rc):
            action = kids(self.find_bind(rc, keys, command), "action")[0]
            for attr in list(action.attrib):
                if attr.lower() in ("command", "execute"):
                    del action.attrib[attr]
            for child in kids(action, "command") + kids(action, "execute"):
                rc.remove(child)
            action.set("command", text)

        self.change_rc(edit)
        self.load_shortcuts()

    def capture(self, command):
        """Ask for the keys of a shortcut that runs `command`, and return them
        as labwc writes them, or None."""
        d = Gtk.Dialog(title="Shortcut", transient_for=self.dialog, modal=True)
        d.add_button("_Cancel", Gtk.ResponseType.CANCEL)
        label = Gtk.Label(wrap=True, max_width_chars=50, margin=18)
        label.set_markup("Press the keys of the shortcut for\n<b>%s</b>\n\nEscape cancels."
                         % GLib.markup_escape_text(command))
        d.get_content_area().add(label)
        result = {}

        def pressed(widget, event):
            keymap = Gdk.Keymap.get_for_display(widget.get_display())
            ok, keyval, _g, _l, _c = keymap.translate_keyboard_state(
                event.hardware_keycode, Gdk.ModifierType(0), 0)
            if not ok:
                keyval = event.keyval
            keyval = Gdk.keyval_to_lower(keyval)
            name = Gdk.keyval_name(keyval)
            if not name or name in MODIFIER_KEYS:
                return True
            state = event.state
            mods = [n for n, bit in MODIFIERS if state & bit]
            if state & Gdk.ModifierType.MOD4_MASK and "W" not in mods:
                mods.append("W")
            if name == "Escape" and not mods:
                d.response(Gtk.ResponseType.CANCEL)
                return True
            lone = name in LONE_KEYS or name.startswith("XF86") or (
                name[0] == "F" and name[1:].isdigit())
            if not lone and not set(mods) & {"C", "A", "W"}:
                label.set_markup("This key needs Ctrl, Alt or Super with it.\n\n"
                                 "Press the keys of the shortcut for\n<b>%s</b>"
                                 % GLib.markup_escape_text(command))
                return True
            order = [n for n, _bit in MODIFIERS if n in mods]
            result["keys"] = "-".join(order + [name])
            d.response(Gtk.ResponseType.OK)
            return True

        d.connect("key-press-event", pressed)
        d.show_all()
        # A grab keeps labwc's own bindings from taking the keys first.
        seat = d.get_display().get_default_seat()
        grabbed = seat.grab(d.get_window(), Gdk.SeatCapabilities.KEYBOARD, False, None, None,
                            None) == Gdk.GrabStatus.SUCCESS
        answer = d.run()
        if grabbed:
            seat.ungrab()
        d.destroy()
        return result.get("keys") if answer == Gtk.ResponseType.OK else None

    def clashes(self, rc, keys, keep):
        """Return whether `keys` may be taken: when another shortcut or one of
        labwc's own has them, ask whether the new one takes their place, and
        say which shortcuts it takes it from. `keep` is the shortcut being
        changed, as (keys, command)."""
        taken = [(k, c) for _e, k, c in rc.keybinds() if same_keys(k, keys) and (k, c) != keep]
        label = keys_label(keys)
        if taken:
            if not ask(self.dialog, "%s already runs %s." % (label, taken[0][1]),
                       "The new shortcut takes its place.", "_Replace"):
                return None
            return taken
        for own, what in LABWC_BINDINGS.items():
            if same_keys(own, keys):
                if not ask(self.dialog, "%s %s." % (label, what),
                           "The new shortcut takes its place.", "_Replace"):
                    return None
        return []

    def set_keys(self, keys, command, old):
        """Give the shortcut `old`, (keys, command) or None for a new one,
        the keys `keys`, after the shortcuts that `keys` takes from."""
        try:
            taken = self.clashes(Rc(), keys, old)
        except (OSError, ValueError, ET.ParseError) as e:
            self.say("rc.xml cannot be read: %s" % e)
            return
        if taken is None:
            return

        def edit(rc):
            for k, c in taken:
                rc.remove(self.find_bind(rc, k, c))
            if old:
                bind = self.find_bind(rc, old[0], old[1])
                bind.set("key", keys)
                # Keys that end with a key that is not a modifier work on
                # their press.
                for attr in list(bind.attrib):
                    if attr.lower() == "onrelease":
                        del bind.attrib[attr]
            else:
                rc.add_keybind(keys, command)

        self.change_rc(edit)
        self.load_shortcuts()

    def add_shortcut(self):
        """Ask for a command and its keys, and add the shortcut."""
        d = Gtk.Dialog(title="Shortcut Command", transient_for=self.dialog, modal=True)
        d.add_button("_Cancel", Gtk.ResponseType.CANCEL)
        d.add_button("_OK", Gtk.ResponseType.OK)
        d.set_default_response(Gtk.ResponseType.OK)
        grid = Gtk.Grid(row_spacing=6, column_spacing=12, margin=12)
        entry = Gtk.Entry(activates_default=True, width_chars=40)
        row(grid, 0, "_Command:", entry)
        d.get_content_area().add(grid)
        d.show_all()
        answer = d.run()
        command = entry.get_text().strip()
        d.destroy()
        if answer != Gtk.ResponseType.OK or not command:
            return
        keys = self.capture(command)
        if keys:
            self.set_keys(keys, command, None)

    def edit_keys(self, path):
        """Ask for other keys for the shortcut on `path`."""
        if path is None:
            return
        command, _label, keys = self.binds[path]
        new = self.capture(command)
        if new and new != keys:
            self.set_keys(new, command, (keys, command))

    def remove_shortcut(self):
        """Remove the selected shortcut."""
        path = self.selected_bind()
        if path is None:
            return
        command, _label, keys = self.binds[path]
        self.change_rc(lambda rc: rc.remove(self.find_bind(rc, keys, command)))
        self.load_shortcuts()

    def reset_shortcuts(self):
        """Put the system's shortcuts in place of the account's."""
        if not ask(self.dialog, "Reset the application shortcuts?",
                   "The shortcuts that run a command become the system's again.", "_Reset"):
            return

        def edit(rc):
            for elem, _k, _c in rc.keybinds():
                rc.remove(elem)
            for elem, _keys, _command in Rc(os.path.join(DEFAULTS, "rc.xml")).keybinds():
                rc.add_copy(elem)

        self.change_rc(edit)
        self.load_shortcuts()

    def layouts(self):
        """The page of the layouts, XKB_DEFAULT_LAYOUT and XKB_DEFAULT_VARIANT,
        and the keys that change them, an option of XKB_DEFAULT_OPTIONS."""
        box = self.tab("Layout")
        self.catalogue = xkb_catalogue()
        names, descriptions, options = self.catalogue
        env = Environment()
        layouts = (env.get("XKB_DEFAULT_LAYOUT") or "us").split(",")
        variants = (env.get("XKB_DEFAULT_VARIANT") or "").split(",")
        variants += [""] * (len(layouts) - len(variants))
        self.options = [o for o in (env.get("XKB_DEFAULT_OPTIONS") or "").split(",") if o]

        grid = frame(box, "Keyboard layout")
        self.layout_store = Gtk.ListStore(str, str, str)  # layout, variant, description
        for layout, variant in zip(layouts, variants):
            self.layout_store.append([layout, variant, descriptions.get((layout, variant),
                                                                      variant or layout)])
        view = Gtk.TreeView(model=self.layout_store, headers_visible=False)
        view.append_column(Gtk.TreeViewColumn("Layout", Gtk.CellRendererText(), text=2))
        self.layout_view = view
        window = scrolled(view)
        window.set_size_request(-1, 160)
        grid.attach(window, 0, 0, 2, 1)
        buttons, made = button_box(("_Add", self.add_layout), ("_Remove", self.remove_layout),
                                   ("Move _Up", lambda: self.move_layout(-1)),
                                   ("Move Do_wn", lambda: self.move_layout(1)))
        self.remove_button = made[1]
        grid.attach(buttons, 0, 1, 2, 1)
        note = Gtk.Label(xalign=0, wrap=True,
                         label="A session begins on the first layout. The mark on the panel "
                               "shows the one in use.")
        note.get_style_context().add_class("dim-label")
        grid.attach(note, 0, 2, 2, 1)

        grid = frame(box, "Change layout option")
        combo = Gtk.ComboBoxText(hexpand=True)
        combo.append("", "None")
        current = ""
        for name, text in options:
            combo.append(name, text)
            if name in self.options:
                current = name
        combo.set_active_id(current)
        combo.connect("changed", self.change_option)
        row(grid, 0, "_Keys that change the layout:", combo)
        self.update_layout_buttons()

    def update_layout_buttons(self):
        """Keep the last layout, which labwc needs."""
        self.remove_button.set_sensitive(len(self.layout_store) > 1)

    def save_layouts(self):
        """Write the layouts of the list."""
        rows = list(self.layout_store)
        self.change_environment((("XKB_DEFAULT_LAYOUT", ",".join(r[0] for r in rows)),
                                 ("XKB_DEFAULT_VARIANT", ",".join(r[1] for r in rows))))
        self.update_layout_buttons()

    def add_layout(self):
        """Ask for a layout or a variant, and add it last."""
        names, _descriptions, _options = self.catalogue
        d = Gtk.Dialog(title="Add Layout", transient_for=self.dialog, modal=True)
        d.set_default_size(420, 480)
        d.add_button("_Cancel", Gtk.ResponseType.CANCEL)
        d.add_button("_Add", Gtk.ResponseType.OK)
        store = Gtk.TreeStore(str, str, str)
        for layout, text, variants in names:
            parent = store.append(None, [layout, "", text])
            for variant, vtext in variants:
                store.append(parent, [layout, variant, vtext])
        view = Gtk.TreeView(model=store, headers_visible=False, search_column=2)
        view.append_column(Gtk.TreeViewColumn("Layout", Gtk.CellRendererText(), text=2))
        view.connect("row-activated", lambda *_a: d.response(Gtk.ResponseType.OK))
        d.get_content_area().pack_start(scrolled(view), True, True, 0)
        d.show_all()
        answer = d.run()
        model, it = view.get_selection().get_selected()
        chosen = model[it][:] if it else None
        d.destroy()
        if answer == Gtk.ResponseType.OK and chosen:
            if any(r[0] == chosen[0] and r[1] == chosen[1] for r in self.layout_store):
                return
            self.layout_store.append(chosen)
            self.save_layouts()

    def remove_layout(self):
        """Remove the selected layout."""
        model, it = self.layout_view.get_selection().get_selected()
        if it and len(model) > 1:
            model.remove(it)
            self.save_layouts()

    def move_layout(self, step):
        """Move the selected layout up or down the list."""
        model, it = self.layout_view.get_selection().get_selected()
        if not it:
            return
        other = model.iter_previous(it) if step < 0 else model.iter_next(it)
        if other:
            model.swap(it, other)
            self.save_layouts()

    def change_option(self, combo):
        """Write the keys that change the layout, keeping the other options."""
        options = [o for o in self.options if not o.startswith("grp:")]
        if combo.get_active_id():
            options.append(combo.get_active_id())
        self.options = options
        self.change_environment((("XKB_DEFAULT_OPTIONS", ",".join(options)),))


def xkb_catalogue():
    """Return xkeyboard-config's layouts and the options that change them,
    named in the session's language: ([(layout, description, [(variant,
    description)])], {(layout, variant): description}, [(option,
    description)])."""
    try:
        tr = gettext.translation("xkeyboard-config", os.path.join(XKB, "locale"))
    except OSError:
        tr = gettext.NullTranslations()
    names, descriptions, options = [], {}, []
    try:
        root = ET.parse(os.path.join(XKB, "X11", "xkb", "rules", "evdev.xml")).getroot()
    except (OSError, ET.ParseError):
        return names, descriptions, options
    for layout in root.iterfind("layoutList/layout"):
        name = layout.findtext("configItem/name")
        if name == "custom":  # empty until the user writes its symbols
            continue
        text = tr.gettext(layout.findtext("configItem/description") or name)
        variants = []
        for variant in layout.iterfind("variantList/variant"):
            vname = variant.findtext("configItem/name")
            vtext = tr.gettext(variant.findtext("configItem/description") or vname)
            variants.append((vname, vtext))
            descriptions[(name, vname)] = vtext
        variants.sort(key=lambda v: v[1].lower())
        names.append((name, text, variants))
        descriptions[(name, "")] = text
    names.sort(key=lambda n: n[1].lower())
    for group in root.iterfind("optionList/group"):
        if group.findtext("configItem/name") == "grp":
            for option in group.iterfind("option"):
                options.append((option.findtext("configItem/name"),
                                tr.gettext(option.findtext("configItem/description"))))
    return names, descriptions, options


# The mouse and the touchpad.

class Mouse(Page):
    """The Mouse and Touchpad dialog: labwc's <libinput> devices of the
    categories non-touch, every mouse, and touchpad."""

    def __init__(self):
        super().__init__("Mouse and Touchpad", "Speed, scrolling and clicks",
                         "org.xfce.settings.mouse")
        rc = Rc()
        self.mouse(rc)
        self.touchpad(rc)

    def setter(self, category, key, value):
        """Set `key` of `category` to `value` now."""
        self.change_rc(lambda rc: rc.set_pointer(category, key, value))

    def toggle(self, grid, line, rc, category, key, text, default):
        """Add a check box on `line` for the setting `key` of `category`."""
        check = Gtk.CheckButton.new_with_mnemonic(text)
        check.set_active(to_bool(rc.pointer(category, key), default))
        check.connect("toggled", lambda c: self.setter(category, key,
                                                       "yes" if c.get_active() else "no"))
        grid.attach(check, 0, line, 2, 1)
        return check

    def speed(self, grid, line, rc, category):
        """Add the pointer's speed, -1 to 1, which libinput takes as 0
        when it is not set."""
        s = scale(-1, 1, 0.1, to_number(rc.pointer(category, "pointerSpeed"), 0.0, float), 1,
                  ((-1, "Slow"), (0, None), (1, "Fast")))
        s.connect("value-changed", lambda w: self.later(category + "speed", lambda: self.setter(
            category, "pointerSpeed", "%.2f" % w.get_value())))
        row(grid, line, "_Speed:", s)

    def mouse(self, rc):
        """The page of every mouse."""
        box = self.tab("Mouse")
        grid = frame(box, "Buttons")
        right = Gtk.RadioButton.new_with_mnemonic(None, "_Right-handed")
        left = Gtk.RadioButton.new_with_mnemonic_from_widget(right, "_Left-handed")
        (left if to_bool(rc.pointer("non-touch", "leftHanded"), False) else right).set_active(True)
        left.connect("toggled", lambda b: self.setter("non-touch", "leftHanded",
                                                      "yes" if b.get_active() else "no"))
        grid.attach(right, 0, 0, 1, 1)
        grid.attach(left, 1, 0, 1, 1)
        grid = frame(box, "Pointer Speed")
        self.speed(grid, 0, rc, "non-touch")
        accel = Gtk.CheckButton.new_with_mnemonic("_Acceleration: faster moves go farther")
        accel.set_active((rc.pointer("non-touch", "accelProfile") or "adaptive").lower() != "flat")
        accel.connect("toggled", lambda c: self.setter(
            "non-touch", "accelProfile", "adaptive" if c.get_active() else "flat"))
        grid.attach(accel, 0, 1, 2, 1)
        grid = frame(box, "Scrolling")
        self.toggle(grid, 0, rc, "non-touch", "naturalScroll",
                    "_Natural scrolling: the content moves the way the wheel turns", False)

    def touchpad(self, rc):
        """The page of every touchpad."""
        box = self.tab("Touchpad")
        grid = frame(box, "Pointer Speed")
        self.speed(grid, 0, rc, "touchpad")
        grid = frame(box, "Clicks and Typing")
        # labwc turns tapping on where it is not set; libinput keeps a
        # touchpad off while one types, where it is not set.
        self.toggle(grid, 0, rc, "touchpad", "tap", "_Tap to click", True)
        self.toggle(grid, 1, rc, "touchpad", "disableWhileTyping",
                    "_Disable the touchpad while typing", True)
        grid = frame(box, "Scrolling")
        self.toggle(grid, 0, rc, "touchpad", "naturalScroll",
                    "_Natural scrolling: the content moves with the fingers", False)
        two = Gtk.RadioButton.new_with_mnemonic(None, "Scroll with t_wo fingers")
        edge = Gtk.RadioButton.new_with_mnemonic_from_widget(two, "Scroll along the _edge")
        method = (rc.pointer("touchpad", "scrollMethod") or "twofinger").lower()
        (edge if method == "edge" else two).set_active(True)
        edge.connect("toggled", lambda b: self.setter("touchpad", "scrollMethod",
                                                      "edge" if b.get_active() else "twofinger"))
        grid.attach(two, 0, 1, 1, 1)
        grid.attach(edge, 1, 1, 1, 1)
        note = Gtk.Label(xalign=0, wrap=True,
                         label="These settings apply to every touchpad, and those of the Mouse "
                               "page to every mouse.")
        note.get_style_context().add_class("dim-label")
        box.pack_start(note, False, False, 0)


# The window manager: theme, title bar buttons, focus and workspaces.

def themes():
    """Return the names of the themes labwc can draw windows with: those with
    a labwc or openbox-3 directory where labwc looks for them."""
    home = os.path.expanduser("~")
    data_home = os.environ.get("XDG_DATA_HOME") or os.path.join(home, ".local", "share")
    data_dirs = (os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":")
    found = set()
    for base in [os.path.join(data_home, "themes"), os.path.join(home, ".themes")] + \
            [os.path.join(d, "themes") for d in data_dirs if d]:
        try:
            names = os.listdir(base)
        except OSError:
            continue
        for name in names:
            for sub in ("labwc", "openbox-3"):
                if os.path.isfile(os.path.join(base, name, sub, "themerc")):
                    found.add(name)
    return sorted(found, key=str.lower)


def parse_layout(layout):
    """Return labwc's title bar layout, as `icon:iconify,max,close`, as the
    side of the close button, whether the window's icon is there, and the
    other buttons shown."""
    left, _, right = (layout or "icon:iconify,max,close").partition(":")
    left = [b.strip() for b in left.split(",") if b.strip()]
    right = [b.strip() for b in right.split(",") if b.strip()]
    side = "left" if "close" in left else "right"
    shown = set(left + right)
    return side, bool(shown & {"icon", "menu"}), shown


def make_layout(side, icon, shown):
    """Return the title bar layout with the close button on `side`, the
    window's icon on the other when `icon`, and the buttons `shown`: on the
    left the close button first, as on a Mac, and on the right last, as
    labwc's own default, icon:iconify,max,close, has it."""
    window = "icon" if icon else ""
    if side == "left":
        return ",".join(["close"] + [b for b, _text in BUTTONS if b in shown]) + ":" + window
    return window + ":" + ",".join([b for b in ("desk", "shade", "iconify", "max")
                                    if b in shown] + ["close"])


class Windows(Page):
    """The Window Manager dialog."""

    def __init__(self, page):
        super().__init__("Window Manager", "Theme, title bar, focus and workspaces",
                         "preferences-system-windows")
        rc = Rc()
        self.style(rc)
        self.focus(rc)
        self.workspaces(rc)
        self.dialog.connect("map", lambda _d: self.notebook.set_current_page(page))

    def style(self, rc):
        """The page of the theme, <theme><name>, and of the title bar's
        buttons, <theme><titlebar><layout>."""
        box = self.tab("Style")
        grid = frame(box, "Theme")
        store = Gtk.ListStore(str)
        current = rc.get(("theme", "name")) or ""
        names = themes()
        if current and current not in names:
            names.append(current)
        for name in names:
            store.append([name])
        view = Gtk.TreeView(model=store, headers_visible=False)
        view.append_column(Gtk.TreeViewColumn("Theme", Gtk.CellRendererText(), text=0))
        window = scrolled(view)
        window.set_size_request(-1, 180)
        grid.attach(window, 0, 0, 2, 1)
        for i, name in enumerate(names):
            if name == current:
                view.get_selection().select_path(Gtk.TreePath(i))
                view.scroll_to_cell(Gtk.TreePath(i), None, False, 0, 0)
        view.get_selection().connect("changed", self.change_theme)

        grid = frame(box, "Title Bar Buttons")
        side, icon, shown = parse_layout(rc.get(("theme", "titlebar", "layout")))
        self.side = Gtk.ComboBoxText()
        self.side.append("right", "Right, the window's icon on the left")
        self.side.append("left", "Left, the window's icon on the right")
        self.side.set_active_id(side)
        self.side.connect("changed", lambda _c: self.change_buttons())
        row(grid, 0, "_Buttons on the:", self.side)
        self.icon = Gtk.CheckButton.new_with_mnemonic("Window _icon, which opens its menu")
        self.icon.set_active(icon)
        self.icon.connect("toggled", lambda _c: self.change_buttons())
        grid.attach(self.icon, 0, 1, 2, 1)
        self.buttons = {}
        for i, (name, text) in enumerate(BUTTONS):
            check = Gtk.CheckButton(label=text)
            check.set_active(name in shown)
            check.connect("toggled", lambda _c: self.change_buttons())
            self.buttons[name] = check
            grid.attach(check, i % 2, 2 + i // 2, 1, 1)
        close = Gtk.Label(xalign=0, label="The close button is always shown.")
        close.get_style_context().add_class("dim-label")
        grid.attach(close, 0, 4, 2, 1)

    def change_theme(self, selection):
        """Draw the windows with the selected theme."""
        model, it = selection.get_selected()
        if it:
            name = model[it][0]
            self.change_rc(lambda rc: rc.set(("theme", "name"), name))

    def change_buttons(self):
        """Write the title bar's layout from the controls."""
        layout = make_layout(self.side.get_active_id(), self.icon.get_active(),
                             {n for n, c in self.buttons.items() if c.get_active()})
        self.change_rc(lambda rc: rc.set(("theme", "titlebar", "layout"), layout))

    def focus(self, rc):
        """The page of the focus: <focus><followMouse>, <raiseOnFocus> and
        <raiseOnFocusDelay>."""
        box = self.tab("Focus")
        grid = frame(box, "Focus Model")
        click = Gtk.RadioButton.new_with_mnemonic(None, "_Click to focus")
        follow = Gtk.RadioButton.new_with_mnemonic_from_widget(click, "Focus _follows mouse")
        following = to_bool(rc.get(("focus", "followMouse")), False)
        (follow if following else click).set_active(True)
        grid.attach(click, 0, 0, 1, 1)
        grid.attach(follow, 1, 0, 1, 1)
        grid = frame(box, "Raise on Focus")
        raising = Gtk.CheckButton.new_with_mnemonic(
            "_Raise a window when the mouse gives it the focus")
        raising.set_active(to_bool(rc.get(("focus", "raiseOnFocus")), False))
        delay = scale(0, 2000, 50, to_number(rc.get(("focus", "raiseOnFocusDelay")), 0))
        grid.attach(raising, 0, 0, 2, 1)
        row(grid, 1, "_Delay (ms):", delay)

        def sensitive():
            raising.set_sensitive(follow.get_active())
            delay.set_sensitive(follow.get_active() and raising.get_active())

        follow.connect("toggled", lambda b: (sensitive(), self.change_rc(
            lambda r: r.set(("focus", "followMouse"), "yes" if b.get_active() else "no"))))
        raising.connect("toggled", lambda b: (sensitive(), self.change_rc(
            lambda r: r.set(("focus", "raiseOnFocus"), "yes" if b.get_active() else "no"))))
        delay.connect("value-changed", lambda s: self.later("raise", lambda: self.change_rc(
            lambda r: r.set(("focus", "raiseOnFocusDelay"), str(int(s.get_value()))))))
        sensitive()

    def workspaces(self, rc):
        """The page of the workspaces: <desktops number="N"> and as many
        <names>, which the panel's pager shows."""
        box = self.tab("Workspaces")
        names = []
        for desktops in kids(rc.root, "desktops"):
            for group in kids(desktops, "names"):
                names += [(n.text or "").strip() for n in kids(group, "name")]
        number = max(to_number(rc.get(("desktops", "number")), 1), len(names), 1)
        names += [str(i + 1) for i in range(len(names), number)]
        grid = frame(box, "Workspaces")
        self.count = Gtk.SpinButton.new_with_range(1, 32, 1)
        self.count.set_value(number)
        self.count.connect("value-changed", lambda _s: self.later("count", self.change_count))
        row(grid, 0, "_Number of workspaces:", self.count)
        self.names = Gtk.ListStore(int, str)
        for i, name in enumerate(names):
            self.names.append([i + 1, name])
        view = Gtk.TreeView(model=self.names)
        view.append_column(Gtk.TreeViewColumn("Workspace", Gtk.CellRendererText(), text=0))
        cell = Gtk.CellRendererText(editable=True)
        cell.connect("edited", self.rename)
        column = Gtk.TreeViewColumn("Name", cell, text=1)
        column.set_expand(True)
        view.append_column(column)
        view.set_tooltip_text("Double-click a name to change it.")
        window = scrolled(view)
        window.set_size_request(-1, 200)
        grid.attach(window, 0, 1, 2, 1)

    def change_count(self):
        """Have as many workspaces as the spin button says; new ones are named
        by their numbers, as the system's are."""
        number = int(self.count.get_value())
        while len(self.names) > number:
            self.names.remove(self.names.get_iter(len(self.names) - 1))
        while len(self.names) < number:
            self.names.append([len(self.names) + 1, str(len(self.names) + 1)])
        self.save_workspaces()

    def rename(self, _cell, path, text):
        """Give the workspace on `path` the name `text`."""
        text = text.strip()
        if text and text != self.names[path][1]:
            self.names[path][1] = text
            self.save_workspaces()

    def save_workspaces(self):
        """Write the number and the names: one <names> of exactly that many,
        since labwc makes a workspace of every name."""
        names = [r[1] for r in self.names]

        def edit(rc):
            desktops = kids(rc.root, "desktops")
            for d in desktops:
                for group in kids(d, "names"):
                    rc.remove(group)
            rc.set(("desktops", "number"), str(len(names)))
            group = rc.element(rc.container(("desktops",)), "names")
            for name in names:
                rc.element(group, "name").text = name

        self.change_rc(edit)


def main(argv):
    """Show the dialog that `argv` names until it is closed."""
    pages = {
        "keyboard": Keyboard,
        "mouse": Mouse,
        "windows": lambda: Windows(0),
        "workspaces": lambda: Windows(2),
    }
    if len(argv) != 2 or argv[1] not in pages:
        print("usage: %s keyboard|mouse|windows|workspaces" % PROGRAM, file=sys.stderr)
        return 2
    # The window's application ID, which the panel matches to the entry.
    GLib.set_prgname("rach2-%s-settings" % argv[1])
    try:
        page = pages[argv[1]]()
    except (OSError, ValueError, ET.ParseError) as e:
        print("%s: %s" % (PROGRAM, e), file=sys.stderr)
        Gtk.MessageDialog(message_type=Gtk.MessageType.ERROR, buttons=Gtk.ButtonsType.CLOSE,
                          text="The settings of labwc cannot be read",
                          secondary_text=str(e)).run()
        return 1
    page.dialog.show_all()
    Gtk.main()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
