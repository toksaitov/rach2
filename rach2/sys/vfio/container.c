/*
 * container.c: the descriptor of /dev/vfio/vfio, VFIO's container, with
 * Linux's Type1 IOMMU driver behind it: the groups set in it share one
 * IOMMU domain, and MAP_DMA pins the caller's memory and maps it there at
 * the IOVA the caller chose.
 */

#include "vfio.h"

#include "../fs/fd.h"
#include "../fs/file.h"
#include "../iommu.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"
#include "../mm/vm.h"
#include "../mm/usercopy.h"

#define PAGE_4K 0x1000ull

/* The boot option that lets a container be set up on a host whose
 * interrupts are not remapped, Linux's bool module parameter of the same
 * name (drivers/vfio/vfio_iommu_type1.c, lines 46 to 48). */
#define UNSAFE_INTERRUPTS "vfio_iommu_type1.allow_unsafe_interrupts"

/* The most valid IOVA ranges GET_INFO reports. */
#define IOVA_RANGES_MAX 32

static int32_t container_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg);
static void container_close(fd_entry_t *e);

const struct file_ops vfio_container_ops = {NULL, NULL, NULL, container_ioctl, container_close,
                                            NULL, NULL, 0};

/** An open of /dev/vfio/vfio: a new container with no group and no IOMMU
 * driver set, the descriptor's object. */
int32_t vfio_container_open(struct devfs_node *node, struct fd_entry *e, int flags)
{
    struct vfio_container *c = (struct vfio_container *)kzalloc(sizeof(*c));

    (void)node;
    (void)flags;
    if (c == NULL) {
        return -ENOMEM;
    }
    c->refs = 1;
    mutex_init(&c->lock, "vfio_container");
    e->priv = c;
    return 0;
}

/** The devfn of the device `d`. */
static uint8_t devfn_of(const struct vfio_device *d)
{
    return (uint8_t)(d->pci.device << 3 | d->pci.function);
}

/** Take the devices of `g` back from the container's domain, under the
 * container's lock. */
static void group_detach_devices(struct vfio_container *c, struct vfio_group *g)
{
    int i;

    if (!g->attached) {
        return;
    }
    for (i = 0; i < g->ndev; i++) {
        const struct vfio_device *d = &vfio_devices[g->devs[i]];

        iommu_detach(c->domain, d->pci.bus, devfn_of(d));
    }
    g->attached = 0;
    vfio_count(VFIO_COUNT_GROUPS, -1);
}

/** Give every device of `g` to the container's domain, under the container's
 * lock: 0, or the first error of `iommu_attach` with none of them given. */
static int group_attach_devices(struct vfio_container *c, struct vfio_group *g)
{
    int i, j, r;

    for (i = 0; i < g->ndev; i++) {
        const struct vfio_device *d = &vfio_devices[g->devs[i]];

        r = iommu_attach(c->domain, d->pci.bus, devfn_of(d));
        if (r != 0) {
            for (j = 0; j < i; j++) {
                d = &vfio_devices[g->devs[j]];
                iommu_detach(c->domain, d->pci.bus, devfn_of(d));
            }
            klog(KLOG_WARN, "vfio", "attach: group %d: %d", g->id, r);
            return r;
        }
    }
    g->attached = 1;
    vfio_count(VFIO_COUNT_GROUPS, 1);
    return 0;
}

/** Mark the pages of `dma` taken back, and count them no more: 1, or 0 when
 * they were already. No page of it is mapped after that (`dma_map_pages`), so
 * whoever marked it unmaps its IOVA next. Any context. */
static int dma_take(struct vfio_dma *dma)
{
    uint32_t flags = spin_lock_irqsave(&dma->lock);
    int ram, taken = !dma->gone;

    dma->gone = 1;
    if (dma->counted) {
        dma->counted = 0;
        ram = (int)pin_ram_count(dma->pin);
        vfio_count(VFIO_COUNT_RAM, -ram);
        vfio_count(VFIO_COUNT_IO_PAGES, ram - (int)pin_count(dma->pin));
    }
    spin_unlock_irqrestore(&dma->lock, flags);
    return taken;
}

