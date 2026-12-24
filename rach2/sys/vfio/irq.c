/*
 * irq.c: a vfio-pci device's interrupts into its owner's eventfds, as
 * Linux's vfio_pci_intrs.c gives them: the line, masked by Interrupt
 * Disable at each interrupt until the owner unmasks it; MSI; MSI-X entry
 * by entry, each through its remapping entry when the host remaps; and the
 * error and request eventfds, which this kernel never signals. What an owner
 * sets up is under the device's `igate`, and what the line's handler changes
 * under its `irqlock` (vfio.h), as Linux has them.
 */

#include "vfio.h"

#include "../arch/arch.h"
#include "../io/eventfd.h"
#include "../irq.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"

#define CMD_MEMORY  0x0002u
#define STATUS_INTX 0x0008u /* the line is asserted */

/** The device's function. */
#define DEV(d) (d)->pci.bus, (d)->pci.device, (d)->pci.function

/* The interrupt each message vector VFIO took is for, or NULL. */
static struct vfio_irq *vector_irq[256];

/* An unmask eventfd's hook, which unmasks the line when the owner writes
 * the eventfd, Linux's virqfd for INTx. */
struct unmask_hook {
    struct eventfd_hook h; /* first, so that the hook is the record */
    struct vfio_device *d;
};

/** The interrupts the device has of the kind `index`, as Linux's
 * vfio_pci_get_irq_count counts them. */
uint32_t vfio_irq_count(const struct vfio_device *d, uint32_t index)
{
    switch (index) {
    case VFIO_PCI_INTX_IRQ_INDEX:
        return d->intx_ok ? 1u : 0u;
    case VFIO_PCI_MSI_IRQ_INDEX:
        if (d->msi_cap == 0) {
            return 0;
        }
        return 1u << ((d->vmsi[2] >> 1) & 0x7u);
    case VFIO_PCI_MSIX_IRQ_INDEX:
        return d->msix_cap != 0 ? d->msix_entries : 0u;
    case VFIO_PCI_ERR_IRQ_INDEX:
        return d->pcie_cap != 0 ? 1u : 0u;
    case VFIO_PCI_REQ_IRQ_INDEX:
        return 1;
    default:
        return 0;
    }
}

/** The eventfd descriptor `i` of a SET_IRQS's data. */
static int32_t fd_at(const uint8_t *data, uint32_t i)
{
    int32_t fd;

    k_memcpy(&fd, data + 4 * i, sizeof(fd));
    return fd;
}

/** Write the command word for the line's state now, under `irqlock`. */
static void intx_apply(struct vfio_device *d)
{
    uint16_t cmd = pci_read_config16(DEV(d), PCI_COMMAND);

    pci_write_config16(DEV(d), PCI_COMMAND, vfio_config_command(d, cmd));
}

/** Make `type`, VFIO_PCI_*_IRQ_INDEX or -1, the kind of interrupt `d` has, with
 * the line masked by VFIO when `masked`, and write the command word for it.
 * Under `igate`. */
static void type_set(struct vfio_device *d, int type, int masked)
{
    uint32_t flags = spin_lock_irqsave(&d->irqlock);

    d->irq_type = type;
    d->intx_masked = masked;
    intx_apply(d);
    spin_unlock_irqrestore(&d->irqlock, flags);
}

/** Mask the line unless it is masked or not the device's interrupt, under
 * `igate`. */
static void intx_mask(struct vfio_device *d)
{
    uint32_t flags = spin_lock_irqsave(&d->irqlock);

    if (d->irq_type == VFIO_PCI_INTX_IRQ_INDEX && !d->intx_masked) {
        d->intx_masked = 1;
        intx_apply(d);
    }
    spin_unlock_irqrestore(&d->irqlock, flags);
}

/** Notify the owner of an INTx interrupt without feeding it back to this
 * device's unmask hook when both roles name the same counter; nothing while
 * the owner's Interrupt Disable is set, as Linux's vfio_send_intx_eventfd
 * with virq_disabled. Under `igate`, or from the line's handler, for which an
 * eventfd and a hook taken out stay until it has returned (`line_sync`); the
 * signal is made without `irqlock`, as Linux's. */
