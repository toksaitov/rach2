/*
 * gpamap.c: a guest's pages mapped into a program of the host. A guest's
 * driver reports a buffer of its own as runs of guest-physical pages; the
 * map resolves them through the VM's slots into the frames of its caller's
 * memory, holds each by a reference, and takes them back when that memory,
 * a slot over it or the VM changes. The transport over memory shared with
 * a VM (vgpu-shm(4)) maps a GPU buffer of the VM's into a program this way.
 */

#include "kvm.h"

#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"
#include "../mm/notify.h"
#include "../mm/paging.h"
#include "../proc/mutex.h"
#include "../proc/smp.h"

/* A part of a map that one slot holds: `pages` guest frames from `gfn`, at
 * `hva` in the caller's memory. */
struct gpamap_run {
    uint64_t gfn;
    uint64_t pages;
    uint64_t hva;
};

/* A map's life: being made, given out, taken back. */
#define MAP_NEW  0
#define MAP_LIVE 1
#define MAP_GONE 2

/*
 * A map. `note` covers the caller's addresses from the lowest of its runs
 * to the end of the highest, and its `invalidate` takes the map back when a
 * change there meets a run. `state`, `calls` and the VM's list, where a map
 * is while it is live, are under `maps_lock`, and the rest does not change
 * once the map is live. Whoever takes a live map back does it once, and
 * counts itself in `calls` until its `revoke` returns, which the owner's
 * `kvm_gpamap_free` waits for.
 */
struct kvm_gpamap {
    struct mmn_range note;   /* first, so that the range is the record */
    struct kvm_vm *vm;       /* read only while the map is live */
    struct kvm_gpamap *next; /* the VM's maps, from vm->gpamap */
    volatile uint32_t state; /* MAP_* */
    volatile uint32_t calls; /* the calls of `revoke` that run outside the notice */
    void (*revoke)(void *owner);
    void *owner;
    uint64_t pages;
    uintptr_t *frames; /* `pages` of them, each with a reference, until the free */
    uint32_t nruns;
    struct gpamap_run *runs;
};

/* Over every VM's list of maps and each map's state: one lock, since a map
 * may be freed after its VM. It is held for a few stores, with interrupts
 * off, and no call is made under it. */
static struct spinlock maps_lock = SPINLOCK_INIT_NAMED("kvm_gpamaps");

/** Take the live map `m` off its VM's list and out of use. Under
 * `maps_lock`. */
static void map_end(struct kvm_gpamap *m)
{
    struct kvm_gpamap **p;

    for (p = (struct kvm_gpamap **)&m->vm->gpamap; *p; p = &(*p)->next) {
        if (*p == m) {
            *p = m->next;
            break;
        }
    }
    m->next = NULL;
    m->state = MAP_GONE;
}

/** Call the `revoke` of `m`, which the caller took out of use and counted in
 * `calls` under one hold of `maps_lock`, and count the call off: `m` may be
 * freed from then on. */
static void map_revoke(struct kvm_gpamap *m)
{
    uint32_t flags;

    if (m->revoke) {
        m->revoke(m->owner);
    }
    flags = spin_lock_irqsave(&maps_lock);
    m->calls--;
    spin_unlock_irqrestore(&maps_lock, flags);
}

/** Whether a run of `m` lies in the caller's [start, end). */
static int meets_hva(const struct kvm_gpamap *m, uintptr_t start, uintptr_t end)
{
    uint32_t i;

    for (i = 0; i < m->nruns; i++) {
        const struct gpamap_run *r = &m->runs[i];

        if (r->hva < end && start < r->hva + r->pages * 4096u) {
            return 1;
        }
    }
    return 0;
}

/** Whether a run of `m` holds a guest frame of the `npages` from `gfn`. */
static int meets_gfn(const struct kvm_gpamap *m, uint64_t gfn, uint64_t npages)
{
    uint32_t i;

    for (i = 0; i < m->nruns; i++) {
        if (m->runs[i].gfn < gfn + npages && gfn < m->runs[i].gfn + m->runs[i].pages) {
            return 1;
        }
    }
    return 0;
}

