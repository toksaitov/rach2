# schedoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of the scheduling calls: 1 the second look at the policy a call
# judged by, 2 the one hold a thread's parameters are read in, 4 the thread's
# lock over prctl's timer slack, 8 the hold in which a nice value and an
# inherited priority take what they keep, 16 the look at the futexes after the
# change and not before it, 32 the big lock over a rebuild of the donations,
# 64 the lock of the list of processes in the priority calls. Any BIT, 1024 too,
# which leaves nothing out, holds each window open.
import sys
T = sys.argv[1] + '/rach2/sys/'
def edit(path, pairs):
    s = open(T + path).read()
    for a, b, n in pairs:
        assert s.count(a) == n, (path, a, s.count(a))
        s = s.replace(a, b)
    open(T + path, 'w').write(s)
edit('proc/sched.h', [('void sched_set_nice(process_t *p, int32_t nice);\n', '''void sched_set_nice(process_t *p, int32_t nice);
extern unsigned int sched_off;
void sched_off_read(void);
#define SCHED_OFF_WAIT(n) do { unsigned int w_; if (sched_off) for (w_ = 0; w_ < (n); w_++) __asm__ __volatile__("pause"); } while (0)
''', 1)])
edit('proc/sched.c', [
 ('int sched_change(process_t *p, const struct sched_change *to)\n{\n', '''unsigned int sched_off;
void sched_off_read(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64"};
    int i;
    for (i = 0; i < 7; i++) if (kcmdline_has(words[i])) sched_off = 1u << i;
    if (kcmdline_has("off=1024")) sched_off = 1024;
}
int sched_change(process_t *p, const struct sched_change *to)
{
''', 1),
 ('    if (to->from >= 0 && p->sched_policy != to->from) {', '    if (!(sched_off & 1) && to->from >= 0 && p->sched_policy != to->from) {', 1),
 ('''    uint32_t flags = sched_thread_lock(p);

    sched_change_end(
        p, flags, sched_priority_locked(p, p->sched_policy, p->rt_priority, p->pi_priority, nice));''',
  '''    uint32_t flags = 0;
    int policy, rt, pi;

    if (!(sched_off & 8)) flags = sched_thread_lock(p);
    policy = p->sched_policy; rt = p->rt_priority; pi = p->pi_priority;
    SCHED_OFF_WAIT(200);
    if (sched_off & 8) flags = sched_thread_lock(p);
    sched_change_end(p, flags, sched_priority_locked(p, policy, rt, pi, nice));''', 1),
 ('''    uint32_t flags = sched_thread_lock(p);

    sched_change_end(p, flags,
                     sched_priority_locked(p, p->sched_policy, p->rt_priority, prio, p->nice));''',
  '''    uint32_t flags = 0;
    int policy, rt, nice;

    if (!(sched_off & 8)) flags = sched_thread_lock(p);
    policy = p->sched_policy; rt = p->rt_priority; nice = p->nice;
    if (sched_off & 8) { SCHED_OFF_WAIT(200); flags = sched_thread_lock(p); }
    sched_change_end(p, flags, sched_priority_locked(p, policy, rt, prio, nice));''', 1),
])
s = open(T + 'proc/sched.c').read()
if 'cmdline.h"' not in s:
    i = s.index('#include "')
    s = s[:i] + '#include "../cmdline.h"\n' + s[i:]
    open(T + 'proc/sched.c', 'w').write(s)
edit('proc/futex.c', [
 ('''    sched_mb();
    if (pi_states == NULL) {
        return;
    }
    bkl_enter();
    futex_pi_recalculate();
    bkl_exit();''', '''    sched_mb();
    if (!(sched_off & 16) && pi_states == NULL) {
        return;
    }
    if (!(sched_off & 32)) bkl_enter();
    futex_pi_recalculate();
    if (!(sched_off & 32)) bkl_exit();''', 1),
 ('''    } while (changed);
''', '''    } while (changed);
    SCHED_OFF_WAIT(200);
''', 1)])
edit('syscall_proc.c', [
 ('    uint32_t flags = sched_thread_lock(p);\n\n    k->sched_policy = p->sched_policy;\n',
  '    uint32_t flags = (sched_off & 2) ? kirq_save() : sched_thread_lock(p);\n\n    k->sched_policy = p->sched_policy;\n    SCHED_OFF_WAIT(200);\n', 1),
 ('    sched_get_params(p, k);\n    sched_thread_unlock(p, flags);', '    sched_get_params(p, k);\n    if (sched_off & 2) kirq_restore(flags); else sched_thread_unlock(p, flags);', 1),
 ('''    uint32_t flags = spin_lock_irqsave(&p->pi_lock);

    if (!sched_policy_rt(p->sched_policy) && p->sched_policy != SCHED_DEADLINE) {
''', '''    uint32_t flags = (sched_off & 4) ? kirq_save() : spin_lock_irqsave(&p->pi_lock);

    if (!sched_policy_rt(p->sched_policy) && p->sched_policy != SCHED_DEADLINE) {
        SCHED_OFF_WAIT(200);
''', 1),
 ('''        p->timer_slack_ns = ns == 0 ? p->default_timer_slack_ns : ns;
    }
    spin_unlock_irqrestore(&p->pi_lock, flags);''', '''        p->timer_slack_ns = ns == 0 ? p->default_timer_slack_ns : ns;
    }
    if (sched_off & 4) kirq_restore(flags); else spin_unlock_irqrestore(&p->pi_lock, flags);''', 1),
 ('''    struct sched_change to;
    int policy, from, reset;
    int32_t rc;

    do {
''', '''    struct sched_change to;
    int policy, from, reset, none;
    int32_t rc;

    sched_off_read();
    none = futex_pi_none();
    if (sched_off & 16) SCHED_OFF_WAIT(400);
    do {
''', 1),
 ('        sched_change_of(&to, a, policy, from, reset);\n', '        sched_change_of(&to, a, policy, from, reset);\n        SCHED_OFF_WAIT(200);\n', 1),
 ('''    if (!to.keep) {
        futex_pi_base_changed();''', '''    if (!to.keep && !((sched_off & 16) && none)) {
        futex_pi_base_changed();''', 1)])
edit('proc/futex.h', [('void futex_pi_base_changed(void);', 'void futex_pi_base_changed(void);\nint futex_pi_none(void);', 1)])
edit('proc/futex.c', [('void futex_pi_base_changed(void)\n{', 'int futex_pi_none(void) { return pi_states == NULL; }\nvoid futex_pi_base_changed(void)\n{', 1)])
s = open(T + 'syscall_proc.c').read()
i, j = s.index('long sys_getpriority(isr_params_t *params)\n{'), s.index('\n}\n', s.index('long sys_ioprio_get(isr_params_t *params)\n{'))
body = s[i:j]
n = body.count('tasklist_read_lock()'), body.count('tasklist_read_unlock(flags);')
assert n[0] == 4 and n[1] >= 4, n
body = body.replace('flags = tasklist_read_lock();', 'flags = (sched_off & 64) ? kirq_save() : tasklist_read_lock();')
body = body.replace('tasklist_read_unlock(flags);', '{ if (sched_off & 64) kirq_restore(flags); else tasklist_read_unlock(flags); }')
s = s[:i] + body + s[j:]
if 'kirq.h"' not in s:
    k = s.index('#include "lib/')
    s = s[:k] + '#include "lib/kirq.h"\n' + s[k:]
open(T + 'syscall_proc.c', 'w').write(s)
