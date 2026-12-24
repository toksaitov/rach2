# twice.py: a test kernel in which the second wake of a parent by a child's end
# finds the parent blocked, and takes the run queues' lock only once the parent
# has left its wait by itself and been preempted, ready and on a queue. In a
# copy whose directory has a file build/tmp/without, the second test of the
# state is taken out. Never committed.
import os

def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)

def named(p):
    return "(%s->comm[0] == 'l' && %s->comm[1] == 'a' && %s->comm[2] == 't' && %s->comm[3] == 'e')" % (p, p, p, p)

sub('rach2/sys/proc/exit.c', [
    ('int proc_exit_cleanup(int32_t status)\n', 'volatile int late_wake;\nvoid k_udelay(uint32_t us);\nint proc_exit_cleanup(int32_t status)\n'),
    ('        if (parent->state == PROC_BLOCKED) {\n', '        if ' + named('parent') + ' {\n            k_udelay(3000);\n            late_wake = 1;\n        }\n        if (parent->state == PROC_BLOCKED) {\n'),
    ('                smp_kick(kick);\n            }\n        }\n', '                smp_kick(kick);\n            }\n        }\n        late_wake = 0;\n'),
])
second = '    if (p->state != state) {\n        spin_unlock(&sched_lock);\n'
sub('rach2/sys/proc/sched.c', [
    ('static int sched_wake_begin(process_t *p, proc_state_t state)\n{\n    if (p->state != state) {\n        return 0;\n    }\n',
     'extern volatile int late_wake;\nvoid k_udelay(uint32_t us);\n#include "../klog.h"\n'
     'static int sched_wake_begin(process_t *p, proc_state_t state)\n{\n    int late = 0, i;\n\n    if (p->state != state) {\n        return 0;\n    }\n'
     '    if (late_wake && ' + named('p') + ') {\n        late = 1;\n        for (i = 0; i < 20000 && *(volatile proc_state_t *)&p->state != PROC_READY; i++) {\n            k_udelay(1);\n        }\n    }\n'),
    (second, '    if (late) {\n        klog(3, "late", "a wake of a blocked thread finds it in state %d, queued %d, on processor %d", p->state, p->se.on_rq, p->cpu);\n    }\n' +
     ('    if (0) {\n        spin_unlock(&sched_lock);\n' if os.path.exists('build/tmp/without') else second)),
    ('    if (sched_wake_begin(p, PROC_BLOCKED)) {\n        kick = sched_wait_ready_locked(p);\n        spin_unlock(&sched_lock);\n',
     '    if (sched_wake_begin(p, PROC_BLOCKED)) {\n        int was = p->se.on_rq, from = p->cpu;\n\n        kick = sched_wait_ready_locked(p);\n'
     '        if (was && p->cpu != from && ' + named('p') + ') {\n            klog(3, "late", "FAULT: a thread on the queue of processor %d is counted on processor %d", from, p->cpu);\n        }\n        spin_unlock(&sched_lock);\n'),
])
sub('rach2/sys/syscall_proc.c', [
    ('    int32_t rc;\n\n    self.proc = current_proc;\n    self.next = NULL;\n', '    int32_t rc;\n    int passes = 0;\n\n    self.proc = current_proc;\n    self.next = NULL;\n'),
    ('        sig_irq_restore(flags);\n        look = wait_scan(', '        sig_irq_restore(flags);\n        if (!(options & WNOHANG) && ' + named('current_proc') + ' && passes++ == 1) {\n            k_udelay(3000);\n        }\n        look = wait_scan('),
    ('            sig_idle_wait(); /* idle until a waker, then re-scan */\n        }\n        wq_poll_remove(&current_proc->tg->chld, &self);\n        current_proc->state = PROC_RUNNING;\n        sig_irq_restore(flags);\n',
     '            sig_idle_wait(); /* idle until a waker, then re-scan */\n        }\n        wq_poll_remove(&current_proc->tg->chld, &self);\n        current_proc->state = PROC_RUNNING;\n        sig_irq_restore(flags);\n        if (' + named('current_proc') + ') {\n            k_udelay(3000);\n        }\n'),
])
p = 'rach2/sys/syscall_proc.c'
s = open(p).read()
i = s.index('#include')
open(p, 'w').write(s[:i] + '#include "udelay.h"\n' + s[i:])
print('twice.py: held,', 'without' if os.path.exists('build/tmp/without') else 'with', 'the second test')
