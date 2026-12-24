# qmp.py SOCKET STEP...: run each STEP on QEMU's monitor in turn: "sleep=S", or
# "COMMAND KEY=VALUE,...", a VALUE after "#" being a number and a dot in a KEY
# leading into a record. Prints an error and goes on.
import json, socket, sys, time
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile('rw')
f.readline()
def run(name, args):
    f.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
    f.flush()
    while True:
        a = json.loads(f.readline())
        if 'return' in a or 'error' in a:
            return a
run('qmp_capabilities', {})
for step in sys.argv[2:]:
    if step.startswith('sleep='):
        time.sleep(float(step[6:]))
        continue
    name, _, rest = step.partition(' ')
    args = {}
    for pair in rest.split(','):
        k, _, v = pair.partition('=')
        at = args
        *up, k = k.split('.')
        for u in up:
            at = at.setdefault(u, {})
        at[k] = int(v[1:]) if v.startswith('#') else v
    a = run(name, args)
    if 'error' in a:
        print('qmp:', step, a['error']['desc'])
