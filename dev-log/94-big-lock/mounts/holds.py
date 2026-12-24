"""holds.py: hold two unmounts of one disk and the flusher, for ../mounts.md.

Run it at the top of a clean checkout of 445258f5e or later, build the kernel,
and take the edit out again with `git checkout rach2`. No branch takes it. With
the word vt=order on the kernel's line the unmount of a bind mount waits 1.5 s
before it takes the mount from view, as for a look-up that reads a slow disk,
and the first pass of the flusher over a volume out of every view stays there
for 3 s. With the argument `early` the volume is noted when `umount` has found
the mount, as c8403d599 did.
"""
import sys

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
s = s[:j] + '''        if (vfs_mount_unseen(m) && !vt_held && kcmdline_has("vt=order")) {
            vt_held = 1;
            vt_sleep(3000);
        }
''' + s[j:]
i = s.index('\nstatic int unmount_drained(')
once('    while ((w.on = unmount_shut(m, spread)) != NULL) {', '''    if (m->bind_of && kcmdline_has("vt=order")) {
        vfs_tree_unlock();
        vt_sleep(1500);
        vfs_tree_lock();
    }
    while ((w.on = unmount_shut(m, spread)) != NULL) {''', i)
if sys.argv[1:] == ['early']:
    once('    if (nr) {\n        volume_note(m, nr);\n', '    if (nr) {\n')
    once('            rc = unmount_mount(m, nr);\n',
         '            volume_note(m, nr);\n            rc = unmount_mount(m, nr);\n')
open(p, 'w').write(s)
