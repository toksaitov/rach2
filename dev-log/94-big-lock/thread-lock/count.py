# count.py: count the takes of the run queues' lock in the copy's sched.c, of
# either version, and show them as /proc/stat's scheduler_steps. Never committed.
import re
P = 'rach2/sys/proc/sched.c'
s = open(P).read()
i = s.index('static struct spinlock sched_lock')
i = s.index('\n', i) + 1
tail = s[i:]
n = 0
tail, k = re.subn(r'spin_lock_irqsave\(&sched_lock\)', 'counted_irqsave()', tail)
n += k
tail, k = re.subn(r'\bspin_lock\(&sched_lock\)', 'counted_lock()', tail)
n += k
s = s[:i] + '''
static unsigned int lock_takes;

/** Take the run queues' lock and count it. */
static void counted_lock(void)
{
    spin_lock(&sched_lock);
    lock_takes++;
}

/** The same with interrupts turned off. */
static uint32_t counted_irqsave(void)
{
    uint32_t flags = spin_lock_irqsave(&sched_lock);

    lock_takes++;
    return flags;
}
''' + tail
a = '''uint32_t sched_work_count(unsigned int index)
{
'''
assert s.count(a) == 1
s = s.replace(a, a + '''    if (index == 1u) {
        return lock_takes;
    }
''')
open(P, 'w').write(s)
print('count.py: %d takes' % n)
