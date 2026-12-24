"""lines.py KERNEL SYMBOLS PROGRAM PLUGIN KIND: the instructions the kernel runs,
and the lines of memory, of code and of data, that it touches, in one round of a
pair of threads on one processor: KIND 1 hands a futex to and fro, 2 yields.
PROGRAM is futexes.c. PLUGIN is lines.c built for the emulator, QEMU's own,
whose counts are exact whatever else the host does (QEMU names another).
SYMBOLS is our kernel.debug or Linux's System.map. MARK names the function that
runs twice a round, schedule.part.0 for ours and __schedule for Linux. TOP is
the rows of each table, CALLERS a pattern of functions whose callers to count,
DATA=1 lists the data."""
import bisect, collections, os, re, subprocess, sys, tempfile
kernel, symbols, program, plugin, kind = sys.argv[1:6]
program, plugin = os.path.abspath(program), os.path.abspath(plugin)
linux = kernel.endswith('bzImage')
mark = os.environ.get('MARK', '__schedule' if linux else 'schedule.part.0')
top = int(os.environ.get('TOP', '40'))
rows = open(symbols).read().splitlines() if symbols.endswith('System.map') else \
    subprocess.run(['nm', symbols], capture_output=True, text=True).stdout.splitlines()
syms = sorted((int(r.split()[0], 16), r.split()[2]) for r in rows if len(r.split()) >= 3 and int(r.split()[0], 16) > 1 << 40)
starts = [a for a, n in syms]
at = {n: a for a, n in syms}
def name(a, off=False):
    i = bisect.bisect_right(starts, a) - 1
    if i < 0 or a > starts[-1] + (1 << 20):
        return 'memory'
    return syms[i][1]
rounds = 8
first = int(os.environ.get('FROM', '6000'))
with tempfile.TemporaryDirectory(prefix='lines.') as d:
    if linux:
        for n in ('proc', 'dev', 'tmp'):
            os.makedirs(d + '/r/' + n)
        subprocess.run(['cp', program, d + '/r/init'], check=True)
        subprocess.run('cd r && find . | cpio -o -H newc >../root 2>/dev/null', shell=True, cwd=d, check=True)
        words = 'console=ttyS0 nokaslr mitigations=off quiet panic=-1 fx.trace=' + kind
    else:
        tree = subprocess.run(['git', 'rev-parse', '--show-toplevel'], capture_output=True, text=True, check=True).stdout.strip()
        open(d + '/list', 'w').write('dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' % program)
        subprocess.run(['truncate', '-s', '4M', d + '/root'], check=True)
        subprocess.run([tree + '/build/krffs/mkfs.krffs', d + '/root'], stdout=subprocess.DEVNULL, check=True)
        subprocess.run([tree + '/build/krffs/stageimage.krffs', d + '/list', d + '/root'],
                       env=dict(os.environ, STAGEIMAGE_DEPS='/dev/null'), stdout=subprocess.DEVNULL, check=True)
        words = 'panic=0 fx.trace=' + kind
    subprocess.run([os.environ.get('QEMU', 'qemu-system-x86_64'), '-nodefaults', '-accel', 'tcg', '-icount', 'shift=1,sleep=off', '-cpu', 'max',
                    '-smp', '1', '-m', '512', '-kernel', kernel, '-append', words, '-initrd', d + '/root',
                    '-serial', 'file:' + d + '/ser', '-display', 'none', '-no-reboot', '-plugin',
                    '%s,mark=%x,from=%d,to=%d,out=%s/log' % (plugin, at[mark], first, first + 2 * rounds, d)],
                   stdin=subprocess.DEVNULL, timeout=55)
    text = open(d + '/log').read().split('mark\n')[1:-1]
