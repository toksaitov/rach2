# steps.py OUT SECONDS DEBUG KEY: task 6770's SSH probes of the guest, run in
# guest.sh's namespace: `ssh true` every half second, each a line `START TOOK
# RC SNAPSHOTS` in OUT/steps.log. A probe that has not ended in LATE seconds
# (from the environment, 2.5 unless given) has gdb take a snapshot of every
# thread (snap.py), then another each second, five at most, into
# OUT/snap-UNIX.N.txt. SNAP=no takes none, so that a run's times are free of
# the stops.
import os
import subprocess
import sys
import time

out, seconds, debug, key = sys.argv[1], float(sys.argv[2]), sys.argv[3], sys.argv[4]
here = os.path.dirname(os.path.abspath(__file__))
late = float(os.environ.get('LATE', '2.5'))
snap = os.environ.get('SNAP') != 'no'
env = dict(os.environ, THREADS_RUNNABLE='1',
           THREADS_NAMES='sshd bash sh true idxload systemd dbus unix_chkpwd nscd')
ssh = ['ssh', '-i', key, '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=30', '-o', 'LogLevel=ERROR',
       '-o', 'UserKnownHostsFile=/dev/null', '-o', 'StrictHostKeyChecking=no', 'root@10.77.0.2', 'true']
end = time.time() + seconds
with open(os.path.join(out, 'steps.log'), 'a', buffering=1) as log:
    while time.time() < end:
        start, n = time.time(), 0
        p = subprocess.Popen(ssh, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        while p.poll() is None:
            if snap and n < 5 and time.time() - start >= late + n:
                with open(os.path.join(out, 'snap-%d.%d.txt' % (int(start), n)), 'w') as f:
                    f.write('steps: waited %.2f s\n' % (time.time() - start))
                    f.flush()
                    subprocess.run(['gdb', '-batch', '-nx', '-ex', 'set pagination off',
                                    '-ex', 'target remote 127.0.0.1:1234',
                                    '-x', os.path.join(here, 'snap.py'), debug],
                                   stdout=f, stderr=subprocess.STDOUT, env=env)
                n += 1
            time.sleep(0.02)
        log.write('%.3f %.3f %d %d\n' % (start, time.time() - start, p.returncode, n))
        time.sleep(max(0.0, start + 0.5 - time.time()))
