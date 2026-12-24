# calloff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the small calls: 1 the look-up of a POSIX timer in the hold that sets or
# reads it, 2 that of its deletion, 4 the LDT's lock, 8 the atomic addition to
# what an address space registered with membarrier, 16 the exchange that takes
# rseq's events, 64 the lock of syslog's
# reader, 128 that of kcmp's keys, 256 the exchange of the first time zone, 512
# the lock of a process's CPU time, 2048 that of the names of a UTS namespace
# and 4096 the hold of an address space that process_vm_readv reads. With any,
# and with 1024, which leaves nothing out, the windows they close are wide, and
# a freed timer is filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p): return open(T + p).read()
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def at(s, name):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return i, j
def within(s, name, a, b, n=1):
    i, j = at(s, name)
    return s[:i] + one(s[i:j], a, b, n) + s[j:]
W = 'extern unsigned int call_off;\nvoid call_wait(unsigned int n);\n'

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "')+ 1) + 1
s = s[:i] + '''
unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) while (n--) __asm__ __volatile__("pause"); }
static uint32_t uts_take(void) { return (call_off & 2048) ? kirq_save() : spin_lock_irqsave(&uts_lock); }
static void uts_give(uint32_t flags) { if (call_off & 2048) kirq_restore(flags); else spin_unlock_irqrestore(&uts_lock, flags); }
''' + s[i:]
s = one(s, 'spin_lock_irqsave(&uts_lock);\n', 'uts_take();\n', 2)
s = one(s, '    spin_unlock_irqrestore(&uts_lock, flags);\n}', '    uts_give(flags);\n}', 2)
s = one(s, '    k_memcpy(field, name, len);\n', '    k_memcpy(field, name, len / 2); call_wait(300); k_memcpy(field + len / 2, name + len / 2, len - len / 2);\n')
s = within(s, 'static uint32_t syslog_take(', '    mutex_lock(&syslog_lock);\n    n = klog_read_from(buf, cap, at);\n',
 '    uint32_t mine;\n\n    if (!(call_off & 64)) mutex_lock(&syslog_lock);\n    mine = *at;\n    n = klog_read_from(buf, cap, &mine);\n    call_wait(2000);\n    *at = mine;\n')
s = within(s, 'static uint32_t syslog_take(', '    mutex_unlock(&syslog_lock);\n', '    if (!(call_off & 64)) mutex_unlock(&syslog_lock);\n')
s = one(s, '        if (arch_atomic_xchg(&tz_set_before, 1) == 0 && ',
 '        if (call_off & 256) before = tz_set_before; else before = arch_atomic_xchg(&tz_set_before, 1);\n        call_wait(400000);\n        tz_set_before = 1;\n        if (before == 0 && ')
s = one(s, '    static volatile unsigned int tz_set_before;\n', '    static volatile unsigned int tz_set_before;\n    unsigned int before;\n')
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64", "off=128", "off=256", "off=512", "off=1024", "off=2048", "off=4096"};
    uint32_t i;

    for (i = 0; i < 13; i++) if (kcmdline_has(words[i])) call_off = 1u << i;
''')
save('syscall.c', s)

s = load('io/timerfd.c')
s = one(s, 'static void ktimer_free(struct ktimer *t)\n{\n    (void)hrtimer_cancel(&t->hr);\n', W + 'static void ktimer_free(struct ktimer *t)\n{\n    (void)hrtimer_cancel(&t->hr);\n    if (call_off) k_memset(t, 0x6b, sizeof(*t));\n')
FIND = '''    if (!t && (call_off & 1)) {
        irq = spin_lock_irqsave(&timer_lock);
        t = *ptimer_link(id);
        timer_unlock(irq);
        if (!t) return -EINVAL;
        call_wait(3000);
    }
'''
s = within(s, 'static int32_t set_and_report(', '    irq = spin_lock_irqsave(&timer_lock);\n', FIND + '    irq = spin_lock_irqsave(&timer_lock);\n')
s = within(s, 'static int32_t current_setting(', '    uint32_t irq = spin_lock_irqsave(&timer_lock);\n\n', '    uint32_t irq;\n\n' + FIND + '    irq = spin_lock_irqsave(&timer_lock);\n')
s = within(s, 'long sys_timer_delete(struct', '    uint32_t irq = spin_lock_irqsave(&timer_lock);\n    struct ktimer **link = ptimer_link((int)SC_ARG(params, 0));\n\n',
 '''    uint32_t irq;
    struct ktimer **link;

    if (call_off & 2) {
        link = ptimer_link((int)SC_ARG(params, 0));
        if (!*link) return -EINVAL;
        call_wait(3000);
        irq = spin_lock_irqsave(&timer_lock);
        if (*link) ptimer_free(link, 1, irq); else timer_unlock(irq);
        return 0;
    }
    irq = spin_lock_irqsave(&timer_lock);
    link = ptimer_link((int)SC_ARG(params, 0));
