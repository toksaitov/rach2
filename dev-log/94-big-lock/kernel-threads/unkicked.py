# unkicked.py TREE: a test-only change of kueventd that finds a change of a
# table which kicks nobody. It passes every 100 ms again, and logs "kueventd:
# UNKICKED ACTION NAME" for each difference such a pass finds that no kick
# explains, neither before it nor in the 100 ms after it. With NOKICK=1 in the
# environment the tables' own kicks are taken out, all but the registry's of
# /dev, which shows that the detector sees each change devices.sh makes.
import os, sys
if os.environ.get('NOKICK'):
    for f in ('audio/audio', 'block/disk', 'block/loop', 'block/usbdisk', 'block/virtio_blk',
              'display/backlight', 'network/driver/netdev', 'rfkill'):
        f = '%s/rach2/sys/%s.c' % (sys.argv[1], f)
        t = open(f).read()
        assert 'sysfs_dev_kick();' in t, f
        open(f, 'w').write(t.replace('sysfs_dev_kick();', ';'))
p=sys.argv[1]+'/rach2/sys/fs/sysfs_dev.c'
s=open(p).read()
def sub(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a)
    s=s.replace(a,b)
sub('#include "../rfkill.h"\n','''#include "../rfkill.h"
#include "../timer.h"

static int lone;
static char met[8][64];
static int nmet;

static void note(const char *action, const char *name)
{
    if (lone && nmet < 8) {
        k_strncpy(met[nmet], action, 15);
        k_strncpy(met[nmet] + 16, name, 47);
        met[nmet][15] = met[nmet][63] = 0;
        nmet++;
    }
}
''')
sub('    (void)sysfs_uevent(c->dir, "add", NULL);','    note("add", c->name);\n    (void)sysfs_uevent(c->dir, "add", NULL);')
sub('    (void)sysfs_uevent(c->dir, "remove", NULL);','    note("remove", c->name);\n    (void)sysfs_uevent(c->dir, "remove", NULL);')
sub('''    (void)sysfs_uevent_path(f->path, fixed_subsystem''','''    note(action, f->id);
    (void)sysfs_uevent_path(f->path, fixed_subsystem''')
i=s.index('/** Whether kueventd\'s sleep is over. */'); j=s.index('void sysfs_dev_start(void)')
s=s[:i]+'''static int kick_due(void *arg)
{
    return kicked != 0 || tick_count() >= *(uint64_t *)arg;
}

static void kueventd_main(void)
{
    uint64_t due;
    uint32_t flags;
    int n;

    arch_irq_enable();
    klog(KLOG_WARN, "sysfs", "kueventd: the test's passes run");
    for (;;) {
        lone = !arch_atomic_xchg(&kicked, 0);
        nmet = 0;
        sysfs_dev_sync();
        lone = 0;
        sched_service_point();
        flags = kirq_save();
        due = tick_count() + TICK_HZ / 10;
        current_proc->wakeup_tick = due;
        kirq_restore(flags);
        (void)wq_wait_event_idle(&kick_wait, kick_due, &due);
        current_proc->wakeup_tick = 0;
        for (n = 0; n < nmet; n++) {
            klog(KLOG_WARN, "sysfs", "kueventd: %s %s %s", kicked ? "late" : "UNKICKED", met[n],
                 met[n] + 16);
        }
    }
}

'''+s[j:]
open(p,'w').write(s)
