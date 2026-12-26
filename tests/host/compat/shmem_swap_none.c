/* What shmem.c's swap reaches past swap.h, for a host test that turns no
 * swap on: no table of owners is made, so no frame is held on the lists,
 * mapped, reclaimed or waited for. */
#include "../../../rach2/sys/klog.h"
#include "../../../rach2/sys/mm/kheap.h"
#include "../../../rach2/sys/mm/lru.h"
#include "../../../rach2/sys/mm/paging.h"
#include "../../../rach2/sys/mm/rmap.h"
#include "../../../rach2/sys/proc/process.h"
#include "../../../rach2/sys/proc/wait_queue.h"

/** Hold a frame on the lists: there are none. */
void lru_hold(uintptr_t phys)
{
    (void)phys;
}

/** Let a frame go from the lists: there are none. */
void lru_unhold(uintptr_t phys)
{
    (void)phys;
}

/** Age a frame on a read or write: nothing ages. */
void lru_mark_accessed(uintptr_t phys)
{
    (void)phys;
}

/** No entry maps a frame. */
uint32_t rmap_mapcount(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** Take a frame from every entry: kept, since reclaim never runs. */
int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed)
{
    (void)phys;
    (void)take;
    (void)arg;
    *freed = 0;
    return RMAP_KEEP;
}

/** Take one entry of shared memory: kept, as `rmap_unmap_as`. */
int paging_take_shmem(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)mm;
    (void)va;
    (void)phys;
    (void)left;
    (void)arg;
    return RMAP_KEEP;
}

/** No frame is pinned. */
int frame_pinned(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** The references to a frame, which reclaim alone reads: none counted. */
uint32_t paging_frame_refs(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** No unmap batch is open. */
int unmap_batch_room(void)
{
    return 0;
}

/** No unmap batch takes a frame. */
int unmap_batch_swap(uintptr_t phys, int unmapped)
{
    (void)phys;
    (void)unmapped;
    return -1;
}

/** No signal is pending. */
int signal_pending(void)
{
    return 0;
}

/** Make a wait queue: nothing waits on it. */
void wait_queue_init_key(wait_queue_t *wq, const char *name, const struct lockdep_key *key)
{
    (void)wq;
    (void)name;
    (void)key;
}

/** Wait for `cond`: true at once, with one thread and no swapoff. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    return 0;
}

/** Wake the waiters: there are none. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** The table of owners' pages: refused, since no swap is turned on. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    (void)count;
    if (phys) {
        *phys = 0;
    }
    return NULL;
}

/** No table here is a disk file's, so no frame joins the files' count. */
void lru_file_hold(uintptr_t phys, uint32_t holder)
{
    (void)phys;
    (void)holder;
}

/** Nor leaves it. */
void lru_file_drop(uintptr_t phys, uint32_t holder)
{
    (void)phys;
    (void)holder;
}

/** Free what `kalloc_pages` gave: nothing. */
void kfree_pages(void *p, uint32_t count)
{
    (void)p;
    (void)count;
}

/** A kernel log line: dropped. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}
