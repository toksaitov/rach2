/*
 * pci.c: the descriptor of a device given to vfio-pci, as Linux's
 * vfio_pci_core.c gives it: its regions at index << 40, read and written
 * through pread and pwrite and its memory BARs mapped as device memory;
 * its information, interrupts and reset through ioctls; and its state put
 * back, by a reset, once the last descriptor and mapping are gone.
 */

#include "vfio.h"

#include "../fs/fd.h"
#include "../fs/file.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/mm.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../mm/vm.h"

#define CMD_IO       0x0001u
#define CMD_MEMORY   0x0002u
#define CMD_MASTER   0x0004u
#define CMD_INTX_OFF 0x0400u

#define PM_CAPS          2       /* the power management capability's PMC word */
#define PM_D1_SUPPORT    0x0200u /* its bits: the states it offers */
#define PM_D2_SUPPORT    0x0400u
#define PM_CTRL          4       /* the capability's control word */
#define PM_NO_SOFT_RESET 0x0008u /* its bit: the state survives D3hot */

#define PAGE           0x1000u
#define REGION_OFFSET  ((1ull << VFIO_PCI_OFFSET_SHIFT) - 1)
#define REGION_PGOFF   ((1u << VFIO_PCI_PGOFF_SHIFT) - 1)
#define SHADOW_ROM     0xC0000u /* the firmware's copy of the VGA ROM */
#define SHADOW_ROM_LEN 0x20000u
#define BOUNCE         256u /* the bytes a read or write moves at a time */

/** The device's function. */
#define DEV(d) (d)->pci.bus, (d)->pci.device, (d)->pci.function

/** read of a device's descriptor, at its position. */
static int32_t device_read(fd_entry_t *e, char __user *buf, uint32_t count);
/** write of a device's descriptor, at its position. */
static int32_t device_write(fd_entry_t *e, const char __user *buf, uint32_t count);
static int32_t device_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg);
static void device_close(fd_entry_t *e);
static int32_t device_mmap(fd_entry_t *e, struct vma *vma);
static int64_t device_llseek(fd_entry_t *e, int64_t offset, int whence);
static void device_release(struct vfio_device *d);

static const struct file_ops device_ops = {device_read,  device_write, NULL,          device_ioctl,
                                           device_close, device_mmap,  device_llseek, 0};

int vfio_device_file_is_valid(const struct fd_entry *e)
{
    return e && e->type == FD_TYPE_ANON && e->ops == &device_ops && e->priv;
}

/**
 * Drop a reference to `d`; the last releases the device, before its
 * group may leave its container, so that the reset runs with the device
 * still in its domain. The locks are Linux's of vfio_df_group_close, the
 * group's and then the opens'. An open may have come in while this waited for
 * them, so whether the reference is the last is settled again under them, in
 * one step with its drop. No other comes to a device whose last one this
 * holds, since a mapping is made through a descriptor, which has one of its
 * own.
 */
static void device_put(struct vfio_device *d)
{
    struct vfio_group *g = &vfio_groups[d->group];

    if (ref_put_unless_last(&d->refs)) {
        return;
    }
    mutex_lock(&g->lock);
    mutex_lock(&d->open_lock);
    if (!ref_put_unless_last(&d->refs)) {
        device_release(d);
        g->dev_open--;
        vfio_count(VFIO_COUNT_DEVICES, -1);
        (void)ref_put(&d->refs);
    }
    mutex_unlock(&d->open_lock);
    vfio_group_drop(g);
    mutex_unlock(&g->lock);
    mm_reap();
}

void vfio_device_put_work(struct work *work)
{
    device_put(
        (struct vfio_device *)(void *)((char *)work - offsetof(struct vfio_device, put_work)));
}

/**
 * Take the pages of every BAR from each mapping of them, in one walk of the
 * spaces that map them, as Linux's vfio_pci_zap_bars unmaps BAR 0 to the ROM
 * in one unmap_mapping_range (drivers/vfio/pci/vfio_pci_core.c:1641-1649).
 * The caller holds `memory_lock` to write from before the call until the BARs
 * have stopped answering, as Linux's
 * vfio_pci_zap_and_down_write_memory_lock: a fault that asks for a page
 * meanwhile waits for it in `bar_page` and finds the BAR as the change left
 * it, and one that had its page before maps nothing after the walk
 * (`paging_zap_spaces`).
 */
void vfio_device_zap(struct vfio_device *d)
{
    paging_zap_spaces(&d->spaces, d, 0, 6u << VFIO_PCI_PGOFF_SHIFT);
}

/** Set `*flag`, `d`'s `power_low` or `resetting`, to `on`: once back, the
 * line's handler either has ended or sees it. */
static void line_flag(struct vfio_device *d, int *flag, int on)
{
    uint32_t flags = spin_lock_irqsave(&d->irqlock);

    *flag = on;
    spin_unlock_irqrestore(&d->irqlock, flags);
}

/** Whether `d` offers the power state `state`: D0 and D3hot always, D1
 * and D2 when its capability's PMC says so, as Linux's d1_support and
 * d2_support. */
