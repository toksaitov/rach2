# holds.py: in the tree of the current directory, a test kernel that counts the
# takes, waits and holds of the run queues' lock on each processor, in cycles of
# the time-stamp counter, and says them every second. Never committed.
import re
p = 'rach2/sys/proc/sched.c'
s = open(p).read()
i = s.index('static struct spinlock sched_lock')
i = s.index('\n', i) + 1
head = '''
#define HOLD_TSC(v) do { uint32_t lo_, hi_; __asm__ __volatile__("rdtsc" : "=a"(lo_), "=d"(hi_)); (v) = ((uint64_t)hi_ << 32) | lo_; } while (0)
static struct { uint64_t takes, met, waited, held, from, pad[3]; } holds[64] __attribute__((aligned(64)));
static void holds_take(void)
{
    uint64_t a, b;
    int c = (int)arch_cpu_id(), met = 0;

    HOLD_TSC(a);
    met = *(volatile unsigned int *)&sched_lock.locked != 0;
    spin_lock(&sched_lock);
    HOLD_TSC(b);
    holds[c].takes++;
    holds[c].met += (uint64_t)met;
    holds[c].waited += met ? b - a : 0;
    holds[c].from = b;
}
static uint32_t holds_take_irqsave(void)
{
    uint32_t f = kirq_save();

    holds_take();
    return f;
}
static void holds_give(void)
{
    uint64_t b;
    int c = (int)arch_cpu_id();

    HOLD_TSC(b);
    holds[c].held += b - holds[c].from;
    spin_unlock(&sched_lock);
}
static void holds_give_irqrestore(uint32_t f)
{
    holds_give();
    kirq_restore(f);
}
static void holds_say(void)
{
    static uint64_t next;
    static uint64_t was[4];
    uint64_t now, t[4];
    int c;

    HOLD_TSC(now);
    if (now < next) {
        return;
    }
    next = now + 1000000000ull;
    t[0] = t[1] = t[2] = t[3] = 0;
    for (c = 0; c < 64; c++) {
        t[0] += holds[c].takes; t[1] += holds[c].met; t[2] += holds[c].waited; t[3] += holds[c].held;
    }
    klog(KLOG_WARN, "holds", "takes %u met %u waited %u held %u kcycles", (unsigned)(t[0] - was[0]), (unsigned)(t[1] - was[1]),
         (unsigned)((t[2] - was[2]) / 1000u), (unsigned)((t[3] - was[3]) / 1000u));
    for (c = 0; c < 4; c++) was[c] = t[c];
}
'''
body = s[i:]
body = body.replace('spin_lock_irqsave(&sched_lock)', 'holds_take_irqsave()').replace('spin_unlock_irqrestore(&sched_lock, ', 'holds_give_irqrestore(')
body = body.replace('spin_lock(&sched_lock)', 'holds_take()').replace('spin_unlock(&sched_lock)', 'holds_give()')
s = s[:i] + head + body
# said from the tick of processor 0, with no lock held
m = re.search(r'\nvoid sched_tick\(void\)\n\{\n(?:    [^\n]*;\n)+\n', s)
s = s[:m.end()] + '    if (arch_cpu_id() == 0) {\n        holds_say();\n    }\n' + s[m.end():]
open(p, 'w').write(s)
