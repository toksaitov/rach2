# hold.py TREE: holds in the windows of the kernel's threads, timers and
# interrupts, for races.c. prctl(0x52414346, CMD, A, B, C): 1 begins a phase
# with the protections of the bits A undone; 2 has slot B & 3 stop the visit
# number B >> 8 of spot A by the process C, or by anyone for 0; 3 says of slot
# A 1 while it holds, 2 once let go, 3 once its 4e9 cycles ran out; 4 lets slot
# A go; 5 counts what went wrong; 6 runs the helper A of the kernel; 7 counts
# the records freed in this phase, 8 those freed while slot A held, and 9 says
# whether a slot holds on processor A. A spot marked `rest` passes quiescent
# states of RCU while it holds, as a thread that slept there would. A record
# freed is noted, and a holder that would go on to use it counts one wrong and
# turns back. Test only.
#
# The bits: 1 the live reference to a memory record's group, 2 the lock of the
# groups' pressure, 4 and 8 the read sections in which the flusher enters a
# mount and a file's pages, 16 the watchdog's lock, 32 the mouse port's, 64 the
# wait for the Intel driver's thread, 128 its hold of submissions in a reset,
# 256 the lock under which ACPI's queue is looked at, 512 the one under which a
# semaphore's waiters are woken, 1024 the windows', 2048 the wait for the
# virtio line's handler, 4096 the swap lock over the writer's progress, 8192
# the one step in which kswapd counts a failure, 16384 the lock of a DRM file's
# table of handles.
import sys

t = sys.argv[1] + '/rach2/sys/'


def within(f, start, pairs):
    s = open(t + f).read()
    assert s.count(start) == 1, (f, start, s.count(start))
    i = s.index(start)
    j = s.index('\n}\n', i) + 1
    b = s[i:j]
    for a, c in pairs:
        assert b.count(a) == 1, (f, start, b.count(a), a[:80])
        b = b.replace(a, c)
    open(t + f, 'w').write(s[:i] + b + s[j:])


def after(f, a, c):
    s = open(t + f).read()
    assert s.count(a) == 1, (f, s.count(a), a)
    open(t + f, 'w').write(s.replace(a, a + c))


def end(f, c):
    s = open(t + f).read()
    open(t + f, 'w').write(s + c)


