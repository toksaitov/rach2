/* Swap for a host test (mm/swap.h, mm/swapfile.h, mm/zswap.h) that has no
 * swap area: no entry ever names a slot, no slot is taken, swapon is
 * refused, and zswap's pool holds nothing. A test of a swap entry's fault
 * sets `host_swap_slot`, the slot every entry then names, `host_swap_frame`,
 * the frame the cache has for it, and `host_swap_get`, its
 * `swap_cache_get`. */
#include "../../../rach2/sys/lib/kerrno.h"
#include "../../../rach2/sys/mm/rmap.h"
#include "../../../rach2/sys/mm/swap.h"
#include "../../../rach2/sys/mm/swapfile.h"
#include "../../../rach2/sys/mm/zswap.h"

int vm_swappiness = 60;
int vm_page_cluster;

swap_slot_t host_swap_slot;
uintptr_t host_swap_frame;
int (*host_swap_get)(swap_slot_t s, uintptr_t *phys);

/** The entry of slot `s`: the mark alone, since no slot exists. */
pte_t swap_pte(swap_slot_t s)
{
    (void)s;
    return PTE_SWAPMARK;
}

/** The slot of entry `e`: the test's, or none. */
swap_slot_t swap_slot_of(pte_t e)
{
    (void)e;
    return host_swap_slot;
}

/** Whether swap takes pages: no. */
int swap_active(void)
{
    return 0;
}

/** Another entry for a slot: refused, there being none. */
int swap_dup(pte_t e)
{
    (void)e;
    return -ENOMEM;
}

/** Count an entry for slot `s`: refused. */
int swap_slot_use(swap_slot_t s, uintptr_t phys)
{
    (void)phys;
    (void)s;
    return -ENOMEM;
}

/** Nothing: no slot is in use. */
void swap_slot_unuse(swap_slot_t s)
{
    (void)s;
}

/** Nothing: no entry names a slot. */
void swap_entry_free(pte_t e)
{
    (void)e;
}

/** The cache's frame for slot `s`: the test's, or none. */
int swap_cache_get(swap_slot_t s, uintptr_t *phys)
{
    return host_swap_get ? host_swap_get(s, phys) : 0;
}

/** Nothing to wait for. */
void swap_wait_read(swap_slot_t s)
{
    (void)s;
}

/** Read slot `s`: there is no area to read. */
int swap_read(swap_slot_t s, uintptr_t phys)
{
    (void)s;
    (void)phys;
    return -EIO;
}

/** Take slot `s` for a frame: no other entry names it. */
int swap_take(swap_slot_t s, uintptr_t phys)
{
    (void)s;
    (void)phys;
    return 1;
}

/** Put a frame in the cache under a new slot: kept, there being no area. */
int swap_cache_add(uintptr_t phys, swap_slot_t *s, int batched)
{
    (void)phys;
    (void)s;
    (void)batched;
    return RMAP_KEEP;
}

/** Settle a frame after an unmap batch's flush: none is in the cache. */
uint32_t swap_unmap_flushed(uintptr_t phys, int unmapped)
{
    (void)phys;
    (void)unmapped;
    return 0;
}

/** Whether the cache gave up a frame: it holds none. */
int swap_cache_exclusive(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** Whether the cache has the page of slot `s`: the test's, or no. */
int swap_cache_ready(swap_slot_t s)
{
    return host_swap_slot != 0 && s == host_swap_slot && host_swap_frame != 0;
}

/** Whether the cache holds a frame: no. */
int swap_cache_has(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** Whether the cache holds frame `phys` for slot `s`: the test's, or no. */
int swap_cache_is(uintptr_t phys, swap_slot_t s)
{
    return host_swap_slot != 0 && s == host_swap_slot && phys == host_swap_frame;
}

/** Nothing: no frame is in the cache. */
void swap_unmapped(uintptr_t phys)
{
    (void)phys;
}

/** The group of a slot an entry names: none. */
int swap_fault_group(swap_slot_t s)
{
    (void)s;
    return 0;
}

/** Whether a frame of a group is on its way to an area: none is. */
int swap_pending_in(int (*in)(int group, const void *arg), const void *arg)
{
    (void)in;
    (void)arg;
    return 0;
}

/** Nothing is written: 0 at once. */
int swap_writeback_wait(void)
{
    return 0;
}

/** Nothing: there are no counts to log. */
void swap_log_counts(void)
{}

/** SwapTotal: none. */
unsigned long swap_total_pages(void)
{
    return 0;
}

/** swapon: refused. */
int swap_on(const char *path, int flags)
{
    (void)path;
    (void)flags;
    return -EPERM;
}

/** swapoff: no area is on. */
int swap_off(const char *path)
{
    (void)path;
    return -EINVAL;
}

/** A row of /proc/swaps: none. */
int swap_area_row(int i, struct swap_row *row)
{
    (void)i;
    (void)row;
    return 0;
}

/** The counts: all 0. */
void swap_counts(struct swap_counts *c)
{
    struct swap_counts none = {0, 0, 0, 0, 0, 0, 0, 0};

    *c = none;
}

/** zswap's counts: all 0. */
void zswap_counts(struct zswap_counts *c)
{
    static const struct zswap_counts none;

    *c = none;
}

/** Give back a group's compressed pages: there are none. */
uint32_t swap_pool_reclaim(int (*in)(int group, const void *arg), const void *arg, uint32_t looks,
                           uint32_t pages)
{
    (void)in;
    (void)arg;
    (void)looks;
    (void)pages;
    return 0;
}
