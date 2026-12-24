# endoff.py TREE: a kernel on which off=BITS of its line leaves out a part of the
# end of an init under the kernel's own shell (#6960): 1 the ended thread's leave
# of its fair queue, 2 the wait for init's first thread to leave the boot stack,
# 4 the interrupts that stay off until the shell's stack is loaded, 8 the end of
# the other processes, 16 the load of an entering program's kernel stack on i686.
# Any BIT, 1024 too, which leaves nothing out, holds init's first thread for 30 ms
# before its last switch and the return for 30 ms before the scheduler goes off,
# with a switch asked of process 0 as a tick asks it, and fills a stack with 6b
# when it is given back. The word switchhold holds every switch for up to 40 us
# before its wait for the incoming thread and again after it. A wait for a
# thread's last switch of more than some 2 s panics, and the shutdown says how
# many waits were met.
import sys
T = sys.argv[1] + '/rach2/'
def edit(path, pairs, head=''):
    s = open(T + path).read()
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    s = s[:i] + ('' if path == 'kernel.c' or head is None else 'extern volatile unsigned int end_off, switch_hold, switch_waits;\nvoid end_hold(unsigned int us);\n' + head) + s[i:]
    for a, b in pairs:
        assert s.count(a) == 1, (path, a, s.count(a))
        s = s.replace(a, b)
    open(T + path, 'w').write(s)
edit('sys/syscall.c', [('void init_syscall(void)\n{\n    uint32_t i;\n', '''volatile unsigned int end_off, switch_hold, switch_waits;
void end_hold(unsigned int us)
{
    uint64_t from = arch_cycles();

    while (arch_cycles() - from < (uint64_t)us * 3000u) arch_relax();
}
void init_syscall(void)
{
    uint32_t i;

    end_off = kcmdline_has("off=1") ? 1 : kcmdline_has("off=2") ? 2 : kcmdline_has("off=4") ? 4 : kcmdline_has("off=8") ? 8 : kcmdline_has("off=16") ? 16 : kcmdline_has("off=1024") ? 1024 : 0;
    switch_hold = (unsigned int)kcmdline_has("switchhold");
''')])
edit('sys/proc/sched.c', [
 ('        (void)sched_dequeue(was, FAIR_DEQ_FORCED);\n', '        if (!(end_off & 1)) (void)sched_dequeue(was, FAIR_DEQ_FORCED);\n'),
 ('    sched_wait_off_cpu(next);\n    next->on_cpu = 1;\n', '''    if (switch_hold) end_hold((unsigned int)(arch_cycles() >> 4) % 41u);
    sched_wait_off_cpu(next);
    next->on_cpu = 1;
    if (switch_hold) end_hold((unsigned int)(arch_cycles() >> 4) % 41u);
'''),
 ('    flags = kirq_save();\n    while (p->on_cpu) {\n', '''    flags = kirq_save();
    from = arch_cycles();
    switch_waits++;
    while (p->on_cpu) {
        if (arch_cycles() - from > (uint64_t)6000 * 1000000u) k_panic("endoff: a wait of 2 s for a thread's switch away");
'''),
 ('void sched_wait_off_cpu(const process_t *p)\n{\n    uint32_t flags;\n', 'void sched_wait_off_cpu(const process_t *p)\n{\n    uint32_t flags;\n    uint64_t from;\n')], '#include "../panic.h"\n')
edit('sys/proc/exit.c', [
 ('    exit_notify(self);\n    return last;\n', '    exit_notify(self);\n    if (end_off && !last && self == leader && debug_shell_is_home) end_hold(30000);\n    return last;\n')])
edit('sys/syscall_proc.c', [
 ('                alive += p->state != PROC_ZOMBIE || p->on_cpu;\n', '                alive += !(end_off & 2) && (p->state != PROC_ZOMBIE || p->on_cpu);\n'),
 ('                continue;\n            }\n            if (p->state == PROC_ZOMBIE) {\n                if (p->pid == p->tgid && !proc_ended(p)) {\n', '                continue;\n            }\n            if (end_off & 8) continue;\n            if (p->state == PROC_ZOMBIE) {\n                if (p->pid == p->tgid && !proc_ended(p)) {\n'),
 ('        kfree_guarded((void *)(top - KERNEL_STACK_SIZE), KERNEL_STACK_SIZE / PAGE_SIZE);\n', '        if (end_off) k_memset((void *)(top - KERNEL_STACK_SIZE), 0x6b, KERNEL_STACK_SIZE);\n        kfree_guarded((void *)(top - KERNEL_STACK_SIZE), KERNEL_STACK_SIZE / PAGE_SIZE);\n'),
 ('    shell_reset_input();\n\n    sched_disable();\n', '    shell_reset_input();\n    if (end_off & 4) arch_irq_enable();\n    for (n = 0; end_off && n < 30; n++) {\n        current_proc->need_resched = 1;\n        end_hold(1000);\n    }\n\n    sched_disable();\n')])
edit('sys/syscall_proc.c', [('    uint32_t exiting_pid;\n    process_t *dead;\n', '    uint32_t exiting_pid;\n    int n;\n    process_t *dead;\n')], None)
edit('sys/arch/i686/context.c', [('    if (current_proc) {\n        tss_set', '    if (current_proc && !(end_off & 16)) {\n        tss_set')])
edit('kernel.c', [('void kernel_shutdown(int how)\n{\n', 'extern volatile unsigned int switch_waits;\nvoid kernel_shutdown(int how)\n{\n'),
 ('    suspend_shut();\n    power_prepare(how);\n', '    klog(KLOG_WARN, "endoff", "%u waits for a thread to switch away", switch_waits);\n    suspend_shut();\n    power_prepare(how);\n')])
