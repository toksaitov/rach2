"""devices.py: put the windows of ../net-devices.md's races into a tree's kernel.

Run it at the top of a clean checkout of later/net-devices, build the x86-64
kernel, and take the edits out again with `git checkout rach2`. No branch takes
them. A word on the kernel's line opens a window of 300 us and counts how often
what is used after it had met its end meanwhile, which the shutdown tells, and a
second one leaves the protection out:

    race.held     race.nohold     between the look-up of an interface for a file
                                  of /sys/class/net or for /proc/net/dev and its
                                  use there
    race.request  race.noconfig   between the look-up of an interface for a
                                  request about an address and the change
    race.space    race.noconfig   between the look-up of the namespace an
                                  interface goes to and the move
"""
import sys
sys.dont_write_bytecode = True
def sub(p, pairs):
    s = open(p).read()
    for old, new in pairs:
        assert s.count(old) == 1, (p, s.count(old), old[:90])
        s = s.replace(old, new)
    open(p, 'w').write(s)
D = 'int race_has(const char *w);\nvoid race_window(const char *w, const volatile unsigned *ends);\nvoid race_tell(void);\n'
sub('rach2/sys/network/net.h', [('uint32_t net_lock(void);', D + 'uint32_t net_lock(void);')])
sub('rach2/sys/network/core/net_core.c', [
('uint32_t net_lock(void)\n{', '''static volatile unsigned int race_asked, race_moved;

int race_has(const char *w)
{
    return kcmdline_has(w);
}

/* Wait 300 us and count whether the end that `ends` counts came meanwhile. */
void race_window(const char *w, const volatile unsigned *ends)
{
    unsigned was = *ends;

    if (!kcmdline_has(w)) {
        return;
    }
    k_udelay(300);
    (void)ref_add(&race_asked, 1);
    if (*ends != was) {
        (void)ref_add(&race_moved, 1);
    }
}

/* The counts, told as the machine goes down. */
void race_tell(void)
{
    klog(KLOG_WARN, "race", "%u windows, %u ended", (unsigned)race_asked, (unsigned)race_moved);
}

uint32_t net_lock(void)
{'''),
('#include "../../klog.h"\n', '#include "../../klog.h"\n#include "../../cmdline.h"\n#include "../../udelay.h"\n#include "../../lib/refcount.h"\n'),
('    mutex_lock(&config_lock);\n', '    if (!race_has("race.noconfig")) {\n        mutex_lock(&config_lock);\n    }\n'),
('    mutex_unlock(&config_lock);\n', '    if (!race_has("race.noconfig")) {\n        mutex_unlock(&config_lock);\n    }\n'),
])
sub('rach2/sys/network/driver/netdev.h', [('struct netdev {\n', 'struct netdev {\n    volatile unsigned race_ends;\n')])
sub('rach2/sys/network/driver/netdev.c', [
('    net_assert_held();\n    ref_get(&nd->holds);\n', '    net_assert_held();\n    if (!race_has("race.nohold")) {\n        ref_get(&nd->holds);\n    }\n'),
('    if (ref_put(&nd->holds)) {\n', '    if (!race_has("race.nohold") && ref_put(&nd->holds)) {\n'),
('    (void)wq_wait_event_nointr(&hold_wq, unheld, nd);\n', '    (void)wq_wait_event_nointr(&hold_wq, unheld, nd);\n    nd->race_ends++;\n'),
])
sub('rach2/sys/proc/ns.c', [('    ns_put(&c->owner->c);\n    kfree(c);\n', '    ns_put(&c->owner->c);\n    c->inum = 0;\n    kfree(c);\n')])
sub('rach2/sys/fs/procfs.c', [
('    if (node == SYSFS_NET_STATS) {\n        ap_netstat(', '    race_window("race.held", &nd->race_ends);\n    if (node == SYSFS_NET_STATS) {\n        ap_netstat('),
('        netdev_counters(all[i], &card);\n', '        race_window("race.held", &all[i]->race_ends);\n        netdev_counters(all[i], &card);\n'),
])
sub('rach2/sys/network/socket/netlink.c', [
('''    move = link_ns_asked(req, body, &to);
    if (move < 0) {
        return move;
    }
''', '''    move = link_ns_asked(req, body, &to);
    if (move < 0) {
        return move;
    }
    if (move && to) {
        race_window("race.space", &to->c.inum);
    }
'''),
('''    dst = destination ? &peer : 0;
    if (type == RTM_DELADDR && local && !ip)
''', '''    dst = destination ? &peer : 0;
    race_window("race.request", &nd->race_ends);
    if (type == RTM_DELADDR && local && !ip)
'''),
])
sub('rach2/sys/syscall.c', [('        kernel_shutdown(POWER_OFF);\n', '        race_tell();\n        kernel_shutdown(POWER_OFF);\n'),
    ('#include "syscall.h"\n', '#include "syscall.h"\n#include "network/net.h"\n')])
