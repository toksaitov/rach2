# ds.py SECONDS: print the guest's disk and reclaim counters twice a second
# for SECONDS, one line each: the uptime; for disk0p1, disk0p2 and loop0 the
# reads, sectors read, ms reading, writes, sectors written, ms writing and
# requests in flight (/proc/diskstats); the file refaults and their
# activations, pgpgin, pswpout and the pages stolen (/proc/vmstat); and
# MemFree, Cached and Buffers in kB. Run it in the guest as root, with an
# oom_score_adj of -1000, writing to a file on tmpfs:
#
#   setsid sh -c 'echo -1000 > /proc/self/oom_score_adj; exec python3 -I ds.py 600' \
#       > /run/ds.log 2>&1 < /dev/null &
#
# It is itself a python3 whose pages reclaim may take, so under a fill it
# waits for the disk as the other programs do.
import sys
import time

end = time.monotonic() + float(sys.argv[1])
VM = ('workingset_refault_file', 'workingset_activate_file', 'pgpgin', 'pgmajfault',
      'pswpout', 'pgsteal_kswapd', 'pgsteal_direct')
while time.monotonic() < end:
    out = [open('/proc/uptime').read().split()[0]]
    for line in open('/proc/diskstats'):
        f = line.split()
        if f[2] in ('disk0p1', 'disk0p2', 'loop0'):
            out.append('%s r %s rs %s rms %s w %s ws %s wms %s q %s' %
                       (f[2], f[3], f[5], f[6], f[7], f[9], f[10], f[11]))
    for line in open('/proc/vmstat'):
        k, v = line.split()
        if k in VM:
            out.append('%s %s' % (k, v))
    for line in open('/proc/meminfo'):
        k = line.split(':')[0]
        if k in ('MemFree', 'Cached', 'Buffers'):
            out.append('%s %s' % (k, line.split()[1]))
    print(' '.join(out), flush=True)
    time.sleep(0.5)
