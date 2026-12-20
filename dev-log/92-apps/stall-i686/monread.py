# monread.py SOCKET SECONDS KERNEL: read the stall rule's state from a running
# i686 guest through QEMU's monitor on the unix socket SOCKET, every half
# second for SECONDS, one line each. KERNEL is the guest's kernel.debug, whose
# symbols give the addresses: the i686 kernel's statics lie at their own
# physical addresses, and the monitor's xp reads guest memory by physical
# address without stopping a processor. Run with python3 -I.
import socket, subprocess, sys, time

# Each static and its size in bytes; full is psi.c's any.avg[STATE_FULL(
# PSI_MEM)][0], 6 totals of 8 bytes and 3 rows of 3 averages of 4 into `any`.
NAMES = {'kernel_ticks': 8, '_free_frames': 4, 'stall_held': 4, 'stall_due': 4,
         'stall_starved': 4, 'stall_since_tick': 8, 'stall_short_at': 8,
         'stall_back_at': 8, 'stall_scant_at': 8, 'stall_bare_at': 8,
         'wmark_low': 4, 'wmark_high': 4}


def symbols(kernel):
    a = {}
    for line in subprocess.run(['nm', kernel], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        w = line.split()
        if len(w) == 3 and w[2] in NAMES or len(w) == 3 and w[2] == 'any':
            a[w[2]] = int(w[0], 16)
    a['full'] = a.pop('any') + 6 * 8 + 3 * 3 * 4
    return a


def main():
    addr = symbols(sys.argv[3])
    s = socket.socket(socket.AF_UNIX)
    s.connect(sys.argv[1])
    buf = b''

    def cmd(c):
        nonlocal buf
        if c:
            s.sendall(c.encode() + b'\n')
        while b'(qemu) ' not in buf:
            buf += s.recv(65536)
        out, _, buf = buf.partition(b'(qemu) ')
        return out.decode(errors='replace')

    def read(name):
        n = NAMES.get(name, 4) // 4
        w = []
        for line in cmd('xp /%dwx 0x%x' % (n, addr[name])).splitlines():
            if ':' in line and line.strip()[:1] in '0123456789abcdef':
                w += [int(x, 16) for x in line.split(':', 1)[1].split()]
        w = w[-n:]
        return w[0] | (w[1] << 32) if n == 2 else w[0]

    cmd('')
    end = time.time() + float(sys.argv[2])
    while time.time() < end:
        v = {k: read(k) for k in addr}
        print('%.2f full %.2f ticks %d free %d held %d due %d starved %d since %d short_at %d '
              'back_at %d scant_at %d bare_at %d low %d high %d' % (
                  time.time(), v['full'] / 2048.0, v['kernel_ticks'], v['_free_frames'],
                  v['stall_held'], v['stall_due'], v['stall_starved'], v['stall_since_tick'],
                  v['stall_short_at'], v['stall_back_at'], v['stall_scant_at'],
                  v['stall_bare_at'], v['wmark_low'], v['wmark_high']), flush=True)
        time.sleep(0.5)


main()
