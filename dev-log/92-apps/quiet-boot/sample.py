#!/usr/bin/env python3
"""sample.py: picture a machine's screen twice a second through its boot.

Usage: python3 -I sample.py STATE OUT SECONDS

STATE is the directory of tests/system/installed-desktop/run.sh, whose `qmp`
socket QEMU serves. Until SECONDS have passed, QEMU has ended or OUT/stop
exists, the screen is taken every half second and judged, and a line `TIME KIND
ROWS SERIAL` is added to OUT/frames.txt: TIME is seconds since the start, KIND
`blank`, nothing lit; `bar`, only a band of at most BAR_ROWS pixel rows lit,
which the progress bar is; `text`, lit rows elsewhere with at most
PICTURE_SHARE of the pixels lit; or `picture`, more, as the login window. ROWS
is how many pixel rows have a lit pixel, SERIAL the length of STATE/serial.log
then, which ties the frame to the console's record. A frame is kept as
OUT/TIME-KIND.png when it differs from the last one kept, or for a picture
when the last one kept was of another kind, since the login window's clock
changes it. The connection to QMP is made anew for each picture, so that
run.sh can press keys between them.
"""

import hashlib
import json
import os
import socket
import sys
import time

import numpy
from PIL import Image

BAR_ROWS = 4
PICTURE_SHARE = 0.2
LIT = 24  # a channel above this is lit
PERIOD = 0.5


def screendump(path, name):
    """Have QEMU write its screen to `name`; returns False once QEMU is gone."""
    s = socket.socket(socket.AF_UNIX)
    try:
        s.connect(path)
    except OSError:
        return False
    with s, s.makefile("rw") as f:
        f.readline()
        for command in ({"execute": "qmp_capabilities"},
                        {"execute": "screendump", "arguments": {"filename": name}}):
            f.write(json.dumps(command) + "\n")
            f.flush()
            while True:
                line = f.readline()
                if not line:
                    return False
                answer = json.loads(line)
                if "return" in answer or "error" in answer:
                    break
    return True


def judge(pixels):
    """Return the KIND of a frame and the number of its lit pixel rows."""
    lit = (pixels > LIT).any(axis=2)
    rows = numpy.flatnonzero(lit.any(axis=1))
    if rows.size == 0:
        return "blank", 0
    if rows[-1] - rows[0] < BAR_ROWS:
        return "bar", rows.size
    if lit.sum() > PICTURE_SHARE * lit.size:
        return "picture", rows.size
    return "text", rows.size


def main(args):
    """Sample the screen as the usage says; returns the status."""
    if len(args) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    state, out, seconds = args[0], os.path.abspath(args[1]), float(args[2])
    os.makedirs(out, exist_ok=True)
    qmp = os.path.join(state, "qmp")
    serial = os.path.join(state, "serial.log")
    dump = os.path.join(out, "now.ppm")
    start = time.monotonic()
    last = None
    n = 0
    with open(os.path.join(out, "frames.txt"), "a") as log:
        while time.monotonic() - start < seconds and not os.path.exists(os.path.join(out, "stop")):
            at = time.monotonic() - start
            if not screendump(qmp, dump):
                if at > 10:
                    break
            elif os.path.exists(dump):
                image = Image.open(dump).convert("RGB")
                kind, rows = judge(numpy.asarray(image))
                size = os.path.getsize(serial) if os.path.exists(serial) else 0
                log.write("%.1f %s %d %d\n" % (at, kind, rows, size))
                log.flush()
                key = kind if kind == "picture" else hashlib.sha256(image.tobytes()).digest()
                if key != last:
                    image.save(os.path.join(out, "%06.1f-%s.png" % (at, kind)))
                    last = key
                os.unlink(dump)
            n += 1
            time.sleep(max(0.0, start + n * PERIOD - time.monotonic()))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