/** Remove the mapping `dma` from the domain and from `c`'s list, unpin
 * its pages and free it, under `c`'s lock, as Linux's Type1 holds iommu->lock
 * across its unpin. Does not sleep: a mapping file the pin held waits for
 * `mm_reap`, which the operation runs at its end, with no lock held. A call of
 * the memory manager's that takes the pages back meanwhile has ended when
 * `unpin` returns, so that the domain may go next. */
static void dma_remove(struct vfio_container *c, struct vfio_dma *dma)
{
    struct vfio_dma **pp;

    for (pp = &c->dmas; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == dma) {
            *pp = dma->next;
            break;
        }
    }
    if (dma_take(dma)) {
        (void)iommu_unmap(c->domain, dma->iova, dma->size);
    }
    unpin(dma->pin);
    c->ndma--;
    vfio_count(VFIO_COUNT_DMAS, -1);
    kfree(dma);
}

/** Drop the Type1 driver of `c`, as Linux's release of it: every mapping,
 * and the domain, which no device is in any longer. Under `c`'s lock. */
static void type1_release(struct vfio_container *c)
{
    while (c->dmas != NULL) {
        dma_remove(c, c->dmas);
    }
    if (c->domain != NULL) {
        iommu_domain_free(c->domain);
    }
    c->domain = NULL;
    c->iommu_type = 0;
}

/** Drop a reference to `c`, with its lock not held. The last frees it: the
 * driver went with the last group, whose reference was one. */
static void container_put(struct vfio_container *c)
{
    if (ref_put(&c->refs)) {
        kfree(c);
    }
}

/** Put `g` in `c`, whose descriptor the caller holds, its devices in the
 * domain if the driver is set, under `g`'s lock. 0, or the error of the
 * attach. */
int vfio_container_attach(struct vfio_container *c, struct vfio_group *g)
{
    int r;

    mutex_lock(&c->lock);
    r = c->iommu_type != 0 ? group_attach_devices(c, g) : 0;
    if (r == 0) {
        ref_get(&c->refs);
        g->container = c;
        g->next_in_container = c->groups;
        c->groups = g;
    }
    mutex_unlock(&c->lock);
    return r;
}

/** Take `g` out of its container, if it is in one, under `g`'s lock. The last
 * group out releases the driver, as on Linux, and frees a container whose
 * descriptor is closed. The caller runs `mm_reap` once it holds no lock, for
 * the mapped files the pins held. */
void vfio_container_detach(struct vfio_group *g)
{
    struct vfio_container *c = g->container;
    struct vfio_group **pp;

    if (c == NULL) {
        return;
    }
    mutex_lock(&c->lock);
    group_detach_devices(c, g);
    for (pp = &c->groups; *pp != NULL; pp = &(*pp)->next_in_container) {
        if (*pp == g) {
            *pp = g->next_in_container;
            break;
        }
    }
    g->container = NULL;
    g->next_in_container = NULL;
    if (c->groups == NULL) {
        type1_release(c);
    }
    mutex_unlock(&c->lock);
    container_put(c);
}

/** The last close of a container's descriptor; the groups in it keep it. */
static void container_close(fd_entry_t *e)
{
    struct vfio_container *c = (struct vfio_container *)e->priv;

    e->priv = NULL;
    if (c != NULL) {
        container_put(c);
    }
}

/** VFIO_CHECK_EXTENSION: 1 for what Type1 has, the two driver types and
 * UNMAP_ALL; 0 for the rest, cache coherence and UPDATE_VADDR among them. */
int vfio_container_check_extension(const struct vfio_container *c, uintptr_t ext)
{
    (void)c;
    switch (ext) {
    case VFIO_TYPE1_IOMMU:
    case VFIO_TYPE1v2_IOMMU:
    case VFIO_UNMAP_ALL:
        return 1;
    default:
        return 0;
    }
}

/**
 * VFIO_SET_IOMMU: set the Type1 driver, version 1 or 2, giving the devices of
 * every group in `c` to a new domain, under `c`'s lock. -EINVAL with no group
 * or another type, -EBUSY once set, -EPERM on a host without interrupt
 * remapping unless the boot line allows it, as Linux's
 * allow_unsafe_interrupts, -ENOMEM, or the attach's error.
 */