static int pm_supports(const struct vfio_device *d, int state)
{
    uint8_t pm = pci_find_capability(DEV(d), PCI_CAP_ID_PM);
    uint16_t pmc = pm != 0 ? pci_read_config16(DEV(d), (uint8_t)(pm + PM_CAPS)) : 0;

    return (state != PCI_D1 || (pmc & PM_D1_SUPPORT)) && (state != PCI_D2 || (pmc & PM_D2_SUPPORT));
}

/** Wait out a change from the power state `from` to `to`, as PCI PM 1.2
 * asks and Linux's pci_set_low_power_state and pci_power_up wait: 10 ms to
 * or from D3hot, which sleeps, 200 us to or from D2. */
static void pm_settle(int from, int to)
{
    if (from == PCI_D3HOT || to == PCI_D3HOT) {
        vfio_hw_msleep(PCI_PM_D3HOT_WAIT);
    } else if (from == PCI_D2 || to == PCI_D2) {
        vfio_hw_udelay(PCI_PM_D2_DELAY);
    }
}

/**
 * Put `d` in the power state `state`, PCI_D0 to PCI_D3HOT, as Linux's
 * vfio_pci_set_power_state with vfio_lock_and_set_power_state. A low state
 * is entered only from a shallower one and only when the function offers
 * it, as Linux's pci_set_low_power_state; D0 is entered from any. On the
 * way to D3hot the BARs' pages are taken from every mapping, and a function
 * that loses its state there (`pm_restore`) has it kept. After the wait the
 * change needs, the state is read back, and it alone says whether the BARs
 * are reached (`power_low`) and whether the kept state is still owed: a
 * function that refused D3hot lost nothing, and one that came back to D0
 * from D3hot has that state and its interrupts written back, or else the
 * BARs the bus's walk gave it, as Linux's pci_restore_bars. The line's
 * handler passes over the function until its state is back. Nothing for a
 * function without a power management capability. `igate` and `memory_lock`,
 * to write, are held across the change and its wait.
 */
static void power_set(struct vfio_device *d, int state)
{
    int now = pci_power_state(&d->pci), got, i;

    if (now < 0) {
        return;
    }
    if (now == state) {
        if (state == PCI_D3HOT && !d->power_low) {
            vfio_device_zap(d); /* it went there without VFIO */
            line_flag(d, &d->power_low, 1);
        } else if (state != PCI_D3HOT) {
            line_flag(d, &d->power_low, 0); /* a reset brought it back without VFIO */
        }
        return;
    }
    if (state != PCI_D0 && (state < now || !pm_supports(d, state))) {
        return;
    }
    if (state == PCI_D3HOT) {
        vfio_device_zap(d);
        line_flag(d, &d->power_low, 1);
        if (d->pm_restore) {
            pci_save_state(&d->pci, &d->pm_saved);
            d->pm_saved_ok = 1;
        }
    }
    (void)pci_set_power_state(&d->pci, state);
    pm_settle(now, state);
    got = pci_power_state(&d->pci);
    if (got != state) {
        klog(KLOG_WARN, "vfio", "power: %s: refused D%d, in D%d", d->name, state, got);
    }
    if (state == PCI_D3HOT && got != PCI_D3HOT) {
        d->pm_saved_ok = 0;
    }
    if (now != PCI_D3HOT || got != PCI_D0) {
        line_flag(d, &d->power_low, got == PCI_D3HOT);
        return;
    }
    if (d->pm_saved_ok) {
        pci_restore_state(&d->pci, &d->pm_saved);
    } else {
        for (i = 0; i < 6; i++) {
            pci_write_config32(DEV(d), (uint8_t)(0x10 + 4 * i), d->pci.bar[i]);
        }
    }
    line_flag(d, &d->power_low, 0);
    if (d->pm_saved_ok) {
        vfio_irq_restore(d);
        d->pm_saved_ok = 0;
    }
}

/** `power_set` with the locks it needs, as Linux's
 * vfio_lock_and_set_power_state. */
void vfio_device_power(struct vfio_device *d, int state)
{
    mutex_lock(&d->igate);
    down_write(&d->memory_lock);
    power_set(d, state);
    up_write(&d->memory_lock);
    mutex_unlock(&d->igate);
}

/** Whether `d` loses its state in D3hot: a power management capability
 * whose No_Soft_Reset is clear, as Linux's vfio_pci_probe_power_state. */
static int pm_loses_state(const struct vfio_device *d)
{
    uint8_t pm = pci_find_capability(DEV(d), PCI_CAP_ID_PM);

    return pm != 0 && pm <= 0xF8u &&
           !(pci_read_config16(DEV(d), (uint8_t)(pm + PM_CTRL)) & PM_NO_SOFT_RESET);
}

/**
 * Whether every memory BAR of `d` is claimed (`pci_resource_claimable`), as
 * Linux's pci_enable_resources requires before it turns memory decoding
 * on, so that the function never answers for addresses the host or
 * another device has. 0, or -EINVAL with a record of the first that is not.
 */
