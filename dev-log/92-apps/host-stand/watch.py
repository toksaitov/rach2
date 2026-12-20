# watch.py PORT DIR STOP KERNEL.debug: every second wait up to 3 s for the
# SSH banner of 127.0.0.1:PORT, logging how long it took to DIR/watch.log;
# when it does not come, write every guest thread to DIR/snap-NN.txt with
# snap.py through QEMU's gdb stub on GDBPORT, at most one each 4 s and four
# in a stand, until the file STOP exists. A banner needs only sshd's
# listener, so it answers as long as user space runs at all.
import os
import socket
import subprocess
import sys
import time

port, d, stop, debug = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
here = os.path.dirname(os.path.abspath(__file__))
log = open(os.path.join(d, 'watch.log'), 'a', buffering=1)
n, last, in_stand = 0, 0.0, 0


def banner():
    t = time.time()
    try:
        s = socket.create_connection(('127.0.0.1', port), timeout=3)
        s.settimeout(3)
        b = s.recv(64)
        s.close()
        return time.time() - t if b.startswith(b'SSH-') else None
    except OSError:
        return None


while not os.path.exists(stop):
    t = time.time()
    took = banner()
    if took is None:
        in_stand += 1
        log.write('%.3f no banner in 3 s\n' % t)
        if in_stand <= 4 and time.time() - last >= 4:
            n += 1
            last = time.time()
            path = os.path.join(d, 'snap-%02d.txt' % n)
            env = dict(os.environ, THREADS_RUNNABLE='1')
            with open(path, 'w') as f:
                f.write('snapshot at %.3f\n' % last)
                f.flush()
                subprocess.run(['gdb', '-batch', '-nx', '-ex', 'target remote 127.0.0.1:%s' % os.environ['GDBPORT'],
                                '-x', os.path.join(here, 'snap.py'), debug],
                               stdout=f, stderr=subprocess.STDOUT, env=env, timeout=60)
            log.write('%.3f snapshot %s\n' % (time.time(), path))
    else:
        in_stand = 0
        log.write('%.3f banner %.3f s\n' % (t, took))
    time.sleep(max(0.0, 1 - (time.time() - t)))