static int32_t set_iommu_locked(struct vfio_container *c, uintptr_t type)
{
    struct vfio_group *g, *h;
    int r;

    if (type != VFIO_TYPE1_IOMMU && type != VFIO_TYPE1v2_IOMMU) {
        return c->groups == NULL ? -EINVAL : -ENODEV;
    }
    if (c->iommu_type != 0) {
        return -EBUSY;
    }
    if (c->groups == NULL) {
        return -EINVAL;
    }
    if (!iommu_irq_remapped() && !vfio_hw_param_bool(UNSAFE_INTERRUPTS)) {
        klog(KLOG_WARN, "vfio",
             "set: interrupts not remapped; boot with " UNSAFE_INTERRUPTS " to allow it");
        return -EPERM;
    }
    c->domain = iommu_domain_alloc();
    if (c->domain == NULL) {
        return -ENOMEM;
    }
    for (g = c->groups; g != NULL; g = g->next_in_container) {
        r = group_attach_devices(c, g);
        if (r != 0) {
            for (h = c->groups; h != g; h = h->next_in_container) {
                group_detach_devices(c, h);
            }
            iommu_domain_free(c->domain);
            c->domain = NULL;
            return r;
        }
    }
    c->iommu_type = (int)type;
    return 0;
}

/** VFIO_SET_IOMMU: `set_iommu_locked` in a hold of `c`'s lock. */
static int32_t set_iommu(struct vfio_container *c, uintptr_t type)
{
    int32_t r;

    mutex_lock(&c->lock);
    r = set_iommu_locked(c, type);
    mutex_unlock(&c->lock);
    return r;
}

/** Take [start, end] out of the `n` sorted ranges of `out`, which may grow
 * to `max`: the ranges' new count. A range the region would split when
 * `out` is full keeps only its part below the region. */
static int exclude(struct vfio_iova_range *out, int n, int max, uint64_t start, uint64_t end)
{
    int k;

    for (k = 0; k < n; k++) {
        struct vfio_iova_range *r = &out[k];

        if (end < r->start || start > r->end) {
            continue;
        }
        if (start > r->start && end < r->end && n < max) {
            k_memmove(&out[k + 2], &out[k + 1], (size_t)(n - k - 1) * sizeof(out[0]));
            out[k + 1].start = end + 1;
            out[k + 1].end = r->end;
            r->end = start - 1;
            n++;
            k++;
        } else if (start <= r->start && end >= r->end) {
            k_memmove(&out[k], &out[k + 1], (size_t)(n - k - 1) * sizeof(out[0]));
            n--;
            k--;
        } else if (start <= r->start) {
            r->start = end + 1;
        } else {
            r->end = start - 1;
        }
    }
    return n;
}

/**
 * The IOVA ranges of `c`'s domain a mapping may use, as Linux's Type1
 * keeps them: the domain's addresses less the reserved regions of every
 * device in the container but the relaxable ones, sorted, in `out`, up
 * to `max`. Their count. Under `c`'s lock, with the driver set.
 */
static int iova_ranges(const struct vfio_container *c, struct vfio_iova_range *out, int max)
{
    struct iommu_region resv[16];
    const struct vfio_group *g;
    int n = 1, i, j, m;

    out[0].start = 0;
    out[0].end = iommu_domain_limit(c->domain) - 1;
    for (g = c->groups; g != NULL; g = g->next_in_container) {
        for (i = 0; i < g->ndev; i++) {
            const struct vfio_device *d = &vfio_devices[g->devs[i]];

            m = iommu_reserved_regions(d->pci.bus, devfn_of(d), resv, 16);
            for (j = 0; j < m; j++) {
                if (resv[j].type != IOMMU_RESV_DIRECT_RELAXABLE) {
                    n = exclude(out, n, max, resv[j].start, resv[j].end);
                }
            }
        }
    }
    return n;
}

