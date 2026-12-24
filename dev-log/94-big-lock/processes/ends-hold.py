# ends-hold.py with|without: turn the copy's sources into a test kernel for
# ends.c, with a hold of 3 ms at each of the four races; "without" is for the
# sources before the repairs. Never committed.
import sys

without = sys.argv[1] == 'without'
HOLD = 'k_udelay(3000);'


def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)


sub('rach2/sys/io/uring/async.c', [
    ('#include "internal.h"\n', '#include "internal.h"\n#include "../../udelay.h"\n#include "../../klog.h"\n'),
    ('static unsigned int pending_count;\n',
     'static unsigned int pending_count;\nstatic struct uring_pending *volatile freed;\n'),
    ('    fd_unkeep(req->kept);\n    kfree(req);\n', '    fd_unkeep(req->kept);\n    freed = req;\n    kfree(req);\n'),
    ('    req->ring = ring;\n    req->owner = current_proc;\n',
     '    freed = freed == req ? NULL : freed;\n    req->ring = ring;\n    req->owner = current_proc;\n'),
    ('''    while ((req = *link) != NULL) {
        if (req->owner == p) {
''', '''    while ((req = *link) != NULL) {
        ''' + HOLD + '''
        if (freed == req) {
            klog(3, "race", "io_uring: an end stands on a request that was freed");
            break;
        }
        if (req->owner == p) {
'''),
])

if without:
    sub('rach2/sys/syscall_proc.c', [
        ('''    proc_set_parent(child, (req->flags & (CLONE_THREAD | CLONE_PARENT)) ? parent->parent_pid
                                                                        : parent->tgid);
''', '''    {
        uint32_t of = (req->flags & (CLONE_THREAD | CLONE_PARENT)) ? parent->parent_pid : parent->tgid;

        if (req->flags & CLONE_PARENT) {
            ''' + HOLD + '''
        }
        proc_set_parent(child, of);
    }
'''),
        ('#include "proc/smp.h"\n', '#include "proc/smp.h"\n#include "udelay.h"\n'),
    ])
    sub('rach2/sys/proc/ptrace.c', [
        ('    proc_set_tracer(current_proc, tgid);\n    flags = signal_state_lock();\n',
         '    ' + HOLD + '\n    proc_set_tracer(current_proc, tgid);\n    flags = signal_state_lock();\n'),
        ('#include "ptrace.h"\n', '#include "ptrace.h"\n#include "../udelay.h"\n'),
    ])
    sub('rach2/sys/io/timerfd.c', [
        ('''    struct ktimer *t = *link;
    struct tgroup *cpu_tg = t->cpu_tg;
    uint32_t irq = spin_lock_irqsave(&timer_lock);

    disarm(t);
''', '''    struct ktimer *t = *link;
    struct tgroup *cpu_tg = t->cpu_tg;
    uint32_t irq;

    if (!keep) {
        ''' + HOLD + '''
    }
    if (freed == t) {
        klog(3, "race", "timers: an end frees a timer that was freed");
        return;
    }
    irq = spin_lock_irqsave(&timer_lock);
    disarm(t);
'''),
    ])
else:
    sub('rach2/sys/syscall_proc.c', [
        ('''        proc_share_parent(child, parent);
''', '''        if (req->flags & CLONE_PARENT) {
            ''' + HOLD + '''
        }
        proc_share_parent(child, parent);
'''),
        ('#include "proc/smp.h"\n', '#include "proc/smp.h"\n#include "udelay.h"\n'),
    ])
    sub('rach2/sys/proc/ptrace.c', [
        ('    list = tasklist_write_lock();\n    if (parent->tg->live != 0) {\n',
         '    ' + HOLD + '\n    list = tasklist_write_lock();\n    if (parent->tg->live != 0) {\n'),
        ('#include "ptrace.h"\n', '#include "ptrace.h"\n#include "../udelay.h"\n'),
    ])
    sub('rach2/sys/io/timerfd.c', [
        ('''    uint32_t irq = spin_lock_irqsave(&timer_lock);
    struct ktimer *t = *link;
    struct tgroup *cpu_tg;

    if (!t) {
''', '''    uint32_t irq;
    struct ktimer *t;
    struct tgroup *cpu_tg;

    if (!keep) {
        ''' + HOLD + '''
    }
    irq = spin_lock_irqsave(&timer_lock);
    t = *link;
    if (t && freed == t) {
        klog(3, "race", "timers: an end frees a timer that was freed");
        timer_unlock(irq);
        return;
    }
    if (!t) {
        klog(3, "held", "timers: a signal had discarded the timer");
'''),
    ])

sub('rach2/sys/io/timerfd.c', [
    ('''    (void)hrtimer_cancel(&t->hr);
    kfree(t);
}
''', '''    (void)hrtimer_cancel(&t->hr);
    freed = t;
    kfree(t);
}
'''),
    ('static int ptimer_fire(struct ktimer *t, uint64_t fresh);\nstatic void ptimer_free(',
     'static int ptimer_fire(struct ktimer *t, uint64_t fresh);\nstatic void ptimer_free('),
    ('static void ktimer_free(struct ktimer *t)\n', 'static struct ktimer *volatile freed;\n\nstatic void ktimer_free(struct ktimer *t)\n'),
    ('''    if (!t) {
        return -EAGAIN;
    }
    hrtimer_init(&t->hr, ktimer_run);
''', '''    if (!t) {
        return -EAGAIN;
    }
    freed = freed == t ? NULL : freed;
    hrtimer_init(&t->hr, ktimer_run);
'''),
])
sub('rach2/sys/proc/exit.c', [
    ('    proc_hook_exit(self);\n', '    proc_hook_exit(self);\n    if (last) {\n        k_udelay(1000);\n    }\n'),
    ('#include "process.h"\n', '#include "process.h"\n#include "../udelay.h"\n'),
])
s = open('rach2/sys/io/timerfd.c').read()
for h in ('#include "../udelay.h"\n', '#include "../klog.h"\n'):
    if h not in s:
        s = s.replace('#include "timerfd.h"\n', '#include "timerfd.h"\n' + h, 1)
        assert h in s
open('rach2/sys/io/timerfd.c', 'w').write(s)
