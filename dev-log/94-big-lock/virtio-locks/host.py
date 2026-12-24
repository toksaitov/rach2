# host.py SOCKET: the host's ends of the ports that console.sh gives a guest,
# by the names beside its QMP socket, until the guest ends: `echo` and `hvc`
# give back what they are sent, `end` answers a byte with a few bytes and closes,
# `sink` reads, `cin` writes newlines, and `swap` writes the bytes 0 to 250 round
# and round to a port that is taken out and put back all the time.
import json, os, socket, sys, threading, time
at = sys.argv[1][:-4]
def reach(name):
    while True:
        s = socket.socket(socket.AF_UNIX)
        try: s.connect(at + '.' + name); return s
        except OSError:
            s.close()
            if not os.path.exists(sys.argv[1]) and time.time() > start + 10: os._exit(0)
            time.sleep(.002)
def echo(name):
    s = reach(name)
    while True:
        b = s.recv(4096)
        if not b: return
        s.sendall(b)
def drain(s):
    while s.recv(65536): pass
def drained(s): threading.Thread(target=quiet, args=(drain, s), daemon=True).start()
def sink(name): drain(reach(name))
def cin(name):
    s = reach(name)
    drained(s)
    while True: s.sendall(b'\n' * 16); time.sleep(.0003)
def end(name):
    n = 0
    while True:
        s = reach(name)
        if not s.recv(1): s.close(); continue
        n += 1
        s.sendall(b'e' * (1 + n * 37 % 700)); s.close()
        time.sleep(.02) # the guest sees the end before the next beginning
def stream(name):
    s = reach(name)
    drained(s)
    b = bytes(range(251))
    while True: s.sendall(b)
def quiet(f, *a):
    try: f(*a)
    except OSError: pass
start = time.time()
for f, name in ((echo, 'echo'), (echo, 'hvc'), (end, 'end'), (sink, 'sink'), (cin, 'cin'), (stream, 'swap')):
    threading.Thread(target=quiet, args=(f, name), daemon=True).start()
q = reach('qmp').makefile('rw')
q.readline()
def line():
    text = q.readline()
    if not text: os._exit(0)
    return json.loads(text)
def ask(what, **args):
    q.write(json.dumps({'execute': what, 'arguments': args}) + '\n'); q.flush()
    while True:
        r = line()
        if 'return' in r or 'error' in r: return r
n = 0
try:
    ask('qmp_capabilities')
    while True:
        q.write(json.dumps({'execute': 'device_del', 'arguments': {'id': 's'}}) + '\n'); q.flush()
        while line().get('data', {}).get('device') != 's': pass # its end of the socket is free
        r = ask('device_add', driver='virtserialport', id='s', bus='a.0', nr=3, chardev='swap', name='swap')
        if 'error' in r: print('host:', r['error']['desc'], flush=True); break
        n += 1
        time.sleep(.004 + n % 7 * .003)
except (OSError, ValueError): pass
os._exit(0)
