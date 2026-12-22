"""pixels.py: a window whose right look is known, and the check of a picture of it.

    python3 -I pixels.py show SECONDS
    python3 -I pixels.py check DIR [KEEP]

show, run on the machine under test with DISPLAY and LIBX11 set, puts two
windows on the X screen, in squares of 32 pixels whose eight colours a hash
gives. The still one is drawn once and never again. The moving one takes a new
place and size every two seconds, 160 to 860 by 128 to 608 pixels. At even steps
its picture is new: half of the squares are pixels the program wrote, half are
rectangles the server drew. At odd steps it is one of 24 pictures the server has
kept since the start, so that a page lost on its way to swap and back shows.
Neither window has a frame, so the place of every square is known.

check takes the pictures DIR/N.ppm in the order of their numbers, as
rdp-probe's `save` writes them, finds the step each shows, and compares every
square but for its 4 outer pixels, which the video coding blurs. A square is
wrong when more than one in fifty of its pixels strays by over 72 of 255 in a
channel. A picture taken between the window's move and its drawing is counted
apart; one more of the same step is wrong. It prints a line for each picture,
`N step STEP SQUARES WRONG; still SQUARES WRONG`, and removes the picture but
for the first 60 with a wrong square and the first KEEP without, 3 unless given.
It ends when DIR/end is there and no picture is left. What strays less, lies in
the 4 outer pixels or comes and goes between two pictures it does not see."""

import ctypes
import hashlib
import os
import sys
import time

SIDE, EDGE, SLACK, PART = 32, 4, 72, 50
WIDE, HIGH = 1280, 720
LEFT, TOP, RIGHT, BOTTOM = 160, 40, 1272, 660  # between the pointer, the panel and the dock
STILL = (1000, 432, 256, 224)
KEPT, STEP = 24, 2.0
COLOURS = ((112, 80, 32), (224, 224, 224), (208, 48, 48), (48, 176, 48),
           (48, 64, 208), (208, 192, 48), (208, 48, 208), (48, 192, 192))
# Under the squares the server draws; it and black, a lost page's, are no square's colour.
GREY = 0x808080


def number(*words):
    """A number that the words give, the same on every machine. A CRC would
    give two pictures whose names differ in a digit the same colours."""
    return int.from_bytes(hashlib.sha256(" ".join(map(str, words)).encode()).digest()[:4], "big")


def picture_of(step):
    """Which picture a step shows: a new one, or one of those kept."""
    return ("new", step) if step % 2 == 0 else ("kept", number("which", step) % KEPT)


def size_of(name):
    return 160 + number("w", *name) % 701, 128 + number("h", *name) % 481


def place_of(step):
    """The moving window's x, y, width and height at a step."""
    wide, high = size_of(picture_of(step))
    return (LEFT + number("x", step) % (RIGHT - LEFT - wide + 1),
            TOP + number("y", step) % (BOTTOM - TOP - high + 1), wide, high)


def colour_of(name, column, row):
    return COLOURS[number("c", *name, column, row) % len(COLOURS)]