static void intx_notify(const struct vfio_device *d)
{
    struct eventfd *ev = d->intx.trigger;

    if (ev != NULL && !d->vcmd_intx) {
        eventfd_signal_except(ev, d->unmask_hook);
    }
}

/** Wait until no handler of `d`'s line that began before the call runs, as
 * Linux's synchronize_irq. */
static void line_sync(const struct vfio_device *d)
{
    isr_vector_sync(IRQ_VECTOR(d->pci.irq));
}

/** A message's interrupt: its eventfd's signal, under the eventfd's own lock
 * and without the big lock (ISR_UNLOCKED), as Linux's vfio_msihandler. The
 * interrupt's record, and an eventfd taken out of it, stay until this has
 * returned (`trigger_set`, `vector_drop`). */
static void msi_isr(isr_params_t *params)
{
    struct vfio_irq *q = vector_irq[params->vector & 0xFFu];
    struct eventfd *ev = q != NULL ? q->trigger : NULL;

    if (ev != NULL) {
        eventfd_signal(ev);
    }
}

/**
 * A platform line's interrupt: each device of VFIO's on the line whose
 * line is asserted and not masked is masked by Interrupt Disable and its
 * eventfd signalled, as Linux's vfio_intx_handler with
 * pci_check_and_mask_intx. The owner unmasks it once it has served it. It
 * runs without the big lock (ISR_UNLOCKED), the test and the mask in one hold
 * of the device's `irqlock`.
 */
static void intx_isr(isr_params_t *params)
{
    unsigned int line = (unsigned int)params->vector - IRQ_VECTOR(0);
    uint32_t flags;
    int i, asserted;

    for (i = 0; i < vfio_ndevices; i++) {
        struct vfio_device *d = &vfio_devices[i];

        if (d->irq_type != VFIO_PCI_INTX_IRQ_INDEX || d->pci.irq != line) {
            continue;
        }
        flags = spin_lock_irqsave(&d->irqlock);
        asserted = d->irq_type == VFIO_PCI_INTX_IRQ_INDEX && !d->intx_masked && !d->power_low &&
                   !d->resetting && (pci_read_config16(DEV(d), PCI_STATUS) & STATUS_INTX) != 0;
        if (asserted) {
            d->intx_masked = 1;
            intx_apply(d);
        }
        spin_unlock_irqrestore(&d->irqlock, flags);
        if (asserted) {
            intx_notify(d);
        }
    }
}

/** Unmask the line, unless the device still asserts it: then it stays
 * masked and the eventfd is signalled again, as Linux's
 * __vfio_pci_intx_unmask. Nothing while the owner's Interrupt Disable is
 * set, which keeps the mask until it is clear. Under `igate`. */
static void intx_unmask(struct vfio_device *d)
{
    uint32_t flags = spin_lock_irqsave(&d->irqlock);
    int again = 0;

    if (d->irq_type == VFIO_PCI_INTX_IRQ_INDEX && d->intx_masked && !d->vcmd_intx) {
        again = (pci_read_config16(DEV(d), PCI_STATUS) & STATUS_INTX) != 0;
        if (!again) {
            d->intx_masked = 0;
            intx_apply(d);
        }
    }
    spin_unlock_irqrestore(&d->irqlock, flags);
    if (again) {
        intx_notify(d);
    }
}

/** Queue an unmask under the eventfd's spinlock and take the counter. The
 * work (`vfio_irq_unmask_work`) signals outside that lock. */
static int unmask_signal(struct eventfd_hook *h)
{
    struct vfio_device *d = ((struct unmask_hook *)h)->d;

    if (arch_atomic_xchg(&d->unmask_pending, 1) == 0) {
        (void)work_queue(work_shared, &d->unmask_work);
    }
    return 1;
}

/** Serve the unmask request of an eventfd, as the thread of Linux's virqfd
 * does, unless the eventfd was dropped since (`unmask_drop`). */
void vfio_irq_unmask_work(struct work *work)
{
    struct vfio_device *d =
        (struct vfio_device *)(void *)((char *)work - offsetof(struct vfio_device, unmask_work));

    mutex_lock(&d->igate);
    if (arch_atomic_xchg(&d->unmask_pending, 0)) {
        intx_unmask(d);
    }
    mutex_unlock(&d->igate);
}

/** Drop the unmask eventfd, if any, and a request of it not yet served, under
 * `igate`. */
