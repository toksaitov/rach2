#!/usr/bin/env python3
# catch.py OUT SYMBOLS HOST:PORT QEMU...: run QEMU, keep its console in
# OUT.out, and at each `ss: SLOW` line stop the guest with a gdb that has read
# SYMBOLS beforehand and append the threads and their kernel calls
# (../stall-runaway/threads.py) to OUT.stacks. At most CATCHES of them, 6
# unless set, since each one stops the guest for some tenths of a second. A
# console silent for 120 s ends the guest.
import os, select, subprocess, sys, time

out, symbols, sock, qemu = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
here = os.path.dirname(os.path.abspath(__file__))
threads = os.path.join(here, '../stall-runaway/threads.py')
left = int(os.environ.get('CATCHES', '6'))
stacks = open(out + '.stacks', 'w')
console = open(out + '.out', 'w')


def ready():
    env = dict(os.environ, THREADS_NAMES='init writeback kswapd loop', THREADS_RUNNABLE='1', THREADS_DEPTH='24')
    g = subprocess.Popen(['gdb', '-nx', '-q', '-ex', 'set pagination off', '-ex', 'set confirm off',
                          symbols], stdin=subprocess.PIPE, stdout=stacks, stderr=stacks, env=env,
                         text=True)
    return g


gdb = ready() if left else None
p = subprocess.Popen(qemu, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
buf = b''
while True:
    r, _, _ = select.select([p.stdout], [], [], 120)
    data = os.read(p.stdout.fileno(), 65536) if r else b''
    if not data:
        if not r:
            console.write('catch: silent for 120 s, stopped\n')
            p.kill()
        break
    buf += data
    *lines, buf = buf.split(b'\n')
    for line in lines:
        text = line.decode('latin-1').rstrip('\r')
        console.write('%.3f %s\n' % (time.time(), text))
        console.flush()
        if 'ss: SLOW' in text and left:
            left -= 1
            stacks.write('==== %s\n' % text)
            stacks.flush()
            gdb.communicate('target remote %s\nsource %s\ndetach\nquit\n' % (sock, threads))
            stacks.flush()
            gdb = ready() if left else None
if gdb:
    gdb.communicate('quit\n')
p.wait()