s = open(t + 'proc/process.h').read()
i = s.rindex('#endif')
open(t + 'proc/process.h', 'w').write(s[:i] + '''extern volatile unsigned int race_off, race_saw, race_phase;
void race_spot(int spot);
int race_armed(int spot);
void race_rest(int spot);
void race_free(const void *p);
int race_used(const void *p);
long race_ctl(long cmd, long a, long b, long c);

''' + s[i:])
after('proc/process.c', '#include "process.h"\n', '#include "../lib/rcu.h"\n#include "../lib/kirq.h"\n')
end('proc/process.c', '''
#define RACE_SLOTS 4
#define RACE_FREED 64

volatile unsigned int race_off, race_saw, race_phase;
static struct {
    volatile int at, pid, nth, state, go, freed, cpu;
} race_slot[RACE_SLOTS];
static const void *volatile race_gone[RACE_FREED];
static volatile unsigned int race_goes;
long race_acpi(long what, long arg);
long race_mouse(long what, long arg);
void race_mark(void);
void race_dog(void);
long race_failures(void);

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void race_hold(int spot, int rest)
{
    uint64_t t0;
    uint32_t flags;
    int i;

    for (i = 0; i < RACE_SLOTS; i++) {
        if (race_slot[i].at != spot ||
            (race_slot[i].pid && (!current_proc || (int)current_proc->pid != race_slot[i].pid)) ||
            --race_slot[i].nth > 0) {
            continue;
        }
        race_slot[i].at = 0;
        race_slot[i].freed = -(int)race_goes;
        race_slot[i].cpu = (int)arch_cpu_id();
        race_slot[i].state = 1;
        for (t0 = race_tsc(); !race_slot[i].go && race_tsc() - t0 < 4000000000u;) {
            __asm__ volatile("pause");
            if (rest) {
                flags = kirq_save();
                rcu_qs();
                kirq_restore(flags);
            }
        }
        race_slot[i].freed += (int)race_goes;
        race_slot[i].state = race_slot[i].go ? 2 : 3;
        return;
    }
}

void race_spot(int spot)
{
    race_hold(spot, 0);
}

int race_armed(int spot)
{
    return race_slot[0].at == spot;
}

void race_rest(int spot)
{
    race_hold(spot, 1);
}

void race_free(const void *p)
{
    unsigned int n = arch_atomic_xadd_race(&race_goes);

    race_gone[n % RACE_FREED] = p;
}

int race_used(const void *p)
{
    int i;

    for (i = 0; i < RACE_FREED; i++) {
        if (race_gone[i] == p) {
            race_saw++;
            return 1;
        }
    }
    return 0;
}

long race_ctl(long cmd, long a, long b, long c)
{
    int i;

    switch (cmd) {
    case 1:
        for (i = 0; i < RACE_SLOTS; i++) {
            race_slot[i].at = 0;
            race_slot[i].go = 1;
            race_slot[i].state = 0;
        }
        for (i = 0; i < RACE_FREED; i++) {
            race_gone[i] = NULL;
        }
        race_goes = 0;
        race_saw = 0;
        race_phase++;
        race_off = (unsigned int)a;
        return 0;
    case 2:
        i = (int)b & 3;
        race_slot[i].go = 0;
        race_slot[i].state = 0;
        race_slot[i].nth = (int)(b >> 8);
        race_slot[i].pid = (int)c;
        race_slot[i].at = (int)a;
        return 0;
    case 3:
        return race_slot[a & 3].state;
    case 4:
        race_slot[a & 3].go = 1;
        return 0;
    case 5:
        return race_saw;
    case 6:
        if (a < 10) {
            return race_acpi(a, b);
        }
        if (a < 20) {
            return race_mouse(a, b);
        }
        if (a == 21) {
            race_dog();
            return 0;
        }
        if (a == 22) {
            return race_failures();
        }
        race_mark();
        return 0;
    case 7:
        return race_goes;
    case 8:
        return race_slot[a & 3].freed;
    case 9:
        for (i = 0; i < RACE_SLOTS && (race_slot[i].state != 1 || race_slot[i].cpu != a); i++) {
        }
        return i < RACE_SLOTS;
    default:
        return -1;
    }
}
''')
s = open(t + 'proc/process.c').read()
s = s.replace('arch_atomic_xadd_race(&race_goes)', 'race_goes++')
open(t + 'proc/process.c', 'w').write(s)
within('syscall_proc.c', '\nlong sys_prctl(isr_params_t *params)\n', [('    long rc;\n', '''    long rc;

    if (SC_ARG(params, 0) == 0x52414346u) {
        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3),
                        (long)SC_ARG(params, 4));
    }
''')])

# 1, 2 and 3: the watchers of a memory record's group told, before the record is
# taken and once its group is, and the group freed once its grace period is over
f = 'proc/controllers/memory.c'
within(f, '\nstatic void events_flush(void)\n', [
    ('    for (;;) {\n', '    for (;;) {\n        int off = race_off & 1u;\n\n        race_rest(1);\n'),
    ('m->group && cgroup_get_live(m->group) ?', 'm->group && (off || cgroup_get_live(m->group)) ?'),
    ('        if (!m) {\n            return;\n        }\n', '''        if (!m) {
            return;
        }
        if (group) {
            race_rest(2);
        }
        if (off && group && race_used(group)) {
            group = NULL;
        }
'''),
    ('        if (group) {\n            cgroup_put(group);', '        if (group && !off) {\n            cgroup_put(group);')])
s = open(t + f).read()
j = s.index('static void mark_changed(struct memcg *m, uint8_t bits)\n{\n')
k = s.rindex('\n\n', 0, j) + 2
s = s[:k] + 'static struct memcg *race_last;\n\n' + s[k:]
s = s.replace('static void mark_changed(struct memcg *m, uint8_t bits)\n{\n',
              'static void mark_changed(struct memcg *m, uint8_t bits)\n{\n    race_last = m->parent ? m : race_last;\n')
s += '''
void race_mark(void);
void race_mark(void)
{
    uint32_t flags = spin_lock_irqsave(&memcg_lock);

    mark_changed(race_last, CH_LOCAL);
    spin_unlock_irqrestore(&memcg_lock, flags);
    events_kick();
}
'''
open(t + f, 'w').write(s)
within('proc/cgroup/cgroup.c', '\nstatic void dead_pass(void)\n', [('    synchronize_rcu();\n', '    synchronize_rcu();\n    race_rest(3);\n')])
within('proc/cgroup/cgroup.c', '\nstatic void group_free(struct cgroup *group', [('    kfree(group);\n', '    race_free(group);\n    kfree(group);\n')])