static void unmask_drop(struct vfio_device *d)
{
    struct eventfd_hook *hook = d->unmask_hook;

    if (d->intx_unmask == NULL) {
        return;
    }
    (void)eventfd_hook_remove(d->intx_unmask, hook, NULL);
    (void)arch_atomic_xchg(&d->unmask_pending, 0);
    eventfd_put(d->intx_unmask);
    d->intx_unmask = NULL;
    d->unmask_hook = NULL;
    line_sync(d);
    kfree(hook);
}

/** Make the eventfd `fd` the line's unmask eventfd, or with -1 drop it. */
static int32_t unmask_set(struct vfio_device *d, int32_t fd)
{
    struct unmask_hook *u;
    struct eventfd *ev;
    int32_t err = 0;

    unmask_drop(d);
    if (fd < 0) {
        return 0;
    }
    ev = eventfd_get(fd, &err);
    if (ev == NULL) {
        return err;
    }
    u = (struct unmask_hook *)kzalloc(sizeof(*u));
    if (u == NULL) {
        eventfd_put(ev);
        return -ENOMEM;
    }
    u->h.signal = unmask_signal;
    u->d = d;
    d->intx_unmask = ev;
    d->unmask_hook = &u->h;
    if (eventfd_hook_add(ev, &u->h) == 1) {
        (void)unmask_signal(&u->h);
    }
    return 0;
}

/** Replace the eventfd `*slot` by the one of `fd`, or with -1 by none.
 * Publish the new target before dropping the one an ISR could see: `vector`
 * is the vector, a message's or the line's, whose handler reads the slot,
 * which is waited for before the old one goes, or -1 for a slot no handler
 * reads. Under `igate`. */
static int32_t trigger_set(struct eventfd **slot, int32_t fd, int vector)
{
    struct eventfd *ev = NULL;
    struct eventfd *old = *slot;
    int32_t err = 0;

    if (fd >= 0) {
        ev = eventfd_get(fd, &err);
        if (ev == NULL) {
            return err;
        }
    }
    *slot = ev;
    if (old != NULL) {
        if (vector >= 0) {
            isr_vector_sync(vector);
        }
        eventfd_put(old);
    }
    return 0;
}

/** Stop the line: Interrupt Disable on and its eventfds dropped. */
static void intx_disable(struct vfio_device *d)
{
    type_set(d, -1, 0);
    unmask_drop(d);
    (void)trigger_set(&d->intx.trigger, -1, IRQ_VECTOR(d->pci.irq));
}

/** Take the line with the eventfd `fd`: 0 or the errno. The handler is never
 * taken off the line, since a line's chain keeps its handlers, and passes over
 * a line that no device of VFIO's has now; a second registration of it changes
 * nothing. */
static int32_t intx_enable(struct vfio_device *d, int32_t fd)
{
    int32_t r = trigger_set(&d->intx.trigger, fd, -1);
    uint32_t flags;

    if (r != 0) {
        return r;
    }
    register_isr_handler((uint8_t)IRQ_VECTOR(d->pci.irq), intx_isr, "vfio-intx");
    isr_register_flags((uint8_t)IRQ_VECTOR(d->pci.irq), intx_isr, ISR_UNLOCKED);
    flags = spin_lock_irqsave(&d->irqlock);
    d->irq_type = VFIO_PCI_INTX_IRQ_INDEX;
    d->intx_masked = d->vcmd_intx != 0; /* as Linux's vfio_intx_enable */
    intx_apply(d);
    spin_unlock_irqrestore(&d->irqlock, flags);
    return 0;
}

/**
 * The owner wrote its Interrupt Disable bit, `off`, as Linux's
 * vfio_basic_config_write: newly set, the line is masked until the bit is
 * clear again; newly clear, it is unmasked, or signalled again while the
 * device still asserts it. It takes `igate`, as Linux's vfio_pci_intx_mask and
 * vfio_pci_intx_unmask do.
 */
void vfio_irq_intx_owner(struct vfio_device *d, uint16_t off)
{
    uint32_t flags;
    uint16_t was;

    mutex_lock(&d->igate);
    flags = spin_lock_irqsave(&d->irqlock);
    was = d->vcmd_intx;
    d->vcmd_intx = off;
    intx_apply(d);
    spin_unlock_irqrestore(&d->irqlock, flags);
    if (off && !was) {
        intx_mask(d);
    } else if (!off && was) {
        intx_unmask(d);
    }
    mutex_unlock(&d->igate);
}

