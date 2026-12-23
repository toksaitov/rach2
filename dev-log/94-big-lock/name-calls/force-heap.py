# force-heap.py TREE: waits in every window of the heap's stacks, an interrupt and an emptying forced into them, and a map of the blocks given out
import re, sys
S=sys.argv[1]+'/rach2/sys/'
f=S+'mm/kheap.c'; s=open(f).read()
def sub(a,b,n=1):
    global s
    assert s.count(a)==n,(a[:70],s.count(a)); s=s.replace(a,b)
sub('#include "../timer.h"\n','''#include "../timer.h"
#include "../platform.h"

/* FORCED: the windows and what was met in them. */
#define HW 16
void hw_report(void);
static const char *const hw_name[HW] = {
    "kmalloc, interrupts as the caller's", "take, before its own lock", "take, holding its own lock",
    "refill, before heap_lock", "refill, holding heap_lock", "refill, a batch in hand",
    "kfree, interrupts as the caller's", "give, before its own lock", "give, a batch taken out",
    "drain, between look and lock", "drain, holding the other's lock", "drain, the blocks in hand",
    "purge, unmapped and not flushed", "purge, flushed", "search of the stacks", "drain, before the runs"};
struct hw_count { uint32_t stood, on, asked, moved, crossed; };
struct hw_cpu { struct hw_count w[HW]; uint32_t seed, drains, emptied, own, real, checks, wrong, pad[6]; } __attribute__((aligned(64)));
struct hw_cpu hw_cpu[NR_CPUS];
volatile uint32_t hw_double, hw_unset, hw_mark, hw_lost, hw_in[NR_CPUS];
volatile uint32_t hw_given[8];
static uint32_t hw_map[KHEAP_FLOOR / 16u / 32u];
static uint32_t hw_rand(void)
{
    struct hw_cpu *h = &hw_cpu[arch_cpu_id()];
    uint32_t v = h->seed ? h->seed : (uint32_t)arch_cycles() | 1u;

    v ^= v << 13; v ^= v >> 17; v ^= v << 5;
    return h->seed = v;
}
static int hw_on(void) { return kernel_ticks > 110u; }
static void hw(int w, uint32_t one_in, uint32_t us)
{
    int cpu = (int)arch_cpu_id(), on = kirq_enabled(), c;
    struct hw_count *n = &hw_cpu[cpu].w[w];
    uint32_t r;
    uint64_t end;

    if (!hw_on() || (r = hw_rand()) % one_in != 0) {
        return;
    }
    n->stood++;
    n->on += on != 0;
    platform_cpu_ipi(cpu);
    hw_in[cpu] = (uint32_t)w + 1u;
    end = arch_cycles() + (uint64_t)(us / 4u + (r >> 8) % us) * 2500u;
    while (arch_cycles() < end) {
        arch_relax();
    }
    for (c = 0; c < NR_CPUS; c++) {
        if (c != cpu && hw_in[c] != 0) { n->crossed++; break; }
    }
    hw_in[cpu] = 0;
    n->asked += cpu_table[cpu].tlb_request || cpu_table[cpu].call_fn || cpu_table[cpu].barrier_request || cpu_table[cpu].space_drop;
    n->moved += cpu != (int)arch_cpu_id();
}
static uint32_t hw_flip(const void *b, int set)
{
    uint32_t i = (uint32_t)(((uintptr_t)b - KVA_HEAP) / 16u), bit = 1u << (i % 32u), old, was;

    if (i / 32u >= KHEAP_FLOOR / 16u / 32u) { return (uint32_t)!set; }
    old = hw_map[i / 32u];
    while ((was = arch_atomic_cmpxchg(&hw_map[i / 32u], old, set ? old | bit : old & ~bit)) != old) { old = was; }
    return (old & bit) != 0;
}
static void hw_add(volatile uint32_t *p, uint32_t d)
{
    uint32_t old = *p, was;

    while ((was = arch_atomic_cmpxchg(p, old, old + d)) != old) { old = was; }
}
''')
# taking
sub('''    block = block_take(cls);
''','''    hw(0, 512, 100);
    block = block_take(cls);
    if (block) {
        if (hw_flip(block, 1)) { hw_add(&hw_double, 1); klog(KLOG_CRIT, "kheap", "FORCED: block %p given out twice, class %u", block, (unsigned int)cls); }
        hw_add(&hw_given[cls], 1);
    }
''')
sub('''    struct free_block *b;

    spin_lock(&own->lock);
    if (!s->now.top) {
        s->now = s->before;''','''    struct free_block *b;

    hw(1, 512, 100);
    spin_lock(&own->lock);
    hw(2, 512, 100);
    if (!s->now.top) {
        s->now = s->before;''')
