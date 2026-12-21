# iops.py SOCKET N: hold the drive d0 of the QEMU whose QMP socket is SOCKET
# to N requests a second, 0 for no limit.
import json
import socket
import sys

s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile('rw')
f.readline()
limits = dict.fromkeys(('bps', 'bps_rd', 'bps_wr', 'iops_rd', 'iops_wr'), 0)
for cmd in ({'execute': 'qmp_capabilities'},
            {'execute': 'block_set_io_throttle',
             'arguments': dict(limits, device='d0', iops=int(sys.argv[2]))}):
    f.write(json.dumps(cmd) + '\n')
    f.flush()
    r = json.loads(f.readline())
    while 'event' in r:
        r = json.loads(f.readline())
    if 'error' in r:
        sys.exit('iops: %s' % r['error'])