/** Give back the vector of the interrupt `q`, whose message the caller has
 * turned off, once a message sent before then has signalled its eventfd
 * (`isr_vector_sync`), as Linux's free_irq; then drop the eventfd. */
static void vector_drop(struct vfio_irq *q)
{
    if (q->vector >= 0) {
        isr_vector_sync(q->vector);
        vector_irq[q->vector] = NULL;
        isr_free_vector(q->vector);
    }
    q->vector = -1;
    (void)trigger_set(&q->trigger, -1, -1);
}

/** Turn memory decoding on, for a write of the MSI-X table: the command
 * word as it was, for `memory_restore`. `memory_lock` is held to write from
 * before the call to after that one. */
static uint16_t memory_force(struct vfio_device *d)
{
    return vfio_command_change(d, 0, CMD_MEMORY);
}

/** Turn memory decoding off again if it was in `cmd`, which `memory_force`
 * returned. */
static void memory_restore(struct vfio_device *d, uint16_t cmd)
{
    if (!(cmd & CMD_MEMORY)) {
        (void)vfio_command_change(d, CMD_MEMORY, 0);
    }
}

/** The MSI-X table's kernel address while MSI-X is on. */
static uintptr_t msix_table(const struct vfio_device *d)
{
    return d->msix_win.va + (d->msix_offset & 0xFFFu);
}

/** Stop the messages: each entry masked and its vector given back, MSI or
 * MSI-X off, the table's window unmapped. */
static void msi_disable(struct vfio_device *d)
{
    unsigned int i;
    uint16_t cmd;

    down_write(&d->memory_lock);
    cmd = memory_force(d);
    if (d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX) {
        pci_msix_disable(&d->pci);
    } else {
        pci_msi_disable(&d->pci);
    }
    memory_restore(d, cmd);
    up_write(&d->memory_lock);
    for (i = 0; i < d->nmsi; i++) {
        vector_drop(&d->msi[i]);
    }
    kfree(d->msi);
    d->msi = NULL;
    d->nmsi = 0;
    pci_bar_unmap(&d->msix_win);
    type_set(d, -1, 0);
}

/** Program entry or message `i` with its vector, as the hardware needs it
 * now. 0, or -EINVAL when the device takes no more. */
static int msi_program(struct vfio_device *d, unsigned int i)
{
    struct vfio_irq *q = &d->msi[i];

    if (d->irq_type == VFIO_PCI_MSI_IRQ_INDEX) {
        return pci_msi_enable(&d->pci, (uint8_t)q->vector) == 0 ? 0 : -EINVAL;
    }
    return pci_msix_entry_set(&d->pci, msix_table(d), i, (uint8_t)q->vector) == 0 ? 0 : -EINVAL;
}

/** Point message or entry `i` at the eventfd `fd`, with a vector of its
 * own, or with -1 mask it and give its vector back. */
static int32_t msi_set_vector(struct vfio_device *d, unsigned int i, int32_t fd)
{
    struct vfio_irq *q = &d->msi[i];
    int32_t r;
    int v;

    if (fd < 0) {
        if (d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX) {
            pci_msix_entry_clear(&d->pci, i);
        } else if (q->vector >= 0) {
            pci_msi_disable(&d->pci);
        }
        vector_drop(q);
        return 0;
    }
    r = trigger_set(&q->trigger, fd, q->vector);
    if (r != 0 || q->vector >= 0) {
        return r;
    }
    v = isr_alloc_vector();
    if (v < 0) {
        (void)trigger_set(&q->trigger, -1, -1);
        return -ENOSPC;
    }
    q->vector = v;
    vector_irq[v] = q;
    register_isr_handler((uint8_t)v, msi_isr,
                         d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX ? "vfio-msix" : "vfio-msi");
    isr_register_flags((uint8_t)v, msi_isr, ISR_UNLOCKED);
    r = msi_program(d, i);
    if (r != 0) {
        vector_drop(q);
    }
    return r;
}

