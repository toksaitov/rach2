# force-put.py TREE [old]: a wait in the put of the last hold of a node of /sys and /dev, before its count is changed for good, and one in a walk before it takes its hold; sync() gives the cached names back. With "old" the put is the one of two steps
import sys
S=sys.argv[1]+'/rach2/sys/'
def sub(f,a,b):
    s=open(S+f).read(); assert s.count(a)==1,(f,a[:60],s.count(a)); open(S+f,'w').write(s.replace(a,b))
def inc(f,t):
    s=open(S+f).read(); i=s.rindex('#include "'); j=s.index('\n',i); open(S+f,'w').write(s[:j+1]+t+s[j+1:])
inc('fs/vfs.c','''volatile uint32_t hw_last, hw_came, hw_bad, hw_walk;
static void hw_wait(uint32_t us)
{
    uint64_t end = arch_cycles() + (uint64_t)us * 4000u;

    while (arch_cycles() < end) {
        arch_relax();
    }
}
''')
sub('fs/vfs.c','''    (void)mnt;
    return synth_count(node, 0, 1);
}

/** The `put_unless_last` of sysfs''','''    (void)mnt;
    if ((++hw_walk & 3u) == 0) {
        hw_wait(60);
    }
    return synth_count(node, 0, 1);
}

/** The `put_unless_last` of sysfs''')
old='''    if (synth_count_last(n)) {
'''
two='''    if (!synth_count(n, 1, -1) && (hw_stand(n), synth_count(n, 0, -1))) {
        if (n->refs != 0 && hw_bad++ < 3u) {
            klog(KLOG_CRIT, "vfs", "FORCED: freed with %u holds", n->refs);
        }
'''
one='''    if (*(volatile unsigned int *)&n->refs == 1u) {
        hw_stand(n);
    }
    if (synth_count_last(n)) {
        if (n->refs != 0 && hw_bad++ < 3u) {
            klog(KLOG_CRIT, "vfs", "FORCED: freed with %u holds", n->refs);
        }
'''
if 'old' in sys.argv: sub('fs/vfs.c','static int synth_count_last(','__attribute__((unused)) static int synth_count_last(')
sub('fs/vfs.c',old,two if 'old' in sys.argv else one)
sub('fs/vfs.c','''/** The `hold` of the synthetic types: one more reference to `node`. */
''','''static void hw_stand(struct synth_node *n)
{
    hw_last++;
    hw_wait(100);
    hw_came += *(volatile unsigned int *)&n->refs > 1u;
}

/** The `hold` of the synthetic types: one more reference to `node`. */
''')
sub('fs/dcache.c','entries > DCACHE_LEAST; seen++','entries > 0; seen++')
s=open(S+'syscall_fs.c').read()
import re
m=re.search(r'\nlong sys_sync\(isr_params_t \*params\)\n\{\n',s)
assert m
s=s[:m.end()]+'    uint32_t hw_seen;\n\n    if (kernel_ticks > 40u) {\n        (void)dcache_shrink(100000u, &hw_seen);\n        return 0;\n    }\n'+s[m.end():]
open(S+'syscall_fs.c','w').write(s)
s=open(S+'acpi/sleep.c').read(); a='    klog(KLOG_INFO, "poweroff", "powering off");\n'
assert s.count(a)==1
s=s.replace(a,'    klog(KLOG_CRIT, "vfs", "FORCED: walks %u, last puts %u, a hold came in between %u, freed while held %u", hw_walk, hw_last, hw_came, hw_bad);\n'+a)
i=s.rindex('#include "'); j=s.index('\n',i)
open(S+'acpi/sleep.c','w').write(s[:j+1]+'extern volatile uint32_t hw_last, hw_came, hw_bad, hw_walk;\n'+s[j+1:])