''')
save('io/timerfd.c', s)

s = load('arch/x86_64/ldt.c')
s = one(s, 'static uint32_t ldt_copy(', W + 'static uint32_t ldt_copy(')
s = one(s, '    if (mutex_lock_killable(&mm->ldt_lock) != 0) {', '    if (!(call_off & 4) && mutex_lock_killable(&mm->ldt_lock) != 0) {')
s = one(s, '    if (!mm->ldt) {\n        mm->ldt = fresh;\n', '    if (!mm->ldt) {\n        call_wait(3000);\n        mm->ldt = fresh;\n')
s = one(s, '    mutex_unlock(&mm->ldt_lock);\n    kfree(fresh);\n', '    if (!(call_off & 4)) mutex_unlock(&mm->ldt_lock);\n    kfree(fresh);\n')
save('arch/x86_64/ldt.c', s)

s = load('proc/membarrier.c')
s = one(s, 'static void mb_state_add(unsigned int bits)\n{\n', W + 'static void mb_state_add(unsigned int bits)\n{\n')
s = one(s, '    do {\n        old = *state;\n    } while (', '    if (call_off & 8) { old = *state; call_wait(300); *state = old | bits; return; }\n    do {\n        old = *state;\n        call_wait(300);\n    } while (')
save('proc/membarrier.c', s)

s = load('proc/rseq.c')
s = one(s, 'static int rseq_fixup(process_t *p', W + 'static int rseq_fixup(process_t *p')
s = one(s, '    event = arch_atomic_xchg(&p->rseq_event, 0);\n', '    if (call_off & 16) { event = p->rseq_event; call_wait(2000); p->rseq_event = 0; } else event = arch_atomic_xchg(&p->rseq_event, 0);\n')
s = within(s, 'void rseq_preempt(process_t *p)', '        p->rseq_notify = 1;\n', '        if (p != current_proc) call_wait(1500);\n        p->rseq_notify = 1;\n')
save('proc/rseq.c', s)

s = load('mm/paging.c')
s = one(s, 'uintptr_t paging_user_phys(page_dir_t *dir, uintptr_t va)\n{\n    pte_t *e = user_pte(dir, va);\n\n', W + 'uintptr_t paging_user_phys(page_dir_t *dir, uintptr_t va)\n{\n    pte_t *e = user_pte(dir, va);\n\n    call_wait(100);\n')
save('mm/paging.c', s)

s = load('proc/kcmp.c')
s = one(s, 'static void draw_cookies(void)\n', W + 'static void draw_cookies(void)\n')
s = one(s, '    mutex_lock(&cookies_lock);\n    if (!cookies_drawn) {\n', '    if (!(call_off & 128)) mutex_lock(&cookies_lock);\n    if (!cookies_drawn) {\n        call_wait(20000u * (1 + arch_cpu_id()));\n')
s = one(s, '    mutex_unlock(&cookies_lock);\n}\n', '    if (!(call_off & 128)) mutex_unlock(&cookies_lock);\n}\n')
save('proc/kcmp.c', s)

s = load('proc/process.c')
s = one(s, 'void tgroup_cpu_time(const struct tgroup *tg, uint64_t *user, uint64_t *sys)\n{\n    uint32_t irq = ptimer_times_lock();\n\n',
 W + 'void tgroup_cpu_time(const struct tgroup *tg, uint64_t *user, uint64_t *sys)\n{\n    uint32_t irq;\n\n    if (call_off & 512) { tgroup_cpu_time_locked(tg, user, sys); return; }\n    irq = ptimer_times_lock();\n')
s = within(s, 'void proc_thread_fold(process_t *t)', '    tg->stime += t->stime;\n', '    tg->stime += t->stime;\n    call_wait(3000);\n')
save('proc/process.c', s)

s = load('proc/process_vm.c')
s = one(s, 'static long pvm_copy(struct mm *mm', W + 'static long pvm_copy(struct mm *mm')
s = within(s, 'static long pvm_copy(struct mm *mm', '                sched_give_way();\n', '                call_wait(200);\n                sched_give_way();\n')
s = within(s, 'static long process_vm_rw(', '    if (rc == 0) {\n        rc = pvm_copy(', '    if (rc == 0) {\n        if (call_off & 4096) { mm_put(mm); }\n        rc = pvm_copy(')
s = within(s, 'static long process_vm_rw(', '    mm_put(mm);\n    kfree(l);\n', '    if (!(call_off & 4096)) mm_put(mm);\n    kfree(l);\n')
save('proc/process_vm.c', s)