/** Turn on MSI, or MSI-X with its table mapped and held masked, with room
 * for every interrupt of the kind and none yet given a vector. -EINVAL for
 * MSI-X whose table is not whole in a claimed memory BAR, as Linux's
 * msix_map_region refuses a table in a BAR without an address. */
static int32_t msi_enable(struct vfio_device *d, int msix)
{
    unsigned int n = msix ? d->msix_entries : 1u, i;
    uint32_t off = d->msix_offset & ~0xFFFu;
    uint32_t len = ((d->msix_offset & 0xFFFu) + d->msix_entries * 16u + 0xFFFu) & ~0xFFFu;

    if (msix && (d->msix_bar < 0 || d->msix_bar > 5 || d->bar_io[d->msix_bar] ||
                 d->bar_size[d->msix_bar] == 0 ||
                 (uint64_t)d->msix_offset + d->msix_size > d->bar_size[d->msix_bar])) {
        return -EINVAL;
    }
    d->msi = (struct vfio_irq *)kzalloc(n * sizeof(d->msi[0]));
    if (d->msi == NULL) {
        return -ENOMEM;
    }
    for (i = 0; i < n; i++) {
        d->msi[i].vdev = d;
        d->msi[i].index = i;
        d->msi[i].vector = -1;
    }
    d->nmsi = n;
    type_set(d, msix ? VFIO_PCI_MSIX_IRQ_INDEX : VFIO_PCI_MSI_IRQ_INDEX, 0);
    if (msix) {
        d->msix_win.bar_size = d->bar_size[d->msix_bar];
        if (pci_bar_map(&d->pci, d->msix_bar, off, len, PTE_NOCACHE, &d->msix_win) == 0 ||
            pci_msix_hold(&d->pci) != 0) {
            msi_disable(d);
            return -EINVAL;
        }
    }
    return 0;
}

/** The eventfds `fds` for interrupts [start, start + count) of a kind on,
 * with `memory_lock` held to write for the table, as Linux's
 * vfio_pci_memory_lock_and_enable. */
static int32_t msi_set_block(struct vfio_device *d, uint32_t start, uint32_t count,
                             const uint8_t *fds)
{
    uint16_t cmd;
    int32_t r = 0;
    uint32_t i;

    down_write(&d->memory_lock);
    cmd = memory_force(d);

    for (i = 0; i < count && r == 0; i++) {
        r = msi_set_vector(d, start + i, fd_at(fds, i));
    }
    if (d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX) {
        pci_msix_unmask(&d->pci);
    }
    memory_restore(d, cmd);
    up_write(&d->memory_lock);
    return r;
}

/**
 * The TRIGGER action of MSI and MSI-X, as Linux's vfio_pci_set_msi_trigger:
 * no data and no count turns the kind off; eventfds turn it on if it is
 * not, and set the range's; no data or true signals the range's eventfds.
 * MSI of more than one message is answered 1, the messages there are,
 * since a remapped message is one vector, as Linux answers a short
 * allocation.
 */
static int32_t msi_trigger(struct vfio_device *d, const struct vfio_irq_set *h, const uint8_t *data)
{
    int msix = h->index == VFIO_PCI_MSIX_IRQ_INDEX;
    uint32_t i;
    int32_t r;

    if (d->irq_type == (int)h->index && h->count == 0 && (h->flags & VFIO_IRQ_SET_DATA_NONE)) {
        msi_disable(d);
        return 0;
    }
    if (d->irq_type != (int)h->index && d->irq_type != -1) {
        return -EINVAL;
    }
    if (h->flags & VFIO_IRQ_SET_DATA_EVENTFD) {
        if (d->irq_type != (int)h->index) {
            if (!msix && h->start + h->count > 1) {
                return 1;
            }
            r = msi_enable(d, msix);
            if (r != 0) {
                return r;
            }
            r = msi_set_block(d, h->start, h->count, data);
            if (r != 0) {
                msi_disable(d);
            }
            return r;
        }
        return msi_set_block(d, h->start, h->count, data);
    }
    if (d->irq_type != (int)h->index) {
        return -EINVAL;
    }
    for (i = h->start; i < h->start + h->count; i++) {
        int on = (h->flags & VFIO_IRQ_SET_DATA_NONE) || data[i - h->start];

        if (on && d->msi[i].trigger != NULL) {
            eventfd_signal(d->msi[i].trigger);
        }
    }
    return 0;
}