/** Whether [iova, last] lies within one of `c`'s valid IOVA ranges. */
static int iova_valid(const struct vfio_container *c, uint64_t iova, uint64_t last)
{
    struct vfio_iova_range r[IOVA_RANGES_MAX];
    int n = iova_ranges(c, r, IOVA_RANGES_MAX), i;

    for (i = 0; i < n; i++) {
        if (iova >= r[i].start && last <= r[i].end) {
            return 1;
        }
    }
    return 0;
}

/**
 * VFIO_IOMMU_GET_INFO, as Linux's Type1 answers it: the page sizes, and
 * with room for them the capabilities, the valid IOVA ranges and the
 * mappings still available, each at an 8-byte boundary. With too little
 * room for the capabilities, `argsz` says how much they need. -EINVAL once
 * the last group has gone and the driver with it.
 */
static int32_t get_info(struct vfio_container *c, uintptr_t arg)
{
    struct vfio_iommu_type1_info info;
    struct vfio_iommu_type1_info_cap_iova_range cap;
    struct vfio_iommu_type1_info_dma_avail avail;
    struct vfio_iova_range r[IOVA_RANGES_MAX];
    uint32_t minsz = offsetof(struct vfio_iommu_type1_info, cap_offset);
    uint32_t iova_size, avail_size, at, ndma;
    int n;

    if (copy_from_user(&info, (const void __user *)arg, minsz) != 0) {
        return -EFAULT;
    }
    if (info.argsz < minsz) {
        return -EINVAL;
    }
    if (info.argsz >= sizeof(info)) {
        minsz = sizeof(info);
    }
    info.flags = VFIO_IOMMU_INFO_PGSIZES;
    info.iova_pgsizes = PAGE_4K | 0x200000ull | 0x40000000ull;
    info.cap_offset = 0;
    info.pad = 0;
    if (minsz == sizeof(info)) {
        mutex_lock(&c->lock);
        n = c->iommu_type != 0 ? iova_ranges(c, r, IOVA_RANGES_MAX) : -1;
        ndma = c->ndma;
        mutex_unlock(&c->lock);
        if (n < 0) {
            return -EINVAL;
        }
        iova_size = (uint32_t)(sizeof(cap) + (uint32_t)n * sizeof(r[0]));
        avail_size = (uint32_t)((sizeof(avail) + 7u) & ~7u);
        info.flags |= VFIO_IOMMU_INFO_CAPS;
        if (info.argsz < sizeof(info) + iova_size + avail_size) {
            info.argsz = (uint32_t)(sizeof(info) + iova_size + avail_size);
        } else {
            at = (uint32_t)sizeof(info);
            k_memset(&cap, 0, sizeof(cap));
            cap.header.id = VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE;
            cap.header.version = 1;
            cap.header.next = at + iova_size;
            cap.nr_iovas = (uint32_t)n;
            k_memset(&avail, 0, sizeof(avail));
            avail.header.id = VFIO_IOMMU_TYPE1_INFO_DMA_AVAIL;
            avail.header.version = 1;
            avail.avail = VFIO_DMA_MAX - ndma;
            if (copy_to_user((void __user *)(arg + at), &cap, sizeof(cap)) != 0 ||
                copy_to_user((void __user *)(arg + at + sizeof(cap)), r,
                             (uint32_t)n * sizeof(r[0])) != 0 ||
                copy_to_user((void __user *)(arg + at + iova_size), &avail, sizeof(avail)) != 0) {
                return -EFAULT;
            }
            info.cap_offset = at;
        }
    }
    return copy_to_user((void __user *)arg, &info, minsz) != 0 ? -EFAULT : 0;
}

/** What a mapping does when an unmap, a revocation of its device pages or a
 * protection change takes its pages back: the device no longer reaches
 * them, as the pin requires. A mapping outlives the end of the address
 * space (PIN_KEEP_PAST_END), device pages and all, until the last group
 * leaves the container (type1_release), after the device's own release at
 * the close of its descriptor has reset it, so that no unmap or IOTLB
 * invalidation reaches the domain while the device runs, as Linux's type1,
 * which takes them in vfio_iommu_type1_detach_group (vfio_iommu_type1.c:2455,
 * :2508 in 6.12.115), called from vfio_group_detach_container
 * (container.c:480) after the device's release. It takes no lock that sleeps
 * and may run on any processor beside the container's calls: the mapping, its
 * container and the domain stay until the `unpin` of `dma_remove`, which waits
 * for it, and pages not yet mapped when it comes never are. */