static int bars_claimed(struct vfio_device *d)
{
    struct pci_resource r;
    int i, claim;

    for (i = 0; i < 6; i++) {
        pci_resource(DEV(d), i, &r);
        if (!(r.flags & PCI_IORESOURCE_MEM)) {
            continue;
        }
        claim = pci_resource_claimable(DEV(d), i);
        if (claim != 0) {
            klog(KLOG_WARN, "vfio", "open: %s: memory BAR %d at 0x%lx not claimed: %d", d->name, i,
                 (unsigned long)r.start, claim);
            return -EINVAL;
        }
    }
    return 0;
}

/**
 * Read the BARs: their addresses, sizes and kinds. A BAR is exposed only
 * once it is claimed (`pci_resource_claimable`), as Linux's vfio-pci
 * reaches a BAR only through pci_request_selected_regions; every memory
 * BAR is, since the open refuses a function with one that is not
 * (`bars_claimed`). An I/O BAR without an address, out of range or over
 * another's decodes nothing VFIO gives, and its size is 0. An I/O BAR's
 * size is the one the bus's walk found, as Linux's pci_resource_len gives
 * it; one that is not claimed keeps the function's I/O decoding off
 * (`io_off`), since the function would answer for host ports.
 */
static void bars_init(struct vfio_device *d)
{
    struct pci_resource r;
    int i, claim;

    d->io_off = 0;
    for (i = 0; i < 6; i++) {
        uint32_t v = pci_read_config32(DEV(d), (uint8_t)(0x10 + 4 * i));

        d->bar_io[i] = (v & 1u) != 0;
        pci_resource(DEV(d), i, &r);
        claim = pci_resource_claimable(DEV(d), i);
        if (claim != 0) {
            d->bar_size[i] = 0;
            if (r.flags != 0) {
                klog(KLOG_WARN, "vfio", "open: %s: BAR %d at 0x%lx not claimed: %d", d->name, i,
                     (unsigned long)r.start, claim);
            }
            d->io_off |= d->bar_io[i] && r.flags != 0;
        } else if (d->bar_io[i]) {
            d->bar_size[i] = r.end - r.start + 1u;
        } else {
            d->bar_size[i] = pci_bar_size64(&d->pci, i);
        }
        d->bar_phys[i] = d->bar_io[i] ? (v & ~3u) : pci_bar_address64(&d->pci, i);
        if (!d->bar_io[i] && (v & 0x6u) == 0x4u && i < 5) {
            i++;
            d->bar_io[i] = 0;
            d->bar_size[i] = 0;
            d->bar_phys[i] = 0;
        }
    }
}

/** Find the ROM: the ROM BAR's when the device has one with an address,
 * else for the boot display the firmware's shadow at 0xC0000, as Linux's
 * pci_map_rom takes it. */
static void rom_init(struct vfio_device *d)
{
    uint32_t v = pci_read_config32(DEV(d), 0x30), size;

    d->rom_size = 0;
    d->rom_shadow = 0;
    pci_write_config32(DEV(d), 0x30, 0xFFFFF800u);
    size = pci_read_config32(DEV(d), 0x30) & 0xFFFFF800u;
    pci_write_config32(DEV(d), 0x30, v);
    if (size != 0 && (v & 0xFFFFF800u) != 0) {
        d->rom_size = ~size + 1u;
        d->rom_phys = v & 0xFFFFF800u;
    } else if (d->pci.class_code == 0x03 && d->pci.subclass == 0x00 &&
               (pci_read_config16(DEV(d), PCI_COMMAND) & CMD_IO)) {
        d->rom_size = SHADOW_ROM_LEN;
        d->rom_phys = SHADOW_ROM;
        d->rom_shadow = 1;
    }
}

/** Whether the device masks its line by Interrupt Disable, PCI 2.3's
 * bit, which Linux's pci_intx_mask_supported tries; the line must be
 * routed and the pin set. */
static int intx_mask_supported(const struct vfio_device *d)
{
    uint16_t cmd = pci_read_config16(DEV(d), PCI_COMMAND), now;

    if (pci_read_config8(DEV(d), 0x3D) == 0 || d->pci.irq == 0 || d->pci.irq >= 0xF0) {
        return 0;
    }
    pci_write_config16(DEV(d), PCI_COMMAND, (uint16_t)(cmd ^ CMD_INTX_OFF));
    now = pci_read_config16(DEV(d), PCI_COMMAND);
    pci_write_config16(DEV(d), PCI_COMMAND, cmd);
    return ((now ^ cmd) & CMD_INTX_OFF) != 0;
}

/**
 * Make `d` ready for its first descriptor, as Linux's vfio_pci_core_enable:
 * put it in D0, refuse it while a memory BAR is not claimed, reset it when
 * it can be, keep its state for the release, read its BARs, ROM,
 * capabilities and MSI-X table, and for an Intel display its OpRegion;
 * then decoding on and the line off until the owner takes it. 0; -EINVAL
 * for a memory BAR not claimed, before the reset; or the OpRegion's error.
 * Under `open_lock`, before anything but the power's change can reach what it
 * sets.
 */
