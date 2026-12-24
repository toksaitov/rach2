# stopoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of the shutdown: 1 its visit to a mount it writes, 2 the mutex that
# keeps a second one out. With any, and with 1024, which leaves nothing out, the
# shutdown waits half a second between its choice of a mount and its write, an
# ended mount's record is filled with a pattern, and a mount takes no big lock
# for the KRFFS of the first root.
import sys
T = sys.argv[1] + '/rach2/'
def one(s, a, b):
    assert s.count(a) == 1, (a, s.count(a))
    return s.replace(a, b)
def edit(p, pairs):
    s = open(T + p).read()
    for a, b in pairs: s = one(s, a, b)
    open(T + p, 'w').write(s)
edit('kernel.c', [
    ('static struct vfs_mount *shutdown_pick(', 'static unsigned int stop_off;\nstatic struct vfs_mount *shutdown_pick('),
    ('again = pick && !*ending && vfs_enter_sync(pick, &end) != 0;', 'again = pick && !*ending && !(stop_off & 1) && vfs_enter_sync(pick, &end) != 0;'),
    ('        if (shutdown_mount(pick)) {\n', '        if (stop_off) k_udelay(500000);\n        if (shutdown_mount(pick)) {\n'),
    ('    suspend_shut();\n', '''    stop_off = kcmdline_has("off=1") ? 1 : kcmdline_has("off=2") ? 2 : kcmdline_has("off=1024") ? 1024 : 0;
    if (!(stop_off & 2)) suspend_shut();
'''),
])
edit('sys/fs/vfs.c', [
    ('    return *(const volatile uint32_t *)&krffs_mounts > 0;\n', '    return !kcmdline_has("off=1") && !kcmdline_has("off=1024") && *(const volatile uint32_t *)&krffs_mounts > 0;\n'),
])
s = open(T + 'sys/fs/vfs.c').read()
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '\nint kcmdline_has(const char *word);\n' + s[i:]
i = s.index('static void mount_record_free('); j = s.index('\n}\n', i)
s = s[:i] + one(s[i:j], '    kfree(m);', '    k_memset(m, 0x6b, sizeof(*m));\n    kfree(m);') + s[j:]
open(T + 'sys/fs/vfs.c', 'w').write(s)
