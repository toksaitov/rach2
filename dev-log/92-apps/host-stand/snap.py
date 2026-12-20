# snap.py: ../stall-runaway/threads.py with one change: the kernel's calls
# of a thread asleep are printed unless it sleeps in one of IDLE's functions,
# the waits of a thread with nothing to do, where threads.py prints them only
# for a sleep without a signal's end. It prints every thread of a stopped Rach2
# guest, one line each: its pid, process id, state, the waits for the disk it
# has finished, its wchan and its name, with the free count first; with
# THREADS_RUNNABLE=1 also each processor's thread, whether it holds the big
# lock, and the calls of every runnable thread off its processor. watch.py
# runs it; by hand, with QEMU's gdb stub started by qmp.py:
#
#   python3 qmp.py QMP-SOCKET 'gdbserver tcp:127.0.0.1:PORT'
#   THREADS_RUNNABLE=1 gdb -batch -nx -ex 'target remote 127.0.0.1:PORT' \
#       -x snap.py KERNEL.debug
#
# gdb stops every processor while it reads, about 1.1 s in the user test's
# machine, and the batch's end detaches.
import os

import gdb

STATES = {0: 'U', 1: 'R', 2: 'R', 3: 'S', 4: 'Z', 5: 'T'}
NAMES = tuple(['sshd'] + os.environ.get('THREADS_NAMES', '').split())
RUNNABLE = os.environ.get('THREADS_RUNNABLE') == '1'
# The waits of a thread with nothing to do, whose calls are not printed.
IDLE = ('futex_wait_queue', 'do_sys_poll', 'wq_wait_event_idle', 'ep_poll', 'do_sigtimedwait',
        'unix_wait', 'fuse_dev_do_read', 'do_select', 'nanosleep', 'wait4')


def text(p):
    try:
        return p.string(length=64).split('\0')[0] if int(p) else '-'
    except gdb.error:
        return '?'


def frames(p, most=12):
    mem = gdb.selected_inferior()

    def word(a):
        return int.from_bytes(bytes(mem.read_memory(a, 8)), 'little')

    names = []
    try:
        sp = int(p['regs']['rsp'])
        bp, pc = word(sp + 40), word(sp + 48)
        while pc and len(names) < most:
            b = gdb.block_for_pc(pc)
            f = b.function if b else None
            while b and not f:
                b = b.superblock
                f = b.function if b else None
            line = gdb.find_pc_line(pc)
            names.append('%s:%d' % (f.name if f else hex(pc), line.line))
            if bp < 0xffff800000000000:
                break
            bp, pc = word(bp), word(bp + 8)
    except (gdb.error, gdb.MemoryError, RuntimeError):
        names.append('?')
    return ' < '.join(names)


def main():
    print('threads: free %d, ticks %d' % (int(gdb.parse_and_eval('_free_frames')),
                                          int(gdb.parse_and_eval('kernel_ticks'))))
    if RUNNABLE:
        cpus = gdb.parse_and_eval('cpu_table')
        for i in range(int(cpus.type.sizeof // cpus[0].type.sizeof)):
            c = cpus[i]
            if not int(c['online']):
                continue
            cur = c['current']
            print('cpu %d: pid %d %s, big lock depth %d%s' %
                  (i, int(cur['pid']) if int(cur) else -1,
                   cur['comm'].string(length=16).split('\0')[0] if int(cur) else '-',
                   int(c['bkl_depth']), ', spinning' if int(c['bkl_spinning']) else ''))
    first = gdb.parse_and_eval('proc_list')
    p, n = first, 0
    while int(p) and n < 4096:
        s = int(p['state'])
        comm = p['comm'].string(length=16).split('\0')[0]
        print('%6d %6d %s %8d %-24s %s' % (int(p['pid']), int(p['tgid']), STATES.get(s, str(s)),
                                           int(p['disk_waits']), text(p['wchan']) if s == 3 else '-',
                                           comm))
        if s in (1, 2, 3) and (comm.startswith(NAMES) or (s == 3 and text(p['wchan']) not in IDLE) or
                            (RUNNABLE and s in (1, 2) and not int(p['on_cpu']))):
            print('         ' + frames(p))
        n += 1
        p = p['next']
        if int(p) == int(first):
            break
    print('threads: %d' % n)


main()