static void dma_released(struct pin *pin, void *owner)
{
    struct vfio_dma *dma = (struct vfio_dma *)owner;

    if (dma_take(dma)) {
        klog(KLOG_INFO, "vfio", "dma: taken back: 0x%lx, %lu pages, %lu of them RAM",
             (unsigned long)dma->iova, (unsigned long)pin_count(pin),
             (unsigned long)pin_ram_count(pin));
        (void)iommu_unmap(dma->container->domain, dma->iova, dma->size);
    }
}

/**
 * Log, as `vfio: release: NAME: ...`, how many pages of `c`'s live
 * mappings of RAM its domain no longer maps to their pinned frames, the
 * first of them, and the DMA faults counted so far. A device of `c` that
 * still runs has had its reads and writes of such a page blocked since it
 * went. Called at the release of the device NAME, before its reset. It holds
 * `c`'s lock, under which nothing maps in `c`, and reads the domain's tables
 * page by page; a mapping whose pages are taken back meanwhile is not counted.
 */
void vfio_container_audit(struct vfio_container *c, const char *name)
{
    const struct vfio_dma *dma;
    unsigned long pages = 0, lost = 0, missing;
    uint64_t first = 0, at = 0, iova;
    uint32_t i, n;

    if (c == NULL) {
        return;
    }
    mutex_lock(&c->lock);
    if (c->domain == NULL) {
        mutex_unlock(&c->lock);
        return;
    }
    for (dma = c->dmas; dma != NULL; dma = dma->next) {
        if (pin_ram_count(dma->pin) != pin_count(dma->pin)) {
            continue;
        }
        n = pin_count(dma->pin);
        missing = 0;
        for (i = 0; i < n; i++) {
            iova = dma->iova + (uint64_t)i * PAGE_4K;
            if (iommu_iova_to_phys(c->domain, iova) != (uint64_t)pin_phys(dma->pin, i) &&
                missing++ == 0) {
                at = iova;
            }
        }
        if (dma->gone) {
            continue;
        }
        if (lost == 0) {
            first = at;
        }
        lost += missing;
        pages += n;
    }
    mutex_unlock(&c->lock);
    klog(lost != 0 ? KLOG_WARN : KLOG_INFO, "vfio",
         "release: %s: %lu of %lu pages of RAM out of the domain, the first at 0x%lx; %lu DMA "
         "faults",
         name, lost, pages, (unsigned long)first, iommu_dma_faults());
}

/**
 * Map the pinned pages of `dma` at its IOVA, each run of physically
 * contiguous pages at once, and count them: 0, or the error with nothing
 * mapped. Each run is mapped in a hold of the mapping's lock that finds the
 * pages not taken back, so that `dma_released`, which marks them taken back
 * under it, unmaps every run mapped before and none is mapped after; the
 * mapping is then one whose pages went, as if they had just after the call.
 */
static int dma_map_pages(struct vfio_container *c, struct vfio_dma *dma)
{
    uint32_t pages = pin_count(dma->pin), ram = pin_ram_count(dma->pin), i = 0, run, flags;
    uint64_t phys;
    int r, gone;

    while (i < pages) {
        phys = pin_phys(dma->pin, i);
        for (run = 1; i + run < pages && pin_phys(dma->pin, i + run) == phys + run * PAGE_4K;
             run++) {
        }
        flags = spin_lock_irqsave(&dma->lock);
        gone = dma->gone;
        r = gone ? 0
                 : iommu_map(c->domain, dma->iova + (uint64_t)i * PAGE_4K, phys, run * PAGE_4K,
                             dma->prot);
        if (r == 0 && !gone && i + run == pages) {
            dma->counted = 1;
            vfio_count(VFIO_COUNT_RAM, (int)ram);
            vfio_count(VFIO_COUNT_IO_PAGES, (int)(pages - ram));
        }
        spin_unlock_irqrestore(&dma->lock, flags);
        if (gone) {
            return 0;
        }
        if (r != 0) {
            if (i != 0) {
                (void)iommu_unmap(c->domain, dma->iova, (uint64_t)i * PAGE_4K);
            }
            return r;
        }
        i += run;
    }
    return 0;
}