/**
 * The change notice of a map's range: any change to a page a run holds,
 * an unmap, a protection change, a copy-on-write break, a drop or a
 * truncation, or the end of the address space, takes the map back. A map
 * still being made sees the change by the space's counts instead
 * (`map_fill`).
 *
 * The frames stay held until `kvm_gpamap_free`, since a fault in a program's
 * mapping of them may have read a frame before the revoke and map it
 * after, and the owner's revoke runs inside a change notice, which must not
 * sleep and so cannot wait for that fault. Linux's udmabuf holds its pages
 * the same way: udmabuf_create pins them (drivers/dma-buf/udmabuf.c:401,
 * memfd_pin_folios at :304) and only the buffer's release unpins them
 * (release_udmabuf, :191-199, unpin_all_folios at :163-174).
 */
static void map_invalidate(struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    struct kvm_gpamap *m = (struct kvm_gpamap *)r;
    uint32_t flags;
    int took;

    if (event != MMN_RELEASE && !meets_hva(m, start, end)) {
        return;
    }
    flags = spin_lock_irqsave(&maps_lock);
    took = m->state == MAP_LIVE;
    if (took) {
        map_end(m);
        m->calls++;
    }
    spin_unlock_irqrestore(&maps_lock, flags);
    if (took) {
        mmn_leave(r);
        map_revoke(m);
    }
}

static const struct mmn_ops map_ops = {map_invalidate};

/* The most pages one map holds. */
#define GPAMAP_MAX_PAGES 0x7FFFFFFFu

/** Check the runs and count their pages and the parts the slots cut them
 * into: 0 with the counts in `*pages` and `*parts`, or -EINVAL or -EFAULT
 * as `kvm_gpamap_new` says. A part holds a page at least, and a map at most
 * GPAMAP_MAX_PAGES, so the parts cannot reach 2^32 - 1; the -ENOMEM at that
 * count only guards `*parts` against overflow. */
static int count_parts(struct kvm_vm *vm, const struct kvm_gpa_run *runs, uint32_t n,
                       uint64_t *pages, uint32_t *parts)
{
    struct kvm_slot_view v;
    uint64_t total = 0, gfn, left, take;
    uint32_t i;

    *parts = 0;
    for (i = 0; i < n; i++) {
        if (runs[i].pages == 0 || (runs[i].gpa & 4095u) ||
            runs[i].pages > GPAMAP_MAX_PAGES - total ||
            runs[i].gpa / 4096u + runs[i].pages > kvm_tdp_frames()) {
            return -EINVAL;
        }
        total += runs[i].pages;
        gfn = runs[i].gpa / 4096u;
        left = runs[i].pages;
        while (left > 0) {
            if (!kvm_slot_find(vm, gfn, &v) || (v.flags & KVM_MEM_READONLY)) {
                klog(KLOG_WARN, "kvm", "gpamap: gfn 0x%lx: refused: in no writable slot",
                     (unsigned long)gfn);
                return -EFAULT;
            }
            take = v.base_gfn + v.npages - gfn;
            take = take < left ? take : left;
            if (*parts == 0xFFFFFFFFu) {
                return -ENOMEM; /* overflow guard; GPAMAP_MAX_PAGES keeps it unreached */
            }
            (*parts)++;
            gfn += take;
            left -= take;
        }
    }
    *pages = total;
    return 0;
}

/** Log why the caller's page at `hva`, the guest's frame `gfn`, gives no
 * frame to a map (`paging_user_ram_frames`): its entry and its region. */
static void page_refused(struct mm *mm, uint64_t gfn, uintptr_t hva)
{
    const pte_t *table = mmu_user_table(mm->dir, hva, 0);
    const vma_t *r = vm_find(&mm->vm, hva);

    klog(KLOG_WARN, "kvm", "gpamap: gfn 0x%lx: refused: entry 0x%lx, region prot 0x%x type %d",
         (unsigned long)gfn, (unsigned long)(table ? table[MMU_INDEX(hva)] : 0),
         r ? (unsigned)r->prot : 0u, r ? (int)r->type : -1);
}

/** Fill `m`'s parts from the runs `count_parts` passed. Under the VM's
 * `slots_lock`, since `count_parts`. */