sub('''        class_fill(cls, &got);
        spin_lock(&own->lock);
        s->now = got;
''','''        hw(3, 8, 150);
        class_fill(cls, &got);
        hw(5, 8, 150);
        spin_lock(&own->lock);
        if (s->now.top || s->before.top) { hw_add(&hw_lost, 1); }
        s->now = got;
''')
sub('''        s->now.count--;
        b->mark = 0;''','''        s->now.count--;
        if (b->mark != block_mark(b)) { hw_add(&hw_mark, 1); }
        b->mark = 0;''')
sub('''    spin_lock(&heap_lock);
    if (!class_room[cls]) {
        (void)add_class_page(cls);
    }
''','''    spin_lock(&heap_lock);
    hw(4, 16, 100);
    if (hw_on() && hw_rand() % 4u == 0) {
        hw_cpu[arch_cpu_id()].own++;
        (void)kept_drain();
    }
    if (!class_room[cls]) {
        (void)add_class_page(cls);
    }
''')
sub('''        b->next = to->top;
        to->top = b;''','''        b->mark = block_mark(b);
        b->next = to->top;
        to->top = b;''')
# giving
sub('''    struct free_block *full = NULL;

    spin_lock(&own->lock);
''','''    struct free_block *full = NULL;

    hw(7, 512, 100);
    spin_lock(&own->lock);
''')
sub('''    if (full) {
        spin_lock(&heap_lock);
''','''    if (full) {
        hw(8, 8, 150);
        spin_lock(&heap_lock);
''')
sub('''    fault = free_fault(hdr, p);
    if (!fault && hdr->cls != KHEAP_LARGE) {
''','''    fault = free_fault(hdr, p);
    if (!fault && hdr->cls != KHEAP_LARGE) {
        hw(6, 512, 100);
        if (hw_on() && hw_rand() % 256u == 0) {
            hw_cpu[arch_cpu_id()].checks++;
            if (block_is_free(p, hdr->cls)) { hw_cpu[arch_cpu_id()].wrong++; }
        }
        if (!hw_flip(p, 0)) { hw_add(&hw_unset, 1); klog(KLOG_CRIT, "kheap", "FORCED: block %p freed and not given out", p); }
        hw_add(&hw_given[hdr->cls], 0xffffffffu);
''')
# draining
sub('''            struct class_stacks got;

            if ((!s->now.top && !s->before.top) || !stacks_lock(c)) {
                continue;
            }
            got = *s;
            k_memset(s, 0, sizeof(*s));
            spin_unlock(&cpu_blocks[c].lock);
''','''            struct class_stacks got;

            if (!s->now.top && !s->before.top) {
                continue;
            }
            hw(9, 32, 60);
            if (!stacks_lock(c)) {
                continue;
            }
            hw(10, 32, 60);
            got = *s;
            k_memset(s, 0, sizeof(*s));
            spin_unlock(&cpu_blocks[c].lock);
            hw_cpu[arch_cpu_id()].emptied++;
            hw(11, 32, 60);
''')
sub('''    flags = spin_lock_irqsave(&heap_lock);
    pages = kept_drain();''','''    flags = spin_lock_irqsave(&heap_lock);
    hw_cpu[arch_cpu_id()].real++;
    pages = kept_drain();''')