# 4: the sampler at a group's pressure
within('mm/psi.c', '\nstatic void psi_groups_sample(uint64_t now', [('    group_gen++;\n    for (g = groups; g; g = g->next) {\n', '''    group_gen++;
    for (g = groups; g; g = g->next) {
        race_spot(4);
        if ((race_off & 2u) && race_used(g)) {
            return;
        }
''')])
within('mm/psi.c', '\nstatic void psi_sample(void)\n{', [
    ('    spin_lock(&groups_lock);\n', '    int off = race_off & 2u;\n\n    if (!off) {\n        spin_lock(&groups_lock);\n    }\n'),
    ('    spin_unlock(&groups_lock);\n', '    if (!off) {\n        spin_unlock(&groups_lock);\n    }\n')])
within('mm/psi.c', '\nvoid psi_group_free(void *state)\n', [('    kfree(state);\n', '    race_free(state);\n    kfree(state);\n')])

# 5 and 6: the flusher at a mount and at the pages of a file, before it enters
within('fs/vfs.c', '\nstatic int writeback_enter(int i', [
    ('    int more;\n', '    int more, off = race_off & 4u;\n'),
    ('    rcu_read_lock();\n', '    if (!off) {\n        rcu_read_lock();\n    }\n'),
    ('    if (*m && ((*m)->state', '''    if (*m && i >= VFS_PERMANENT && (*m)->dev && !(*m)->bind_of) {
        if (off) {
            race_rest(5);
        } else {
            race_spot(5);
        }
        if (off && race_used(*m)) {
            *m = NULL;
            return more;
        }
    }
    if (*m && ((*m)->state'''),
    ('    rcu_read_unlock();\n', '    if (!off) {\n        rcu_read_unlock();\n    }\n')])
within('fs/vfs.c', '\nstatic void mount_memory_free(struct rcu_head *head)\n', [('    mount_record_free(', '    race_free(head);\n    mount_record_free(')])
joined = 'static int dshare_write_all(int wait)' in open(t + 'mm/filemap.c').read()
enter = 'refused = ds && vfs_enter_sync(ds->mnt, &end) != 0;' if joined else 'entered = ds && vfs_enter(ds->mnt) == 0;'
within('mm/filemap.c', '\nstatic int dshare_write_all(int wait)\n' if joined else '\nvoid filemap_sync_all(void)\n', [
    ('        rcu_read_lock();\n', '        off = race_off & 8u;\n        if (!off) {\n            rcu_read_lock();\n        }\n'),
    ('        int refused;\n', '        int refused, off;\n') if joined else ('    int entered;\n', '    int entered, off;\n'),
    ('        ' + enter + '\n        rcu_read_unlock();\n', '''        if (ds && off) {
            race_rest(6);
        } else if (ds) {
            race_spot(6);
        }
        if (ds && off && race_used(ds->mnt)) {
            %s;
        } else {
            %s
        }
        if (!off) {
            rcu_read_unlock();
        }
''' % ('end.mnt = NULL, refused = 1' if joined else 'entered = 0', enter))])

# 7: watchdogd, between its look whether a program has the watchdog and its feed
s = open(t + 'arch/x86/itco.c').read()
i = s.index('#include')
open(t + 'arch/x86/itco.c', 'w').write(s[:i] + '#include "../../proc/process.h"\n' + s[i:])
within('arch/x86/itco.c', '\nstatic void itco_feed_work(struct itco *t)\n', [('        itco_ping(t);\n', '        race_spot(7);\n        race_saw += t->opened != 0;\n        itco_ping(t);\n')])
within('arch/x86/itco.c', '\nstatic void itco_feeder(void)\n', [
    ('        held = spin_lock_irqsave(&watchdog_lock);\n', '        off = race_off & 16u;\n        held = off ? 0 : spin_lock_irqsave(&watchdog_lock);\n'),
    ('    uint32_t held, age;\n', '    uint32_t held, age;\n    int off;\n'),
    ('        spin_unlock_irqrestore(&watchdog_lock, held);\n', '        if (!off) {\n            spin_unlock_irqrestore(&watchdog_lock, held);\n        }\n')])

