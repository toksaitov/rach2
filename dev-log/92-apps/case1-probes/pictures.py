#!/usr/bin/python3 -I
"""pictures.py: run the remote desktop's client and note when each command began.

accept.sh takes it for its client, as `-P .../pictures.py`. It runs the
program that RDP_PROBE names with its own arguments, passes the program's
lines and its status on unchanged, and adds a line `TIME COMMAND` to the file
that PICTURES names for each command the client says it begins, so that
picturegaps.py can read each wait for a new picture."""

import os
import signal
import subprocess
import sys
import time


def main():
    p = subprocess.Popen([os.environ["RDP_PROBE"]] + sys.argv[1:],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    signal.signal(signal.SIGTERM, lambda *_: p.terminate())
    with open(os.environ["PICTURES"], "a") as log:
        log.write("%.3f begin %d\n" % (time.time(), p.pid))
        for line in p.stdout:
            now = time.time()
            sys.stdout.buffer.write(line)
            sys.stdout.buffer.flush()
            if line.startswith(b"rdp-probe: ") and b"args-from" not in line:
                log.write("%.3f %s\n" % (now, line[11:60].decode("ascii", "replace").strip()))
        status = p.wait()
        log.write("%.3f end %d\n" % (time.time(), status))
    return status if status >= 0 else 128 - status


sys.exit(main())
