# consoleoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of the virtio console: 1 the look at a port in the hold in which a
# transfer uses its queue, 2 the look at the port's life in a read, 4 the one
# look at the bytes and the host's end, 8 the mutex of a device's control queue,
# 16 a close's drop of what came before the next open, 32 the one hold in which
# an open looks and claims, 64 that of the last close and the device's removal,
# 128 that of a flush with the port it empties,
# 512 the thread's hold on the driver's mutex, 2048 the shutdown's, 4096 the reap
# before the host's end is recorded closed. With any, and with 1024, which leaves
# nothing out, the windows they close are milliseconds wide and a freed record
# is filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
BITS = [1, 2, 4, 8, 16, 32, 64, 128, 512, 1024, 2048, 4096]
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
    static const char *const words[] = {%s};
    static const unsigned int bits[] = {%s};
    uint32_t i;

    for (i = 0; i < %d; i++) if (kcmdline_has(words[i])) call_off = bits[i];
''' % (', '.join('"off=%d"' % b for b in BITS), ', '.join(map(str, BITS)), len(BITS)))
save('syscall.c', s)

s = load('virtio/virtqueue.c')
s = one(s, '#include "../lib/kerrno.h"\n', '#include "../lib/kerrno.h"\n#include "../lib/kstring.h"\n')
s = one(s, 'kfree(vq);\n', '{ if (call_off) k_memset(vq, 0x6b, sizeof(*vq)); kfree(vq); }\n', 2)
s = within(s, 'void virtio_interrupt_queues(', '        virtio_interrupt_queue(d->queues[i]);\n', '        virtio_interrupt_queue(d->queues[i]);\n        if (i == 2) call_wait((call_off & 4096) ? 4000 : (call_off & 1024) && d->nqueues > 12 ? 200 : 0);\n')
save('virtio/virtqueue.c', s)

s = load('virtio/virtio_console.c')
# 1
s = within(s, 'static int32_t vcon_vport_put(', '        (void)virtqueue_reap(p->txq);\n', '''        if (call_off & 1) {
            vcon_tx_leave(flags);
            call_wait(4000);
            if (!vcon_tx_enter(&flags)) return -EIO;
        } else if (n) {
            call_wait(300);
        }
        (void)virtqueue_reap(p->txq);
''')
# 2
s = within(s, 'static uint32_t vcon_rx_peek(', 'vcon_here(p, life) ?', '(call_off & 2) || vcon_here(p, life) ?')
s = within(s, 'static int vcon_rx_consume(', '= vcon_here(p, life);', '= (call_off & 2) || vcon_here(p, life);')
s = within(s, 'static int32_t vcon_rx_copy(', '        done += n;\n', '        done += n;\n        call_wait((call_off & 2) ? 6000 : 400);\n')
# 4
s = within(s, 'static unsigned int vcon_rx_look(', '''        is = (p->rx_n > 0 ? VCON_BYTES : 0) | (p->host_open ? VCON_HOST : 0);
''', '''        is = p->rx_n > 0 ? VCON_BYTES : 0;
        if (call_off & 4) {
            console_unlock(flags);
            call_wait(1500);
            flags = console_lock();
        }
        is |= p->host_open ? VCON_HOST : 0;
''')
# 8
s = one(s, 'mutex_lock(&p->dev->ctl_mutex);\n', 'if (!(call_off & 8)) mutex_lock(&p->dev->ctl_mutex);\n', s.count('mutex_lock(&p->dev->ctl_mutex);\n'))
s = one(s, 'mutex_unlock(&p->dev->ctl_mutex);\n', 'if (!(call_off & 8)) mutex_unlock(&p->dev->ctl_mutex);\n', s.count('mutex_unlock(&p->dev->ctl_mutex);\n'))
s = one(s, ' mutex_lock(&d->ctl_mutex);\n', ' if (!(call_off & 8)) mutex_lock(&d->ctl_mutex);\n', s.count(' mutex_lock(&d->ctl_mutex);\n'))
s = one(s, ' mutex_unlock(&d->ctl_mutex);\n', ' if (!(call_off & 8)) mutex_unlock(&d->ctl_mutex);\n', s.count(' mutex_unlock(&d->ctl_mutex);\n'))
s = within(s, 'static void vcon_ctl_owed(', '    side = vcon_guest_side(p);\n', '    side = vcon_guest_side(p);\n    if (!side) call_wait((call_off & 8) ? 4000 : 300);\n')
# 16
s = within(s, 'static void vcon_vport_close(', '        vcon_rx_drop(p);\n', '        if (!(call_off & 16)) vcon_rx_drop(p);\n')
s = within(s, 'static void vcon_vport_close(', '    e->priv = NULL;\n', '    if (call_off & 16) { call_wait(4000); vcon_rx_drop(p); }\n    e->priv = NULL;\n')
# 32
s = within(s, 'static int32_t vcon_vport_open(', 'if (!(call_off & 8)) mutex_lock', 'if (!(call_off & (8 | 32))) mutex_lock')
s = within(s, 'static int32_t vcon_vport_open(', 'if (!(call_off & 8)) mutex_unlock', 'if (!(call_off & (8 | 32))) mutex_unlock')
s = within(s, 'static int32_t vcon_vport_open(', '        h->p = p;\n', '''        if (call_off & 32) {
            vcon_state_unlock(irq);
            call_wait(3000);
            irq = vcon_state_lock();
        } else {
            call_wait(300);
        }
        h->p = p;