after('arch/x86/itco.c', 'static int feed_waiting(void *arg)\n{\n    (void)arg;\n    return watchdog.feed_due;\n}\n', '''
void race_dog(void);
void race_dog(void) /* as at boot with the timer started for the kernel to feed */
{
    uint32_t held = spin_lock_irqsave(&watchdog_lock);

    watchdog.boot_feed = 1;
    (void)itco_boot_arm(&watchdog);
    itco_feed_next();
    spin_unlock_irqrestore(&watchdog_lock, held);
}
''')

# 8: a byte of the mouse read, and not yet put into the packet
within('arch/x86/ps2mouse.c', '\nstatic void mouse_interrupt(void)\n', [('    now = (uint32_t)kernel_ticks;\n', '''    race_spot(8);
    if (state == STATE_CMD) {
        race_saw++;
        return;
    }
    now = (uint32_t)kernel_ticks;
''')])
within('arch/x86/ps2mouse.c', '\nstatic void mouse_irq_handler(isr_params_t *params)\n', [
    ('    uint32_t flags = ps2mouse_lock();\n', '    int off = race_off & 32u;\n    uint32_t flags = off ? 0 : ps2mouse_lock();\n'),
    ('    ps2mouse_unlock(flags);\n', '    if (!off) {\n        ps2mouse_unlock(flags);\n    }\n')])
end('arch/x86/ps2mouse.c', '''
long race_mouse(long what, long arg);
long race_mouse(long what, long arg)
{
    if (what == 10) { /* the controller gives `arg` as a byte of the mouse */
        while (inb(PS2_STATUS_PORT) & 2u) {
        }
        outb(PS2_STATUS_PORT, 0xD3);
        while (inb(PS2_STATUS_PORT) & 2u) {
        }
        outb(PS2_DATA_PORT, (uint8_t)arg);
        return 0;
    }
    if (what == 11) {
        ps2mouse_cmd_begin();
        return 0;
    }
    if (what == 12) {
        ps2mouse_cmd_end();
        return 0;
    }
    return state; /* 13 */
}
''')

# 9: the Intel driver's thread at a device
within('drm/i915/i915_request.c', '\nint i915_submit_work(void)\n', [('i915 = submit_step(i915)) {\n', '''i915 = submit_step(i915)) {
        race_rest(9);
        if ((race_off & 64u) && race_used(i915)) {
            break;
        }
''')])
within('drm/i915/i915_request.c', '\nvoid i915_requests_leave(struct drm_i915_private *i915)\n', [('    (void)wq_wait_event_idle(&submit_left', '    if (!(race_off & 64u))\n        (void)wq_wait_event_idle(&submit_left')])
within('drm/i915/i915_pci.c', '\nstatic void i915_unplug(struct drm_device *dev)\n{', [('    i915_gem_unlock(i915, taken);\n', '    i915_gem_unlock(i915, taken);\n    race_free(i915);\n')])

# 10: a reset, its rings stopped, and a submission beside it
s = open(t + 'drm/i915/i915_request.c').read()
s = s.replace('void i915_submit_hold(struct drm_i915_private *i915)\n{', 'volatile int race_reset;\n\nvoid i915_submit_hold(struct drm_i915_private *i915)\n{', 1)
s = s.replace('static void engine_submit(', 'extern volatile int race_reset;\n\nstatic void engine_submit(', 1)
open(t + 'drm/i915/i915_request.c', 'w').write(s)
for fn in ('hold', 'release'):
    within('drm/i915/i915_request.c', '\nvoid i915_submit_%s(struct drm_i915_private *i915)\n' % fn,
           [('    lockdep_assert_held(&i915->gem.lock);\n', '    lockdep_assert_held(&i915->gem.lock);\n    if (race_off & 128u) {\n        return;\n    }\n')])
within('drm/i915/i915_request.c', '\nstatic void engine_submit(struct', [('    e->hw_tail = last->tail;\n', '    e->hw_tail = last->tail;\n    race_saw += race_reset != 0;\n')])
within('drm/i915/i915_reset.c', '\nint32_t i915_reset_engine(struct', [('    err = gdrst(i915, e->reset_domain);\n', '    err = gdrst(i915, e->reset_domain);\n    race_reset = 1;\n    race_spot(10);\n    race_reset = 0;\n')])
after('drm/i915/i915_reset.c', '#include "i915_reg.h"\n', '#include "../../proc/process.h"\n\nextern volatile int race_reset;\n')

