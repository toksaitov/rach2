# plug.py SOCKET: on the QMP socket of a guest with a controller `x.0`, plug a
# hub and a mouse on it and unplug both, again and again until the guest ends.
import json, os, socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(100):
    try: s.connect(sys.argv[1]); break
    except OSError: time.sleep(.05)
f = s.makefile('rw')
f.readline()
def ask(what, **args):
    f.write(json.dumps({'execute': what, 'arguments': args}) + '\n'); f.flush()
    while True:
        line = f.readline()
        if not line: os._exit(0)
        r = json.loads(line)
        if 'return' in r or 'error' in r: return r
try:
    ask('qmp_capabilities')
    time.sleep(1)
    while True:
        ask('device_add', driver='usb-hub', id='h', bus='x.0', port='1')
        ask('device_add', driver='usb-mouse', id='m', bus='x.0', port='1.1')
        time.sleep(.6)
        ask('device_del', id='h'); ask('device_del', id='m')
        time.sleep(.25)
except (OSError, ValueError): pass
os._exit(0)
