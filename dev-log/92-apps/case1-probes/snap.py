# snap.py: stall-runaway/threads.py with each thread's wait on a run queue:
# gdb's Python script that prints every thread of a stopped Rach2 guest, one
# line each: its pid, process id, state, the waits for the disk it has
# finished (`disk_waits`), the milliseconds it has waited on a run queue
# since it was queued, or `-`, and in all (`run_delay`), the function it
# sleeps in (/proc/PID/wchan's name) and its name, with the free count first,
# and after them each TCP block of port 22 or 3390; the walk sequence's
# changes under way (`seq_active` in walkseq.c) come after the free count,
# and a thread that has begun a change it has not ended (`walk_tokens`) has
# ` change N` after its name and its calls printed;
# and for a thread off its processor that sleeps without a signal's end or
# whose name begins with sshd, or with a word of THREADS_NAMES in gdb's
# environment, the kernel's calls it waits in, read through
# the frame pointers from what x86_64_switch saved: the six registers and the
# return address at `regs.rsp`, rbp fifth. With THREADS_RUNNABLE=1 it also
# prints each processor's thread and whether it holds the big lock, and the
# calls of every runnable thread off its processor.
# For the guest of ahci.sh, with QEMU's gdb stub started through QMP's
# human-monitor-command `gdbserver tcp:127.0.0.1:PORT`:
#
#   sh dev-log/92-apps/stall-runaway/ahci.sh in gdb -batch -nx \
#       -ex 'target remote 127.0.0.1:PORT' -x dev-log/92-apps/stall-runaway/threads.py \
#       build/x86_64/rach2/kernel.debug
#
# gdb stops every processor while it reads, and the batch's end detaches.
import os

import gdb

STATES = {0: 'U', 1: 'R', 2: 'R', 3: 'S', 4: 'Z', 5: 'T'}
NAMES = tuple(['sshd'] + os.environ.get('THREADS_NAMES', '').split())
RUNNABLE = os.environ.get('THREADS_RUNNABLE') == '1'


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
    print('walkseq: active %d, sequence %d' % (int(gdb.parse_and_eval("'walkseq.c'::seq_active")),
                                               int(gdb.parse_and_eval("'walkseq.c'::seq_now"))))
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
    # The tick's count stands for the monotonic clock, at 250 a second; the
    # newest queue time, when later, for a clock the tick has not caught.
    p, n, now = first, 0, int(gdb.parse_and_eval('kernel_ticks')) * 4000000
    while int(p) and n < 4096:
        if int(p['run_queued']) and int(p['queued_ns']) > now:
            now = int(p['queued_ns'])
        n += 1
        p = p['next']
        if int(p) == int(first):
            break
    p, n = first, 0
    while int(p) and n < 4096:
        s = int(p['state'])
        comm = p['comm'].string(length=16).split('\0')[0]
        queued = '-'
        if int(p['run_queued']):
            queued = '%d' % ((now - int(p['queued_ns'])) // 1000000)
        tokens = int(p['walk_tokens'])
        print('%6d %6d %s %8d %6s %8d %-24s %s%s' % (int(p['pid']), int(p['tgid']), STATES.get(s, str(s)),
                                                    int(p['disk_waits']), queued, int(p['run_delay']) // 1000000,
                                                    text(p['wchan']) if s == 3 else '-', comm,
                                                    ' change %d' % tokens if tokens else ''))
        if s in (1, 2, 3) and (comm.startswith(NAMES) or tokens or
                            (s == 3 and text(p['wchan']) == 'wq_wait_event_nointr') or
                            (RUNNABLE and s in (1, 2) and not int(p['on_cpu']))):
            print('         ' + frames(p))
        n += 1
        p = p['next']
        if int(p) == int(first):
            break
    print('threads: %d' % n)
    tcp()


TCP_STATES = ('CLOSED', 'LISTEN', 'SYN_SENT', 'SYN_RCVD', 'ESTABLISHED', 'FIN_WAIT_1', 'FIN_WAIT_2',
              'CLOSE_WAIT', 'CLOSING', 'LAST_ACK', 'TIME_WAIT')


def tcp():
    """Each TCP block of port 22 or 3390 at either end: its state, ports,
    the bytes sent and not acknowledged, its retransmission timer's ticks
    left and its count of timeouts, and for a listener its queue."""
    ticks = int(gdb.parse_and_eval('kernel_ticks')) & 0xffffffff
    first = gdb.parse_and_eval('tcbs')
    t, n = first, 0
    while int(t) and n < 4096:
        lp, rp = int(t['local_port']), int(t['remote_port'])
        if lp in (22, 3390) or rp in (22, 3390):
            st = int(t['state'])
            line = 'tcp: %s %d>%d unacked %d rto %s backoff %d retx %d' % (
                TCP_STATES[st] if st < len(TCP_STATES) else st, lp, rp,
                (int(t['snd_nxt']) - int(t['snd_una'])) & 0xffffffff,
                ((int(t['rto_due']) - ticks) & 0xffffffff) if int(t['rto_due']) else '-',
                int(t['rto_backoff']), int(t['retransmits']))
            sock = t['sock']
            if int(sock) and int(sock['listening']):
                line += ' queue %d' % ((int(sock['accept_tail']) - int(sock['accept_head'])) & 0xffff)
            print(line)
        n += 1
        t = t['next']
        if int(t) == int(first):
            break


main()
