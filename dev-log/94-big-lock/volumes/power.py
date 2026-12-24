# power.py TREE: 30 ms between the first flush of a KRFFS root at a power off and
# the clear of its dirty flag, and the changes made in them on the log. With
# `power.off` on the kernel's line the shutdown gives the root's namespace lock
# back before the flush. Test only.
import sys
t = sys.argv[1] + '/rach2/'


def put(f, old, new):
    s = open(t + f).read()
    assert s.count(old) == 1, (f, s.count(old), old)
    open(t + f, 'w').write(s.replace(old, new))


put('sys/fs/krffs.c', '/** Make every entry of the lookup cache stale. */\n', '''uint64_t race_changes(void);

uint64_t race_changes(void)
{
    return krffs_names_gen;
}

/** Make every entry of the lookup cache stale. */
''')
put('kernel.c', 'static int krffs_disk_mark_clean(void)\n', '''extern uint64_t race_changes(void);

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static int krffs_disk_mark_clean(void)
''')
put('kernel.c', '    if (krffs_root_check_owed() || krffs_root_has_orphans()) {\n', '''    if (kcmdline_has("power.off")) {
        sleep_lock_give(&vfs_root_mount()->ns);
    }
    if (krffs_root_check_owed() || krffs_root_has_orphans()) {
''')
FLUSHED = '''flush failed before the clear; image stays dirty");
        return -1;
    }
'''
put('kernel.c', FLUSHED, FLUSHED + '''    {
        uint64_t was = race_changes(), t0;

        for (t0 = race_tsc(); race_tsc() - t0 < 100000000u;) {
            __asm__ volatile("pause");
        }
        klog(KLOG_WARN, "power", "%d changes between the flush and the clear",
             (int)(race_changes() - was));
    }
''')
