"""asleep.py: hold the flusher and an unmount's last look, for asleep.c.

Run it at the top of a clean checkout, build the kernel, and take the edit out
again with `git checkout rach2`, which drops any other change there too. No
branch takes it. With the word vt=syncfs on
the kernel's line a sync asks the server of a fuseblk mount for SYNCFS too, as
Linux's does and ours does of virtiofs alone. With vt=flusher the first pass of
the flusher over a volume out of every view stays there for 3 s. With vt=mark
an unmount that has waited its second sleeps for 0.6 s more before it says that
it waits no longer.
"""
p = 'rach2/sys/fs/vfs.c'
s = open(p).read()

def once(a, b, start=0):
    global s
    i = s.index(a, start)
    assert start or s.count(a) == 1, (s.count(a), a)
    s = s[:i] + b + s[i + len(a):]

once('static wait_queue_t unmounts_wq;', '''static wait_queue_t unmounts_wq;
#include "../cmdline.h"
static wait_queue_t vt_wq;
static int vt_held;
static int vt_over(void *arg) { return kernel_ticks >= *(const uint64_t *)arg; }
static void vt_sleep(uint32_t ms)
{
    uint64_t end = kernel_ticks + TICK_HZ * ms / 1000;

    while (!vt_over(&end)) {
        current_proc->wakeup_tick = end;
        (void)wq_wait_event_nointr(&vt_wq, vt_over, &end);
        current_proc->wakeup_tick = 0;
    }
}
''')
i = s.index('\nvoid vfs_writeback_all(')
j = s.index('        if (!m) {\n', i)
j = s.index('        }\n', j) + len('        }\n')
s = s[:j] + '''        if (vfs_mount_unseen(m) && !vt_held && kcmdline_has("vt=flusher")) {
            vt_held = 1;
            vt_sleep(3000);
        }
''' + s[j:]
i = s.index('\nstatic void reap_waiting(void)\n{')
once('        if (kernel_ticks >= end) {\n', '''        if (kernel_ticks >= end) {
            if (kcmdline_has("vt=mark")) {
                vt_sleep(600);
            }
''', i)
open(p, 'w').write(s)

p = 'rach2/sys/fs/fuse/mount.c'
s = open(p).read()
once('#include "../../proc/ns.h"\n', '#include "../../proc/ns.h"\n#include "../../cmdline.h"\n')
once('    fs->destroy = dev != NULL;\n',
     '    fs->destroy = dev != NULL;\n    fs->sync_fs = dev != NULL && kcmdline_has("vt=syncfs");\n')
open(p, 'w').write(s)
