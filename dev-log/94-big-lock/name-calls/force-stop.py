# force-stop.py TREE [stat]: the stop waits until another processor is in the heap's purge, which then takes 300 us; the locks that the power-off takes after the stop are kept
import sys
S=sys.argv[1]+'/rach2/sys/'
def sub(f,a,b):
    s=open(S+f).read(); assert s.count(a)==1,(f,a[:60],s.count(a)); open(S+f,'w').write(s.replace(a,b))
def inc(f,t):
    s=open(S+f).read(); i=s.rindex('#include "'); j=s.index('\n',i); open(S+f,'w').write(s[:j+1]+t+s[j+1:])
s=open(S+'mm/kheap.c').read()
a='    smp_kernel_flush(KVA_HEAP + (uintptr_t)lo * PAGE_SIZE'
assert s.count(a)==1
i=s.index(a); j=s.index(';\n',i)+2
s=s[:i]+'''    if (kernel_ticks > 40u) {
        uint64_t end = arch_cycles() + 750000u;

        hw_purging = arch_cpu_id() + 1u;
        while (arch_cycles() < end) {
            arch_relax();
        }
    }
'''+s[i:j]+'    hw_purging = 0;\n'+s[j:]
open(S+'mm/kheap.c','w').write(s)
inc('mm/kheap.c','volatile uint32_t hw_purging;\n')
inc('proc/smp.c','extern volatile uint32_t hw_purging;\nextern volatile uint32_t hw_after;\n')
sub('proc/smp.c','    for (c = 0; c < NR_CPUS; c++) {\n        asked[c] = c != me && cpu_table[c].online;','''    for (waited = 0; hw_purging == 0 && waited < 1000000u; waited += 10u) {
        k_udelay(10);
    }
    klog(KLOG_CRIT, "smp", "FORCED: the stop came %u us later, processor %d in the purge", (unsigned int)waited, (int)hw_purging - 1);
    for (c = 0; c < NR_CPUS; c++) {
        asked[c] = c != me && cpu_table[c].online;''')
sub('arch/x86/power.c','    smp_stop_others();\n    kvmclock_cpu_stop();','    smp_stop_others();\n    hw_after = arch_cpu_id() + 1u;\n    kvmclock_cpu_stop();')
inc('arch/x86/power.c','extern volatile uint32_t hw_after;\n')
inc('lib/spinlock.c','volatile uint32_t hw_after;\nuintptr_t hw_lock[64], hw_from[64];\nvolatile uint32_t hw_locks;\n')
sub('lib/spinlock.c','''    unsigned int val = arch_atomic_cmpxchg(&lock->locked, 0, Q_LOCKED);
    struct bkl_spin spin;
''','''    unsigned int val = arch_atomic_cmpxchg(&lock->locked, 0, Q_LOCKED);
    struct bkl_spin spin;

    if (hw_after == arch_cpu_id() + 1u) {
        uint32_t i;

        for (i = 0; i < hw_locks && hw_lock[i] != (uintptr_t)lock; i++) {
        }
        if (i == hw_locks && i < 64u) {
            hw_from[i] = (uintptr_t)(const char *)__builtin_return_address(0);
            hw_lock[i] = (uintptr_t)lock;
            hw_locks++;
        }
    }
''')
s=open(S+'acpi/sleep.c').read(); a='    klog(KLOG_INFO, "poweroff", "powering off");\n'
assert s.count(a)==1
s=s.replace(a,'''    {
        uint32_t i;

        for (i = 0; i < hw_locks; i++) {
            klog(KLOG_CRIT, "smp", "FORCED: lock 0x%lx", (unsigned long)hw_lock[i]);
        }
    }
'''+a)
i=s.rindex('#include "'); j=s.index('\n',i)
open(S+'acpi/sleep.c','w').write(s[:j+1]+'extern uintptr_t hw_lock[64];\nextern volatile uint32_t hw_locks;\n'+s[j+1:])