sub('''    uint32_t i;

    stacks_drain();
''','''    uint32_t i;

    hw_cpu[arch_cpu_id()].drains++;
    stacks_drain();
    hw(15, 8, 100);
''')
sub('''    smp_kernel_flush(KVA_HEAP + (uintptr_t)lo * PAGE_SIZE, KVA_HEAP + (uintptr_t)hi * PAGE_SIZE);
''','''    hw(12, 4, 100);
    smp_kernel_flush(KVA_HEAP + (uintptr_t)lo * PAGE_SIZE, KVA_HEAP + (uintptr_t)hi * PAGE_SIZE);
    hw(13, 4, 100);
''')
sub('''        if (stacks_lock(c)) {
            found = stack_has''','''        if (cpu_runs(c)) { hw(14, 16, 60); }
        if (stacks_lock(c)) {
            found = stack_has''')
s+='''
/** FORCED: what the windows met and whether the counts agree. */
void hw_report(void)
{
    uint32_t w, c, i, flags, off[8], given[8], drains = 0, own = 0, real = 0, emptied = 0, checks = 0, wrong = 0;
    struct hw_count t;

    for (w = 0; w < HW; w++) {
        k_memset(&t, 0, sizeof(t));
        for (c = 0; c < NR_CPUS; c++) {
            t.stood += hw_cpu[c].w[w].stood; t.on += hw_cpu[c].w[w].on; t.asked += hw_cpu[c].w[w].asked;
            t.moved += hw_cpu[c].w[w].moved; t.crossed += hw_cpu[c].w[w].crossed;
        }
        klog(KLOG_CRIT, "kheap", "FORCED %s: stood %u, interrupts on %u, asked %u, moved %u, another in a window %u", hw_name[w], t.stood, t.on, t.asked, t.moved, t.crossed);
    }
    flags = kirq_save();
    w = (uint32_t)spin_trylock(&heap_lock);
    klog(KLOG_CRIT, "kheap", "FORCED heap_lock at the end: %s", w ? "free" : "held by a processor that was stopped");
    for (i = 0; i < KHEAP_CLASSES; i++) {
        off[i] = class_out[i];
        for (c = 0; c < NR_CPUS; c++) {
            off[i] -= cpu_blocks[c].cls[i].now.count + cpu_blocks[c].cls[i].before.count;
        }
        given[i] = hw_given[i];
    }
    if (w) { spin_unlock(&heap_lock); }
    kirq_restore(flags);
    for (c = 0; c < NR_CPUS; c++) {
        drains += hw_cpu[c].drains; own += hw_cpu[c].own; real += hw_cpu[c].real; emptied += hw_cpu[c].emptied;
        checks += hw_cpu[c].checks; wrong += hw_cpu[c].wrong;
    }
    klog(KLOG_CRIT, "kheap", "FORCED drains %u, of them forced by a refill %u, by reclaim %u, for want of a page %u, stacks emptied %u", drains, own, real, drains - own - real, emptied);
    klog(KLOG_CRIT, "kheap", "FORCED given twice %u, freed and not given %u, mark gone %u, stack not empty after a refill %u, searches %u, wrong %u", hw_double, hw_unset, hw_mark, hw_lost, checks, wrong);
    for (i = 0; i < KHEAP_CLASSES; i++) {
        klog(KLOG_CRIT, "kheap", "FORCED class %u: off the pages and the stacks %u, given out %u", class_size[i], off[i], given[i]);
    }
}
'''
open(f,'w').write(s)
import subprocess,sys
for f,n in ('acpi/sleep.c',1),('arch/x86/power.c',3):
    t=open(S+f).read(); a='klog(KLOG_INFO, "poweroff", "powering off");'
    assert t.count(a)==n,(f,t.count(a))
    t=t.replace(a,'hw_report();\n    '+a); i=t.rindex('#include "'); j=t.index('\n',i)
    open(S+f,'w').write(t[:j+1]+'void hw_report(void);\n'+t[j+1:])