def squares(wide, high):
    """Each square of a picture: its column, row, x, y, width and height."""
    for row in range((high + SIDE - 1) // SIDE):
        for column in range((wide + SIDE - 1) // SIDE):
            x, y = column * SIDE, row * SIDE
            yield column, row, x, y, min(SIDE, wide - x), min(SIDE, high - y)


def packed(colour):
    return colour[0] << 16 | colour[1] << 8 | colour[2]


def show(seconds):
    """Draw until the time is over or the display ends."""
    x11 = ctypes.CDLL(os.environ.get("LIBX11", "libX11.so.6"))
    ptr, xid, num, uns = ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint
    for name, result, *args in (
            ("XOpenDisplay", ptr, ctypes.c_char_p),
            ("XDefaultRootWindow", xid, ptr), ("XDefaultScreen", num, ptr),
            ("XDefaultVisual", ptr, ptr, num), ("XDefaultDepth", num, ptr, num),
            ("XCreateSimpleWindow", xid, ptr, xid, num, num, uns, uns, uns, xid, xid),
            ("XChangeWindowAttributes", num, ptr, xid, xid, ptr),
            ("XMapRaised", num, ptr, xid), ("XCreateGC", ptr, ptr, xid, xid, ptr),
            ("XMoveResizeWindow", num, ptr, xid, num, num, uns, uns),
            ("XCreatePixmap", xid, ptr, xid, uns, uns, uns), ("XFreePixmap", num, ptr, xid),
            ("XSetForeground", num, ptr, ptr, xid),
            ("XFillRectangle", num, ptr, xid, ptr, num, num, uns, uns),
            ("XCreateImage", ptr, ptr, ptr, uns, num, num, ptr, uns, uns, num, num),
            ("XPutImage", num, ptr, xid, ptr, ptr, num, num, num, num, uns, uns),
            ("XCopyArea", num, ptr, xid, xid, ptr, num, num, uns, uns, num, num),
            ("XFree", num, ptr), ("XSync", num, ptr, num)):
        call = getattr(x11, name)
        call.restype, call.argtypes = result, args
    display = x11.XOpenDisplay(None)
    if not display:
        sys.exit("pixels: no display")
    root, screen = x11.XDefaultRootWindow(display), x11.XDefaultScreen(display)
    visual, depth = x11.XDefaultVisual(display, screen), x11.XDefaultDepth(display, screen)
    if depth != 24:
        sys.exit("pixels: the display has %d bits, not 24" % depth)
    pen = x11.XCreateGC(display, root, 0, None)

    def window(x, y, wide, high):
        """A window that no window manager places: override_redirect, no background."""
        made = x11.XCreateSimpleWindow(display, root, x, y, wide, high, 0, 0, 0)
        words = (ctypes.c_long * 16)()  # XSetWindowAttributes: pixmap first, the flag at 88
        ctypes.cast(ctypes.addressof(words) + 88, ctypes.POINTER(num))[0] = 1
        x11.XChangeWindowAttributes(display, made, 1 << 0 | 1 << 9, words)
        return made

    def drawn(name, wide, high):
        """A pixmap with a picture: every second square is the server's drawing."""
        pixmap = x11.XCreatePixmap(display, root, wide, high, depth)
        lines, line, last = [], [], 0
        mine = []
        for column, row, x, y, w, h in squares(wide, high):
            if row != last:
                lines.append(b"".join(line) * SIDE)
                line, last = [], row
            colour = packed(colour_of(name, column, row))
            if (column + row) % 2:
                mine.append((colour, x, y, w, h))
                colour = GREY
            line.append(colour.to_bytes(4, "little") * w)
        lines.append(b"".join(line) * (high - last * SIDE))
        data = ctypes.create_string_buffer(b"".join(lines), wide * high * 4)
        image = x11.XCreateImage(display, visual, depth, 2, 0, data, wide, high, 32, wide * 4)
        x11.XPutImage(display, pixmap, pen, image, 0, 0, 0, 0, wide, high)
        x11.XFree(image)
        for colour, x, y, w, h in mine:
            x11.XSetForeground(display, pen, colour)
            x11.XFillRectangle(display, pixmap, pen, x, y, w, h)
        x11.XSync(display, 0)
        return pixmap

    still = window(*STILL)
    x11.XMapRaised(display, still)
    once = drawn(("still",), *STILL[2:])
    x11.XSync(display, 0)
    time.sleep(1)
    x11.XCopyArea(display, once, still, pen, 0, 0, STILL[2], STILL[3], 0, 0)
    x11.XFreePixmap(display, once)
    kept = [drawn(("kept", k), *size_of(("kept", k))) for k in range(KEPT)]
    moving = window(*place_of(0))
    x11.XMapRaised(display, moving)
    x11.XSync(display, 0)
    end, step = time.monotonic() + seconds, 0
    while time.monotonic() < end:
        began = time.monotonic()
        name, place = picture_of(step), place_of(step)
        source = drawn(name, *place[2:]) if name[0] == "new" else kept[name[1]]
        x11.XMoveResizeWindow(display, moving, *place)
        x11.XCopyArea(display, source, moving, pen, 0, 0, place[2], place[3], 0, 0)
        x11.XSync(display, 0)
        if name[0] == "new":
            x11.XFreePixmap(display, source)
        print("%.3f step %d took %.0f ms" % (
            time.time(), step, (time.monotonic() - began) * 1e3), flush=True)
        step += 1
        time.sleep(max(0, began + STEP - time.monotonic()))


def read(path):
    """A picture as an array of rows, or None while it is being written."""
    with open(path, "rb") as f:
        data = f.read()
    word = data.split(None, 4)[:4] if data[:2] == b"P6" else []
    if len(word) < 4:
        return None
    wide, high = int(word[1]), int(word[2])
    if len(data) < wide * high * 3 + 9:
        return None
    rows = numpy.frombuffer(data[-wide * high * 3:], numpy.uint8)
    return rows.reshape(high, wide, 3).astype(numpy.int16)


def covered(over, x, y, w, h):
    """Whether a square lies under a window or, even in part, under the dock,
    where the moving window can be for the moment before a resize."""
    return (x + w > RIGHT or y + h > BOTTOM or over and
            over[0] - w < x < over[0] + over[2] and over[1] - h < y < over[1] + over[3])


def judge(image, name, place, over=None):
    """The number of squares seen of a picture at its place, and those that
    are wrong, each with the part of its pixels that stray."""
    seen, wrong = 0, []
    for column, row, x, y, w, h in squares(*place[2:]):
        x, y = x + place[0], y + place[1]
        if min(w, h) <= 2 * EDGE + 2 or covered(over, x, y, w, h):
            continue
        part = image[y + EDGE:y + h - EDGE, x + EDGE:x + w - EDGE]
        stray = numpy.abs(part - colour_of(name, column, row)).max(axis=2) > SLACK
        seen += 1
        if stray.mean() * PART > 1:
            wrong.append("%d,%d:%.0f" % (column, row, 100 * stray.mean()))
    return seen, wrong


def fit(image, step, place):
    """The part of a step's squares whose middle pixel is right, with the
    moving window at a place."""
    name, good = picture_of(step), []
    for column, row, x, y, w, h in squares(*place[2:]):
        x, y = x + place[0], y + place[1]
        if x + w <= WIDE and y + h <= HIGH:
            stray = abs(image[y + h // 2, x + w // 2] - colour_of(name, column, row))
            good.append(stray.max() <= SLACK)
    return sum(good) / len(good)


def shown(image, last):
    """The step a picture shows after step `last`, -1 for the first, and the
    place of the moving window. A picture may fall between a step's move and
    its drawing: the window is at the new place with the last picture. No step
    is -1. Of the steps that fit, the one with the fewest wrong squares counts,
    since two may show one kept picture a few pixels apart."""
    tried = []
    for step in range(0, 2000) if last < 0 else range(max(0, last - 1), last + 40):
        own = place_of(step)
        for place in own, place_of(step + 1)[:2] + own[2:]:
            tried.append((-fit(image, step, place), step, place))
    tried.sort()
    good = [t[1:] for t in tried if t[0] <= -0.9][:8]
    if not good:
        return -1, tried[0][2]

    def faults(found):
        """The wrong squares with a step and a place, then the likelier of the two."""
        step, place = found
        wrong = judge(image, picture_of(step), place)[1]
        stained = judge(image, ("still",), STILL, place)[1]
        return len(wrong) + len(stained), place != place_of(step), step

    return min(good, key=faults)


def pictures(where):
    """The pictures of a directory by their numbers, as they come."""
    done = 0
    while True:
        ended = os.path.exists(where + "/end")
        names = [n[:-4] for n in os.listdir(where) if n.endswith(".ppm")]
        waiting = min((int(n) for n in names if n.isdigit() and int(n) > done), default=0)
        path = "%s/%d.ppm" % (where, waiting)
        image = read(path) if waiting else None
        if image is not None and image.shape == (HIGH, WIDE, 3):
            yield waiting, path, image
            done = waiting
        elif not ended:
            time.sleep(0.2)
        elif waiting:
            print("%d not a whole picture of %d by %d" % (waiting, WIDE, HIGH), flush=True)
            done = waiting
        else:
            return


def check(where, keep):
    """Judge the pictures of a directory as they come. A window that is still
    not drawn in the next picture is wrong too."""
    last, count, bad, between, undrawn = -1, 0, 0, 0, -1
    for count, path, image in pictures(where):
        step, place = shown(image, last)
        moved = step >= 0 and place != place_of(step)
        seen, wrong = judge(image, picture_of(step), place) if step >= 0 else (0, ["no step fits"])
        still, stained = judge(image, ("still",), STILL, place)
        if moved and undrawn == step:
            wrong.append("still not drawn")
        said = " (moved, not drawn yet)" if moved else ""
        if wrong or stained:
            said += " " + " ".join((wrong + ["|"] + stained)[:12])
        print("%d step %d %d squares, %d wrong; still %d, %d wrong%s" % (
            count, step, seen, len(wrong), still, len(stained), said), flush=True)
        last, undrawn, between = max(last, step), step if moved else -1, between + moved
        if wrong or stained:
            bad += 1
            if bad > 60:
                os.unlink(path)
        elif keep > 0:
            keep -= 1
        else:
            os.unlink(path)
    print("pictures to %d, %d with a wrong square, %d between a move and its drawing" % (
        count, bad, between))


if __name__ == "__main__":
    if sys.argv[1:2] == ["show"]:
        show(float(sys.argv[2]))
    elif sys.argv[1:2] == ["check"]:
        import numpy
        check(sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 3)
    else:
        sys.exit(__doc__)
