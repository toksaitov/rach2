# late.py: a test kernel in which the second wake of a parent by a child's end
# comes late, over the stop that the parent makes meanwhile. For either version
# of the sources; only a process named "late" is held. Never committed.
def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)

def named(p):
    return "(%s->comm[0] == 'l' && %s->comm[1] == 'a' && %s->comm[2] == 't' && %s->comm[3] == 'e')" % (p, p, p, p)

# the ending child: 3 ms between the wake of the parent's queue and the look
# whether the parent is blocked, after which its wake is the late one
sub('rach2/sys/proc/exit.c', [
    ('int proc_exit_cleanup(int32_t status)\n', 'volatile int late_wake;\nvoid k_udelay(uint32_t us);\nint proc_exit_cleanup(int32_t status)\n'),
    ('        if (parent->state == PROC_BLOCKED) {\n', '        if ' + named('parent') + ' {\n            k_udelay(3000);\n            late_wake = 1;\n        }\n        if (parent->state == PROC_BLOCKED) {\n'),
    ('                smp_kick(kick);\n            }\n        }\n', '                smp_kick(kick);\n            }\n        }\n        late_wake = 0;\n'),
])
# the late wake: 6 ms between its test and its store
sub('rach2/sys/proc/sched.c', [
    ('static int sched_wait_ready_locked(process_t *p)\n{\n', 'extern volatile int late_wake;\nvoid k_udelay(uint32_t us);\nstatic int sched_wait_ready_locked(process_t *p)\n{\n    if (late_wake && ' + named('p') + ') {\n        k_udelay(6000);\n    }\n'),
])
# the parent: 3 ms off the queue after the first wake, and 3 ms between its
# mark and its look at the children
sub('rach2/sys/syscall_proc.c', [
    ('    int32_t rc;\n\n    self.proc = current_proc;\n    self.next = NULL;\n', '    int32_t rc;\n    int passes = 0;\n\n    self.proc = current_proc;\n    self.next = NULL;\n'),
    ('        sig_irq_restore(flags);\n        look = wait_scan(', '        sig_irq_restore(flags);\n        if (!(options & WNOHANG) && ' + named('current_proc') + ' && passes++ == 1) {\n            k_udelay(3000);\n        }\n        look = wait_scan('),
    ('            sig_idle_wait(); /* idle until a waker, then re-scan */\n        }\n        wq_poll_remove(&current_proc->tg->chld, &self);\n        current_proc->state = PROC_RUNNING;\n        sig_irq_restore(flags);\n',
     '            sig_idle_wait(); /* idle until a waker, then re-scan */\n        }\n        wq_poll_remove(&current_proc->tg->chld, &self);\n        current_proc->state = PROC_RUNNING;\n        sig_irq_restore(flags);\n        if (' + named('current_proc') + ') {\n            k_udelay(3000);\n        }\n'),
])
# the parent's stop: 10 ms before it is marked again, once the late wake ended it
sub('rach2/sys/proc/ptrace.c', [
    ('        schedule();\n        if (current_proc->state == PROC_STOPPED) {\n', '        schedule();\n        if (' + named('self') + ' && self->ptrace_status != 0 && self->state == PROC_RUNNING) {\n            klog(3, "late", "a stopped thread is ready before its stop has ended");\n            k_udelay(10000);\n        }\n        if (current_proc->state == PROC_STOPPED) {\n'),
])
for p in ('rach2/sys/syscall_proc.c', 'rach2/sys/proc/ptrace.c'):
    s = open(p).read()
    i = s.index('#include')
    s = s[:i] + '#include "' + ('udelay.h"\n#include "klog.h"\n' if p.count('/') == 2 else '../udelay.h"\n#include "../klog.h"\n') + s[i:]
    open(p, 'w').write(s)
print('late.py: held')
