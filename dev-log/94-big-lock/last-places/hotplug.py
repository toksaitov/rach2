# hotplug.py SOCKET: on the QMP socket of a guest, put a virtio function no
# driver serves at 00:13.0 and take it out, again and again until the guest
# ends. A card the guest does not let go of within 5 s is told on SOCKET.lost.
import json, os, socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(100):
    try: s.connect(sys.argv[1]); break
    except OSError: time.sleep(.05)
s.settimeout(5)
buf = b''
def line():
    global buf
    while b'\n' not in buf:
        got = s.recv(65536)
        if not got: os._exit(0)
        buf += got
    one, buf = buf.split(b'\n', 1)
    return json.loads(one)
def send(what, **args): s.sendall((json.dumps({'execute': what, 'arguments': args}) + '\n').encode())
def ask(what, **args):
    send(what, **args)
    while True:
        r = line()
        if 'return' in r or 'error' in r: return r
n = 0
try:
    line(); ask('qmp_capabilities')
    time.sleep(.5)
    while True:
        r = ask('device_add', driver='virtio-rng-pci', id='c', addr='0x13', rng='r')
        time.sleep(.004 + n % 7 * .003)
        send('device_del', id='c')
        while True:
            r = line()
            if r.get('event') == 'DEVICE_DELETED' and r['data'].get('device') == 'c': break
        n += 1
        time.sleep(.004)
except socket.timeout: open(sys.argv[1] + '.lost', 'w').write('card %d: not let go of in 5 s\n' % n)
except (OSError, ValueError): pass
os._exit(0)
