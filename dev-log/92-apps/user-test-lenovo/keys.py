# keys.py: a keyboard for a labwc desktop that nobody sees, which types what
# it reads from a FIFO into the window that has the focus.
#
#   python3 keys.py FIFO
#
# Each line written to FIFO is one command:
#
#   type TEXT     type TEXT, printable ASCII, with Shift where the US
#                 layout needs it
#   key SPEC...   press each SPEC, as ctrl+s, ctrl+shift+grave or Return:
#                 modifiers joined to one key by "+", the key named as in
#                 KEYS below or by one character of TEXT's
#   sleep SECONDS wait
#
# The keyboard is a zwp_virtual_keyboard_v1 with the US keymap, as rdpd's
# is, and it stays for as long as the program runs. A keyboard made for one
# command and gone after it, as wlrctl's is, takes the seat's keyboard away
# between commands, and Code, an Electron program drawing on Wayland, took
# none of wlrctl's keys. It speaks the wire protocol with
# tests/graphics/zoom.py's client, which must be beside it. Each command's
# outcome goes to stdout as `keys: ok: LINE` or `keys: error: LINE`.

import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zoom  # noqa: E402 # beside this file, found by the path above

KEYMAP = """xkb_keymap {
    xkb_keycodes { include "evdev+aliases(qwerty)" };
    xkb_types { include "complete" };
    xkb_compat { include "complete" };
    xkb_symbols { include "pc+us+inet(evdev)" };
};
"""

# Linux input event codes, which are the keymap's keycodes less 8.
KEYS = {
    "Escape": 1, "BackSpace": 14, "Tab": 15, "Return": 28, "space": 57,
    "ctrl": 29, "shift": 42, "alt": 56, "super": 125,
    "minus": 12, "equal": 13, "grave": 41,
    "F1": 59, "F2": 60, "F3": 61, "F4": 62, "F5": 63, "F6": 64, "F7": 65,
    "F8": 66, "F9": 67, "F10": 68, "F11": 87, "F12": 88,
    "Home": 102, "Up": 103, "Prior": 104, "Left": 105, "Right": 106,
    "End": 107, "Down": 108, "Next": 109, "Insert": 110, "Delete": 111,
}
PLAIN = {}
SHIFTED = {}
for row, codes in (("1234567890-=", range(2, 14)), ("qwertyuiop[]", range(16, 28)),
                   ("asdfghjkl;'`", range(30, 42)), ("\\zxcvbnm,./", range(43, 54))):
    PLAIN.update(zip(row, codes))
for row, codes in (("!@#$%^&*()_+", range(2, 14)), ("QWERTYUIOP{}", range(16, 28)),
                   ('ASDFGHJKL:"~', range(30, 42)), ("|ZXCVBNM<>?", range(43, 54))):
    SHIFTED.update(zip(row, codes))
PLAIN[" "] = 57
# The modifier each modifier key sets, by its bit in the keymap's mask.
MODS = {29: 4, 42: 1, 56: 8, 125: 64}


class Keyboard:
    """A virtual keyboard of the compositor's default seat."""

    def __init__(self, env):
        """Make the keyboard on the compositor that `env` names and give it
        the keymap."""
        path = os.path.join(env["XDG_RUNTIME_DIR"], env["WAYLAND_DISPLAY"])
        self.wl = zoom.Wayland(path)
        seat = self.wl.bind("wl_seat", 1)
        manager = self.wl.bind("zwp_virtual_keyboard_manager_v1", 1)
        self.keyboard = self.wl.new()
        self.mods = 0
        self.wl.send(manager, 0, struct.pack("=II", seat, self.keyboard))
        data = KEYMAP.encode() + b"\0"
        fd = os.memfd_create("keys-keymap")
        os.write(fd, data)
        self.wl.send(self.keyboard, 0, struct.pack("=II", 1, len(data)), fds=(fd,))
        os.close(fd)
        self.wl.roundtrip()
        # Let the clients bind the keyboard the seat now has.
        time.sleep(1)

    def send(self, code, state):
        """Press (`state` 1) or release (0) the key of event code `code`.

        The compositor keeps no modifier state for a virtual keyboard, so
        a modifier key sends the modifiers it leaves down as well."""
        now = int(time.monotonic() * 1000) & 0xffffffff
        self.wl.send(self.keyboard, 1, struct.pack("=III", now, code, state))
        if code in MODS:
            self.mods = self.mods | MODS[code] if state else self.mods & ~MODS[code]
            self.wl.send(self.keyboard, 2, struct.pack("=IIII", self.mods, 0, 0, 0))
        self.wl.roundtrip()
        time.sleep(0.03)

    def chord(self, codes):
        """Press `codes` in order and release them in reverse."""
        for code in codes:
            self.send(code, 1)
        for code in reversed(codes):
            self.send(code, 0)

    def type(self, text):
        """Type `text`, character by character."""
        for c in text:
            if c in PLAIN:
                self.chord([PLAIN[c]])
            elif c in SHIFTED:
                self.chord([KEYS["shift"], SHIFTED[c]])
            else:
                raise ValueError("no key types %r" % c)

    def key(self, spec):
        """Press the chord `spec`, as ctrl+shift+grave."""
        codes = []
        for name in spec.split("+"):
            if name in KEYS:
                codes.append(KEYS[name])
            elif name in PLAIN:
                codes.append(PLAIN[name])
            elif name in SHIFTED:
                codes += [KEYS["shift"], SHIFTED[name]]
            else:
                raise ValueError("no key is named %r" % name)
        self.chord(codes)


def run(keyboard, line):
    """Carry out the command `line`."""
    word, _, rest = line.partition(" ")
    if word == "type":
        keyboard.type(rest)
    elif word == "key":
        for spec in rest.split():
            keyboard.key(spec)
    elif word == "sleep":
        time.sleep(float(rest))
    else:
        raise ValueError("no command %r" % word)


def main():
    """Make the keyboard and carry out what comes on the FIFO, for ever."""
    if len(sys.argv) != 2:
        sys.stderr.write("usage: keys.py FIFO\n")
        return 2
    fifo = sys.argv[1]
    if not os.path.exists(fifo):
        os.mkfifo(fifo, 0o622)
    keyboard = Keyboard(os.environ)
    print("keys: ready", flush=True)
    while True:
        with open(fifo) as f:
            for line in f:
                line = line.rstrip("\n")
                if not line:
                    continue
                try:
                    run(keyboard, line)
                    print("keys: ok: %s" % line, flush=True)
                except (ValueError, zoom.Failed) as e:
                    print("keys: error: %s: %s" % (line, e), flush=True)


if __name__ == "__main__":
    sys.exit(main())