/** The checks of a MAP_DMA that need no pages, in Linux's order, under `c`'s
 * lock. 0 or the errno, -EINVAL once the driver has gone with the last
 * group. */
static int32_t map_check(const struct vfio_container *c, const struct vfio_iommu_type1_dma_map *m)
{
    const struct vfio_dma *dma;
    uint64_t last = m->iova + m->size - 1;

    if (c->iommu_type == 0) {
        return -EINVAL;
    }
    if ((m->flags & ~(VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE)) != 0) {
        return -EINVAL;
    }
    if ((m->flags & (VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE)) == 0 || m->size == 0 ||
        ((m->size | m->iova | m->vaddr) & (PAGE_4K - 1)) != 0) {
        return -EINVAL;
    }
    if (last < m->iova || m->vaddr + m->size - 1 < m->vaddr ||
        m->vaddr + m->size - 1 > (uint64_t)(uintptr_t)-1) {
        return -EINVAL;
    }
    for (dma = c->dmas; dma != NULL; dma = dma->next) {
        if (dma->iova <= last && m->iova <= dma->iova + dma->size - 1) {
            return -EEXIST;
        }
    }
    if (c->ndma >= VFIO_DMA_MAX) {
        return -ENOSPC;
    }
    if (!iova_valid(c, m->iova, last)) {
        return -EINVAL;
    }
    return 0;
}

/** Pin and map what `m` asks for, whose checks have passed, and put the
 * mapping in `c`'s list, under `c`'s lock. 0, or the errno with nothing
 * kept. */
static int32_t dma_add(struct vfio_container *c, const struct vfio_iommu_type1_dma_map *m)
{
    struct vfio_dma *dma = (struct vfio_dma *)kzalloc(sizeof(*dma)), **pp;
    int32_t r;

    if (dma == NULL) {
        return -ENOMEM;
    }
    spin_lock_init(&dma->lock, "vfio_dma");
    dma->iova = m->iova;
    dma->size = m->size;
    dma->vaddr = m->vaddr;
    dma->prot = ((m->flags & VFIO_DMA_MAP_FLAG_READ) ? IOMMU_READ : 0) |
                ((m->flags & VFIO_DMA_MAP_FLAG_WRITE) ? IOMMU_WRITE : 0);
    dma->container = c;
    dma->holder.release = dma_released;
    dma->holder.owner = dma;
    dma->holder.flags = PIN_KEEP_PAST_END;
    r = pin_user(vfio_hw_mm(), (uintptr_t)m->vaddr, (uintptr_t)m->size,
                 PIN_IO | PIN_SLOW | PIN_LONGTERM |
                     ((m->flags & VFIO_DMA_MAP_FLAG_WRITE) ? PIN_WRITE : 0u),
                 &dma->holder, &dma->pin);
    if (r == 0) {
        r = dma_map_pages(c, dma);
        if (r != 0) {
            unpin(dma->pin);
        }
    }
    if (r != 0) {
        kfree(dma);
        return r;
    }
    for (pp = &c->dmas; *pp != NULL && (*pp)->iova < dma->iova; pp = &(*pp)->next) {
    }
    dma->next = *pp;
    *pp = dma;
    c->ndma++;
    vfio_count(VFIO_COUNT_DMAS, 1);
    return 0;
}

/** VFIO_IOMMU_MAP_DMA: pin the caller's [vaddr, vaddr + size) and map it at
 * [iova, iova + size) with the access the flags give, the checks, the pin,
 * which may sleep, and the mapping in one hold of the container's lock, as
 * Linux's Type1 makes them all under iommu->lock. */
