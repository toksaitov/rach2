"""idle-holds.py TREE: three waits of 20 to 220 us, one time in four, in a throwaway
kernel: in virtqueue_kick between the ring's index and the read of the device's
word, in virtqueue_reap between the mark and the first entry, and in idle_sleep
between the last look for work and the halt, with interrupts off. The power off
says how many of each there were."""
import sys, os
t = sys.argv[1]
def edit(p, pairs):
    p = os.path.join(t, p); s = open(p).read()
    for a, b in pairs:
        assert s.count(a) == 1, (p, a, s.count(a))
        s = s.replace(a, b)
    open(p, 'w').write(s)
H = '''volatile uint32_t held_open[3];
void hold_open(int k)
{
    uint64_t c = arch_cycles();
    if (((c >> 5) & 3u) == 0) {
        (void)__sync_fetch_and_add(&held_open[k], 1);
        k_udelay(20u + (uint32_t)((c >> 7) % 200u));
    }
}
'''
edit('rach2/sys/virtio/virtqueue.c', [
    ('    vq->kicked_idx = now;\n', '    vq->kicked_idx = now;\n    { extern void hold_open(int); hold_open(0); }\n'),
    ('        until = now;\n    }\n    spin_unlock_irqrestore(&vq->lock, flags);\n', '        until = now;\n    }\n    spin_unlock_irqrestore(&vq->lock, flags);\n    { extern void hold_open(int); hold_open(1); }\n')])
edit('rach2/sys/proc/sched.c', [
    ('    arch_idle_masked();\n    if (stop_tick && per_us != 0) {\n', '    if (stop_tick) {\n        hold_open(2);\n    }\n    arch_idle_masked();\n    if (stop_tick && per_us != 0) {\n'),
    ('static int idle_sleep(int stop_tick, uint32_t per_us)\n', H + '\nstatic int idle_sleep(int stop_tick, uint32_t per_us)\n')])
edit('rach2/sys/arch/x86/power.c', [
    ('    klog_keep();\n    smp_stop_others();\n', '    { extern volatile uint32_t held_open[3];\n      klog(KLOG_INFO, "held", "kick %u, reap %u, halt %u", held_open[0], held_open[1], held_open[2]); }\n    klog_keep();\n    smp_stop_others();\n')])
