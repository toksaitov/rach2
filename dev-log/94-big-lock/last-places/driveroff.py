# driveroff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of virtiofs or of the drivers of PCI functions: 1 the one hold in
# which a mount looks for its share and claims it, 2 the look at a share that
# has gone, 4 a teardown's wait for the worker's turn, 8 the worker's hold on
# the share it is at, 16 the one hold that finds and takes an interrupt slot,
# 32 the lock of a bind, an unbind and a hot plug, 64 the mutex of a share.
# With any, and with 1024, which leaves nothing out, the windows they close are
# milliseconds wide, as the reads of the bus's registers around them take as
# long, a freed record is filled with a pattern, and a mount takes no big lock for
# the KRFFS of the first root, which the program has left.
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
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''#include "udelay.h"

unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) k_udelay(n); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {"off=1", "off=2", "off=4", "off=8", "off=16", "off=32", "off=64", "off=1024"};
    uint32_t i;

    for (i = 0; i < 8; i++) if (kcmdline_has(words[i])) call_off = i < 7 ? 1u << i : 1024;
''')
save('syscall.c', s)

s = load('fs/virtiofs/virtiofs.c')
s = within(s, 'static struct virtiofs *mount_begin(', '    if (*rc == 0) {\n', '''    if (call_off & 1) {
        spin_unlock_irqrestore(&devices_lock, flags);
        call_wait(4000);
        flags = spin_lock_irqsave(&devices_lock);
    }
    if (*rc == 0) {
''')
s = within(s, 'static int conn_begin(', '    mutex_lock(&v->mutex);\n    if (v->gone) {', '    call_wait(4000);\n    if (!(call_off & 64)) mutex_lock(&v->mutex);\n    if (v->gone && !(call_off & 2)) {')
s = within(s, 'static int conn_begin(', '        fuse_conn_limit_pages(fc, v->max_pages);\n', '        call_wait(2000);\n        fuse_conn_limit_pages(fc, v->max_pages);\n')
s = within(s, 'static int conn_begin(', '    mutex_unlock(&v->mutex);\n', '    if (!(call_off & 64)) mutex_unlock(&v->mutex);\n')
s = within(s, 'static void virtiofs_removed(', '    mutex_lock(&v->mutex);\n', '    if (!(call_off & 64)) mutex_lock(&v->mutex);\n')
s = within(s, 'static void virtiofs_removed(', '    mutex_unlock(&v->mutex);\n', '    if (!(call_off & 64)) mutex_unlock(&v->mutex);\n')
s = within(s, 'struct virtiofs *virtiofs_next(', '        next->refs++;\n', '        if (!(call_off & 8)) next->refs++;\n')
s = within(s, 'struct virtiofs *virtiofs_next(', '    if (v) {\n', '    if (v && !(call_off & 8)) {\n')
s = within(s, 'void virtiofs_put(', '        kfree(v);\n', '        if (call_off) k_memset(v, 0x6b, sizeof(*v));\n        kfree(v);\n')
save('fs/virtiofs/virtiofs.c', s)

s = load('fs/virtiofs/queue.c')
s = within(s, 'static void worker_main(', '                service(v);\n                turn_end(v);\n            }\n', '                call_wait(1000);\n                service(v);\n                turn_end(v);\n            }\n            call_wait((call_off & 8) ? 8000 : 100);\n')
s = within(s, 'void virtiofs_down(', '    (void)wq_wait_event_nointr(&v->idle, not_serving, v);\n', '    if (!(call_off & 4)) (void)wq_wait_event_nointr(&v->idle, not_serving, v);\n')
s = within(s, 'static int submit(', '    int rc = virtqueue_add(q->vq, r->sg, r->out_pages, r->in_pages, r);\n', '    int rc;\n\n    if (call_off & 4) call_wait(3000);\n    rc = virtqueue_add(q->vq, r->sg, r->out_pages, r->in_pages, r);\n')
save('fs/virtiofs/queue.c', s)

s = load('virtio/virtio_pci.c')
s = within(s, 'static int vp_slot_take(', '    if (k < VP_SLOTS) {\n', '''    if (call_off & 16) {
        spin_unlock_irqrestore(&vp_slots_lock, flags);
        call_wait(4000);
        flags = spin_lock_irqsave(&vp_slots_lock);
    }
    if (k < VP_SLOTS) {
''')
s = within(s, 'static void vp_let_go(', '        kfree(vp);\n', '        if (call_off) k_memset(vp, 0x6b, sizeof(*vp));\n        kfree(vp);\n')
s = within(s, 'static int vp_bind(', '    k = vp_probe_one(p, &vp);\n', '    call_wait(4000);\n    k = vp_probe_one(p, &vp);\n')
s = within(s, 'static void vp_unbind(', '    (void)virtio_reset(&vp->dev);\n', '    call_wait(4000);\n    (void)virtio_reset(&vp->dev);\n')
save('virtio/virtio_pci.c', s)

s = load('pci.c')
s = within(s, 'void pci_rescan_lock(', '    mutex_lock(&pci_rescan_mutex);\n', '    if (!(call_off & 32)) mutex_lock(&pci_rescan_mutex);\n')
s = within(s, 'void pci_rescan_unlock(', '    mutex_unlock(&pci_rescan_mutex);\n', '    if (!(call_off & 32)) mutex_unlock(&pci_rescan_mutex);\n')
save('pci.c', s)

s = load('acpi/pcihp.c')
s = within(s, 'static void pcihp_eject(', '    (void)pci_slot_remove(0, s->device);\n', '    call_wait(2000);\n    (void)pci_slot_remove(0, s->device);\n')
save('acpi/pcihp.c', s)

s = load('fs/vfs.c')
s = within(s, 'static int mounts_big(void)\n{', '    return *(const volatile uint32_t *)&krffs_mounts > 0;\n', '    return !call_off && *(const volatile uint32_t *)&krffs_mounts > 0;\n')
save('fs/vfs.c', s)
