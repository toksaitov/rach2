# gs.py OUT: in the guest, every 0.25 s append to OUT the wall and monotonic
# times and the kernel's counts that tell a stand's kind: the processors'
# ticks, runnable and blocked tasks, the big lock's waits and holds, the
# disk's latency and requests, and PSI's totals. Every file is opened once
# and read again from offset 0, so no read walks a path.
import os
import time

out = open(os.sys.argv[1], 'a', buffering=1)
fd = {n: os.open(n, os.O_RDONLY) for n in ('/proc/stat', '/proc/diskstats', '/proc/pressure/io',
                                           '/proc/pressure/cpu', '/proc/pressure/memory')}
KEYS = ('procs_running', 'procs_blocked', 'ctxt', 'bkl_wait_us', 'bkl_wait_max_us', 'bkl_hold_max_us',
        'latency_disk_us', 'latency_diskwait_us')


def read(n):
    return os.pread(fd[n], 65536, 0).decode(errors='replace')


while True:
    w, m = time.time(), time.monotonic()
    st = {}
    for line in read('/proc/stat').split('\n'):
        f = line.split()
        if f and (f[0] == 'cpu' or f[0] in KEYS):
            st[f[0]] = ' '.join(f[1:9]) if f[0] == 'cpu' else f[1]
    disk = '-'
    for line in read('/proc/diskstats').split('\n'):
        f = line.split()
        if len(f) > 12 and f[2] == 'disk0':
            disk = '%s %s %s %s' % (f[3], f[7], f[11], f[12])
    psi = ' '.join(read('/proc/pressure/' + k).split('\n')[0].split('total=')[1] for k in ('io', 'cpu', 'memory'))
    out.write('%.3f %.3f cpu %s | %s | disk %s | psi %s\n' % (w, m, st.get('cpu', '-'),
                                                             ' '.join(st.get(k, '-') for k in KEYS), disk, psi))
    time.sleep(0.25)