static void cut_parts(struct kvm_gpamap *m, struct kvm_vm *vm, const struct kvm_gpa_run *runs,
                      uint32_t n)
{
    struct kvm_slot_view v;
    uint64_t gfn, left, take;
    uint32_t i, k = 0;

    for (i = 0; i < n; i++) {
        gfn = runs[i].gpa / 4096u;
        left = runs[i].pages;
        while (left > 0) {
            (void)kvm_slot_find(vm, gfn, &v);
            take = v.base_gfn + v.npages - gfn;
            take = take < left ? take : left;
            m->runs[k].gfn = gfn;
            m->runs[k].pages = take;
            m->runs[k].hva = v.hva;
            k++;
            gfn += take;
            left -= take;
        }
    }
}

/** Let go of the first `n` of `m`'s frames. */
static void drop_frames(struct kvm_gpamap *m, uint64_t n)
{
    uint64_t i;

    for (i = 0; i < n; i++) {
        frame_unref(m->frames[i]);
    }
}

/** Read `m`'s frames from the maker's tables, each part's in one walk, with
 * a reference to each (`paging_user_ram_frames`): 0, or -EFAULT for a page
 * that is not ordinary RAM, with none held. Under the regions' lock of `mm`
 * held to read. */
static int read_frames(struct kvm_gpamap *m, struct mm *mm)
{
    const struct gpamap_run *r;
    uint64_t got, page = 0;
    uint32_t k;

    for (k = 0; k < m->nruns; k++) {
        r = &m->runs[k];
        got = paging_user_ram_frames(mm, (uintptr_t)r->hva, r->pages, &m->frames[page]);
        page += got;
        if (got != r->pages) {
            page_refused(mm, r->gfn + got, (uintptr_t)r->hva + (uintptr_t)got * 4096u);
            drop_frames(m, page);
            return -EFAULT;
        }
    }
    return 0;
}

/** The lowest and the end of the highest of `m`'s parts in the caller. */
static void hva_bounds(const struct kvm_gpamap *m, uintptr_t *lo, uintptr_t *hi)
{
    uint32_t i;

    *lo = (uintptr_t)m->runs[0].hva;
    *hi = *lo;
    for (i = 0; i < m->nruns; i++) {
        uintptr_t a = (uintptr_t)m->runs[i].hva, b = a + (uintptr_t)m->runs[i].pages * 4096u;

        *lo = a < *lo ? a : *lo;
        *hi = b > *hi ? b : *hi;
    }
}

/** Free the record of `m`, which is off the notice and has no frame. */
static void map_kfree(struct kvm_gpamap *m)
{
    kfree(m->frames);
    kfree(m->runs);
    kfree(m);
}

/**
 * Read the frames of `m`, whose range is on the notice of `mm`, and put it on
 * its VM's list, live, in `*out`: 0; -EFAULT for a page refused; or -EAGAIN
 * when a page of `mm` changed meanwhile. A change by a holder of the regions'
 * lock to write is kept out by the lock held here to read. One by a holder
 * to read counts itself from before its notice to after its entry
 * (`mmn_change_begin`), and the question asked under `maps_lock` finds it
 * under way or finished; one that begins after the question calls the
 * notice after it too, and finds the map live.
 */
static int map_fill(struct kvm_gpamap *m, struct mm *mm, struct kvm_gpamap **out)
{
    uint32_t changes = mm->changes, flags;
    int rc;

    k_barrier();
    mmap_read_lock(mm);
    rc = read_frames(m, mm);
    if (rc == 0) {
        flags = spin_lock_irqsave(&maps_lock);
        if (mm->changing || mm->changes != changes) {
            rc = -EAGAIN;
        } else {
            m->next = (struct kvm_gpamap *)m->vm->gpamap;
            m->vm->gpamap = m;
            *out = m;
            m->state = MAP_LIVE;
        }
        spin_unlock_irqrestore(&maps_lock, flags);
    }
    mmap_unlock(mm);
    if (rc == -EAGAIN) {
        drop_frames(m, m->pages);
        arch_relax();
    }
    return rc;
}

/** Make the map `m`, whose VM and owner are set, in the slots as they are and
 * give it out in `*out`: 0, or `kvm_gpamap_new`'s error with nothing held but
 * the record's memory. Under the VM's `slots_lock`, with the maker's space
 * `mm` held as a user. */
static int map_make(struct kvm_gpamap *m, struct mm *mm, const struct kvm_gpa_run *runs, uint32_t n,
                    struct kvm_gpamap **out)
{
    uintptr_t lo, hi;
    int rc = count_parts(m->vm, runs, n, &m->pages, &m->nruns);

