#!/usr/bin/env python3
"""Print each wait of 2 ms that the host ended 8 ms late or later."""
import sys, time
end = time.time() + float(sys.argv[1])
while time.time() < end:
    a = time.monotonic()
    time.sleep(0.002)
    d = time.monotonic() - a
    if d > 0.010:
        print("%.3f %.1f" % (time.time(), 1e3 * d), flush=True)
