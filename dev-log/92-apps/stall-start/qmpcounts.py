# qmpcounts.py SOCKET SECONDS KERNEL: read the stall rule's state and the
# counts its progress test may judge from a running x86-64 guest through its
# QMP socket SOCKET, every half second for SECONDS, one line each, as
# ../stall-hang/qmpread.py does: memory's full pressure, the tick, the free
# count, whether the rule holds and since when, whether kswapd is in a turn,
# and the counts since boot of the pages of the working set read back
# (workingset_refault_anon and _file), those of them activated
# (workingset_activate_anon and _file), the pages read from swap and from
# zswap's pool (pswpin, zswpin), those written to swap and stored in the pool
# (pswpout, zswpout), and the pool's pages written to their slots (zswpwb).
# KERNEL is the guest's kernel.debug. A static lies at its link address less
# KVA_IMAGE, and QMP's human-monitor-command runs xp, which reads guest
# memory by physical address without stopping a processor. For
# ../stall-runaway/ahci.sh's guest, from the worktree:
#
#   sh dev-log/92-apps/stall-runaway/ahci.sh in python3 -I \
#       dev-log/92-apps/stall-start/qmpcounts.py build/tmp/6634/guest/qmp 900 \
#       build/x86_64/rach2/kernel.debug
import json, socket, subprocess, sys, time

KVA = 0xFFFFFFFF80000000
# name: (source file, bytes)
NAMES = {'kernel_ticks': (None, 8), '_free_frames': (None, 8), 'stall_held': ('pressure.c', 4),
         'stall_since_tick': ('pressure.c', 8), 'kswapd_busy': ('pressure.c', 4),
         '_events': ('lru.c', 0), '_c': ('zswap.c', 0), '_pswpin': ('swap.c', 8),
         '_pswpout': ('swap.c', 8), 'any': ('psi.c', 0)}
# struct lru_counts on x86-64: pages[5], then ten counts, then the refaults
LRU = {'refault_anon': 120, 'refault_file': 128, 'activate_anon': 136, 'activate_file': 144}
# struct zswap_counts: stored, same_filled, pool_pages, zswpin, zswpout, zswpwb
ZSWAP = {'zswpin': 24, 'zswpout': 32, 'zswpwb': 40}


def symbols(kernel):
    a = {}
    for line in subprocess.run(['nm', '-l', kernel], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        w = line.split()
        if len(w) < 3 or w[2] not in NAMES:
            continue
        src = NAMES[w[2]][0]
        if src and (len(w) < 4 or ('/' + src + ':') not in w[3]):
            continue
        a[w[2]] = int(w[0], 16) - KVA
    a['full'] = a.pop('any') + 6 * 8 + 3 * 3 * 4
    for k, off in LRU.items():
        a[k] = a['_events'] + off
    for k, off in ZSWAP.items():
        a[k] = a['_c'] + off
    del a['_events'], a['_c']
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

    def read(name):
        size = NAMES[name][1] if name in NAMES else 8
        n = 2 if size in (0, 8) else 1
        w = []
        out = call('human-monitor-command', {'command-line': 'xp /%dwx 0x%x' % (n, addr[name])})
        for line in out.splitlines():
            if ':' in line:
                w += [int(x, 16) for x in line.split(':', 1)[1].split()]
        w = w[-n:]
        return w[0] | (w[1] << 32) if n == 2 else w[0]

    order = ['full', 'kernel_ticks', '_free_frames', 'stall_held', 'stall_since_tick',
             'kswapd_busy', 'refault_anon', 'refault_file', 'activate_anon', 'activate_file',
             '_pswpin', 'zswpin', '_pswpout', 'zswpout', 'zswpwb']
    end = time.time() + float(sys.argv[2])
    while time.time() < end:
        v = {k: read(k) for k in order}
        print('%.2f full %.2f ticks %d free %d held %d since %d busy %d rf_anon %d rf_file %d '
              'act_anon %d act_file %d pswpin %d zswpin %d pswpout %d zswpout %d zswpwb %d' % (
                  time.time(), (v['full'] & 0xFFFFFFFF) / 2048.0, v['kernel_ticks'],
                  v['_free_frames'], v['stall_held'], v['stall_since_tick'], v['kswapd_busy'],
                  v['refault_anon'], v['refault_file'], v['activate_anon'], v['activate_file'],
                  v['_pswpin'], v['zswpin'], v['_pswpout'], v['zswpout'], v['zswpwb']),
              flush=True)
        time.sleep(0.5)


main()
