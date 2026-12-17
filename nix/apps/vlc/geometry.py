# The VLC launcher's repair of the main window's saved size, run before VLC.
"""vlc: forget a saved size of VLC's window that is larger than its screen.

VLC's Qt interface keeps the main window's place, size and screen in the key
`geometry` of the group General of vlc-qt-interface.conf, a byte array that
QDataStream wrote, and gives the window that size at the next start on the
same screen. A size saved while VLC drew its own title bar on Wayland holds
its shadow too, and can be larger than the screen; this script removes such
a size, so that VLC opens at its default size, centered. It leaves the rest
of the file, and a file it cannot read, as they are. With --print it prints
the saved size and changes nothing, for nix/apps/vlc/prove.sh.
"""

import os
import re
import struct
import sys

# Qt's escapes in a value of an INI file, beside \xNN.
ESCAPES = {"0": 0, "a": 7, "b": 8, "f": 12, "n": 10, "r": 13, "t": 9, "v": 11, '"': 34, "\\": 92}
# The first word of the byte array, VLC's in place of Qt's own, and the
# major version of its layout.
MAGIC = 0x1D94200
MAJOR = 1


def log(text):
    """Say what was done or why nothing was, in the program's journal."""
    print("vlc: geometry: " + text, file=sys.stderr, flush=True)


def unescape(value):
    """Return the bytes of a byte array that QSettings wrote as `value`, or
    raise ValueError for an escape it does not write."""
    if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        value = value[1:-1]
    out = bytearray()
    i = 0
    while i < len(value):
        c = value[i]
        if c != "\\":
            out.append(ord(c) & 0xFF)
            i += 1
        elif value[i + 1 : i + 2] == "x":
            # Qt writes a hex digit after a hex escape as an escape too, so
            # the escape ends at the first character that is not one.
            j = i + 2
            while j < len(value) and value[j] in "0123456789abcdefABCDEF":
                j += 1
            out.append(int(value[i + 2 : j], 16) & 0xFF)
            i = j
        elif value[i + 1 : i + 2] in ESCAPES:
            out.append(ESCAPES[value[i + 1]])
            i += 2
        else:
            raise ValueError("unknown escape " + value[i : i + 2])
    return bytes(out)


def sizes(data):
    """Return the saved window's and its screen's sizes, each (width,
    height), from the byte array `data`, or None when VLC would not read it.
    The layout is QDataStream's of Qt 4.0, big-endian, as VLC's
    QVLCTools::saveWindowPosition writes it: the magic word, the major and
    minor versions, the screen's name, its pixel ratio and its rectangle, the
    window's position and its rectangle, and two flags."""
    match = re.fullmatch(rb"@ByteArray\((.*)\)", data, re.S)
    if not match:
        return None
    data = match.group(1)
    magic, major, _ = struct.unpack_from(">IBB", data, 0)
    if magic != MAGIC or major != MAJOR:
        return None
    (length,) = struct.unpack_from(">I", data, 6)
    if length == 0xFFFFFFFF:
        return None
    at = 10 + length + 8
    # A QRect is its left, top, right and bottom, each counted inclusive.
    left, top, right, bottom = struct.unpack_from(">iiii", data, at)
    screen = (right - left + 1, bottom - top + 1)
    left, top, right, bottom = struct.unpack_from(">iiii", data, at + 16 + 8)
    return (right - left + 1, bottom - top + 1), screen


def main(args):
    """Remove an oversized `geometry` from vlc-qt-interface.conf, or, with
    `--print`, print the saved window's size and its screen's, as WxH WxH,
    and change nothing. Return the exit status: 1 when `--print` finds no
    size VLC would read, 2 for other arguments, and 0 otherwise."""
    if args not in ([], ["--print"]):
        print("usage: geometry.py [--print]", file=sys.stderr)
        return 2
    show = bool(args)
    home = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    path = os.path.join(home, "vlc", "vlc-qt-interface.conf")
    try:
        # Latin-1 gives every byte back as it was read.
        with open(path, encoding="latin-1", newline="") as f:
            lines = f.read().splitlines(keepends=True)
    except FileNotFoundError:
        return int(show)
    group = None
    for n, line in enumerate(lines):
        text = line.rstrip("\r\n")
        if text.startswith("["):
            group = text
        elif group == "[General]" and text.startswith("geometry="):
            break
    else:
        return int(show)
    try:
        found = sizes(unescape(text[len("geometry=") :]))
    except (ValueError, IndexError, struct.error) as e:
        log("%s: cannot read the saved size: %s" % (path, e))
        return int(show)
    if found is None:
        return int(show)
    (width, height), (screen_width, screen_height) = found
    if show:
        print("%dx%d %dx%d" % (width, height, screen_width, screen_height))
        return 0
    if width <= screen_width and height <= screen_height:
        return 0
    del lines[n]
    temporary = path + ".rach2"
    try:
        with open(temporary, "w", encoding="latin-1", newline="") as f:
            f.writelines(lines)
        os.chmod(temporary, os.stat(path).st_mode & 0o7777)
        os.replace(temporary, path)
    except OSError as e:
        log("%s: cannot forget the saved size: %s" % (path, e))
        try:
            os.unlink(temporary)
        except OSError:
            pass
        return 0
    log("forgot the saved size %dx%d, larger than its screen's %dx%d"
        % (width, height, screen_width, screen_height))
    return 0


sys.exit(main(sys.argv[1:]))