rounds = [text[i] + text[i + 1] for i in range(0, len(text) - 1, 2)]
# a round with an interrupt in it is longer; keep the shorter half
rounds.sort(key=len)
rounds = rounds[:max(1, len(rounds) // 2)]
code, data, wrote, locked = [], [], [], 0
cf, df, ins = collections.Counter(), collections.Counter(), 0
fi, runs, prev = collections.Counter(), collections.Counter(), None
callers = collections.Counter()
want = os.environ.get('CALLERS')
firsts = set(starts)
where = collections.defaultdict(set)
for r in rounds:
    c, m, w = set(), {}, set()
    for l in r.splitlines():
        f = l.split()
        a = int(f[1], 16)
        if f[0] == 'x':
            ins += int(f[3]); fn = name(a); fi[fn] += int(f[3])
            if a in firsts:
                runs[fn] += 1
                if want and re.fullmatch(want, fn): callers[(fn, prev)] += 1
            prev = fn
            for x in range(a >> 6, (a + int(f[2]) - 1 >> 6) + 1):
                if x not in c:
                    c.add(x); cf[name(a)] += 1
        else:
            v = int(f[2], 16)
            if v < 1 << 47:
                continue
            if v >> 6 not in m:
                m[v >> 6] = name(a); df[name(a)] += 1
            where[v >> 6].add((name(a), name(v) if v >= starts[0] else 'memory %x' % (v & ~63)))
            if f[3] == 'w': w.add(v >> 6)
    code.append(len(c)); data.append(len(m)); wrote.append(len(w))
n = len(rounds)
print('%s: %d rounds: %.0f instructions, %.0f lines of code, %.0f of data, %.0f of them written' % (os.path.basename(kernel), n, ins / n, sum(code) / n, sum(data) / n, sum(wrote) / n))
GROUPS = [
    ('clock', r'vclock_(?!tick)|rtc_|tsc_ordered|timer_now|tick_count|tick_read|tick_div|refclock|arch_cycles|sched_clock|native_sched|kvmclock|pit_now|sched_irq_ns|arch_cpu_steal|timer_calibrate|update_rq_clock|ktime|read_tsc|sched_clock_task'),
    ('locks and interrupt flag', r'spin_|kirq_|_raw_spin|arch_atomic|arch_store_u8|arch_irq|k_barrier|sched_mb|sched_lock|sched_thread|lock_waits'),
    ('timer of the slice and the sleep', r'hr_|hrtimer|timer_slice|timer_queue|lapic|sched_slice|proc_timer|fair_next_event|fair_server|kcpu_|timer_'),
    ('psi', r'psi_|record_times'),
    ('groups, cgroup charge', r'group_|cpu_charge|proc_hook|cpuacct|charge'),
    ('load averages', r'pelt|load_avg|decay_load'),
    ('fair class', r'fair|eevdf|vruntime|entity|rb_|entities|update_curr|update_se|dl_se|dl_server|preempt_wakeup|vlag|lag|calc_delta|requeue_delayed|avg_|deadline|_rt\b|place'),
    ('futex and wait queue', r'futex|wq_|wake_q|wait_|plist|usercopy|get_user|mmap_|vm_'),
    ('entry and exit', r'syscall|isr_|entry_|exit|fpregs|do_syscall|ptrace|rseq|smp_call_end|tallies'),
    ('switch and wake', r'sched|switch|ttwu|try_to_wake|wakeup|fpu|arch_bases|rcu|membarrier|bkl|waketime|usb_stamp|enqueue|dequeue|resched|arch_debug|prandom|affinity|suspend'),
]
def group(f):
    for g, r in GROUPS:
        if re.search(r, f):
            return g
    return 'other'
gi, gr, gc, gd = (collections.Counter() for i in range(4))
for f, v in fi.items(): gi[group(f)] += v
for f, v in runs.items(): gr[group(f)] += v
for f, v in cf.items(): gc[group(f)] += v
for f, v in df.items(): gd[group(f)] += v
print('%8s %7s %6s %6s' % ('instr', 'calls', 'code', 'data'))
for g, v in gi.most_common():
    print('%8.0f %7.1f %6.0f %6.0f  %s' % (v / n, gr[g] / n, gc[g] / n, gd[g] / n, g))
for (f, c), v in callers.most_common(60):
    print('   %5.1f %s from %s' % (v / n, f, c))
if top:
    print('-- instructions, calls')
    for f, v in fi.most_common(top):
        print('%8.0f %6.1f  %s' % (v / n, runs[f] / n, f))
print('-- lines of code first run by: / lines of data first touched by:')
for (a, x), (b, y) in zip(cf.most_common(top), df.most_common(top)):
    print('%6.1f %-34s %6.1f %s' % (x / n, a, y / n, b))
if os.environ.get('DATA'):
    print('-- the data lines: what they are, who touches them')
    kinds = collections.Counter()
    for l, s in sorted(where.items()):
        print('%x %-28s %s' % (l << 6, ','.join(sorted({v for f, v in s}))[:60], ' '.join(sorted({f for f, v in s}))[:150]))