# 11: ACPI's work off the queue and not yet marked as running; 12: a semaphore
# given its unit, its waiters not yet woken; 13: a window looked for and not made
f = 'acpi/osl.c'
within(f, '\nstatic int queue_is_idle(void *arg)\n', [
    ('    uint32_t flags = spin_lock_irqsave(&queue_lock);\n', '    int off = race_off & 256u;\n    uint32_t flags = off ? 0 : spin_lock_irqsave(&queue_lock);\n'),
    ('    spin_unlock_irqrestore(&queue_lock, flags);\n', '    if (!off) {\n        spin_unlock_irqrestore(&queue_lock, flags);\n    }\n')])
within(f, '\nvoid osl_drain(void)\n', [('        queue_running = 1;\n', '        race_spot(11);\n        queue_running = 1;\n')])
within(f, '\nACPI_STATUS AcpiOsSignalSemaphore(', [('    wq_wake_all(&s->waiters);\n    spin_unlock_irqrestore(&sem_lock, flags);\n', '''    if (race_off & 512u) {
        spin_unlock_irqrestore(&sem_lock, flags);
        race_spot(12);
        if (!race_used(s)) {
            wq_wake_all(&s->waiters);
        }
        return AE_OK;
    }
    race_spot(12);
    wq_wake_all(&s->waiters);
    spin_unlock_irqrestore(&sem_lock, flags);
''')])
within(f, '\nACPI_STATUS AcpiOsDeleteSemaphore(', [('    kfree(handle);\n', '    race_free(handle);\n    kfree(handle);\n')])
within(f, '\nvoid *AcpiOsMapMemory(', [
    ('    uint32_t flags = spin_lock_irqsave(&maps_lock);\n', '    int off = race_off & 1024u;\n    uint32_t flags = off ? 0 : spin_lock_irqsave(&maps_lock);\n'),
    ('    spin_unlock_irqrestore(&maps_lock, flags);\n', '    if (!off) {\n        spin_unlock_irqrestore(&maps_lock, flags);\n    }\n')])
after('acpi/mapcache.c', '#include "mapcache.h"\n', '\nvoid race_spot(int spot);\n')
within('acpi/mapcache.c', '\nuintptr_t acpi_mapcache_get(', [
    ('    c->windows[c->n].phys = start;\n', '    race_spot(13);\n    c->windows[c->n].phys = start;\n')])
end(f, '''
static volatile int race_ran;
static ACPI_SEMAPHORE race_sem;

static void race_work(void *arg)
{
    (void)arg;
    race_ran = 1;
}

long race_acpi(long what, long arg);
long race_acpi(long what, long arg)
{
    int i;

    switch (what) {
    case 1: /* queue a work */
        race_ran = 0;
        return (long)AcpiOsExecute(OSL_NOTIFY_HANDLER, race_work, NULL);
    case 2: /* wait until the queue has run, and look whether it did */
        AcpiOsWaitEventsComplete();
        race_saw += race_ran == 0;
        return race_ran;
    case 3:
        return (long)AcpiOsCreateSemaphore(1, 0, &race_sem);
    case 4:
        return (long)AcpiOsSignalSemaphore(race_sem, 1);
    case 5: /* the last user of the semaphore takes its unit and deletes it */
        (void)AcpiOsWaitSemaphore(race_sem, 1, ACPI_WAIT_FOREVER);
        return (long)AcpiOsDeleteSemaphore(race_sem);
    case 6:
        return AcpiOsMapMemory((ACPI_PHYSICAL_ADDRESS)(uintptr_t)arg, 16) != NULL;
    case 7: /* the windows that hold the address, of which there may be one */
        for (what = 0, i = 0; i < maps.n; i++) {
            what += (uint64_t)(uintptr_t)arg >= maps.windows[i].phys &&
                    (uint64_t)(uintptr_t)arg < maps.windows[i].phys + maps.windows[i].len;
        }
        return what;
    default:
        return -1;
    }
}
''')

