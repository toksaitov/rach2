# fileoff.py TREE: a kernel on which off=BITS of its line leaves out a protection
# of the files of /proc and /sys: 1 the hold on a descriptor whose fdinfo is
# read, 2 that of a mount that /proc/locks names, 4 the mutex of the real-time
# bandwidth, 8 that of oom_score_adj, 16 that of the uevents' number, 32 that of
# a USB device's row. With any, and with 1024, which leaves nothing out, the
# windows they close are wide, and a freed mount or USB record is filled with a
# pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
def load(p):
    s = open(T + p).read()
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    return s if p == 'syscall.c' else s[:i] + '\nextern unsigned int call_off;\nvoid call_wait(unsigned int n);\n' + s[i:]
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def at(s, name):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return i, j
def within(s, name, a, b, n=1):
    i, j = at(s, name)
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''
unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) while (n--) __asm__ __volatile__("pause"); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=1024"};
    uint32_t i;

    for (i = 0; i < 7; i++) if (kcmdline_has(words[i])) call_off = i < 6 ? 1u << i : 1024;
''')
save('syscall.c', s)

s = load('fs/procfs.c')
s = within(s, 'static int procfs_gen_fdinfo(', '    nids = pidfd_fdinfo_ids(', '    if (call_off & 1) fd_peek_drop(&copy);\n    call_wait(3000);\n    nids = pidfd_fdinfo_ids(')
s = within(s, 'static int procfs_gen_fdinfo(', '    fd_peek_drop(&copy);\n    if (named', '    if (!(call_off & 1)) fd_peek_drop(&copy);\n    if (named')
s = within(s, 'static uint32_t lock_mount_dev(', 'if (m == mnt && vfs_enter(m) == 0) {', 'if (m == mnt && ((call_off & 2) || vfs_enter(m) == 0)) {')
s = within(s, 'static uint32_t lock_mount_dev(', '    dev = procfs_mount_dev(at, found);\n    vfs_leave(found);\n',
 '    call_wait((call_off & 2) ? 200000 : 20000);\n    dev = procfs_mount_dev(at, found);\n    if (!(call_off & 2)) vfs_leave(found);\n')
s = within(s, 'static int sysctl_sched_store(', '    mutex_lock(&rt_mutex);\n    sched_rt_bandwidth(&period, &runtime);\n', '    if (!(call_off & 4)) mutex_lock(&rt_mutex);\n    sched_rt_bandwidth(&period, &runtime);\n    call_wait(2000);\n')
s = within(s, 'static int sysctl_sched_store(', '    mutex_unlock(&rt_mutex);\n', '    if (!(call_off & 4)) mutex_unlock(&rt_mutex);\n')
s = within(s, 'static int32_t procfs_oom_write(', '    mutex_lock(&oom_adj_mutex);\n', '    if (!(call_off & 8)) mutex_lock(&oom_adj_mutex);\n')
s = within(s, 'static int32_t procfs_oom_write(', '    mutex_unlock(&oom_adj_mutex);\n', '    if (!(call_off & 8)) mutex_unlock(&oom_adj_mutex);\n')
save('fs/procfs.c', s)

s = load('mm/pressure.c')
s = within(s, 'int mem_oom_adjust(', '    oom_set_adjustment(p->tg, value, privileged);\n    list =', '    if (!privileged) call_wait(5000);\n    oom_set_adjustment(p->tg, value, privileged);\n    list =')
save('mm/pressure.c', s)

s = load('fs/sysfs.c')
s = one(s, '    mutex_lock(&uevent_mutex);\n', '    if (!(call_off & 16)) mutex_lock(&uevent_mutex);\n')
s = one(s, '    if (!m.full) {\n        uevent_seqnum++;\n', '    call_wait(300);\n    if (!m.full) {\n        uevent_seqnum++;\n')
s = one(s, '    mutex_unlock(&uevent_mutex);\n', '    if (!(call_off & 16)) mutex_unlock(&uevent_mutex);\n')
save('fs/sysfs.c', s)

s = load('fs/vfs.c')
s = one(s, '            call_rcu(&m->rcu, mount_memory_free);\n', '            if (call_off) m->source_dev = 0x6b6b6b6b;\n            call_rcu(&m->rcu, mount_memory_free);\n')
save('fs/vfs.c', s)

s = load('usb/core.c')
s = within(s, 'static const struct usb_device_state *device_read(', '    mutex_lock(&device_mutex[index]);\n', '    if (!(call_off & 32)) mutex_lock(&device_mutex[index]);\n')
s = within(s, 'static void device_read_end(', '    mutex_unlock(&device_mutex[index]);\n', '    if (!(call_off & 32)) mutex_unlock(&device_mutex[index]);\n')
s = within(s, 'static void row_fill(', '    row->bus = bus_of(d) + 1;\n', '    call_wait(20000);\n    row->bus = bus_of(d) + 1;\n')
s = one(s, '        free_kernel_frame(devices[i]);\n', '        if (call_off) k_memset(devices[i], 0x6b, sizeof(*devices[i]));\n        free_kernel_frame(devices[i]);\n')
save('usb/core.c', s)
