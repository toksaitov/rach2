/**
 * swap_hosttest.c: reclaim's step for an anonymous page, `swap_reclaim` and
 * `swap_unmap_flushed` of rach2/sys/mm/swap.c, while the page's owner frees
 * it.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/atomic_host.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/space_walk_host.c
 *
 * swap.c is included whole, so that the rows set its tables without a disk
 * or a writer. The frames are an array of reference counts, one of them the
 * page; the pool takes every page it is offered; and the reverse map takes
 * the page's one entry, naming the slot in its place.
 *
 * The scan of the page lists holds no reference to the frame it gives to
 * reclaim. So a row has the owner free the page, and another program be
 * given the frame, at each place where another processor may do it: before
 * the swap cache takes the frame, after the entry went and before the frame
 * is settled, and the same with the page in an unmap batch, once the batch's
 * flush is done. Before the cache takes it, the frame may also have gone to a
 * read from swap, which is about to put it in the cache for another slot. Each
 * time the frame must stay out of the cache with its slot free, and the new
 * owner must keep its one reference. A page nobody touches meanwhile is
 * freed, with its slot in use until its entry goes. So is a page that two
 * programs map when the one whose entry reclaim could not take ends before
 * the batch's flush, and one that it still maps stays in the cache.
 *
 * Further rows give the page a memory group. Its slot is charged to the group
 * from the moment the page has it until its entry goes, whoever holds the frame
 * by then; a group at its memory.swap.max keeps its page mapped, with no slot
 * taken; and a page that the pool refuses is one of the group's on its way to
 * the area, and of no other's. A group whose pages may go to the pool alone
 * keeps a page that the pool would refuse, mapped and with no slot; and one
 * refused after its entry went waits in the cache, where the writer offers it
 * to the pool again and never writes it to the area, which would end the test.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */
#include "mm/swap.c"

extern int dprintf(int fd, const char *format, ...);
extern void (*host_spin_hook)(struct spinlock *lock); /* before a take (spinlock_host.c) */

#define FRAMES 16u /* the frames of the model */
#define PAGE   5u  /* the one that holds the page */
#define PHYS   ((uintptr_t)PAGE * PAGE_SIZE)
#define SLOTS  8u /* the area's, the header among them */
#define GROUP  7  /* the memory group of the rows that have one */

/* The kernel calls no row reaches. */
#define UNREACHED __builtin_trap()

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;
process_t *proc_list;
size_t _frames_number = FRAMES;

static int failures;
static uint32_t refs[FRAMES];
static uint16_t map[SLOTS];
static uint16_t groups[SLOTS];
static int entry;       /* the page's entry maps it */
static int kept;        /* a second entry maps it, which reclaim cannot take */
static int batched;     /* reclaim has an unmap batch open */
static int entry_goes;  /* the entry that names the slot goes as soon as it does */
static int flush_goes;  /* or as the flush's settling wakes the faults that wait */
static swap_slot_t out; /* the slot the page's entry names, or 0 */
static int given;       /* another program was given the freed frame */
static int anon;        /* the frame's mark as an anonymous page */
static int group;       /* the memory group the frame is charged to */
static int charged;     /* the slots charged to GROUP */
static int at_limit;    /* GROUP is at its memory.swap.max */
static int refusals;    /* the pages it was refused a slot for */
static int pool_full;   /* the pool takes no page */
static int pool_only;   /* GROUP's pages may not go to the area */
static int pool_room;   /* what the group's limits in the pool leave (`mem_pool_room`) */
static int admits;      /* the pool would take the page before its entry goes */

/** Report `what` as failed unless `ok`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        dprintf(2, "swap-hosttest: fail: %s\n", what);
        failures++;
    }
}

/* ---- the frames ---- */

int frame_get(uintptr_t phys)
{
    if (refs[phys / PAGE_SIZE] == 0) {
        return 0;
    }
    refs[phys / PAGE_SIZE]++;
    return 1;
}

void frame_ref(uintptr_t phys)
{
    (void)frame_get(phys);
}

uint32_t frame_unref(uintptr_t phys)
{
    return refs[phys / PAGE_SIZE] ? --refs[phys / PAGE_SIZE] : 0;
}

uint32_t paging_frame_refs(uintptr_t phys)
{
    return refs[phys / PAGE_SIZE];
}