    if (rc != 0) {
        return rc;
    }
    m->frames = kzalloc((size_t)m->pages * sizeof(*m->frames));
    m->runs = kzalloc((size_t)m->nruns * sizeof(*m->runs));
    if (!m->frames || !m->runs) {
        return -ENOMEM;
    }
    cut_parts(m, m->vm, runs, n);
    hva_bounds(m, &lo, &hi);
    kvm_count(KVM_COUNT_GPA_MAP, 1);
    kvm_count(KVM_COUNT_GPA_MAP_PAGE, (int)m->pages);
    mmn_register(mm, &m->note, lo, hi, &map_ops, m);
    do {
        rc = map_fill(m, mm, out);
    } while (rc == -EAGAIN);
    if (rc != 0) {
        mmn_unregister(&m->note);
        kvm_count(KVM_COUNT_GPA_MAP_PAGE, -(int)m->pages);
        kvm_count(KVM_COUNT_GPA_MAP, -1);
    }
    return rc;
}

int kvm_gpamap_new(struct kvm_vm *vm, const struct kvm_gpa_run *runs, uint32_t n,
                   void (*revoke)(void *owner), void *owner, struct kvm_gpamap **out)
{
    struct mm *mm = kvm_vm_mm(vm);
    struct kvm_gpamap *m;
    int rc;

    *out = NULL;
    if (n == 0) {
        return -EINVAL;
    }
    m = kzalloc(sizeof(*m));
    if (!m) {
        return -ENOMEM;
    }
    m->vm = vm;
    m->revoke = revoke;
    m->owner = owner;
    if (!mm || !mm_get_live(mm)) {
        map_kfree(m);
        return -EFAULT;
    }
    mutex_lock(&vm->slots_lock);
    rc = map_make(m, mm, runs, n, out);
    mutex_unlock(&vm->slots_lock);
    mm_put_async(mm); /* the last user's end calls `revoke`, whose locks the caller may hold */
    if (rc != 0) {
        map_kfree(m);
    }
    return rc;
}

uintptr_t kvm_gpamap_frame(const struct kvm_gpamap *m, uint64_t i)
{
    return m && m->state == MAP_LIVE && i < m->pages ? m->frames[i] : 0;
}

void kvm_gpamap_free(struct kvm_gpamap *m)
{
    uint32_t flags, calls;

    if (!m) {
        return;
    }
    flags = spin_lock_irqsave(&maps_lock);
    if (m->state == MAP_LIVE) {
        map_end(m);
    }
    spin_unlock_irqrestore(&maps_lock, flags);
    mmn_unregister(&m->note);
    do {
        flags = spin_lock_irqsave(&maps_lock);
        calls = m->calls;
        spin_unlock_irqrestore(&maps_lock, flags);
        if (calls != 0) {
            smp_service();
            arch_relax();
        }
    } while (calls != 0);
    drop_frames(m, m->pages);
    kvm_count(KVM_COUNT_GPA_MAP_PAGE, -(int)m->pages);
    kvm_count(KVM_COUNT_GPA_MAP, -1);
    map_kfree(m);
}

/** Take back the maps of `vm` with a page in the `npages` frames from `gfn`,
 * or with `npages` 0 every map, one at a time from the list's head, since
 * the list may change while a `revoke` runs. */
static void take_back(struct kvm_vm *vm, uint64_t gfn, uint64_t npages)
{
    struct kvm_gpamap *m;
    uint32_t flags;

    do {
        flags = spin_lock_irqsave(&maps_lock);
        for (m = (struct kvm_gpamap *)vm->gpamap; m && npages && !meets_gfn(m, gfn, npages);
             m = m->next) {
        }
        if (m) {
            map_end(m);
            m->calls++;
        }
        spin_unlock_irqrestore(&maps_lock, flags);
        if (m) {
            map_revoke(m);
        }
    } while (m);
}

void kvm_gpamap_zap(struct kvm_vm *vm, uint64_t gfn, uint64_t npages)
{
    take_back(vm, gfn, npages);
}

void kvm_gpamap_vm_end(struct kvm_vm *vm)
{
    take_back(vm, 0, 0);
}
