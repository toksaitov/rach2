"""races.py NAME, run in a tree with no edits: put one race of the-lock.md in the kernel. anon has two threads
give regions an identity at once, and anonbad does so without the page-table lock; vec has a vector's handler ask
the processor that waits for it, and vecbad has that processor not answer. The kernel prints a line "mut:"."""
import sys
name=sys.argv[1]
def sub(p,pairs):
    s=open(p).read()
    for a,b in pairs:
        assert s.count(a)==1,(p,s.count(a),a[:60]); s=s.replace(a,b)
    open(p,'w').write(s)
if name.startswith('anon'):
    sub('rach2/sys/mm/vm.c',[("""    if (++vm->anon_last == 0) {
        vm->anon_last = 1;
    }
    return vm->anon_last;
""","""    uint32_t n = vm->anon_last + 1u;

    if (vm == race_vm) {
        k_udelay(300);
    }
    vm->anon_last = n;
    return n;
"""),("static uint32_t vm_anon_new(vm_space_t *vm)\n","extern vm_space_t *race_vm;\nvoid k_udelay(uint32_t us);\nstatic uint32_t vm_anon_new(vm_space_t *vm)\n")])
    s=open('rach2/sys/mm/mm.c').read()
    s=s.replace("        if (paging_user_private(mm->dir, r->start, r->end, r->file != NULL)) {","        if (&mm->vm == race_vm || paging_user_private(mm->dir, r->start, r->end, r->file != NULL)) {")
    s=s.replace("void mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end)\n{","vm_space_t *race_vm;\nstatic struct mm *race_mm;\nstatic volatile unsigned int race_in, race_out;\nvoid mm_race_start(void);\n\nvoid mm_note_anon(struct mm *mm, uintptr_t start, uintptr_t end)\n{",1)
    if name=='anonbad':
        a="            flags = mm_ptl_lock(mm);\n            vm_anon_prepare(&mm->vm, r);\n            mm_ptl_unlock(mm, flags);\n"
        assert s.count(a)==1; s=s.replace(a,"            (void)flags;\n            vm_anon_prepare(&mm->vm, r);\n")
    s+="""
#define RACE_N 50
#define RACE_AT(i) ((uintptr_t)0x10000000 + (uintptr_t)(i) * 0x10000)

/** One of two threads that hold the regions' lock to read and give regions of their own an identity at once. */
static void race_main(void)
{
    int me = (int)(uintptr_t)current_proc->kthread_data, i;

    arch_irq_enable();
    for (i = 0; i < RACE_N; i++) {
        mmap_read_lock(race_mm);
        (void)arch_atomic_xchg(me ? &race_out : &race_in, (unsigned int)i + 1u);
        while ((me ? race_in : race_out) < (unsigned int)i + 1u) {
            arch_relax();
        }
        mm_note_anon(race_mm, RACE_AT(2 * i + me), RACE_AT(2 * i + me) + PAGE_SIZE);
        mmap_unlock(race_mm);
        sched_give_way();
    }
    if (me) {
        const vma_t *r, *q;
        int n = 0, same = 0;

        k_udelay(20000);
        mmap_read_lock(race_mm);
        for (r = vm_first(&race_mm->vm); r; r = vm_next(r)) {
            n++;
            for (q = vm_next(r); q; q = vm_next(q)) {
                same += q->anon == r->anon;
            }
        }
        mmap_unlock(race_mm);
        klog(KLOG_ERR, "mut", "anon: %d regions, %d pairs with one identity", n, same);
    }
    for (;;) {
        idle_wait_irq_on();
        sched_give_way();
    }
}

void mm_race_start(void)
{
    int i;

    race_mm = mm_new();
    for (i = 0; i < 2 * RACE_N; i++) {
        (void)vm_insert(&race_mm->vm, RACE_AT(i), RACE_AT(i) + PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_ANON);
    }
    race_vm = &race_mm->vm;
    sched_set_affinity(kthread_create_data("race0", race_main, (void *)0), 2);
    sched_set_affinity(kthread_create_data("race1", race_main, (void *)1), 4);
}
"""
    for h in ('../klog.h','../udelay.h','../proc/sched.h','../proc/smp.h','../lib/kirq.h'):
        if '#include "%s"'%h not in s: s=s.replace('#include "mm.h"\n','#include "mm.h"\n#include "%s"\n'%h,1)
    open('rach2/sys/mm/mm.c','w').write(s); call='mm_race_start'
else:
    s=open('rach2/sys/arch/x86/isr.c').read()
    if name=='vecbad':
        a="        smp_service();"; assert s.count(a)==1; s=s.replace(a,"        ;")
    s+="""
static volatile unsigned int race_on, race_ran;
void isr_race_start(void);

static void race_answer(void *arg)
{
    (void)arg;
    race_ran = 1;
}

/** A chain under way on its processor, which asks another for something. */
static void race_chain(void)
{
    count_up(&vector_active[200]);
    race_on = 1;
    k_udelay(50000);
    smp_call(2, race_answer, NULL);
    count_down(&vector_active[200]);
    klog(KLOG_ERR, "mut", "vector: the chain has its answer: %u", race_ran);
    for (;;) {
        arch_irq_enable();
        idle_wait_irq_on();
    }
}

/** That other, which waits with interrupts off until the vector is quiet. */
static void race_wait(void)
{
    while (!race_on) {
        smp_service();
        arch_relax();
    }
    isr_vector_sync(200);
    klog(KLOG_ERR, "mut", "vector: quiet");
    for (;;) {
        arch_irq_enable();
        idle_wait_irq_on();
    }
}

void isr_race_start(void)
{
    sched_set_affinity(kthread_create("racew", race_wait), 4);
    sched_set_affinity(kthread_create("racec", race_chain), 2);
}
"""
    for h in ('../../klog.h','../../udelay.h','../../proc/sched.h','../../proc/process.h'):
        if '#include "%s"'%h not in s: s=s.replace('#include "../../proc/smp.h"\n','#include "../../proc/smp.h"\n#include "%s"\n'%h,1)
    open('rach2/sys/arch/x86/isr.c','w').write(s); call='isr_race_start'
sub('rach2/kernel.c',[("        work_threads_start();\n","        work_threads_start();\n        %s();\n"%call)])
s=open('rach2/kernel.c').read(); s=s.replace('#include "sys/proc/smp.h"\n','#include "sys/proc/smp.h"\nvoid %s(void);\n'%call,1); open('rach2/kernel.c','w').write(s)