static int device_enable(struct vfio_device *d)
{
    uint8_t bar;
    uint32_t off, entries;
    int r;

    d->pm_restore = pm_loses_state(d);
    d->pm_saved_ok = 0;
    d->power_low = 0;
    vfio_device_power(d, PCI_D0);
    r = bars_claimed(d);
    if (r != 0) {
        return r;
    }
    d->reset_method = pci_reset_method(&d->pci);
    d->reset_works =
        d->reset_method != PCI_RESET_NONE && pci_reset_function(&d->pci, vfio_hw_msleep) == 0;
    pci_save_state(&d->pci, &d->saved);
    bars_init(d);
    rom_init(d);
    d->intx_ok = intx_mask_supported(d);
    d->irq_type = -1;
    d->intx_masked = 0;
    d->msix_entries = 0;
    if (pci_msix_table(&d->pci, &bar, &off, &entries) == 0) {
        d->msix_bar = bar;
        d->msix_offset = off;
        d->msix_entries = entries;
        d->msix_size = entries * 16u;
    }
    k_memset(&d->igd, 0, sizeof(d->igd));
    if (d->pci.vendor_id == 0x8086 && d->pci.class_code == 0x03) {
        r = vfio_igd_init(d);
        if (r != 0 && r != -ENODEV) {
            klog(KLOG_WARN, "vfio", "open: %s: OpRegion: %d", d->name, r);
            return r;
        }
    }
    vfio_config_init(d);
    d->cfg_size =
        (d->pcie_cap != 0 && pci_read_config32_ext(DEV(d), 0x100) != 0xFFFFFFFFu) ? 4096u : 256u;
    (void)vfio_command_change(d, 0, CMD_MEMORY | CMD_IO);
    return 0;
}

/**
 * Release `d` once nothing holds it, as Linux's vfio_pci_core_disable:
 * D0 first, as the owner may have left it in D3hot; every interrupt off,
 * bus mastering off, a reset when one worked at the open, and the state
 * kept then written back; then the identity and the header read back to
 * see the device came back as it was. Under the group's lock, which keeps the
 * group in its container, and `open_lock`.
 */
static void device_release(struct vfio_device *d)
{
    struct pci_saved_state now;
    int r = 0, i, bad = 0;

    vfio_container_audit(vfio_groups[d->group].container, d->name);
    vfio_device_power(d, PCI_D0);
    vfio_irq_disable(d);
    (void)vfio_command_change(d, CMD_MASTER, 0); /* and the line off, no longer its interrupt */
    if (d->reset_works) {
        r = pci_reset_function(&d->pci, vfio_hw_msleep);
    }
    pci_restore_state(&d->pci, &d->saved);
    pci_save_state(&d->pci, &now);
    for (i = 0; i < 16; i++) {
        bad += i != 1 && now.header[i] != d->saved.header[i];
    }
    if (r != 0 || bad != 0) {
        klog(KLOG_WARN, "vfio", "release: %s: reset %d, %d registers differ", d->name, r, bad);
    }
    vfio_igd_free(d);
    paging_spaces_free(&d->spaces);
}

/** A descriptor of the caller's on `d`, which `device_enable` makes ready when
 * it is the first, as Linux's vfio_df_open: the descriptor or the errno. Under
 * the group's lock and `open_lock`. */
static int32_t device_open_locked(struct vfio_device *d)
{
    int first = d->refs == 0;
    int32_t fd = first ? device_enable(d) : 0;

    if (fd != 0) {
        return fd;
    }
    ref_get(&d->refs);
    fd = vfio_hw_fd_new(&device_ops, d);
    if (fd < 0) {
        if (first) {
            device_release(d);
        }
        (void)ref_put(&d->refs);
    } else if (first) {
        vfio_groups[d->group].dev_open++;
        vfio_count(VFIO_COUNT_DEVICES, 1);
    }
    return fd;
}

/** A descriptor on `d` for the caller, `d` made ready if it is the first:
 * the descriptor, -ENODEV for a function vfio-pci does not have, -EINVAL while
 * its group is in no container whose IOMMU is set, or the errno. The
 * container's word is read without its lock: once set, it stays while the
 * group is in it. */
int32_t vfio_device_open_fd(struct vfio_device *d)
{
    struct vfio_group *g = &vfio_groups[d->group];
    int32_t fd;

    mutex_lock(&g->lock);
    mutex_lock(&d->open_lock);
    if (!d->bound) {
        fd = -ENODEV;
    } else if (g->container == NULL || g->container->iommu_type == 0) {
        fd = -EINVAL;
    } else {
        fd = device_open_locked(d);
    }
    mutex_unlock(&d->open_lock);
    mutex_unlock(&g->lock);
    return fd;
}

/** The last close of a device's descriptor. */
static void device_close(fd_entry_t *e)
{
    struct vfio_device *d = (struct vfio_device *)e->priv;

    e->priv = NULL;
    if (d != NULL) {
        device_put(d);
    }
}

