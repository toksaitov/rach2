# catch.py OUT SECONDS DEBUG: task 6762's catcher of a slow start of sshd's
# session, run in guest.sh's namespace, DEBUG being the guest kernel's
# symbols. Every second it connects to the guest's port 22 and waits for
# sshd's banner, which comes once the listener has forked and the session
# has started. A banner that has not come in 2 s has gdb take a snapshot of
# every thread (snap.py), and another each second while it stays away,
# five at most, into OUT/snap-UNIX.N.txt; snapshots are taken at most once
# in 30 s. Each probe goes to OUT/banner.log as `START SECONDS SNAPSHOTS`,
# SECONDS -1 for none in 30 s.
import os
import socket
import subprocess
import sys
import time

out, seconds, debug = sys.argv[1], float(sys.argv[2]), sys.argv[3]
here = os.path.dirname(os.path.abspath(__file__))
env = dict(os.environ, THREADS_RUNNABLE='1',
           THREADS_NAMES='sshd rdp bash sh cat sleep true date idxload xfce4-term systemd nscd')
end = time.time() + seconds
last_snap = 0.0
with open(os.path.join(out, 'banner.log'), 'a', buffering=1) as log:
    while time.time() < end:
        start = time.time()
        snaps = 0
        took = -1.0
        try:
            s = socket.create_connection(('10.77.0.2', 22), timeout=10)
            s.settimeout(0.2)
            got = b''
            while time.time() - start < 30:
                try:
                    b = s.recv(256)
                    if not b:
                        break
                    got += b
                    if b'\n' in got:
                        took = time.time() - start
                        break
                except socket.timeout:
                    pass
                waited = time.time() - start
                if waited >= 2 + snaps and snaps < 5 and (snaps or start - last_snap >= 30):
                    path = os.path.join(out, 'snap-%d.%d.txt' % (int(start), snaps))
                    with open(path, 'w') as f:
                        f.write('catch: waited %.2f s\n' % waited)
                        f.flush()
                        subprocess.run(['gdb', '-batch', '-nx', '-ex', 'set pagination off',
                                        '-ex', 'target remote 127.0.0.1:1234',
                                        '-x', os.path.join(here, 'snap.py'), debug],
                                       stdout=f, stderr=subprocess.STDOUT, env=env)
                    snaps += 1
                    last_snap = start
            s.close()
        except OSError as e:
            log.write('%.3f error %s\n' % (start, e))
        log.write('%.3f %.3f %d\n' % (start, took, snaps))
        time.sleep(max(0.0, start + 1 - time.time()))