/** The mark lasts until the frame is given out again; the rows but one leave
 * it, as when the new owner's page is anonymous too. */
int paging_frame_anon(uintptr_t phys)
{
    (void)phys;
    return anon;
}

/* ---- the memory controller ---- */

int paging_frame_group(uintptr_t phys)
{
    (void)phys;
    return group;
}

int mem_swap_charge(int id)
{
    if (id == GROUP && at_limit) {
        return -1;
    }
    charged += id == GROUP;
    return 0;
}

void mem_swap_uncharge(int id)
{
    charged -= id == GROUP;
}

void mem_swap_refused(int id, int limit)
{
    refusals += id == GROUP && limit;
}

void mem_swap_count(int id, int what, int32_t n)
{
    (void)id;
    (void)what;
    (void)n;
}

int mem_pool_room(int id)
{
    return id == GROUP ? pool_room : 1;
}

int mem_pool_only(int id)
{
    return id == GROUP && pool_only;
}

/** Whether `id` is the group `*arg`, for `swap_pending_in`. */
static int is_group(int id, const void *arg)
{
    return id == *(const int *)arg;
}

/** Whether a page of `id` is on its way to the area. */
static int pending(int id)
{
    return swap_pending_in(is_group, &id);
}

/* ---- the page's owner, and the program given its frame ---- */

/** The entry that names the slot goes, as in an munmap. */
static void entry_free(void)
{
    swap_slot_t s = out;

    out = 0;
    swap_entry_free(swap_pte(s));
}

/** Another program is given the frame, unless it has it already. */
static void frame_give(void)
{
    if (!given) {
        given = 1;
        refs[PAGE] = 1;
    }
}

/** Another processor's turn before a take of the swap lock: a program is
 * given the frame the owner freed. */
static void frame_given(struct spinlock *lock)
{
    (void)lock;
    host_spin_hook = NULL;
    frame_give();
}

/** Another processor's turn before a take of the swap lock: the owner frees
 * the page. */
static void frame_freed(struct spinlock *lock)
{
    (void)lock;
    host_spin_hook = NULL;
    entry = 0;
    refs[PAGE] = 0;
}

/** Another processor's turn before a take of the swap lock: the owner frees
 * the page, and a read from swap is given the frame, which it has not put in
 * the cache yet. */
static void frame_reread(struct spinlock *lock)
{
    frame_freed(lock);
    anon = 0;
    frame_give();
}

/* ---- the reverse map and the batch ---- */

/** Take the page's entry, which names slot `*arg` from then on. The new
 * owner of a frame that was freed is given it here at the latest. */
int rmap_unmap_as(uintptr_t phys,
                  int (*take)(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left,
                              void *arg),
                  void *arg, int *freed)
{
    (void)take;
    (void)freed;
    if (entry) {
        entry = 0;
        out = *(const swap_slot_t *)arg;
        (void)swap_slot_use(out, phys);
        frame_unref(phys);
        if (entry_goes) {
            entry_free();
            host_spin_hook = frame_given;
        }
    } else {
        frame_give();
    }
    return kept ? RMAP_BUSY : RMAP_UNMAPPED;
}

uint32_t rmap_mapcount(uintptr_t phys)
{
    (void)phys;
    return (uint32_t)(entry + kept);
}

int rmap_mapped(uintptr_t phys)
{
    return rmap_mapcount(phys) != 0;
}

/** The program whose entry reclaim could not take ends. */
static void kept_goes(void)
{
    kept = 0;
    swap_unmapped(PHYS); /* as the reverse map does with the last entry */
    frame_unref(PHYS);
}

int unmap_batch_room(void)
{
    return batched;
}

int unmap_batch_swap(uintptr_t phys, int unmapped)
{
    (void)phys;
    (void)unmapped;
    return 0;
}

/** A fault that waited for the flush is woken: another thread's munmap may
 * run before the caller goes on. */
void wq_wake_all(wait_queue_t *wq)
{
    if (wq == &_read_wq && flush_goes && out) {
        entry_free();
        host_spin_hook = frame_given;
    }
}

/* ---- the pool ---- */

int zswap_enabled(void)
{
    return 1;
}

int zswap_admits(uintptr_t phys)
{
    (void)phys;
    return admits;
}