''')
# 64
s = within(s, 'static void vcon_vport_close(', '    last = --d->opens == 0 && !d->vdev;\n    spin_unlock_irqrestore(&vcon_tx_lock, flags);\n', '''    last = --d->opens == 0;
    if (call_off & 64) {
        spin_unlock_irqrestore(&vcon_tx_lock, flags);
        call_wait(6000);
        last = last && !d->vdev;
        call_wait(10000);
    } else {
        last = last && !d->vdev;
        spin_unlock_irqrestore(&vcon_tx_lock, flags);
    }
''')
s = within(s, 'static void vcon_remove(', '    d->vdev = 0;\n    last = d->opens == 0;\n    spin_unlock_irqrestore(&vcon_tx_lock, flags);\n', '''    d->vdev = 0;
    if (call_off & 64) {
        spin_unlock_irqrestore(&vcon_tx_lock, flags);
        call_wait(6000);
        last = d->opens == 0;
        call_wait(10000);
    } else {
        last = d->opens == 0;
        spin_unlock_irqrestore(&vcon_tx_lock, flags);
    }
''')
s = within(s, 'static void vcon_free(', '    kfree(d->port);\n', '    if (call_off) k_memset(d->port, 0x6b, d->nports * sizeof(*d->port));\n    kfree(d->port);\n')
s = within(s, 'static void vcon_free(', '    kfree(d);\n', '    if (call_off) k_memset(d, 0x6b, sizeof(*d));\n    kfree(d);\n')
# 128
s = within(s, 'static void vcon_rx_discard(void)\n{', '    uint32_t flags = console_lock();\n', '''    uint32_t flags;
    struct vcon_port *in = vcon_in;

    if (call_off & 128) {
        call_wait(40000);
        if (in) vcon_rx_drop(in);
        return;
    }
    flags = console_lock();
''')
# 512
s = within(s, 'static void vcon_thread(', '        mutex_lock(&vcon_mutex);\n', '        if (!(call_off & 512)) mutex_lock(&vcon_mutex);\n')
s = within(s, 'static void vcon_thread(', '        mutex_unlock(&vcon_mutex);\n', '        if (!(call_off & 512)) mutex_unlock(&vcon_mutex);\n')
s = within(s, 'static void vcon_hvc_pump(', '            p->hold_n = pty_kernel_take(p->tty, p->hold, VCON_HOLD);\n', '            call_wait((call_off & 512) ? 3000 : 50);\n            p->hold_n = pty_kernel_take(p->tty, p->hold, VCON_HOLD);\n')
# 2048
s = within(s, 'void virtio_console_park(', '    mutex_lock(&vcon_mutex);\n', '    if (!(call_off & 2048)) mutex_lock(&vcon_mutex);\n')
s = within(s, 'static void vcon_remove(', '    vcon_free_pages(d);\n', '    vcon_free_pages(d);\n    call_wait((call_off & 2048) ? 200000 : 1000);\n')
s = within(s, 'void virtio_console_shutdown(', '        if (virtio_halt(d->vdev) == 0) {\n', '        call_wait(250000);\n        if (virtio_halt(d->vdev) == 0) {\n')
# 4096
s = within(s, 'static void vcon_ctl_message(', '        vcon_rx_reap(p->rxq);\n', '        if (!(call_off & 4096)) vcon_rx_reap(p->rxq);\n')
save('virtio/virtio_console.c', s)
