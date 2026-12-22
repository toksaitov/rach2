"""standstill.py SECONDS: say when the host this runs on stood still.

Beside a run whose probes start from this host: a line for each time that
this process, which sleeps 0.1 s at a time, did not run for 0.7 s or more, or
that the clock was set by more than 0.1 s, with the time in UTC+6. A gap in
the probes at such a time is this host's and not the machine's under test."""

import sys
import time


def main():
    mono, real = time.monotonic(), time.time()
    end = mono + float(sys.argv[1])
    while mono < end:
        time.sleep(0.1)
        mono1, real1 = time.monotonic(), time.time()
        stood, moved = mono1 - mono, (real1 - real) - (mono1 - mono)
        if stood > 0.7 or abs(moved) > 0.1:
            print("%s stood still %.2f s, the clock set by %.2f s" %
                  (time.strftime("%H:%M:%S", time.gmtime(real + 6 * 3600)), stood, moved), flush=True)
        mono, real = mono1, real1


main()
