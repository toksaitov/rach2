# ruleread.py SOCKET SECONDS KERNEL [BPS]: print one line for each reading of the
# rule of a sustained stall (stall_note, rach2/sys/mm/pressure.c) in a running
# x86-64 guest, read through its QMP socket SOCKET for SECONDS. KERNEL is the
# guest's kernel.debug. The statics of pressure.c are read in one xp, which
# stops no processor, five times a second; a line is printed when
# stall_read_at has moved, from the state that reading left, and its `why`
# names what kept the rule from holding or from ending a process:
#
#   pressure  full, memory's full pressure over 10 s, under 50 per cent
#   short     memory not short within the last 10 s
#   sign      nothing of the working set read back, and no second without a
#             frame, within the last 10 s
#   progress  the second counted as one of progress
#   fresh     the rule not held, and no sign in this second to start it
#   time      the rule holds, for less than 20 s
#   refaults  held 20 s, with too little of the working set read back
#   due       a victim is due
#
# up is the uptime in seconds, as the kernel's log counts it; read, sent and
# back are this second's pages of the working set read back, sent out to swap
# or the pool, and read back from them; ra, rf the anonymous and the file
# pages of `read`; free the count's least and greatest of the second's
# samples; kscan, ksteal kswapd's entries looked at and frames given back.
#
# With BPS, the writes of the disk d0 go unlimited until the free count is
# first under half of memory, and at BPS bytes a second from there on. The
# load writes its files before it fills memory and waits for them, 11 GiB at
# 45 per cent, so that they cost three minutes at the LENOVO's rate and
# nothing is judged by then; the limit is back before anything is swapped.
import json, socket, subprocess, sys, time

KVA = 0xFFFFFFFF80000000
HZ, WINDOW = 250, 2500
RULE = {'stall_read_at': 8, 'stall_last': 8, 'stall_sent': 8, 'stall_sent_back': 8,
        'stall_short_at': 8, 'stall_back_at': 8, 'stall_scant_at': 8, 'stall_bare_at': 8,
        'stall_since_tick': 8, 'stall_base': 8, 'stall_held': 4, 'stall_starved': 4,
        'stall_due': 4, 'wmark_min': 8, 'wmark_low': 8, 'wmark_high': 8,
        'scanned_kswapd': 8, 'scanned_direct': 8, 'kswapd_frames': 8}
OTHER = ['_free_frames', '_managed_frames', '_events', 'any']


def main():
    addr = {}
    for line in subprocess.run(['nm', '-l', sys.argv[3]], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        w = line.split()
        if len(w) > 2 and (w[2] in RULE or w[2] in OTHER):
            if w[2] == '_events' and '/lru.c:' not in line:
                continue
            addr[w[2]] = int(w[0], 16) - KVA
    low = min(addr[n] for n in RULE) & ~7
    words = (max(addr[n] for n in RULE) + 8 - low) // 4
    s = socket.socket(socket.AF_UNIX)
    s.connect(sys.argv[1])
    f = s.makefile('rw')
    f.readline()

    def call(cmd, args=None):
        f.write(json.dumps({'execute': cmd, 'arguments': args or {}}) + '\n')
        f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                return r.get('return', '')

    def xp(at, n):
        out = call('human-monitor-command', {'command-line': 'xp /%dwx 0x%x' % (n, at)})
        return [int(x, 16) for line in out.splitlines() if ':' in line
                for x in line.split(':', 1)[1].split()]

    def quads(at, n):
        w = xp(at, 2 * n)
        return [w[i] | w[i + 1] << 32 for i in range(0, 2 * n, 2)]

    def rule():
        w = xp(low, words)
        v = {}
        for n, size in RULE.items():
            i = (addr[n] - low) // 4
            v[n] = w[i] | (w[i + 1] << 32 if size == 8 else 0)
        return v

    def limit(bps):
        r = call('block_set_io_throttle', {'device': 'd0', 'bps': 0, 'bps_rd': 0, 'bps_wr': bps,
                                           'iops': 0, 'iops_rd': 0, 'iops_wr': 0})
        print('ruleread: writes of d0 limited to %d bytes/s%s' % (bps, ': failed' if r == '' else ''),
              file=sys.stderr, flush=True)

    call('qmp_capabilities')
    bps = int(sys.argv[4]) if len(sys.argv) > 4 else 0
    if bps:
        limit(0)
    total = quads(addr['_managed_frames'], 1)[0]
    prev, pe, free = None, None, []
    end = time.time() + float(sys.argv[2])
    while time.time() < end:
        time.sleep(0.2)
        free.append(quads(addr['_free_frames'], 1)[0])
        if bps and free[-1] < total // 2:
            limit(bps)
            bps = 0
        v = rule()
        if prev and v['stall_read_at'] == prev['stall_read_at']:
            continue
        full = (xp(addr['any'] + 6 * 8 + 3 * 3 * 4, 1)[0]) >> 11
        ev = quads(addr['_events'] + 15 * 8, 2)
        if prev is None:
            prev, pe, free = v, ev, []
            continue
        now = v['stall_read_at']
        sent, back = v['stall_sent'] - prev['stall_sent'], v['stall_sent_back'] - prev['stall_sent_back']
        read = v['stall_last'] - prev['stall_last']
        bare = max(v['stall_scant_at'], v['stall_bare_at'])
        progress = sent > 0 and sent >= total // 2560 and sent >= 16 * back and now - bare >= WINDOW
        age = now - v['stall_since_tick']
        why = []
        if full < 50:
            why.append('pressure')
        if now - v['stall_short_at'] >= WINDOW:
            why.append('short')
        if now - max(v['stall_back_at'], bare) >= WINDOW:
            why.append('sign')
        if progress:
            why.append('progress')
        if not why and not v['stall_held']:
            why.append('fresh')
        if v['stall_held']:
            why = ['due' if v['stall_due'] else 'time' if age < 20 * HZ else 'refaults']
        print('%.1f up %.1f full %d read %d ra %d rf %d sent %d back %d free %d %d marks %d %d %d '
              'short %.0f scant %.0f bare %.0f progress %d held %d kscan %d ksteal %d dscan %d gap %.1f why %s' % (
                  time.time(), now / HZ, full, read, ev[0] - pe[0], ev[1] - pe[1], sent, back,
                  min(free), max(free), v['wmark_min'], v['wmark_low'], v['wmark_high'],
                  min(999, (now - v['stall_short_at']) / HZ), min(999, (now - v['stall_scant_at']) / HZ),
                  min(999, (now - v['stall_bare_at']) / HZ), progress,
                  age // HZ if v['stall_held'] else 0,
                  v['scanned_kswapd'] - prev['scanned_kswapd'],
                  v['kswapd_frames'] - prev['kswapd_frames'],
                  v['scanned_direct'] - prev['scanned_direct'],
                  (now - prev['stall_read_at']) / HZ, '+'.join(why)), flush=True)
        prev, pe, free = v, ev, []


try:
    main()
except (BrokenPipeError, ConnectionResetError, json.JSONDecodeError):
    pass  # QEMU has ended