/** lseek of a device's descriptor: from the start or the position. */
static int64_t device_llseek(fd_entry_t *e, int64_t offset, int whence)
{
    int64_t at;

    if (whence == 0) {
        at = offset;
    } else if (whence == 1) {
        at = (int64_t)e->ofd->offset + offset;
    } else {
        return -EINVAL;
    }
    return at < 0 ? -EINVAL : at;
}

/* A transfer of a read or write: its kernel buffer, bytes and direction. */
struct xfer {
    uint8_t *buf;
    uint32_t len;
    int write;
};

/** Move the bytes of `x` between BAR `i`'s window `va`, its byte `at`, and
 * the buffer, in aligned accesses of 4, 2 and 1 bytes; the bytes of the
 * MSI-X table read as 0xFF and take no write, as Linux keeps them. */
static void mmio_rw(const struct vfio_device *d, int i, uintptr_t va, uint64_t at,
                    const struct xfer *io)
{
    uint8_t *buf = io->buf;
    uint32_t len = io->len, done = 0, n;
    int write = io->write;

    while (done < len) {
        uint64_t pos = at + done;
        uintptr_t a = va + done;
        volatile uint8_t *p = (volatile uint8_t *)a;
        int table = i == d->msix_bar && d->msix_entries != 0 && pos >= d->msix_offset &&
                    pos < (uint64_t)d->msix_offset + d->msix_size;

        n = (len - done >= 4 && (pos & 3u) == 0)   ? 4u
            : (len - done >= 2 && (pos & 1u) == 0) ? 2u
                                                   : 1u;
        if (table) {
            n = 1;
            if (!write) {
                buf[done] = 0xFF;
            }
        } else if (n == 4) {
            uint32_t v;

            if (write) {
                k_memcpy(&v, buf + done, 4);
                *(volatile uint32_t *)a = v;
            } else {
                v = *(volatile uint32_t *)a;
                k_memcpy(buf + done, &v, 4);
            }
        } else if (n == 2) {
            uint16_t v;

            if (write) {
                k_memcpy(&v, buf + done, 2);
                *(volatile uint16_t *)a = v;
            } else {
                v = *(volatile uint16_t *)a;
                k_memcpy(buf + done, &v, 2);
            }
        } else if (write) {
            *p = buf[done];
        } else {
            buf[done] = *p;
        }
        done += n;
    }
}

/** Whether the memory BARs of `d` answer: memory decoding on and the function
 * not in D3hot, as Linux's __vfio_pci_memory_enabled. Under `memory_lock`. */
static int memory_on(const struct vfio_device *d)
{
    return !d->power_low && (pci_read_config16(DEV(d), PCI_COMMAND) & CMD_MEMORY) != 0;
}

/** The port accesses of an I/O BAR, as `mmio_rw` makes them. */
static void port_rw(uint16_t port, uint8_t *buf, uint32_t len, int write)
{
    uint32_t done = 0;

    while (done < len) {
        uint16_t p = (uint16_t)(port + done);

        if (len - done >= 4 && (p & 3u) == 0) {
            uint32_t v;

            if (write) {
                k_memcpy(&v, buf + done, 4);
                pci_io_write32(p, v);
            } else {
                v = pci_io_read32(p);
                k_memcpy(buf + done, &v, 4);
            }
            done += 4;
        } else if (len - done >= 2 && (p & 1u) == 0) {
            uint16_t v;

            if (write) {
                k_memcpy(&v, buf + done, 2);
                pci_io_write16(p, v);
            } else {
                v = pci_io_read16(p);
                k_memcpy(buf + done, &v, 2);
            }
            done += 2;
        } else {
            if (write) {
                pci_io_write8(p, buf[done]);
            } else {
                buf[done] = pci_io_read8(p);
            }
            done += 1;
        }
    }
}

/** Read or write `len` bytes of BAR `i` at `at`, at most BOUNCE: the
 * bytes moved, -EINVAL past the BAR, -EIO for a memory BAR with memory
 * decoding off or in D3hot, which `memory_lock`, held to read, keeps as they
 * are until the access is made, as Linux's vfio_pci_core_do_io_rw. */
static int32_t bar_rw(struct vfio_device *d, int i, uint64_t at, uint8_t *buf, uint32_t len,
                      int write)
{
    struct pci_window w;
    struct xfer io;
    uint64_t base;
    uintptr_t va;
    int32_t r;

    if (d->bar_size[i] == 0 || at >= d->bar_size[i]) {
        return -EINVAL;
    }
    if (len > d->bar_size[i] - at) {
        len = (uint32_t)(d->bar_size[i] - at);
    }
    if (d->bar_io[i]) {
        port_rw((uint16_t)(d->bar_phys[i] + at), buf, len, write);
        return (int32_t)len;
    }
    k_memset(&w, 0, sizeof(w));
    w.bar_size = d->bar_size[i];
    base = at & ~(uint64_t)(PAGE - 1);
    io.buf = buf;
    io.len = len;
    io.write = write;
    down_read(&d->memory_lock);
    if (!memory_on(d)) {
        r = -EIO;
    } else if ((va = pci_bar_map(&d->pci, i, base,
                                 (size_t)((at - base + len + PAGE - 1) & ~(PAGE - 1)), PTE_NOCACHE,
                                 &w)) == 0) {
        r = -ENOMEM;
    } else {
        mmio_rw(d, i, va + (uintptr_t)(at - base), at, &io);
        pci_bar_unmap(&w);
        r = (int32_t)len;
    }
    up_read(&d->memory_lock);
    return r;
}

