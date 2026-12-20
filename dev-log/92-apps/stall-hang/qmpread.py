# qmpread.py SOCKET SECONDS KERNEL: read the stall rule's state from a running
# x86-64 guest through its QMP socket SOCKET, every half second for SECONDS,
# one line each, as ../stall-i686/monread.py does on i686. KERNEL is the
# guest's kernel.debug, of 03233e49c or later, which has kswapd_busy. Each line
# ends with the rule's last window (`stall_progress`): the pages sent out and
# the working set read back over the readings it keeps, and their count. A static
# lies at its link address less KVA_IMAGE, and QMP's human-monitor-command
# runs xp, which reads guest memory by physical address without stopping a
# processor. For the dry-run guest, from the worktree:
#
#   sh dev-log/92-apps/memaccept-trial/dryrun.sh in python3 -I dev-log/92-apps/stall-hang/qmpread.py \
#       build/tmp/6634/guest/qmp 900 build/x86_64/rach2/kernel.debug
import json, socket, subprocess, sys, time

KVA = 0xFFFFFFFF80000000
NAMES = {'kernel_ticks': 8, '_free_frames': 8, 'stall_held': 4, 'stall_due': 4,
         'stall_starved': 4, 'stall_since_tick': 8, 'stall_short_at': 8,
         'stall_back_at': 8, 'stall_scant_at': 8, 'stall_bare_at': 8,
         'wmark_low': 8, 'wmark_high': 8, 'kswapd_busy': 4}
WINDOW = {'stall_out_seen': 10, 'stall_read_seen': 10, 'stall_seen': 0, 'stall_seen_count': 0}


def symbols(kernel):
    a = {}
    for line in subprocess.run(['nm', kernel], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        w = line.split()
        if len(w) == 3 and (w[2] in NAMES or w[2] in WINDOW or w[2] == 'any'):
            a[w[2]] = int(w[0], 16) - KVA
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

    def read(name, n=None):
        n = n or NAMES.get(name, 4) // 4
        w = []
        out = call('human-monitor-command', {'command-line': 'xp /%dwx 0x%x' % (n, addr[name])})
        for line in out.splitlines():
            if ':' in line:
                w += [int(x, 16) for x in line.split(':', 1)[1].split()]
        w = w[-n:]
        if n > 2:
            return [w[i] | (w[i + 1] << 32) for i in range(0, n, 2)]
        return w[0] | (w[1] << 32) if n == 2 else w[0]

    def window():
        if 'stall_out_seen' not in addr:
            return ''
        out = read('stall_out_seen', 2 * WINDOW['stall_out_seen'])
        back = read('stall_read_seen', 2 * WINDOW['stall_read_seen'])
        seen, count = read('stall_seen', 1), read('stall_seen_count', 1)
        if count == 0:
            return ' win_out 0 win_back 0 win_n 0'
        new = (seen - 1) % len(out)
        old = seen if count == len(out) else 0
        return ' win_out %d win_back %d win_n %d' % (out[new] - out[old], back[new] - back[old], count)

    end = time.time() + float(sys.argv[2])
    while time.time() < end:
        v = {k: read(k) for k in addr if k not in WINDOW}
        print('%.2f full %.2f ticks %d free %d held %d due %d starved %d since %d short_at %d '
              'back_at %d scant_at %d bare_at %d low %d high %d busy %d' % (
                  time.time(), v['full'] / 2048.0, v['kernel_ticks'], v['_free_frames'],
                  v['stall_held'], v['stall_due'], v['stall_starved'], v['stall_since_tick'],
                  v['stall_short_at'], v['stall_back_at'], v['stall_scant_at'],
                  v['stall_bare_at'], v['wmark_low'], v['wmark_high'], v['kswapd_busy']) + window(),
              flush=True)
        time.sleep(0.5)


main()