int zswap_store(swap_slot_t s, uintptr_t phys, int admitted)
{
    (void)s;
    (void)phys;
    (void)admitted;
    return pool_full ? -ENOSPC : 0;
}

int zswap_full(void)
{
    return 0;
}

swap_slot_t zswap_oldest(void)
{
    return 0;
}

swap_slot_t zswap_oldest_in(int (*in)(int id, const void *arg), const void *arg, int any,
                            uint32_t *len)
{
    (void)in;
    (void)arg;
    (void)any;
    *len = 0;
    return 0;
}

int zswap_holds(swap_slot_t s)
{
    (void)s;
    return 0;
}

void zswap_invalidate(swap_slot_t s)
{
    (void)s;
}

/* ---- the rows ---- */

/** Start a row: the page is mapped once, nothing is in the cache, and the
 * area's slots are free. */
static void row(void)
{
    static uint32_t slots[FRAMES], next[FRAMES], buckets[1];
    static uint8_t state[FRAMES];
    static struct ring_entry ring[RING_SIZE];
    struct swap_area *a = &swap_areas[0];

    _cache_slot = slots;
    _cache_next = next;
    _cache_state = state;
    _buckets = buckets;
    _cache_frames = FRAMES;
    _ring = ring;
    _active = 1;
    a->flags = SWAP_AREA_USED | SWAP_AREA_WRITE;
    a->pages = SLOTS;
    a->usable = SLOTS - 1u;
    a->inuse = 0;
    a->cursor = 1;
    a->map = map;
    a->group = groups;
    k_memset(slots, 0, sizeof(slots));
    k_memset(state, 0, sizeof(state));
    buckets[0] = _cached = _ring_head = _ring_count = 0;
    k_memset(map, 0, sizeof(map));
    k_memset(groups, 0, sizeof(groups));
    map[0] = SWAP_MAP_BAD;
    refs[PAGE] = 1;
    entry = anon = 1;
    out = 0;
    kept = batched = entry_goes = flush_goes = given = 0;
    group = charged = at_limit = refusals = pool_full = pool_only = _kept = 0;
    pool_room = admits = 1;
    host_spin_hook = NULL;
}

/** Give the frame to another program, if none has it yet, and check that it
 * is that program's alone and that no slot is left in use. */
static void check_given(void)
{
    host_spin_hook = NULL;
    frame_give();
    check(refs[PAGE] == 1, "and the program given its frame keeps its reference");
    check(!swap_cache_has(PHYS) && swap_areas[0].inuse == 0,
          "and the frame is not in the cache and its slot is free");
}

/** The rows of a page with a memory group. */
static void group_rows(void)
{
    int freed = 0;
    swap_slot_t s;

    row();
    group = GROUP;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && charged == 1,
          "the slot of a group's page is charged to the group");
    s = out;
    group = 0; /* the frame is another's by now */
    check(swap_fault_group(s) == GROUP, "which a fault on its entry finds");
    entry_free();
    check(charged == 0 && swap_fault_group(s) == 0, "until the entry goes, and to none after");

    row();
    group = GROUP;
    entry_goes = 1;
    (void)swap_reclaim(PHYS, &freed);
    check(charged == 0, "a slot whose entry goes before the frame is settled is charged no more");
    check_given();

    row();
    group = GROUP;
    at_limit = 1;
    check(swap_reclaim(PHYS, &freed) == RMAP_KEEP && entry && refs[PAGE] == 1,
          "a page of a group at its memory.swap.max stays mapped");
    check(!swap_cache_has(PHYS) && swap_areas[0].inuse == 0 && charged == 0,
          "with no slot taken or charged");
    check(refusals == 1, "and the refusal is counted for its limit");

    row();
    group = GROUP;
    pool_full = 1;
    freed = 0;
    check(!pending(GROUP), "a group with no page on its way to the area has none to wait for");
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 0 && swap_cache_has(PHYS),
          "a page the pool refuses waits in the cache for the writer");
    check(pending(GROUP) && !pending(GROUP + 1), "and its group waits with it, but no other");

    row();
    group = GROUP;
    pool_room = 0;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 0 && pending(GROUP),
          "a page of a group at its memory.zswap.max goes to the area");
}

