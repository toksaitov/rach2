"""typist.py OUT COMMAND...: run a guest whose serial port is COMMAND's standard
input and output, keep what it prints in OUT, and type what it asks for: "TYPE
NOW" 200 lines, "TYPE ONE" an x, "TYPE DIGITS" digits in order until "STOP
DIGITS", "HMP COMMAND" a command to QEMU's monitor."""
import os
import re
import select
import socket
import subprocess
import sys
import time

p = subprocess.Popen(sys.argv[2:], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
os.set_blocking(p.stdin.fileno(), False)
net, got, times = None, b'', {}
port = re.search(r'NCPORT(\d+)', ' '.join(sys.argv))
monitor = re.search(r'unix:([^ ,]+)', ' '.join(sys.argv))
hmp = None
if port:
    net = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    net.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    net.bind(('127.0.0.1', int(port.group(1))))
    net.setblocking(False)


def receive():
    global got
    while net:
        try:
            got += net.recv(65536)
        except BlockingIOError:
            break


seen, queue, digits, digit = b'', b'', False, 0
with open(sys.argv[1], 'wb', buffering=0) as out:
    while True:
        receive()
        r, w, _ = select.select([p.stdout], [p.stdin] if queue else [], [], 0.002 if digits else 1)
        if r:
            data = os.read(p.stdout.fileno(), 65536)
            if not data:
                break
            out.write(data)
            seen = (seen + data)[-65536 - 64:]
            for mark in (b'hard LOCKUP', b'LOCKUP ENDED'):
                if mark in seen:
                    times.setdefault(mark, time.time())
            for command in re.findall(rb'HMP ([^\r\n]+)\r?\n', seen):
                if not hmp:
                    hmp = socket.socket(socket.AF_UNIX)
                    hmp.connect(monitor.group(1))
                hmp.sendall(command + b'\n')
            seen = re.sub(rb'HMP [^\r\n]+\r?\n', b'', seen)
            for ask in (b'TYPE NOW', b'TYPE ONE', b'TYPE DIGITS', b'STOP DIGITS', b'NET NOW'):
                while ask in seen:
                    seen = seen.replace(ask, b'', 1)
                    if ask == b'NET NOW':
                        receive()
                        out.write(b'a record beside the timer    %s\n' % (b'right: it came' if b'K94END' in got else b'WRONG: it has not come'))
                    if ask == b'TYPE NOW':
                        queue += b''.join(b'typed line %d of the port\n' % i for i in range(200))
                    elif ask == b'TYPE ONE':
                        queue += b'x'
                    digits = ask == b'TYPE DIGITS' or digits and ask != b'STOP DIGITS'
        if digits and len(queue) < 8:
            queue += b'%d' % digit
            digit = (digit + 1) % 10
        if queue:
            try:
                queue = queue[os.write(p.stdin.fileno(), queue[:64]):]
            except BlockingIOError:
                pass
            except BrokenPipeError:
                queue = b''
rc = p.wait()
if b'LOCKUP ENDED' in times:
    hard = times.get(b'hard LOCKUP')
    open(sys.argv[1], 'ab').write(b'typist: the report of the hard lockup: %s\n' % (
        b'none' if hard is None else b'%d ms before the end' % ((times[b'LOCKUP ENDED'] - hard) * 1000)))
if net:
    receive()
    open(sys.argv[1] + '.net', 'wb').write(got)
sys.exit(rc)