static int32_t map_dma(struct vfio_container *c, uintptr_t arg)
{
    struct vfio_iommu_type1_dma_map m;
    int32_t r;

    if (copy_from_user(&m, (const void __user *)arg, sizeof(m)) != 0) {
        return -EFAULT;
    }
    if (m.argsz < sizeof(m)) {
        return -EINVAL;
    }
    mutex_lock(&c->lock);
    r = map_check(c, &m);
    if (r == 0) {
        r = dma_add(c, &m);
    }
    mutex_unlock(&c->lock);
    if (r != 0) {
        mm_reap();
    }
    return r;
}

/** Whether an unmap of [first, last] would split a mapping of `c`, which
 * version 2 of the driver refuses. Under `c`'s lock. */
static int unmap_splits(const struct vfio_container *c, uint64_t first, uint64_t last)
{
    const struct vfio_dma *dma;

    for (dma = c->dmas; dma != NULL; dma = dma->next) {
        uint64_t dlast = dma->iova + dma->size - 1;

        if ((dma->iova < first && dlast >= first) || (dma->iova <= last && dlast > last)) {
            return 1;
        }
    }
    return 0;
}

/**
 * VFIO_IOMMU_UNMAP_DMA: remove the mappings in [iova, iova + size), or with
 * VFIO_DMA_UNMAP_FLAG_ALL every one, and write the bytes removed in `size`.
 * Version 2 refuses with -EINVAL a range that would split a mapping;
 * version 1 removes each mapping the range touches whole, as Linux's.
 * -EINVAL once the driver has gone with the last group.
 */
static int32_t unmap_dma(struct vfio_container *c, uintptr_t arg)
{
    struct vfio_iommu_type1_dma_unmap u;
    struct vfio_dma *dma, *next;
    uint64_t last, done = 0;
    int all;

    if (copy_from_user(&u, (const void __user *)arg, sizeof(u)) != 0) {
        return -EFAULT;
    }
    if (u.argsz < sizeof(u) || (u.flags & ~VFIO_DMA_UNMAP_FLAG_ALL) != 0) {
        return -EINVAL;
    }
    all = (u.flags & VFIO_DMA_UNMAP_FLAG_ALL) != 0;
    if (all ? (u.iova != 0 || u.size != 0)
            : (u.size == 0 || ((u.iova | u.size) & (PAGE_4K - 1)) != 0 ||
               u.iova + u.size - 1 < u.iova)) {
        return -EINVAL;
    }
    last = all ? ~0ull : u.iova + u.size - 1;
    mutex_lock(&c->lock);
    if (c->iommu_type == 0 ||
        (c->iommu_type == VFIO_TYPE1v2_IOMMU && !all && unmap_splits(c, u.iova, last))) {
        mutex_unlock(&c->lock);
        return -EINVAL;
    }
    for (dma = c->dmas; dma != NULL; dma = next) {
        next = dma->next;
        if (dma->iova <= last && dma->iova + dma->size - 1 >= (all ? 0 : u.iova)) {
            done += dma->size;
            dma_remove(c, dma);
        }
    }
    mutex_unlock(&c->lock);
    mm_reap();
    u.size = done;
    return copy_to_user((void __user *)arg, &u, sizeof(u)) != 0 ? -EFAULT : 0;
}

/** The ioctls of a container. Those of the driver are -EINVAL before it is
 * set, as Linux's container answers with no driver. */
static int32_t container_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct vfio_container *c = (struct vfio_container *)e->priv;

    switch (request) {
    case VFIO_GET_API_VERSION:
        return VFIO_API_VERSION;
    case VFIO_CHECK_EXTENSION:
        return vfio_container_check_extension(c, arg);
    case VFIO_SET_IOMMU:
        return set_iommu(c, arg);
    default:
        break;
    }
    if (c->iommu_type == 0) {
        return -EINVAL;
    }
    switch (request) {
    case VFIO_IOMMU_GET_INFO:
        return get_info(c, arg);
    case VFIO_IOMMU_MAP_DMA:
        return map_dma(c, arg);
    case VFIO_IOMMU_UNMAP_DMA:
        return unmap_dma(c, arg);
    default:
        return -ENOTTY;
    }
}
