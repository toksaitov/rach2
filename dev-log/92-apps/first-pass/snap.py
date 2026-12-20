# snap.py: gdb's Python script that prints where a stopped Rach2 guest's
# reclaim stands: the free count, the tick, the big lock's word and
# reclaim's counts, then each processor's calls as gdb unwinds them, then
# every thread, one line each, as ../stall-runaway/threads.py prints them,
# with the calls of kswapd0, swapwrite, memload and every thread off its
# processor that waits, read through the frame pointers from what
# x86_64_switch saved. For the guest of ../stall-runaway/ahci.sh, with
# QEMU's gdb stub started through QMP's human-monitor-command
# `gdbserver tcp:127.0.0.1:PORT`:
#
#   sh dev-log/92-apps/stall-runaway/ahci.sh in gdb -batch -nx \
#       -ex 'target remote 127.0.0.1:PORT' -x dev-log/92-apps/first-pass/snap.py \
#       build/x86_64/rach2/kernel.debug
#
# gdb stops every processor while it reads, and the batch's end detaches.
import re

import gdb

STATES = {0: 'U', 1: 'R', 2: 'R', 3: 'S', 4: 'Z', 5: 'T'}
COUNTS = ['_free_frames', 'kernel_ticks', 'bkl_word', 'kswapd_busy', 'direct_active',
          'scanned_kswapd', 'scanned_direct', 'kswapd_failures']


def text(p):
    try:
        return p.string(length=64).split('\0')[0] if int(p) else '-'
    except gdb.error:
        return '?'


def name(pc):
    b = gdb.block_for_pc(pc)
    f = b.function if b else None
    while b and not f:
        b = b.superblock
        f = b.function if b else None
    return '%s:%d' % (f.name if f else hex(pc), gdb.find_pc_line(pc).line)


def frames(p, most=16):
    mem = gdb.selected_inferior()

    def word(a):
        return int.from_bytes(bytes(mem.read_memory(a, 8)), 'little')

    names = []
    try:
        sp = int(p['regs']['rsp'])
        bp, pc = word(sp + 40), word(sp + 48)
        while pc and len(names) < most:
            names.append(name(pc))
            if bp < 0xffff800000000000:
                break
            bp, pc = word(bp), word(bp + 8)
    except (gdb.error, gdb.MemoryError, RuntimeError):
        names.append('?')
    return ' < '.join(names)


def interrupted(bt, most=16):
    """The calls of the context the innermost interrupt in `bt` stopped, from
    the rip and rbp its frame saved, or '' when it stopped none or user mode."""
    m = re.search(r'_irq_router \(params=(0x[0-9a-f]+)\)', bt)
    if not m:
        return ''
    mem = gdb.selected_inferior()

    def word(a):
        return int.from_bytes(bytes(mem.read_memory(a, 8)), 'little')

    names = []
    try:
        f = gdb.parse_and_eval('(struct isr_params *)%s' % m.group(1)).dereference()
        pc, bp = int(f['rip']), int(f['rbp'])
        if pc < 0xffff800000000000:
            return 'user mode'
        while pc and len(names) < most:
            names.append(name(pc))
            if bp < 0xffff800000000000:
                break
            bp, pc = word(bp), word(bp + 8)
    except (gdb.error, gdb.MemoryError, RuntimeError):
        names.append('?')
    return ' < '.join(names)


def main():
    counts = []
    for c in COUNTS:
        try:
            counts.append('%s %d' % (c, int(gdb.parse_and_eval(c))))
        except gdb.error:
            pass
    print('snap: ' + ', '.join(counts))
    for i in range(4):
        try:
            c = gdb.parse_and_eval('cpu_table[%d]' % i)
            cur = c['current']
            print('snap: cpu %d: bkl_depth %d, current %s %s' % (
                i, int(c['bkl_depth']), int(cur['pid']) if int(cur) else '-',
                cur['comm'].string(length=16).split('\0')[0] if int(cur) else '-'))
        except gdb.error as e:
            print('snap: cpu %d: %s' % (i, e))
    for t in sorted(gdb.selected_inferior().threads(), key=lambda t: t.num):
        t.switch()
        try:
            bt = gdb.execute('bt 16', to_string=True).replace('\n', ' | ')
        except gdb.error as e:
            bt = str(e)
        print('cpu %d: %s' % (t.num - 1, bt))
        under = interrupted(bt)
        if under:
            print('cpu %d interrupted: %s' % (t.num - 1, under))
    first = gdb.parse_and_eval('proc_list')
    p, n = first, 0
    while int(p) and n < 4096:
        s = int(p['state'])
        comm = p['comm'].string(length=16).split('\0')[0]
        wchan = text(p['wchan']) if s == 3 else '-'
        print('%6d %6d %s %d %-24s %s' % (int(p['pid']), int(p['tgid']), STATES.get(s, str(s)),
                                          int(p['cpu']), wchan, comm))
        if comm in ('kswapd0', 'swapwrite', 'memload') or (s == 3 and wchan.startswith('wq_wait')):
            print('         ' + frames(p))
        n += 1
        p = p['next']
        if int(p) == int(first):
            break
    print('snap: %d threads' % n)


main()
