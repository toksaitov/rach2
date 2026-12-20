# qmp.py SOCKET HMP-COMMAND: give QEMU's monitor one human command through QMP
# and print its answer.
import json
import socket
import sys

s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile('rw')
f.readline()


def call(cmd, **args):
    f.write(json.dumps({'execute': cmd, 'arguments': args} if args else {'execute': cmd}) + '\n')
    f.flush()
    while True:
        r = json.loads(f.readline())
        if 'return' in r or 'error' in r:
            return r


call('qmp_capabilities')
r = call('human-monitor-command', **{'command-line': sys.argv[2]})
print(r.get('return', r))