/** The rows of a page that may go to the pool alone. */
static void pool_rows(void)
{
    int freed = 0;

    row();
    group = GROUP;
    pool_only = 1;
    admits = 0;
    check(swap_reclaim(PHYS, &freed) == RMAP_KEEP && entry && refs[PAGE] == 1,
          "a page kept from the area stays mapped when the pool would refuse it");
    check(!swap_cache_has(PHYS) && swap_areas[0].inuse == 0 && charged == 0,
          "with no slot taken or charged");
    admits = 1;
    pool_room = 0;
    check(swap_reclaim(PHYS, &freed) == RMAP_KEEP && entry,
          "and when its group is at its memory.zswap.max");
    pool_room = 1;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 1 && refs[PAGE] == 0,
          "and is freed when the pool takes it");

    row();
    group = GROUP;
    pool_only = pool_full = 1;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 0 && swap_cache_has(PHYS),
          "one that the pool refuses after its entry went waits in the cache");
    check(!pending(GROUP) && _kept, "but off the ring, for the writer to offer again");
    kept_offer();
    check(pending(GROUP) && !_kept, "which it does with each such page");
    check(writer_pass() == 1 && refs[PAGE] == 1 && swap_cache_has(PHYS) && _kept,
          "and one that the pool refuses again stays in the cache");
    check(_pswpout == 0 && _write_errors == 0, "neither written nor counted as a failed write");
    pool_full = 0;
    kept_offer();
    check(writer_pass() == 1 && refs[PAGE] == 0 && !swap_cache_has(PHYS),
          "until the pool takes it");
    check(out != 0 && swap_areas[0].inuse == 1, "with its slot in use, which its entry names");

    row();
    group = GROUP;
    pool_full = 1;
    (void)swap_reclaim(PHYS, &freed);
    pool_only = 1;
    pool_full = 0;
    check(writer_pass() == 1 && refs[PAGE] == 0 && _pswpout == 0,
          "one on its way to the area when its group is kept from it goes to the pool");
}

int main(void)
{
    int freed = 0;

    row();
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 1 && refs[PAGE] == 0,
          "a page that nothing touches meanwhile is freed");
    check(!swap_cache_has(PHYS) && out != 0 && swap_areas[0].inuse == 1,
          "with its slot in use, which its entry names");
    check(!swap_cache_ready(out), "and mincore finds it in swap alone");
    entry_free();
    check(swap_areas[0].inuse == 0, "until the entry goes");

    row();
    host_spin_hook = frame_freed;
    check(swap_reclaim(PHYS, &freed) == RMAP_BUSY && freed == 0,
          "a page freed before the cache takes it is left alone");
    check_given();

    row();
    host_spin_hook = frame_reread;
    check(swap_reclaim(PHYS, &freed) == RMAP_BUSY && freed == 0,
          "one whose frame a read from swap was given by then is left alone too");
    check_given();

    row();
    entry_goes = 1;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 0,
          "a page whose entry goes before its frame is settled is not freed twice");
    check_given();

    row();
    batched = 1;
    check(swap_reclaim(PHYS, &freed) == RMAP_UNMAPPED && freed == 0 && swap_cache_has(PHYS),
          "a page in an unmap batch waits in the cache for the flush");
    flush_goes = 1;
    check(swap_unmap_flushed(PHYS, 1) == 0,
          "one whose entry goes as the flush is done is not freed twice");
    check_given();

    row();
    batched = kept = 1;
    refs[PAGE] = 2;
    check(swap_reclaim(PHYS, &freed) == RMAP_BUSY && freed == 0 && swap_cache_has(PHYS),
          "a page that a second program maps waits in the cache for the flush");
    kept_goes();
    check(swap_unmap_flushed(PHYS, 0) == 1 && refs[PAGE] == 0 && !swap_cache_has(PHYS),
          "and is freed at the flush when that program has ended by then");
    check(out != 0 && swap_areas[0].inuse == 1, "with its slot in use, which its entry names");
    entry_free();
    check(swap_areas[0].inuse == 0, "until that entry goes too");

    row();
    batched = kept = 1;
    refs[PAGE] = 2;
    (void)swap_reclaim(PHYS, &freed);
    check(!swap_cache_ready(out), "which mincore does not count before the flush");
    check(swap_unmap_flushed(PHYS, 0) == 0 && refs[PAGE] == 2 && swap_cache_has(PHYS),
          "and stays in the cache while the second program still maps it");
    check(swap_cache_ready(out), "where mincore finds it in memory");

    group_rows();
    pool_rows();

    if (failures) {
        dprintf(2, "swap-hosttest: result: fail: %d rows\n", failures);
        return 1;
    }
    dprintf(1, "swap-hosttest: result: pass\n");
    return 0;
}

