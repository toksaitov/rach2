# shmoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of virtio-gpu's shared-memory transport: 1 the lock of the copies of
# the two blocks, 2 the reference of a report and of a detach, 4 the look, under
# the lock of the driver's interrupts, at whether they are on before an event is
# passed on. With any, and with 1024, which leaves nothing out, the windows they close
# are wider, and a freed record of the transport's or of the card's is filled with a
# pattern, which the reader of either looks for.
import sys
T = sys.argv[1] + '/rach2/sys/'
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]
def words(s, text, after='\n#include "../lib/kerrno.h"'):
    i = s.index('\n', s.index(after) + 1) + 1
    return s[:i] + text + s[i:]
p = 'virtio/shmem.c'
s = open(T + p).read()
s = words(s, '''
#include "../cmdline.h"
#include "../udelay.h"
unsigned int shm_off;
static void shm_wait(unsigned int n) { if (shm_off) k_udelay(n); }
''')
i = s.index('/** The transport\'s record of the device `d`. */')
s = s[:i] + '''static uint32_t state_take(struct spinlock *l) { return shm_off & 1 ? 0 : spin_lock_irqsave(l); }
static void state_give(struct spinlock *l, uint32_t flags) { if (!(shm_off & 1)) spin_unlock_irqrestore(l, flags); }

''' + s[i:].replace('spin_lock_irqsave(&vs->state_lock)', 'state_take(&vs->state_lock)').replace('spin_unlock_irqrestore(&vs->state_lock, flags)', 'state_give(&vs->state_lock, flags)')
s = within(s, 'static void vshm_epoch(', '    k_memset(&vs->dev, 0, sizeof(vs->dev));\n', '')
s = within(s, 'static void vshm_epoch(', '    vs->doorbells = 0;\n', '    shm_wait(100);\n    k_memset(&vs->dev, 0, sizeof(vs->dev));\n    vs->doorbells = 0;\n')
s = within(s, 'static struct vshm *vshm_hold(', '        ref_get(&vs->refs);\n    }\n    spin_unlock_irqrestore(&vshm_lock, flags);\n', '        if (!(shm_off & 2)) ref_get(&vs->refs);\n    }\n    spin_unlock_irqrestore(&vshm_lock, flags);\n    shm_wait(300);\n')
s = within(s, 'static int32_t vshm_detach(', '    vs_put(&vs->vdev);\n', '    if (!(shm_off & 2)) vs_put(&vs->vdev);\n')
s = within(s, 'static int32_t vshm_ioctl(', '            vs_put(&vs->vdev);\n', '            if (!(shm_off & 2)) vs_put(&vs->vdev);\n')
s = within(s, 'static void vshm_free(struct vshm *vs)\n{', '    kfree(vs);\n', '    if (shm_off) k_memset(vs, 0x6b, sizeof(*vs));\n    kfree(vs);\n')
i = s.index('static void vshm_event(struct vshm *vs)\n'); i = s.rindex('/**', 0, i)
s = s[:i] + '''static void event_late(struct vshm *vs)
{
    void (*changed)(struct virtio_dev *) = vs->vdev.config_changed;
    shm_wait(20000);
    if (changed) changed(&vs->vdev);
}

''' + s[i:]
s = one(s, '        vshm_event(vs);\n', '        if (shm_off & 4) event_late(vs); else vshm_event(vs);\n')
s = within(s, 'int32_t vgpu_shm_start(void)\n{', '    if (!vshm_ready) {\n', '    shm_off = kcmdline_has("off=1") ? 1 : kcmdline_has("off=2") ? 2 : kcmdline_has("off=4") ? 4 : kcmdline_has("off=1024") ? 1024 : 0;\n    if (!vshm_ready) {\n')
open(T + p, 'w').write(s)
p = 'drm/virtio_gpu.c'
s = open(T + p).read()
s = words(s, '\nextern unsigned int shm_off;\nvoid k_panic(const char *why) __attribute__((noreturn));\n')
s = within(s, 'static void vgpu_release(', '    kfree(vg);\n', '    if (shm_off) k_memset(vg, 0x6b, sizeof(*vg));\n    kfree(vg);\n')
s = within(s, 'static void vgpu_config_changed(', '    (void)arch_atomic_xchg(', '    if (shm_off && *(const uint32_t *)(const void *)&vg->vdev == 0x6b6b6b6bu) k_panic("an event for a card that has gone");\n    (void)arch_atomic_xchg(')
open(T + p, 'w').write(s)
