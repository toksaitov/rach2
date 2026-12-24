"""syncgate.py: hold an unmount while sync(2) or a power off comes, for ../mounts.md.

Run it at the top of a clean checkout, build the kernel, and take the edit out
again with `git checkout rach2`. No branch takes it. The words on the kernel's
line hold the first unmount for half a second:

    race.decide   once it lets nobody enter and before it looks whether the
                  mount stays
    race.hold     the same, and the look finds a reference, as an open that
                  came while the unmount waited leaves one: the mount stays
    race.write    as it begins to write what the mount has

The sync or the power off of the thread `cutter` begins once the unmount is
held, and the machine stops without another write when that sync returns. A
release of a shared mapping by the thread `storer` writes no page, as for want
of memory, so that its pages wait for the next pass.
"""
def sub(p, pairs):
    s = open(p).read()
    for a, b in pairs:
        assert s.count(a) == 1, (p, s.count(a), a[:90])
        s = s.replace(a, b)
    open(p, 'w').write(s)

sub('rach2/sys/fs/vfs.h', [('int vfs_enter(struct vfs_mount *mnt);\n', 'int vfs_enter(struct vfs_mount *mnt);\nint gate_thread(const char *name);\nvoid gate_meet(void);\nvoid gate_cut(void);\n')])
sub('rach2/sys/fs/vfs.c', [
('#include "vfs.h"\n', '#include "vfs.h"\n#include "../cmdline.h"\n#include "../arch/x86/portio.h"\nstatic int streq(const char *a, const char *b);\n'),
('''int vfs_enter(struct vfs_mount *mnt)
{
''', '''static volatile int gate_state; /* 1 while the unmount is held, 2 after */
static wait_queue_t gate_wq;
int gate_thread(const char *name)
{
    return current_proc && streq(current_proc->comm, name);
}
static int gate_tick(void *arg)
{
    return kernel_ticks >= *(const uint64_t *)arg;
}
static void gate_sleep(uint32_t ticks)
{
    uint64_t end = kernel_ticks + ticks;

    current_proc->wakeup_tick = end;
    (void)wq_wait_event_nointr(&gate_wq, gate_tick, &end);
    current_proc->wakeup_tick = 0;
}
static int gate_hold(const struct vfs_mount *m, const char *a, const char *b)
{
    if (gate_state || !m->dev || m->bind_of || !(kcmdline_has(a) || kcmdline_has(b))) {
        return 0;
    }
    gate_state = 1;
    gate_sleep(TICK_HZ / 2);
    gate_state = 2;
    return 1;
}
void gate_meet(void)
{
    int i;

    for (i = 0; i < 300 && !gate_state; i++) {
        gate_sleep(1);
    }
    klog(KLOG_WARN, "gate", "met: the unmount is %s", gate_state == 1 ? "held" : "not held");
}
void gate_cut(void)
{
    klog(KLOG_WARN, "gate", "cut: the unmount is %s", gate_state == 1 ? "held" : "not held");
    outb(0xcf9, 6);
    for (;;) {
    }
}
int vfs_enter(struct vfs_mount *mnt)
{
'''),
('''        arch_atomic_xchg(draining, 0);
        if (drained(m)) {
''', '''        arch_atomic_xchg(draining, 0);
        (void)gate_hold(m, "race.decide", "race.hold");
        if (drained(m)) {
'''),
('''    unmount_drained(m);
    busy = vfs_umount_busy(m, spread);
    if (!busy) {
        unmount_hide(m, spread);
    }
    stays = busy || vfs_mount_refs(m) > 0;
''', '''    unmount_drained(m);
    if (m->dev && !m->bind_of && kcmdline_has("race.hold")) {
        vfs_mount_get(m);
    }
    busy = vfs_umount_busy(m, spread);
    if (!busy) {
        unmount_hide(m, spread);
    }
    stays = busy || vfs_mount_refs(m) > 0;
    if (m->dev && !m->bind_of && kcmdline_has("race.hold")) {
        (void)vfs_mount_put(m);
    }
'''),
('''    if (!type_unlocked(m->type)) {
        /* The pages in memory''', '''    (void)gate_hold(m, "race.write", "race.write");
    if (!type_unlocked(m->type)) {
        /* The pages in memory'''),
])
sub('rach2/sys/syscall_fs.c', [('''    (void)params;
    (void)sync_all(NULL);
    return 0;
''', '''    (void)params;
    if (gate_thread("cutter")) {
        gate_meet();
    }
    (void)sync_all(NULL);
    if (gate_thread("cutter")) {
        gate_cut();
    }
    return 0;
''')])
sub('rach2/kernel.c', [('''    shutdown_started = 1;
''', '''    shutdown_started = 1;
    if (gate_thread("cutter")) {
        gate_meet();
    }
''')])
sub('rach2/sys/mm/filemap.c', [('''    if (!have) {
        return 0;
    }
    entered = dshare_enter(ds);
''', '''    if (!have) {
        return 0;
    }
    if (gate_thread("storer")) {
        flags = spin_lock_irqsave(&dshare_lock);
        ds->passes--;
        spin_unlock_irqrestore(&dshare_lock, flags);
        return -ENOMEM;
    }
    entered = dshare_enter(ds);
''')])