# 14: the virtio line's handler at the device in slot 10
within('virtio/virtio_pci.c', '\nstatic void vp_intx(isr_params_t *p)\n', [('        isr = vp_isr_status(vp);\n', '''        if (vp->pci.device == 10) {
            race_spot(14);
        }
        if ((race_off & 2048u) && race_used(vp)) {
            break;
        }
        isr = vp_isr_status(vp);
''')])
within('virtio/virtio_pci.c', '\nstatic void vp_line_wait(void)\n', [('    do {\n', '    if (race_off & 2048u) {\n        return;\n    }\n    do {\n')])
within('virtio/virtio_pci.c', '\nstatic void vp_irq_release(struct virtio_dev *d)\n', [('        vp_line_wait();\n', '        vp_line_wait();\n        race_free(vp); /* its queues are freed next */\n')])

# 15: the swap writer's count read and not yet stored; 16: kswapd's failure
# counted and not yet stored
within('mm/swap.c', '\nstatic void progress_made(void)\n', [('    uint32_t flags = spin_lock_irqsave(&swap_lock);\n', '''    uint32_t flags, seen;

    if (race_off & 4096u) {
        seen = _progress;
        race_spot(15);
        race_saw += _progress != seen;
        _progress = seen + 1u;
        wq_wake_all(&_progress_wq);
        return;
    }
    flags = spin_lock_irqsave(&swap_lock);
    race_spot(15);
''')])
within('mm/pressure.c', '\nstatic void kswapd_main(void)\n', [('            (void)arch_atomic_cmpxchg(&kswapd_failures, failures, failures + 1u);\n', '''            if (failures == 0 && race_armed(16)) { /* as after a turn before that failed */
                kswapd_failures = failures = 1u;
            }
            race_spot(16);
            if (race_off & 8192u) {
                race_saw += kswapd_failures != failures;
                kswapd_failures = failures + 1u;
            } else {
                (void)arch_atomic_cmpxchg(&kswapd_failures, failures, failures + 1u);
            }
''')])

after('mm/pressure.c', 'static volatile uint32_t kswapd_failures;\n', 'long race_failures(void);\nlong race_failures(void)\n{\n    return (long)kswapd_failures;\n}\n')

# 17: a handle found by its close and still in the table; 18: a buffer found by
# its handle and not yet counted
for start, what, use, undo in (
        ('static struct drm_handle *handle_take(struct drm_handles *t, uint32_t id, int reserved)', '17', '''        if (h && handle_at(t, id) != h) {
            race_saw++;
            h = NULL;
        }
''', '    if (h && (h->object == NULL) != (reserved != 0)) {\n'),
        ('struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle)', '18', '''        if (obj && race_used(obj)) {
            obj = NULL;
        }
''', '    drm_gem_object_get(obj);\n')):
    lock = 't->lock' if what == '17' else 'file->objects.lock'
    seen = 'h ? h->object : NULL' if what == '17' else 'obj'
    within('drm/drm_gem.c', '\n' + start + '\n', [(undo, '''    if (race_off & 16384u) {
        spin_unlock_irqrestore(&%s, flags);
        race_buffer(%s, %s);
        flags = spin_lock_irqsave(&%s);
%s    } else {
        race_buffer(%s, %s);
    }
''' % (lock, what, seen, lock, use, what, seen) + undo)])
within('drm/drm_gem.c', '\nvoid drm_gem_object_put(struct drm_gem_object *obj)\n', [('    dev = obj->dev;\n', '    dev = obj->dev;\n    if (obj == race_watched && race_phase == race_watched_in) {\n        race_free(obj);\n    }\n')])
# Only the buffer of the hold counts as freed, and only in that phase, since
# other rows close cards too and a later buffer may get its address.
after('drm/drm_gem.c', '#include "drm.h"\n', '''
static const void *volatile race_watched;
static volatile unsigned int race_watched_in;

static void race_buffer(int spot, const void *obj)
{
    if (race_armed(spot)) {
        race_watched_in = race_phase;
        race_watched = obj;
    }
    race_spot(spot);
}
''')

# each file that holds knows the names
for f in ('proc/controllers/memory.c', 'proc/cgroup/cgroup.c', 'mm/psi.c', 'fs/vfs.c', 'mm/filemap.c', 'arch/x86/ps2mouse.c',
          'drm/i915/i915_pci.c', 'drm/drm_gem.c', 'acpi/osl.c', 'virtio/virtio_pci.c', 'mm/swap.c', 'mm/pressure.c'):
    s = open(t + f).read()
    if '/process.h"' not in s and '"process.h"' not in s:
        i = s.index('#include')
        s = s[:i] + '#include "%sproc/process.h"\n' % ('../' * f.count('/')) + s[i:]
        open(t + f, 'w').write(s)
