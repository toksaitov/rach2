# groupoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the control groups, of ptrace's links or of a wait for a child: 1 the look at PT_TRACED under the
# locks in a TRACEME, 2 that in an attach, 4 the count of the changes of a
# group's owners, 8 the mutex of a group's share, 16 the hierarchy's mutex, 32
# the hold a detach has on its stop, 64 the order of a wait's mark and its join. With any, and with 1024, which leaves
# nothing out, the windows they close are wide, a freed group is filled with a
# pattern, and a read of cpu.idle is -EIO when the share is not that of the
# weight and the idleness.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p):
    s = open(T + p).read()
    i = s.index('\n', s.index('\n#include "') + 1) + 1
    return s if p == 'syscall.c' else s[:i] + '\nextern unsigned int call_off;\nvoid call_wait(unsigned int n);\n' + s[i:]
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''
unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) while (n--) __asm__ __volatile__("pause"); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64", "off=1024"};
    uint32_t i;

    for (i = 0; i < 8; i++) if (kcmdline_has(words[i])) call_off = i < 7 ? 1u << i : 1024;
''')
save('syscall.c', s)

s = load('proc/ptrace.c')
s = within(s, 'static int ptrace_traceme(void)\n{', '    list = tasklist_write_lock();\n    flags = signal_state_lock();\n    if (self->ptrace & PT_TRACED) {\n',
 '    was = self->ptrace;\n    call_wait(20000);\n    list = tasklist_write_lock();\n    flags = signal_state_lock();\n    if (((call_off & 1) ? was : self->ptrace) & PT_TRACED) {\n')
s = within(s, 'static int ptrace_traceme(void)\n{', '    int rc = 0;\n', '    uint32_t was;\n    int rc = 0;\n')
s = within(s, 'static int ptrace_take(', '    uint32_t list = tasklist_write_lock();\n    uint32_t flags = signal_state_lock();\n    int rc = -EPERM;\n',
 '    uint32_t was = t->ptrace;\n    uint32_t list, flags;\n    int rc = -EPERM;\n\n    call_wait(3000);\n    list = tasklist_write_lock();\n    flags = signal_state_lock();\n')
s = within(s, 'static int ptrace_take(', '!(t->ptrace & PT_TRACED)', '!(((call_off & 2) ? was : t->ptrace) & PT_TRACED)')
s = within(s, 'static long ptrace_link(process_t *t, long request, unsigned long data)\n{', '(request == PTRACE_DETACH && !ptrace_freeze(t))', '(request == PTRACE_DETACH && !ptrace_freeze(t) && !(call_off & 32))')
s = within(s, 'static long ptrace_link(process_t *t, long request, unsigned long data)\n{', '    ptrace_detach(t, (int)data);\n', '    call_wait(3000);\n    ptrace_detach(t, (int)data);\n')
save('proc/ptrace.c', s)

s = load('fs/cgroup2/mount.c')
s = within(s, 'void cgroup2_attrs(const struct cgroup_node *node', '        st->uid = now->uid;\n', '        st->uid = now->uid;\n        call_wait(100);\n')
s = within(s, 'void cgroup2_attrs(const struct cgroup_node *node', '        if (!(moves & 1u) && attr_moves == moves) {', '        if ((call_off & 4) || (!(moves & 1u) && attr_moves == moves)) {')
save('fs/cgroup2/mount.c', s)

s = load('proc/controllers/cpu.c')
s = within(s, 'static void cpu_apply(', '    mutex_lock(&shares_mutex);\n    *setting = v;\n    if (s->tg) {\n        tg_set_shares(s->tg, s->idle ? CPU_IDLE_SHARES : (s->weight * NICE_0_LOAD + 50u) / 100u);\n    }\n    mutex_unlock(&shares_mutex);\n',
'''    if (!(call_off & 8)) mutex_lock(&shares_mutex);
    *setting = v;
    if (s->tg) {
        unsigned long shares = s->idle ? CPU_IDLE_SHARES : (s->weight * NICE_0_LOAD + 50u) / 100u;

        call_wait(setting == &s->idle ? 3000 : 9000);
        tg_set_shares(s->tg, shares);
    }
    if (!(call_off & 8)) mutex_unlock(&shares_mutex);
''')
s = within(s, 'static int32_t idle_read(', '    (void)group;\n', '''    {
        const struct cpu_state *s = state;

        (void)group;
        if (s->tg && s->tg->shares != (s->idle ? CPU_IDLE_SHARES : (s->weight * NICE_0_LOAD + 50u) / 100u)) return -EIO;
    }
''')
save('proc/controllers/cpu.c', s)

s = load('proc/cgroup/cgroup.c')
s = one(s, '{\n    mutex_lock(&cgroup_mutex);\n}', '{\n    if (!(call_off & 16)) mutex_lock(&cgroup_mutex);\n}')
s = one(s, '{\n    mutex_unlock(&cgroup_mutex);\n}', '{\n    if (!(call_off & 16)) mutex_unlock(&cgroup_mutex);\n}')
s = within(s, 'static void group_free(struct cgroup *group, unsigned int states)\n{', '    kfree(group->nodes);\n    kfree(group);\n', '    if (call_off) k_memset(group->nodes, 0x6b, sizeof(*group->nodes) * 8);\n    kfree(group->nodes);\n    if (call_off) k_memset(group, 0x6b, sizeof(*group));\n    kfree(group);\n')
s = within(s, 'void cgroup_link(struct cgroup *group)\n{', '    group->next = parent->children;\n', '    group->next = parent->children;\n    call_wait(3000);\n')
s = within(s, 'int cgroup_remove(struct cgroup *group)\n{', '    group->removed = 1;\n', '    call_wait(1000);\n    group->removed = 1;\n')
s = within(s, 'int cgroup_set_subtree(struct cgroup *group, unsigned int mask)\n{', '    irq = sched_lock_take();\n', '    call_wait(5000);\n    irq = sched_lock_take();\n')
s = within(s, 'static int move_process(struct cgroup *to, struct process *thread)\n{', '    rc = may_attach(from, to, thread);\n', '    call_wait(5000);\n    rc = may_attach(from, to, thread);\n')
save('proc/cgroup/cgroup.c', s)

s = load('syscall_proc.c')
s = within(s, 'static int32_t wait_find(int idtype', '            sched_set_current_state(PROC_BLOCKED);\n            wq_poll_add(chld, &self); /* once more after a wake, which took it off */\n            kirq_restore(flags);\n',
"""            if (!(call_off & 64)) sched_set_current_state(PROC_BLOCKED);
            call_wait(3000);
            wq_poll_add(chld, &self);
            kirq_restore(flags);
            call_wait(3000);
            if (call_off & 64) sched_set_current_state(PROC_BLOCKED);
""")
save('syscall_proc.c', s)