/** The line's MASK and UNMASK actions, as Linux's vfio_pci_set_intx_mask
 * and _unmask. */
static int32_t intx_mask_unmask(struct vfio_device *d, const struct vfio_irq_set *h,
                                const uint8_t *data, int unmask)
{
    int on;

    if (d->irq_type != VFIO_PCI_INTX_IRQ_INDEX || h->start != 0 || h->count != 1) {
        return -EINVAL;
    }
    on = (h->flags & VFIO_IRQ_SET_DATA_NONE) || ((h->flags & VFIO_IRQ_SET_DATA_BOOL) && data[0]);
    if (h->flags & VFIO_IRQ_SET_DATA_EVENTFD) {
        return unmask ? unmask_set(d, fd_at(data, 0)) : -ENOTTY;
    }
    if (on && unmask) {
        intx_unmask(d);
    } else if (on) {
        intx_mask(d);
    }
    return 0;
}

/** The line's TRIGGER action, as Linux's vfio_pci_set_intx_trigger. */
static int32_t intx_trigger(struct vfio_device *d, const struct vfio_irq_set *h,
                            const uint8_t *data)
{
    int is_intx = d->irq_type == VFIO_PCI_INTX_IRQ_INDEX;

    if (is_intx && h->count == 0 && (h->flags & VFIO_IRQ_SET_DATA_NONE)) {
        intx_disable(d);
        return 0;
    }
    if (!(is_intx || d->irq_type == -1) || h->start != 0 || h->count != 1) {
        return -EINVAL;
    }
    if (h->flags & VFIO_IRQ_SET_DATA_EVENTFD) {
        int32_t fd = fd_at(data, 0);

        if (is_intx) {
            return trigger_set(&d->intx.trigger, fd, IRQ_VECTOR(d->pci.irq));
        }
        return fd < 0 ? 0 : intx_enable(d, fd);
    }
    if (!is_intx) {
        return -EINVAL;
    }
    if ((h->flags & VFIO_IRQ_SET_DATA_NONE) || data[0]) {
        intx_notify(d);
    }
    return 0;
}

/** The TRIGGER action of the error and request eventfds, which hold one. */
static int32_t single_trigger(struct eventfd **slot, const struct vfio_irq_set *h,
                              const uint8_t *data)
{
    if (h->flags & VFIO_IRQ_SET_DATA_EVENTFD) {
        return h->count == 1 ? trigger_set(slot, fd_at(data, 0), -1) : -EINVAL;
    }
    if (h->count == 0 && (h->flags & VFIO_IRQ_SET_DATA_NONE)) {
        return trigger_set(slot, -1, -1);
    }
    if (h->count == 1 && *slot != NULL && ((h->flags & VFIO_IRQ_SET_DATA_NONE) || data[0])) {
        eventfd_signal(*slot);
    }
    return h->count <= 1 ? 0 : -EINVAL;
}

/** Do the action of `h` with its data. -ENOTTY for an action the kind does
 * not have. */
static int32_t irq_dispatch(struct vfio_device *d, const struct vfio_irq_set *h,
                            const uint8_t *data)
{
    uint32_t action = h->flags & VFIO_IRQ_SET_ACTION_TYPE_MASK;

    switch (h->index) {
    case VFIO_PCI_INTX_IRQ_INDEX:
        if (action == VFIO_IRQ_SET_ACTION_MASK || action == VFIO_IRQ_SET_ACTION_UNMASK) {
            return intx_mask_unmask(d, h, data, action == VFIO_IRQ_SET_ACTION_UNMASK);
        }
        return action == VFIO_IRQ_SET_ACTION_TRIGGER ? intx_trigger(d, h, data) : -ENOTTY;
    case VFIO_PCI_MSI_IRQ_INDEX:
    case VFIO_PCI_MSIX_IRQ_INDEX:
        return action == VFIO_IRQ_SET_ACTION_TRIGGER ? msi_trigger(d, h, data) : -ENOTTY;
    case VFIO_PCI_ERR_IRQ_INDEX:
        return action == VFIO_IRQ_SET_ACTION_TRIGGER ? single_trigger(&d->err_trigger, h, data)
                                                     : -ENOTTY;
    default:
        return action == VFIO_IRQ_SET_ACTION_TRIGGER ? single_trigger(&d->req_trigger, h, data)
                                                     : -ENOTTY;
    }
}

