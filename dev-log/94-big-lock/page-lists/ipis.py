# ipis.py TREE: a kernel that counts, in lines `tlb_NAME` of /proc/stat, what a
# fork, an exit and a wait do beside their own work: `one` and `many`, the
# interrupts one processor sends another or several, by their kind; `wait_`,
# the cycles it waits for the answers; `stack_` and `purge`, the stacks taken
# from the heap's waiting runs or mapped afresh, and the times those runs are
# given back; `run`, the runs given back, by their pages; `rcu_free` and
# `own_`, a process record's callback and its parts; and `pair`, the searches
# for consecutive free frames that found some, `pair_passed`, the shorter runs
# they passed, and `pair_reach`, the frames from the first looked at to the
# one found. `_c16` and `_c256` are cycles by 16 and 256. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def sub(f,a,b,n=1):
    s=open(t+f).read()
    assert s.count(a)==n,(f,s.count(a),a[:70])
    open(t+f,'w').write(s.replace(a,b))
sub('proc/smp.c','static void ipi_send(int cpu, int kind)\n{','''volatile unsigned int look_count[40];

void look_add(int which, unsigned int by)
{
    unsigned int old;

    do {
        old = look_count[which];
    } while (arch_atomic_cmpxchg(&look_count[which], old, old + by) != old);
}

unsigned int look_tsc(void)
{
    unsigned int lo, hi;

    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return lo;
}

static void ipi_send(int cpu, int kind)
{
    look_add(kind & 7, 1);''')
sub('proc/smp.c','    platform_cpu_ipi_many(cpus);\n','    platform_cpu_ipi_many(cpus);\n    look_add(8 + (kind & 7), 1);\n')
s=open(t+'proc/smp.c').read()
i=s.index('static void tlb_wait(void)\n{'); j=s.index('\n}\n',i)
b=s[i:j].replace('    int c;\n','    int c;\n    unsigned int from = look_tsc();\n')+'\n    look_add(16, (look_tsc() - from) >> 8);'
s=s[:i]+b+s[j:]
i=s.index('void smp_space_release('); j=s.index('\n}\n',i)
b=s[i:j].replace('    int c;\n','    int c;\n    unsigned int from = look_tsc();\n')+'\n    look_add(17, (look_tsc() - from) >> 8);'
s=s[:i]+b+s[j:]
open(t+'proc/smp.c','w').write(s)
s=open(t+'proc/smp.h').read(); i=s.rindex('#endif')
open(t+'proc/smp.h','w').write(s[:i]+'extern volatile unsigned int look_count[40];\nvoid look_add(int which, unsigned int by);\nunsigned int look_tsc(void);\n\n'+s[i:])
s=open(t+'mm/kheap.c').read()
a='''    if (r >= lazy_runs) {
        return heap_pages;
    }
'''
assert s.count(a)==1
s=s.replace(a,'''    if (guarded) {
        look_add(r >= lazy_runs ? 19 : 18, 1);
    }
'''+a)
a='''    if (lazy_runs == 0) {
        return 0;
    }
'''
assert s.count(a)==1
s=s.replace(a,a+'    look_add(20, 1);\n')
i=s.index('static uint32_t lazy_purge(void)\n{'); j=s.index('\n}\n',i)
b=s[i:j].replace('pages = lazy_pages;\n','pages = lazy_pages;\n    unsigned int from = look_tsc();\n',1).replace('    return pages;','    look_add(23, (look_tsc() - from) >> 4);\n    return pages;')
s=s[:i]+b+s[j:]
i=s.index('static void release_run(uint32_t page, uint32_t count, int guarded)\n{')
i=s.index('{\n',i)+2
s=s[:i]+'    look_add(count <= 4 ? 23 + count : count < 8 ? 28 : count == 8 ? 29 : count <= 16 ? 30 : 31, 1);\n'+s[i:]
open(t+'mm/kheap.c','w').write(s)
s=open(t+'proc/process.c').read()
i=s.index('static void proc_free_rcu(struct rcu_head *head)\n{'); j=s.index('\n}\n',i)
b=s[i:j].replace('offsetof(process_t, rcu));\n','offsetof(process_t, rcu));\n    unsigned int from = look_tsc();\n',1)+'\n    look_add(21, (look_tsc() - from) >> 4);\n    look_add(22, 1);'
b=b.replace('    fpu_area_free(p->fpu);\n    kstack_free(p->kernel_stack);\n    kfree(p);\n','    look_add(32, (look_tsc() - from) >> 4);\n    fpu_area_free(p->fpu);\n    look_add(34, (look_tsc() - from) >> 4);\n    kstack_free(p->kernel_stack);\n    look_add(33, (look_tsc() - from) >> 4);\n    kfree(p);\n    look_add(35, (look_tsc() - from) >> 4);\n')
s=s[:i]+b+s[j:]
open(t+'proc/process.c','w').write(s)
s=open(t+'mm/paging.c').read()
i=s.index('static uintptr_t frame_run_free('); j=s.index('\n}\n',i)
b=s[i:j].replace('uintptr_t first, i;','uintptr_t first, i, start = from;\n    unsigned int passed = 0, tsc = look_tsc();')
b=b.replace('            return first;\n','''            look_add(36, (unsigned int)(first - start));
            look_add(37, 1);
            look_add(38, passed);
            look_add(39, (look_tsc() - tsc) >> 4);
            return first;
''').replace('        from = first + i + 1u;','        passed++;\n        from = first + i + 1u;')
assert b.count('look_add')==4 and 'passed++' in b
s=s[:i]+b+s[j:]
if '"proc/smp.h"' not in s:
    s=s.replace('#include "mm/paging.h"','#include "mm/paging.h"\n#include "proc/smp.h"',1)
open(t+'mm/paging.c','w').write(s)
sub('fs/procfs.c','''    ap_u32(t, smp_tlb_count(2));
''','''    ap_u32(t, smp_tlb_count(2));
    for (i = 0; i < 40; i++) {
        static const char *const n[40] = {"one0", "one1", "one2", "one3", "one4", "one5", "one6", "one7",
            "many0", "many1", "many2", "many3", "many4", "many5", "many6", "many7", "wait_flush_c256", "wait_space_c256",
            "stack_kept", "stack_fresh", "purge", "rcu_free_c16", "rcu_free", "purge_c16", "run1", "run2", "run3", "run4", "run5_7", "run8", "run9_16", "run17", "rel_c16", "own_kstack_c16", "own_fpu_c16", "own_rec_c16", "pair_reach", "pair", "pair_passed", "pair_c16"};

        ap_str(t, "\\ntlb_");
        ap_str(t, n[i]);
        ap_ch(t, ' ');
        ap_u32(t, look_count[i]);
    }
''')
