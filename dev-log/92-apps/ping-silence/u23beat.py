# u23beat.py LOG: a stand-in for a program of the desktop in u23.sh: twice
# a second it runs true, a fork and an exec that need frames, as a
# program the user works with takes memory for what it does, and appends
# the time to LOG, so that a gap in LOG is a time it could not.
import subprocess
import sys
import time

with open(sys.argv[1], 'a', buffering=1) as log:
    while True:
        subprocess.run(['/run/current-system/sw/bin/true'], check=False)
        log.write('%.3f\n' % time.time())
        time.sleep(0.5)