/**
 * VFIO_DEVICE_SET_IRQS: the header checked as Linux's
 * vfio_set_irqs_validate_and_prepare checks it, its data copied in, and
 * its action done under `igate`.
 */
int32_t vfio_irq_set(struct vfio_device *d, uintptr_t arg)
{
    struct vfio_irq_set h;
    uint32_t size, max;
    uint8_t *data = NULL;
    int32_t r;

    if (copy_from_user(&h, (const void __user *)arg, sizeof(h)) != 0) {
        return -EFAULT;
    }
    max = h.index < VFIO_PCI_NUM_IRQS ? vfio_irq_count(d, h.index) : 0;
    if (h.argsz < sizeof(h) || h.index >= VFIO_PCI_NUM_IRQS || h.start >= max ||
        h.count >= 0xFFFFFFFFu - h.start || h.start + h.count > max ||
        (h.flags & ~(VFIO_IRQ_SET_DATA_TYPE_MASK | VFIO_IRQ_SET_ACTION_TYPE_MASK)) != 0) {
        return -EINVAL;
    }
    switch (h.flags & VFIO_IRQ_SET_DATA_TYPE_MASK) {
    case VFIO_IRQ_SET_DATA_NONE:
        size = 0;
        break;
    case VFIO_IRQ_SET_DATA_BOOL:
        size = 1;
        break;
    case VFIO_IRQ_SET_DATA_EVENTFD:
        size = 4;
        break;
    default:
        return -EINVAL;
    }
    if (size != 0) {
        if (h.argsz - sizeof(h) < h.count * size) {
            return -EINVAL;
        }
        data = (uint8_t *)kmalloc(h.count * size);
        if (data == NULL) {
            return -ENOMEM;
        }
        if (copy_from_user(data, (const void __user *)(arg + sizeof(h)), h.count * size) != 0) {
            kfree(data);
            return -EFAULT;
        }
    }
    mutex_lock(&d->igate);
    r = irq_dispatch(d, &h, data);
    mutex_unlock(&d->igate);
    kfree(data);
    return r;
}

/** Stop every interrupt of the device and drop every eventfd, under `igate`:
 * at the device's release, before its reset. */
void vfio_irq_disable(struct vfio_device *d)
{
    mutex_lock(&d->igate);
    if (d->irq_type == VFIO_PCI_INTX_IRQ_INDEX) {
        intx_disable(d);
    } else if (d->irq_type == VFIO_PCI_MSI_IRQ_INDEX || d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX) {
        msi_disable(d);
    }
    (void)trigger_set(&d->err_trigger, -1, -1);
    (void)trigger_set(&d->req_trigger, -1, -1);
    mutex_unlock(&d->igate);
}

/** Program the interrupts again after a reset or D3hot, as Linux's
 * pci_restore_msi_state. The caller holds `igate` and, to write,
 * `memory_lock`. Each path writes the command word for the line's state now
 * (`vfio_command_change`), which the reset or the state put back undid. */
void vfio_irq_restore(struct vfio_device *d)
{
    uint16_t cmd;
    unsigned int i;
    int msix = d->irq_type == VFIO_PCI_MSIX_IRQ_INDEX;

    if (d->irq_type != VFIO_PCI_MSI_IRQ_INDEX && !msix) {
        (void)vfio_command_change(d, 0, 0);
        return;
    }
    cmd = memory_force(d);
    if (msix && pci_msix_hold(&d->pci) != 0) {
        klog(KLOG_WARN, "vfio", "reset: %s: MSI-X lost", d->name);
        memory_restore(d, cmd);
        return;
    }
    for (i = 0; i < d->nmsi; i++) {
        if (msix) {
            uintptr_t ctl = msix_table(d) + (uintptr_t)i * 16u + 12u;

            /* A reset loses the vector mask bits along with the messages. */
            mmio_write32(ctl, mmio_read32(ctl) | 1u);
        }
        if (d->msi[i].vector >= 0 && msi_program(d, i) != 0) {
            klog(KLOG_WARN, "vfio", "reset: %s: interrupt %u lost", d->name, i);
        }
    }
    if (msix) {
        pci_msix_unmask(&d->pci);
    }
    memory_restore(d, cmd);
}