/* ---- what the rows do not reach, and what does nothing ---- */

uint32_t lru_shadow_bits(uintptr_t phys)
{
    (void)phys;
    return 0;
}

void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
{
    (void)a;
    (void)b;
    (void)bits;
}

void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

void aes_xts_decrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len)
{
    (void)x;
    (void)unit;
    (void)dst;
    (void)src;
    (void)len;
    UNREACHED;
}

void aes_xts_encrypt(const struct aes_xts *x, uint64_t unit, void *dst, const void *src,
                     uint32_t len)
{
    (void)x;
    (void)unit;
    (void)dst;
    (void)src;
    (void)len;
    UNREACHED;
}

uintptr_t alloc_frame(void)
{
    UNREACHED;
}

void free_frame(uintptr_t phys)
{
    (void)phys;
    UNREACHED;
}

int block_read_frames(block_device_t *device, uint64_t lba, uint32_t count, const uintptr_t *frames)
{
    (void)device;
    (void)lba;
    (void)count;
    (void)frames;
    UNREACHED;
}

int block_request_flags(block_device_t *device, int write, uint64_t lba, uint32_t count,
                        void *buffer, uint32_t flags)
{
    (void)device;
    (void)write;
    (void)lba;
    (void)count;
    (void)buffer;
    (void)flags;
    UNREACHED;
}

void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    (void)count;
    (void)phys;
    UNREACHED;
}

void kfree_pages(void *p, uint32_t count)
{
    (void)p;
    (void)count;
    UNREACHED;
}

void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    (void)phys;
    (void)flags;
    UNREACHED;
}

void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    (void)flags;
    UNREACHED;
}

process_t *kthread_create(const char *name, void (*entry_point)(void))
{
    (void)name;
    (void)entry_point;
    UNREACHED;
}

int lru_refault(uint32_t a, uint32_t b, uintptr_t phys)
{
    (void)a;
    (void)b;
    (void)phys;
    UNREACHED;
}

int lru_refault_workingset(uint32_t a, uint32_t b)
{
    (void)a;
    (void)b;
    UNREACHED;
}

void lru_set_anon_reclaim(int (*reclaim)(uintptr_t phys, int *freed))
{
    (void)reclaim;
    UNREACHED;
}

void mm_put(struct mm *mm)
{
    (void)mm;
    UNREACHED;
}

int paging_swap_entry(struct mm *mm, uintptr_t va, uintptr_t phys, uint32_t *left, void *arg)
{
    (void)mm;
    (void)va;
    (void)phys;
    (void)left;
    (void)arg;
    UNREACHED;
}

int paging_swap_unuse(struct mm *mm, int area)
{
    (void)mm;
    (void)area;
    UNREACHED;
}

void sched_give_way(void)
{
    UNREACHED;
}

int shmem_reclaim(uintptr_t phys, int *freed)
{
    (void)phys;
    (void)freed;
    UNREACHED;
}

int shmem_swap_setup(size_t frames)
{
    (void)frames;
    UNREACHED;
}

int shmem_swap_unuse(int area)
{
    (void)area;
    UNREACHED;
}

int signal_pending(void)
{
    UNREACHED;
}

int signal_kill_pending(void)
{
    UNREACHED;
}

uint64_t tick_count(void)
{
    UNREACHED;
}

void wait_queue_init_key(wait_queue_t *wq, const char *name, const struct lockdep_key *key)
{
    (void)wq;
    (void)name;
    (void)key;
    UNREACHED;
}

int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    UNREACHED;
}

int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    UNREACHED;
}

void zswap_area_off(int index)
{
    (void)index;
    UNREACHED;
}

void zswap_counts(struct zswap_counts *c)
{
    (void)c;
    UNREACHED;
}

int zswap_load(swap_slot_t s, uintptr_t phys, int writeback)
{
    (void)s;
    (void)phys;
    (void)writeback;
    UNREACHED;
}

void zswap_writeback_failed(void)
{
    UNREACHED;
}

void arch_irq_enable(void)
{
    UNREACHED;
}
