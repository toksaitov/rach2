# keysend.py QMP SECONDS [PERIOD]: send the key a, b, ... z in turn to the
# machine's keyboard through its QMP socket every PERIOD seconds, 0.25 unless
# given, for SECONDS, connecting for each key so that other users of the
# socket take turns, and print each key's host time and letter, or the
# error that kept it from QEMU.
import json
import socket
import sys
import time


def send(path, letter):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    s.connect(path)
    f = s.makefile('rw')
    f.readline()
    for cmd in ({'execute': 'qmp_capabilities'},
                {'execute': 'send-key',
                 'arguments': {'keys': [{'type': 'qcode', 'data': letter}]}}):
        f.write(json.dumps(cmd) + '\n')
        f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                break
        if 'error' in r:
            raise RuntimeError(r['error'].get('desc'))
    s.close()


path, seconds = sys.argv[1], float(sys.argv[2])
period = float(sys.argv[3]) if len(sys.argv) > 3 else 0.25
end = time.time() + seconds
n = 0
next_at = time.time()
while time.time() < end:
    letter = chr(ord('a') + n % 26)
    t = time.time()
    try:
        send(path, letter)
        print('%.3f %s' % (t, letter), flush=True)
    except (OSError, RuntimeError, ValueError) as e:
        print('%.3f %s error %s' % (t, letter, e), flush=True)
    n += 1
    next_at += period
    time.sleep(max(0, next_at - time.time()))
