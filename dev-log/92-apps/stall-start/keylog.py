# keylog.py OUT: in a terminal of the desktop, write to OUT each key that
# reaches the terminal, one line each, as the guest's time and the key, so
# that the longest gap between keys sent at a steady pace (keysend.py) is
# the desktop's longest time without input.
import os
import sys
import termios
import time
import tty

out = open(sys.argv[1], 'a', buffering=1)
fd = sys.stdin.fileno()
old = termios.tcgetattr(fd)
tty.setraw(fd)
try:
    while True:
        c = os.read(fd, 1)
        if not c or c == b'\x03':
            break
        out.write('%.3f %s\n' % (time.time(), c.decode('ascii', 'replace')))
finally:
    termios.tcsetattr(fd, termios.TCSADRAIN, old)
