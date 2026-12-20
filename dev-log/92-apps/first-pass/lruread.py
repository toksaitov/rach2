# lruread.py SOCKET SECONDS KERNEL: read reclaim's state from a running x86-64
# guest through its QMP socket SOCKET every half second for SECONDS, one line
# each: the stall rule's state as ../stall-hang/qmpread.py reads it, then the
# page lists' sizes, the scans and frames given back, kswapd's turns and
# progress, the direct reclaims that run and the swap writer's ring. KERNEL is
# the guest's kernel.debug. QMP's xp reads guest memory by physical address
# without stopping a processor; a static lies at its link address less KVA.
# For the dry-run guest, from the worktree:
#
#   sh dev-log/92-apps/stall-runaway/ahci.sh in python3 -I dev-log/92-apps/first-pass/lruread.py \
#       build/tmp/6634/guest/qmp 900 build/x86_64/rach2/kernel.debug
import json, socket, subprocess, sys, time

KVA = 0xFFFFFFFF80000000
# name: (bytes, file the static belongs to, or None when the name is unique)
NAMES = {'kernel_ticks': (8, None), '_free_frames': (8, None), 'stall_held': (4, None),
         'stall_due': (4, None), 'stall_scant_at': (8, None), 'kswapd_busy': (4, None),
         'scanned_kswapd': (8, None), 'scanned_direct': (8, None), 'kswapds': (8, None),
         'kswapd_progress': (4, None), 'kswapd_failures': (4, None),
         'direct_active': (4, None), 'kswapd_frames': (8, None),
         'reclaimed_frames': (8, None), '_ring_count': (4, 'swap.c'),
         '_writing': (4, 'swap.c'), '_progress': (4, 'swap.c'), '_pswpout': (8, 'swap.c'),
         '_lists': (5 * 16, 'lru.c'), '_events': (168, 'lru.c')}
WINDOW = {'stall_out_seen': 10, 'stall_read_seen': 10, 'stall_seen': 0, 'stall_seen_count': 0}
EVENTS = ['activate', 'deactivate', 'refill', 'scan_anon', 'scan_file', 'steal_anon',
          'steal_file', 'culled', 'rescued', 'unmapped', 'refault_anon', 'refault_file',
          'activate_anon', 'activate_file', 'restore_anon', 'restore_file']


def symbols(kernel):
    a = {}
    for line in subprocess.run(['nm', '-l', kernel], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        w = line.split()
        if len(w) < 3:
            continue
        name = w[2]
        if name in NAMES:
            where = NAMES[name][1]
            if where and (len(w) < 4 or ('/' + where + ':') not in w[3]):
                continue
            a[name] = int(w[0], 16) - KVA
        elif name in WINDOW or name == 'any':
            a[name] = int(w[0], 16) - KVA
    a['full'] = a.pop('any') + 6 * 8 + 3 * 3 * 4
    return a


def main():
    addr = symbols(sys.argv[3])
    s = socket.socket(socket.AF_UNIX)
    s.connect(sys.argv[1])
    f = s.makefile('rw')
    json.loads(f.readline())

    def call(cmd, args=None):
        f.write(json.dumps({'execute': cmd, 'arguments': args or {}}) + '\n')
        f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                return r.get('return', '')

    call('qmp_capabilities')

    def words(name, n):
        w = []
        out = call('human-monitor-command', {'command-line': 'xp /%dwx 0x%x' % (n, addr[name])})
        for line in out.splitlines():
            if ':' in line:
                w += [int(x, 16) for x in line.split(':', 1)[1].split()]
        return w[-n:]

    def read(name):
        size = NAMES[name][0] if name in NAMES else 4
        w = words(name, max(1, size // 4))
        if size == 4:
            return w[0]
        q = [w[i] | (w[i + 1] << 32) for i in range(0, len(w) - 1, 2)]
        return q[0] if size == 8 else q

    def window():
        out = [a | b << 32 for a, b in zip(*[iter(words('stall_out_seen', 20))] * 2)]
        back = [a | b << 32 for a, b in zip(*[iter(words('stall_read_seen', 20))] * 2)]
        seen, count = words('stall_seen', 1)[0], words('stall_seen_count', 1)[0]
        if count == 0:
            return 0, 0
        new = (seen - 1) % len(out)
        old = seen if count == len(out) else 0
        return out[new] - out[old], back[new] - back[old]

    end = time.time() + float(sys.argv[2])
    while time.time() < end:
        v = {k: read(k) for k in NAMES}
        lists = v['_lists']
        ev = dict(zip(EVENTS, v['_events'][5:]))
        wo, wb = window()
        print('%.2f full %.2f ticks %d free %d held %d due %d scant_at %d busy %d win_out %d '
              'win_back %d ia %d aa %d if %d af %d un %d scan_anon %d scan_file %d '
              'steal_anon %d steal_file %d activate %d deactivate %d refill %d '
              'kscan %d dscan %d kswapds %d kprog %d kfail %d dact %d kfreed %d dfreed %d '
              'ring %d writing %d wprog %d pswpout %d' % (
                  time.time(), read('full') / 2048.0, v['kernel_ticks'], v['_free_frames'],
                  v['stall_held'], v['stall_due'], v['stall_scant_at'], v['kswapd_busy'], wo, wb,
                  lists[1], lists[3], lists[5], lists[7], lists[9], ev['scan_anon'],
                  ev['scan_file'], ev['steal_anon'], ev['steal_file'], ev['activate'],
                  ev['deactivate'], ev['refill'], v['scanned_kswapd'], v['scanned_direct'],
                  v['kswapds'], v['kswapd_progress'], v['kswapd_failures'], v['direct_active'],
                  v['kswapd_frames'], v['reclaimed_frames'], v['_ring_count'], v['_writing'],
                  v['_progress'], v['_pswpout']), flush=True)
        time.sleep(0.5)


main()