/** Read `len` bytes of the ROM at `at`, its decoding on meanwhile for a
 * ROM BAR, with `memory_lock` held to write, so that of two reads at once the
 * second does not take the first's decoding for the owner's. */
static int32_t rom_read(struct vfio_device *d, uint64_t at, uint8_t *buf, uint32_t len)
{
    uint32_t rom = 0, base, span;
    uint16_t cmd = 0;
    uintptr_t va;

    if (d->rom_size == 0 || at >= d->rom_size) {
        return -EINVAL;
    }
    if (len > d->rom_size - at) {
        len = (uint32_t)(d->rom_size - at);
    }
    if (!d->rom_shadow) {
        down_write(&d->memory_lock);
        rom = pci_read_config32(DEV(d), 0x30);
        pci_write_config32(DEV(d), 0x30, (uint32_t)d->rom_phys | 1u);
        cmd = vfio_command_change(d, 0, CMD_MEMORY);
    }
    base = (uint32_t)at & ~(PAGE - 1);
    span = ((uint32_t)at - base + len + PAGE - 1) & ~(PAGE - 1);
    va = vfio_hw_map(d->rom_phys + base, span);
    if (va != 0) {
        k_memcpy(buf, (const void *)(va + ((uint32_t)at - base)), len);
        vfio_hw_unmap(va, span);
    }
    if (!d->rom_shadow) {
        if (!(cmd & CMD_MEMORY)) {
            (void)vfio_command_change(d, CMD_MEMORY, 0);
        }
        pci_write_config32(DEV(d), 0x30, rom);
        up_write(&d->memory_lock);
    }
    return va != 0 ? (int32_t)len : -ENOMEM;
}

/** Move up to BOUNCE bytes of the region at `pos` through `buf`. */
static int32_t region_rw(struct vfio_device *d, uint64_t pos, uint8_t *buf, uint32_t len, int write)
{
    uint32_t index = (uint32_t)(pos >> VFIO_PCI_OFFSET_SHIFT);
    uint64_t at = pos & REGION_OFFSET;

    if (index <= VFIO_PCI_BAR5_REGION_INDEX) {
        return bar_rw(d, (int)index, at, buf, len, write);
    }
    if (index == VFIO_PCI_ROM_REGION_INDEX) {
        return write ? -EINVAL : rom_read(d, at, buf, len);
    }
    if (index == VFIO_PCI_CONFIG_REGION_INDEX) {
        return at >= d->cfg_size ? -EINVAL : vfio_config_rw(d, (uint32_t)at, buf, len, write);
    }
    if (index >= VFIO_IGD_OPREGION_INDEX && !write && at < 0xFFFFFFFFu) {
        return vfio_igd_read(d, index, (uint32_t)at, buf, len);
    }
    return -EINVAL;
}

/** A read or write of a device's descriptor at its position, which it
 * moves: the bytes moved, or the first error when none moved. The owner's
 * memory is copied with no lock held, since it may be a BAR's own mapping,
 * whose fault takes `memory_lock`. */
static int32_t device_rw(fd_entry_t *e, uint8_t __user *ubuf, uint32_t count, int write)
{
    struct vfio_device *d = (struct vfio_device *)e->priv;
    uint8_t buf[BOUNCE];
    uint32_t done = 0;
    int32_t n;

    while (done < count) {
        uint32_t len = count - done > BOUNCE ? BOUNCE : count - done;
        uint64_t pos = e->ofd->offset;

        if (write && copy_from_user(buf, ubuf + done, len) != 0) {
            n = -EFAULT;
        } else {
            n = region_rw(d, pos, buf, len, write);
        }
        if (n > 0 && !write && copy_to_user(ubuf + done, buf, (uint32_t)n) != 0) {
            n = -EFAULT;
        }
        if (n <= 0) {
            return done != 0 ? (int32_t)done : n;
        }
        e->ofd->offset = pos + (uint32_t)n;
        done += (uint32_t)n;
        if ((uint32_t)n < len) {
            break;
        }
    }
    return (int32_t)done;
}

/** read of a device's descriptor, at its position. */
static int32_t device_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return device_rw(e, (uint8_t __user *)buf, count, 0);
}

/** write of a device's descriptor, at its position. */
static int32_t device_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return device_rw(e, (uint8_t __force __user *)(__force uintptr_t)buf, count, 1);
}

/** The physical page `pgoff` of a mapping of a BAR, or -1 past the BAR's end
 * or while the BAR cannot be reached: memory decoding off or D3hot, asked under
 * `memory_lock`, so that a fault during a reset or a change of the power waits
 * for its end, as Linux's vfio_pci_mmap_huge_fault. */
