# wl.py: drive a labwc desktop through its Wayland socket, as a pointer
# and a task list would, and keep pictures of it, for a desktop that nobody
# sees and whose programs draw as Wayland clients, which XTEST cannot reach.
#
#   python3 wl.py COMMAND [ARG...] [-- COMMAND [ARG...]]...
#
# Commands, run in order on $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY:
#
#   tops                each toplevel: its title, application id and state,
#                       which lists `minimized` and `activated` when set
#   click X Y [BUTTON]  move the pointer to X, Y of the screen and press and
#                       release BUTTON, left unless `right` or `middle`
#   move X Y            move the pointer to X, Y of the screen
#   minimize TEXT       minimize each toplevel whose title or application id
#                       holds TEXT, as the panel's task list does
#   close TEXT          ask each such toplevel to close, as its close button
#                       does
#   shot FILE           write the screen as a PNG file
#   sleep SECONDS       wait
#
# It speaks the wire protocol itself, with tests/graphics/zoom.py's client,
# which must be beside it: wlr-foreign-toplevel-management, wlr-virtual-
# pointer and wlr-screencopy, which labwc offers every client. Exit 0; 1
# when the desktop refuses or a toplevel is not found; 2 for a wrong usage.

import os
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zoom  # noqa: E402 # beside this file, found by the path above

BUTTONS = {"left": 0x110, "right": 0x111, "middle": 0x112}
STATES = {0: "maximized", 1: "minimized", 2: "activated", 3: "fullscreen"}


class Desk(zoom.Desktop):
    """zoom.py's desktop, with each toplevel's state and any button."""

    def _handle(self, obj, opcode, body):
        """Keep a toplevel's state as well as its title and id."""
        top = self.tops.get(obj)
        if top is not None and opcode == 4:  # state
            n = struct.unpack_from("=I", body)[0] // 4
            top["state"] = [STATES.get(s, str(s)) for s in struct.unpack_from("=%dI" % n, body, 4)]
            return
        super()._handle(obj, opcode, body)

    def size(self):
        """Give the screen's width and height, from a copy of it."""
        image = self.capture()
        return image.width, image.height

    def move(self, x, y):
        """Put the pointer at `x`, `y`, from 10 pixels off, as a hand does."""
        width, height = self.size()
        for px, py in ((min(x + 10, width - 1), min(y + 10, height - 1)), (x, y)):
            now = int(time.monotonic() * 1000) & 0xffffffff
            self.wl.send(self.pointer, 1, struct.pack("=IIIII", now, px, py, width, height))
            self.wl.send(self.pointer, 4)  # frame
            self.wl.roundtrip()
            time.sleep(0.2)

    def press(self, button):
        """Press and release `button` where the pointer is."""
        for state in (1, 0):
            now = int(time.monotonic() * 1000) & 0xffffffff
            self.wl.send(self.pointer, 2, struct.pack("=III", now, button, state))
            self.wl.send(self.pointer, 4)
            self.wl.roundtrip()
            time.sleep(0.1)

    def matching(self, text):
        """Give the handles of the toplevels whose title or id holds `text`."""
        self.toplevels(0.2)
        return [h for h, t in self.tops.items() if text in t["title"] or text in t["app_id"]]


def usage():
    sys.exit(2)


def main():
    """Run the commands of the arguments in order."""
    words = sys.argv[1:]
    if not words:
        usage()
    env = {"XDG_RUNTIME_DIR": os.environ.get("XDG_RUNTIME_DIR", ""),
           "WAYLAND_DISPLAY": os.environ.get("WAYLAND_DISPLAY", "")}
    if not env["XDG_RUNTIME_DIR"] or not env["WAYLAND_DISPLAY"]:
        sys.exit("wl: no XDG_RUNTIME_DIR or WAYLAND_DISPLAY")
    try:
        desk = Desk(env)
    except (OSError, zoom.Failed) as e:
        sys.exit("wl: %s" % e)
    commands, current = [], []
    for word in words:
        if word == "--":
            commands.append(current)
            current = []
        else:
            current.append(word)
    commands.append(current)
    try:
        for command in commands:
            run(desk, command)
    except zoom.Failed as e:
        sys.exit("wl: %s" % e)
    except (ValueError, IndexError):
        usage()
    finally:
        desk.close()


def run(desk, command):
    """Run one command and its arguments."""
    name, args = command[0], command[1:]
    if name == "tops" and not args:
        desk.toplevels(0.2)
        for top in desk.tops.values():
            print("%s\t%s\t%s" % (top["title"], top["app_id"], ",".join(top.get("state", []))))
    elif name in ("click", "move") and len(args) in (2, 3):
        desk.move(int(args[0]), int(args[1]))
        if name == "click":
            desk.press(BUTTONS[args[2] if len(args) == 3 else "left"])
    elif name in ("minimize", "close") and len(args) == 1:
        handles = desk.matching(args[0])
        if not handles:
            raise zoom.Failed("no toplevel holds %s" % args[0])
        for handle in handles:
            desk.wl.send(handle, 2 if name == "minimize" else 5)  # set_minimized, close
        desk.wl.roundtrip()
    elif name == "shot" and len(args) == 1:
        Path(args[0]).write_bytes(desk.capture().png())
    elif name == "sleep" and len(args) == 1:
        time.sleep(float(args[0]))
    else:
        usage()


if __name__ == "__main__":
    main()
