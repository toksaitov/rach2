# diskoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of the virtio disks: 1 the work for a disk that is held at its
# removal, 2 the mutex over that work, 4 the shutdown's take of the mutex. 8 and
# 1024 leave nothing out. With any, the work lets go of a disk 25 ms after it
# read its holds, and with 4 and 8 a bind stands 200 ms before its disk counts as
# up.
import sys
T = sys.argv[1] + '/rach2/'
BITS = [1, 2, 4, 8, 1024]
def load(p):
    s = open(T + p).read()
    i = s.index('\n', (s.index if p == 'kernel.c' else s.rindex)('\n#include "') + 1) + 1
    return s if p == 'sys/syscall.c' else s[:i] + '\nextern unsigned int call_off;\nvoid call_wait(unsigned int n);\n' + s[i:]
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('sys/syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''#include "udelay.h"

unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) k_udelay(n); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {%s};
    static const unsigned int bits[] = {%s};
    uint32_t i;

    for (i = 0; i < %d; i++) if (kcmdline_has(words[i])) call_off = bits[i];
''' % (', '.join('"off=%d"' % b for b in BITS), ', '.join(map(str, BITS)), len(BITS)))
save('sys/syscall.c', s)

s = load('sys/block/virtio_blk.c')
s = within(s, 'static void vblk_removed(', '        (void)work_delay(', '        if (!(call_off & 1)) (void)work_delay(')
s = within(s, 'static void vblk_work_run(struct work *work)\n{', '    mutex_lock(&vblk_mutex);\n', '    if (!(call_off & 2)) mutex_lock(&vblk_mutex);\n')
s = within(s, 'static void vblk_work_run(struct work *work)\n{', '    mutex_unlock(&vblk_mutex);\n', '    if (!(call_off & 2)) mutex_unlock(&vblk_mutex);\n')
s = within(s, 'static int vblk_reclaim(', '        disk_release(d);\n', '        call_wait(vblk_late() ? 25000 : 100);\n        disk_release(d);\n')
s = one(s, 'static int vblk_reclaim(struct vblk *vb)\n{', 'static volatile int call_late;\nstatic int vblk_late(void) { int late = call_late; call_late = 0; return late; }\nstatic int vblk_reclaim(struct vblk *vb)\n{')
s = within(s, 'static void vblk_work_run(struct work *work)\n{', '            held += !vblk_reclaim(vb);\n', '            call_late = 1;\n            held += !vblk_reclaim(vb);\n            call_late = 0;\n')
s = within(s, 'static int32_t vblk_attach(', '    vb->up = 1;\n', '    if (call_off & 12) call_wait(200000);\n    vb->up = 1;\n')
save('sys/block/virtio_blk.c', s)
s = load('kernel.c')
s = within(s, 'void kernel_shutdown(int how)', '    virtio_blk_park();\n', '    if (!(call_off & 4)) virtio_blk_park();\n')
save('kernel.c', s)