static int bar_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    struct vfio_device *d = (struct vfio_device *)obj;
    uint32_t i = pgoff >> VFIO_PCI_PGOFF_SHIFT;
    uint64_t at = (uint64_t)(pgoff & REGION_PGOFF) * PAGE;
    int on;

    if (i > 5 || d->bar_size[i] == 0 || d->bar_io[i] || at >= d->bar_size[i]) {
        return -1;
    }
    down_read(&d->memory_lock);
    on = memory_on(d);
    up_read(&d->memory_lock);
    *phys = (uintptr_t)(d->bar_phys[i] + at);
    return on ? 0 : -1;
}

/** The last region of a mapping of a BAR went: drop the reference it held.
 * The device's last goes by a work, as Linux's fput hands the end of a file to
 * one: any fault or reclaim may release a region (`mm_reap`), of a thread that
 * holds a container's lock or a group's, which the device's release takes. */
static void bar_put(void *obj)
{
    struct vfio_device *d = (struct vfio_device *)obj;

    if (!ref_put_unless_last(&d->refs)) {
        (void)work_queue(work_shared, &d->put_work);
    }
}

/** The list of the spaces that may map a BAR of the device `obj`. */
static struct vm_spaces *bar_spaces(void *obj)
{
    return &((struct vfio_device *)obj)->spaces;
}

static const struct vm_device_ops bar_vm_ops = {bar_page, bar_put, NULL, 0, bar_spaces};

/** mmap of a memory BAR of a page or more, uncached; the mapping holds the
 * device. -EINVAL for another region or a range past the BAR. */
static int32_t device_mmap(fd_entry_t *e, struct vma *vma)
{
    struct vfio_device *d = (struct vfio_device *)e->priv;
    uint32_t i = vma->pgoff >> VFIO_PCI_PGOFF_SHIFT;
    uint64_t at = (uint64_t)(vma->pgoff & REGION_PGOFF) * PAGE;
    uint64_t len = vma->end - vma->start;
    int32_t r;

    if (i > 5 || d->bar_io[i] || d->bar_size[i] < PAGE ||
        at + len > ((d->bar_size[i] + PAGE - 1) & ~(uint64_t)(PAGE - 1))) {
        return -EINVAL;
    }
    ref_get(&d->refs);
    r = vm_device_map(vma, &bar_vm_ops, d, VM_PROT_UC);
    if (r != 0) {
        (void)ref_put(&d->refs); /* the caller's descriptor has another */
    }
    return r;
}

/** Add the capability `cap` of `len` bytes after the reply `ri`, as
 * Linux's vfio_info_add_capability: with too little room in its `argsz`,
 * `argsz` says the room needed. 0 or -EFAULT. */
static int32_t cap_put(uintptr_t arg, struct vfio_region_info *ri, const void *cap, uint32_t len)
{
    ri->flags |= VFIO_REGION_INFO_FLAG_CAPS;
    if (ri->argsz < sizeof(*ri) + len) {
        ri->argsz = (uint32_t)(sizeof(*ri) + len);
        return 0;
    }
    if (copy_to_user((void __user *)(arg + sizeof(*ri)), cap, len) != 0) {
        return -EFAULT;
    }
    ri->cap_offset = (uint32_t)sizeof(*ri);
    return 0;
}

/** The size and flags of the standard region `index`. -EINVAL for VGA,
 * which this kernel does not give, as Linux without VGA. */
static int32_t region_of(const struct vfio_device *d, uint32_t index, struct vfio_region_info *ri)
{
    ri->flags = 0;
    if (index <= VFIO_PCI_BAR5_REGION_INDEX) {
        ri->size = d->bar_size[index];
        if (ri->size != 0) {
            ri->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE;
            if (!d->bar_io[index] && ri->size >= PAGE) {
                ri->flags |= VFIO_REGION_INFO_FLAG_MMAP;
            }
        }
    } else if (index == VFIO_PCI_ROM_REGION_INDEX) {
        ri->size = d->rom_size;
        ri->flags = d->rom_size != 0 ? VFIO_REGION_INFO_FLAG_READ : 0;
    } else if (index == VFIO_PCI_CONFIG_REGION_INDEX) {
        ri->size = d->cfg_size;
        ri->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE;
    } else if (index >= VFIO_IGD_OPREGION_INDEX &&
               index < VFIO_IGD_OPREGION_INDEX + vfio_igd_regions(d)) {
        ri->size = vfio_igd_region_size(d, index);
        ri->flags = VFIO_REGION_INFO_FLAG_READ;
    } else {
        return -EINVAL;
    }
    return 0;
}

/** VFIO_DEVICE_GET_REGION_INFO, with the IGD's regions' type and the
 * MSI-X BAR's capability that it may be mapped whole. */
static int32_t get_region_info(struct vfio_device *d, uintptr_t arg)
{
    struct vfio_region_info ri;
    struct vfio_region_info_cap_type type;
    struct vfio_info_cap_header msix;
    int32_t err;

    if (copy_from_user(&ri, (const void __user *)arg, sizeof(ri)) != 0) {
        return -EFAULT;
    }
    if (ri.argsz < sizeof(ri)) {
        return -EINVAL;
    }
    err = region_of(d, ri.index, &ri);
    if (err != 0) {
        return err;
    }
    ri.offset = (uint64_t)ri.index << VFIO_PCI_OFFSET_SHIFT;
    ri.cap_offset = 0;
    if (ri.index >= VFIO_IGD_OPREGION_INDEX) {
        k_memset(&type, 0, sizeof(type));
        type.header.id = VFIO_REGION_INFO_CAP_TYPE;
        type.header.version = 1;
        type.type = VFIO_REGION_TYPE_PCI_VENDOR_TYPE | 0x8086u;
        type.subtype = VFIO_REGION_SUBTYPE_INTEL_IGD_OPREGION + ri.index - VFIO_IGD_OPREGION_INDEX;
        err = cap_put(arg, &ri, &type, sizeof(type));
    } else if (d->msix_entries != 0 && ri.index == (uint32_t)d->msix_bar) {
        k_memset(&msix, 0, sizeof(msix));
        msix.id = VFIO_REGION_INFO_CAP_MSIX_MAPPABLE;
        msix.version = 1;
        err = cap_put(arg, &ri, &msix, sizeof(msix));
    }
    if (err != 0) {
        return err;
    }
    return copy_to_user((void __user *)arg, &ri, sizeof(ri)) != 0 ? -EFAULT : 0;
}

/** VFIO_DEVICE_GET_INFO. */
static int32_t get_info(struct vfio_device *d, uintptr_t arg)
{
    struct vfio_device_info di;
    uint32_t minsz = offsetof(struct vfio_device_info, cap_offset);

    if (copy_from_user(&di, (const void __user *)arg, minsz) != 0) {
        return -EFAULT;
    }
    if (di.argsz < minsz) {
        return -EINVAL;
    }
    di.flags = VFIO_DEVICE_FLAGS_PCI | (d->reset_works ? VFIO_DEVICE_FLAGS_RESET : 0u);
    di.num_regions = VFIO_PCI_NUM_REGIONS + vfio_igd_regions(d);
    di.num_irqs = VFIO_PCI_NUM_IRQS;
    return copy_to_user((void __user *)arg, &di, minsz) != 0 ? -EFAULT : 0;
}

/** VFIO_DEVICE_GET_IRQ_INFO. */
static int32_t get_irq_info(struct vfio_device *d, uintptr_t arg)
{
    struct vfio_irq_info ii;

    if (copy_from_user(&ii, (const void __user *)arg, sizeof(ii)) != 0) {
        return -EFAULT;
    }
    if (ii.argsz < sizeof(ii) || ii.index >= VFIO_PCI_NUM_IRQS) {
        return -EINVAL;
    }
    ii.flags = VFIO_IRQ_INFO_EVENTFD;
    ii.count = vfio_irq_count(d, ii.index);
    if (ii.index == VFIO_PCI_INTX_IRQ_INDEX) {
        ii.flags |= VFIO_IRQ_INFO_MASKABLE | VFIO_IRQ_INFO_AUTOMASKED;
    } else if (ii.index != VFIO_PCI_MSIX_IRQ_INDEX) {
        ii.flags |= VFIO_IRQ_INFO_NORESIZE;
    }
    return copy_to_user((void __user *)arg, &ii, sizeof(ii)) != 0 ? -EFAULT : 0;
}

/** VFIO_DEVICE_RESET: the mappings' pages taken, the function put in D0
 * and reset with its state put back, and its interrupts programmed again,
 * as Linux's vfio_pci_ioctl_reset, with `memory_lock` held to write from
 * before the walk to the end, and `igate` for the interrupts. */
static int32_t device_reset(struct vfio_device *d)
{
    int r;

    if (!d->reset_works) {
        return -EINVAL;
    }
    mutex_lock(&d->igate);
    down_write(&d->memory_lock);
    vfio_device_zap(d);
    power_set(d, PCI_D0);
    line_flag(d, &d->resetting, 1);
    r = pci_reset_function(&d->pci, vfio_hw_msleep);
    line_flag(d, &d->resetting, 0);
    vfio_irq_restore(d);
    up_write(&d->memory_lock);
    mutex_unlock(&d->igate);
    return r;
}

/** The ioctls of a device. */
static int32_t device_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct vfio_device *d = (struct vfio_device *)e->priv;

    switch (request) {
    case VFIO_DEVICE_GET_INFO:
        return get_info(d, arg);
    case VFIO_DEVICE_GET_REGION_INFO:
        return get_region_info(d, arg);
    case VFIO_DEVICE_GET_IRQ_INFO:
        return get_irq_info(d, arg);
    case VFIO_DEVICE_SET_IRQS:
        return vfio_irq_set(d, arg);
    case VFIO_DEVICE_RESET:
        return device_reset(d);
    case VFIO_DEVICE_GET_PCI_HOT_RESET_INFO:
    case VFIO_DEVICE_PCI_HOT_RESET:
        return -ENODEV; /* no slot or bus reset, as on a root bus */
    default:
        return -ENOTTY;
    }
}
