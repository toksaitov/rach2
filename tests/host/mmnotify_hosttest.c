/**
 * Host test of the address-space change notice (mm/notify.c) and of the
 * shrinkers reclaim asks (mm/pressure.c), with i686's `cpu.h`;
 * mmnotify64_hosttest.c runs the same rows with x86-64's.
 *
 * host-deps: rach2/sys/mm/vm.c rach2/sys/mm/frame.c rach2/sys/mm/notify.c
 * host-deps: rach2/sys/mm/pressure.c rach2/sys/mm/regions.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/mmap_lock_host.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/commit_none.c
 * host-deps: tests/host/compat/swap_none.c
 * host-deps: tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/tasklist_none.c
 * host-deps: tests/host/compat/space_walk_host.c
 * host-deps: tests/host/compat/relax_none.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 * host-cflags: -U__UINTPTR_TYPE__ -D__UINTPTR_TYPE__=unsigned
 * host-cflags: -U__INTPTR_TYPE__ -D__INTPTR_TYPE__=int
 * host-cflags: -U__SIZE_TYPE__ -D__SIZE_TYPE__=unsigned
 * host-cflags: -U__PTRDIFF_TYPE__ -D__PTRDIFF_TYPE__=int
 *
 * mm_model.h includes paging.c whole over a model of the page tables, and
 * pressure.c is the kernel's, over caches that give nothing back and a signal
 * path that reaches only the reap rows' victim. The rows: a registered range
 * is called for each change that overlaps it, with the part they share, its
 * count raised, and not for a change outside it or in another address space; a
 * range may unregister itself in its call, and one unregistered is called no
 * more; the end of the address space unregisters each range and calls it with
 * MMN_RELEASE and its whole range, an empty range among them. paging.c tells a
 * fork's write-protection of a private region (MMN_PROTECT), each copy a write
 * makes of a shared page (MMN_COW) and a device's taking back of its pages
 * (MMN_TRUNCATE), the last two counted under way across the notice
 * (`mmn_change_begin`) and the first, under the write lock, not. Below the min
 * mark, direct reclaim asks the shrinkers, the last registered first, for what
 * the caches did not give, one batch of 32 frames at most, and lets none
 * sleep; above it no one is asked. The unmapped pages of mapped files are
 * asked for their part of a batch while swap takes the rest, a few buffers for
 * theirs without swap until a round of direct reclaim finds no frame, and a
 * turn of
 * kswapd that gets nothing goes on until their walk has come round: past a run
 * of locked pages to the clean ones behind it, with a share that comes to
 * nothing too; and while a file's lock is held it looks again each tick for a
 * tenth of a second. A reclaim for a memory group goes on past the first end of
 * its walk, waits while pages are busy, and ends when there is nothing. Two
 * faults of one page interleaved across a file's fill, which lets the regions'
 * lock go, map it once, and a device's page taken back during the device's call
 * is asked for again. The first fault of an object that asks it maps its whole
 * region, up to the object's end, a batch at a time; a zap during a batch's
 * calls maps nothing of the batch, and a region cut short maps what remains. A
 * zap walk that waits for one space's lock zaps again a space that faulted the
 * object back in while it waited. The out-of-memory killer ends a process whose
 * space a reader holds past its end, and the next choice reaps the space: its
 * private pages are freed and its memfd's region removed, the memfd's pages
 * freed with it, while a disk file's shared region stays; a choice made during
 * the reap waits, as one does for a second when the regions' lock refuses the
 * reap, and the choice after waits for the space no more. For a kernel heap
 * with no addresses left the process whose end gives the heap the most is
 * ended, whatever memory another has, and the next only once it has given its
 * page tables back or a second is over; clean buffers and a run of the heap's
 * reserve spare it; and a call waits for the run it was refused, fails when
 * nobody can be ended, and has room made for it when it finds the run each time
 * and is refused again. `--lock-only` runs the rows of faults that let the
 * regions' lock go, and the walk, alone.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#define MM_MODEL_PRESSURE
#include "mm_model.h"

#include <setjmp.h>

#include "fs/debugfs.h"
#include "fs/procfs.h"
#include "fs/synthfs.h"
#include "mm/lru.h"
#include "mm/shmem.h"
#include "proc/ns.h"
#include "proc/sched.h"
#include "proc/tgroup.h"
#include "proc/wait_queue.h"
#include "timer.h"

#define VA (WIN_BASE)
#define VD (WIN_BASE + SPAN)
#define P  ((uintptr_t)PAGE_SIZE)
#define RW (VM_PROT_READ | VM_PROT_WRITE)

#ifdef RACH2_HOST_X86_64
#define NAME "mmnotify64-hosttest"
#else
#define NAME "mmnotify-hosttest"
#endif

/* ---- the caches reclaim asks first: they give nothing ---- */

static int irq_on, in_call;
/* The buffers of the buffer cache, and the most frames it was asked for at
 * once. */
static uint32_t cached_buffers, buffers_asked;

/* The kernel heap: the pages free in it, whether a run is among them, the runs
 * of its reserve that may be opened, and the clean buffers that make one. */
static struct {
    uint32_t room, opens, buffers;
    int run;
} heap;

/** The buffers of a row on the heap, which make a run there; or nothing, from
 * buffers that may give a frame at the next pass. */
uint32_t bcache_scan(uint32_t want, uint32_t scan, int can_write, uint32_t *written,
                     uint32_t *scanned, int *same)
{
    (void)scan;
    (void)can_write;
    (void)written;
    (void)scanned;
    buffers_asked = want > buffers_asked ? want : buffers_asked;
    *same = 0;
    if (heap.buffers != 0) {
        want = want < heap.buffers ? want : heap.buffers;
        heap.buffers -= want;
        heap.run = heap.buffers == 0;
        return want;
    }
    return 0;
}

/** Nothing, and nothing looked at. */
uint32_t dcache_shrink(uint32_t scan, uint32_t *scanned)
{
    (void)scan;
    *scanned = 0;
    return 0;
}

/** No change. */
uint64_t bcache_changes(void)
{
    return 0;
}

/** `cached_buffers` buffers. */
uint32_t bcache_resident(void)
{
    return cached_buffers;
}

/** Those a row has. */
uint32_t bcache_heap_spare(void)
{
    return heap.buffers;
}

/** A small machine's 256 MiB, on both architectures. */
uint32_t kheap_region_pages(void)
{
    return 65536u;
}

/** The region's, with no page past it. */
uint32_t kheap_most_pages(void)
{
    return 65536u;
}

/** As the row says, whatever the run's length. */
int kheap_finds(uint32_t count, uint32_t *room)
{
    (void)count;
    *room = heap.room;
    return heap.run;
}

/** Open one of the runs a row has left. */
int kheap_open_run(void)
{
    if (heap.opens == 0) {
        return 0;
    }
    heap.opens--;
    heap.run = 1;
    return 1;
}

/** No run of the heap's kept or waiting to be unmapped. */
uint32_t kheap_reclaimable(void)
{
    return 0;
}

/** The heap has its room. */
uint32_t kheap_lacks(uint32_t share)
{
    (void)share;
    return 0;
}

/** The heap has refused nothing. */
int kheap_refused(int clear)
{
    (void)clear;
    return 0;
}

/* The frames that the file page cache was last asked for, the pages it might
 * let go for them, and the frames it still gives. */
static uint32_t cache_asked, cache_turns, cache_gives;

/** As many of `cache_gives` as it is asked for, of which nothing is freed. */
uint32_t filecache_scan(uint32_t want, uint32_t turn, uint32_t scan, uint32_t *scanned, int *same)
{
    uint32_t gives = want < cache_gives ? want : cache_gives;

    (void)scan;
    (void)scanned;
    cache_asked = want;
    cache_turns = turn;
    cache_gives -= gives;
    *same = gives == 0;
    return gives;
}

/* The pages of the file page cache, and the frames that it, the tables of
 * mapped files or both hold. */
static uint32_t cached_files;
static size_t file_frames;

/** A change for each of the cache's pages. */
uint64_t filecache_changes(void)
{
    return cached_files;
}

/** `cached_files` pages. */
uint32_t filecache_pages(void)
{
    return cached_files;
}

/** `file_frames` frames. */
size_t lru_file_frames(void)
{
    return file_frames;
}

/** Nothing. */
uint32_t pc_shrink(uint32_t want, int can_write, uint32_t *written)
{
    (void)want;
    (void)can_write;
    (void)written;
    return 0;
}

/** No page held. */
uint32_t pc_resident(void)
{
    return 0;
}

/** No change. */
uint32_t pc_changes(void)
{
    return 0;
}

/* The pages on the file lists, the frames that mapped files hold, whether the
 * anonymous lists can be reclaimed, the file side's share of a batch, and the
 * frames that the files' unmapped pages were last asked for. */
static size_t listed_files, held_files;
static int swap_on;
static uint32_t file_share = LRU_SHARE_ONE / 2u;
static uint32_t unmapped_asked;

static uint64_t model_ticks;

/* The table that the walk of unmapped pages goes over: a run of locked pages
 * and the clean ones behind it, which are frames the walk gives back; whether
 * the file's lock is held, and the ticks after which it is let go, 0 for never;
 * the entry the walk is at, its passes and the ticks waited for the lock. */
static struct {
    uint32_t locked, clean, at, passes, unlock_after, turns;
    uintptr_t *frames;
    int held;
} walk;

/* The pages the scans of the file lists have looked at, and their count when a
 * share was first asked for by the kinds' sizes alone, NOT_YET before. */
#define NOT_YET 0xFFFFFFFFu
static uint32_t files_looked, equal_at = NOT_YET;

/** `listed_files` pages on the inactive file list, and no other. */
void lru_counts(struct lru_counts *c)
{
    k_memset(c, 0, sizeof(*c));
    c->pages[LRU_INACTIVE_FILE] = listed_files;
    c->scan_file = files_looked;
}

/** `held_files` frames in the tables of mapped files. */
void shmem_counts(struct shmem_counts *c)
{
    k_memset(c, 0, sizeof(*c));
    c->disk = held_files;
}

/** The clean pages of `walk` that the pass comes to, and what it was asked
 * for. A file whose lock is held is passed over at one look. */
uint32_t filemap_scan(uint32_t want, uint32_t scan, uint32_t *scanned, int *ended, int *same)
{
    uint32_t freed = 0, looks = 0;

    unmapped_asked = want;
    walk.passes++;
    if (walk.held) {
        mem_reclaim_busy();
        looks = 1;
        walk.at = walk.locked + walk.clean;
    }
    while (freed < want && looks < scan && walk.at < walk.locked + walk.clean) {
        looks++;
        if (walk.at < walk.locked) {
            walk.at++;
        } else {
            free_frame(walk.frames[--walk.clean]);
            freed++;
        }
    }
    *scanned = looks;
    *ended = looks < scan && freed < want;
    *same = 0;
    if (*ended) {
        walk.at = 0;
    }
    return freed;
}

/** `filemap_scan` for a group, from the walk's one place. */
uint32_t filemap_scan_group(struct filemap_hand *hand, uint32_t want, uint32_t scan,
                            uint32_t *scanned, int *ended)
{
    int same;

    (void)hand;
    return filemap_scan(want, scan, scanned, ended, &same);
}

/** Nothing, from empty lists. */
uint32_t lru_shrink(uint32_t want, uint32_t file, uint32_t scan, int give_way, uint32_t *scanned)
{
    (void)want;
    (void)file;
    (void)scan;
    (void)give_way;
    (void)scanned;
    return 0;
}

/** Without swap the anonymous lists cannot be reclaimed. */
int lru_anon_reclaimable(void)
{
    return swap_on;
}

/** `file_share` of the batch to the file side, all of it without swap. */
uint32_t lru_file_share(size_t caches, int equal, size_t *lists)
{
    (void)caches;
    equal_at = equal && equal_at == NOT_YET ? files_looked : equal_at;
    *lists = listed_files;
    return swap_on ? file_share : LRU_SHARE_ONE;
}

/** No working set to read back. */
void lru_snapshot_refaults(void)
{}

/* ---- the kernel's services reclaim starts with: none runs ---- */

/* The process that runs kswapd in its rows, its entry, whether it has taken its
 * wake, and where its next wait goes. */
static process_t *kswapd_proc;
static void (*kswapd_entry)(void);
static int kswapd_ran;
static jmp_buf kswapd_waits;

/** `kswapd_proc`, which is none but in kswapd's rows: the others reclaim in the
 * caller alone. */
process_t *kthread_create(const char *name, void (*entry)(void))
{
    (void)name;
    kswapd_entry = entry;
    return kswapd_proc;
}

/** Nothing: sysctl is not part of the model. */
int sysctl_register(const struct sysctl_def *def)
{
    (void)def;
    return 0;
}

/** Nothing: debugfs is not part of the model. */
int32_t debugfs_create_text(const char *path, uint32_t mode, const struct debugfs_text_ops *ops,
                            void *data)
{
    (void)path;
    (void)mode;
    (void)ops;
    (void)data;
    return 0;
}

/** A clock that does not move. */
uint32_t timer_now_us(void)
{
    return 0;
}

/** No timed wait. */
int64_t proc_wait_set(uint64_t tick, int64_t ns, uint32_t steps, int fresh)
{
    (void)tick;
    (void)ns;
    (void)steps;
    (void)fresh;
    return 0;
}

/** Nothing to set up. */
void wait_queue_init_key(wait_queue_t *wq, const char *name, const struct lockdep_key *key)
{
    (void)wq;
    (void)name;
    (void)key;
}

/* The processes of the heap's rows, NULL in the others, the throttle's waits so
 * far, and the one in which the heap's victim ends. */
static process_t *heapers;
static uint32_t throttled, ends_at;
static struct mm *ending;

/** No wait: the model runs one thread, so a throttle's wait ends at once; in a
 * row on the heap its victim may end meanwhile and leave its tables' room. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)wq;
    (void)cond;
    (void)arg;
    (void)name;
    throttled++;
    if (heapers && throttled > 1000u) {
        __builtin_trap(); /* a wait for the heap without end */
    }
    if (ending && throttled == ends_at) {
        ending->oom_victim = MM_OOM_ENDED;
        mem_oom_freed(ending);
        heap.run = 1;
    }
    return 0;
}

/** No wait: the model runs one thread, so a shrinker has no other user; but for
 * reclaim's wait for the lock of `walk`'s file, during which a tick passes and
 * the lock may be let go. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (!cond(arg)) {
        model_ticks++;
        if (!walk.held || !cond(arg)) {
            __builtin_trap();
        }
        walk.held = ++walk.turns != walk.unlock_after;
    }
    return 0;
}

/** kswapd's wait for a wake: none before its turn, and after it the way back to
 * the row. */
int wq_wait_event_idle(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    if (kswapd_ran) {
        longjmp(kswapd_waits, 1);
    }
    kswapd_ran = 1;
    return 0;
}

/** Nobody to wake. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** As a row sets. */
int kirq_enabled(void)
{
    return irq_on;
}

/** As a row sets. */
int proc_in_syscall(void)
{
    return in_call;
}

/* ---- the out-of-memory path: the reap's rows choose a victim, and no row
 * takes memory down to the reserve ---- */

/** 0: the model has no kernel thread. */
int proc_is_kthread(const process_t *p)
{
    (void)p;
    return 0;
}

/** 0: no process of the model holds a capability. */
int ns_capable(const process_t *p, const struct userns *ns, uint32_t cap)
{
    (void)p;
    (void)ns;
    (void)cap;
    return 0;
}

/* The processes of the heap's rows, with a space each, whose directories no
 * translation goes through, and the page tables each has. */
#define HEAPERS 5
static page_dir_t heaper_dir[HEAPERS];
static uint32_t heaper_tables[HEAPERS];

/** What a row gave a process of the heap's; for any other 0, so that the score
 * counts no page tables. */
unsigned long mmu_user_table_pages(const page_dir_t *dir)
{
    return dir >= heaper_dir && dir < heaper_dir + HEAPERS ? heaper_tables[dir - heaper_dir] : 0;
}

/* The time in ticks, which the reap's rows move. */
/** The model's time. */
uint64_t tick_count(void)
{
    return model_ticks;
}

/** `n` divided by `d`, with the remainder in `*rem` when it is not NULL. */
uint64_t tick_div64(uint64_t n, uint64_t d, uint64_t *rem)
{
    if (rem) {
        *rem = n % d;
    }
    return n / d;
}

/** The model's records stay for its whole run, so none is counted. */
void proc_ref_get(process_t *p)
{
    (void)p;
}

/** Let go of a record that `proc_ref_get` did not count. */
void proc_ref_put(process_t *p)
{
    (void)p;
}

/** NULL: no row looks a process up by its id. */
process_t *get_process(uint32_t pid)
{
    (void)pid;
    return NULL;
}

/** 0: /proc is not part of the model. */
int proc_file_register(const struct proc_file_def *def)
{
    (void)def;
    return 0;
}

/** Nothing: /proc is not part of the model. */
void procfs_put_char(struct procfs_text *t, char c)
{
    (void)t;
    (void)c;
}

/** Nothing: /proc is not part of the model. */
void procfs_put_u64(struct procfs_text *t, uint64_t v)
{
    (void)t;
    (void)v;
}

/* The process the killer may end, which the reap's rows name, and the
 * SIGKILLs it was sent; and which of `heapers`, any of which it may end, it
 * ended last. */
static process_t *oom_target;
static uint32_t oom_signals;
static int heap_ended = -1;

/** `p` when it is the row's target, NULL for every other process. */
process_t *signal_process_target(process_t *p)
{
    return p == oom_target || (heapers && p >= heapers && p < heapers + HEAPERS) ? p : NULL;
}

/** Count a SIGKILL to the row's target. */
void signal_post_multi(process_t *target, int signo, const struct k_siginfo *info)
{
    (void)info;
    oom_signals += target == oom_target && signo == SIGKILL;
    if (target != oom_target && signo == SIGKILL) {
        heap_ended = (int)(target - heapers);
        ending = target->mm;
    }
}

/** None: the model's thread, which no row ends, waits for no frame in a
 * system call (`mem_call_wait`). */
int signal_kill_pending(void)
{
    return 0;
}

/** Nothing: the model runs one thread. */
void schedule(void)
{}

/* ---- the ranges' calls ---- */

#define CALLS 16

/* A call a range had, with mm_a's count of page changes under way then. */
struct call {
    struct mmn_range *r;
    int event;
    uintptr_t start, end;
    uint32_t changing;
};

static struct call calls[CALLS];
static uint32_t ncalls;

/** Record the call. */
static void record(struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    if (ncalls < CALLS) {
        calls[ncalls].r = r;
        calls[ncalls].event = event;
        calls[ncalls].start = start;
        calls[ncalls].end = end;
        calls[ncalls].changing = mm_a.changing;
    }
    ncalls++;
}

/** Record the call, and take the range off from the call itself. */
static void record_once(struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    record(r, event, start, end);
    mmn_leave(r);
}

static const struct mmn_ops ops = {record};
static const struct mmn_ops once_ops = {record_once};

/** Whether call `i` was of `r` with `event` over [start, end). */
static int had(uint32_t i, struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    return i < ncalls && i < CALLS && calls[i].r == r && calls[i].event == event &&
           calls[i].start == start && calls[i].end == end;
}

/* ---- the rows ---- */

/** Calls with the part a change and a range share; none outside, none for
 * another space, none after an unregister; a range leaves in its own call. */
static void notify_rows(void)
{
    struct mmn_range r1, r2, r3;
    int owner;

    mmn_register(&mm_a, &r1, VA, VA + 4 * P, &ops, &owner);
    mmn_register(&mm_a, &r2, VA + 2 * P, VA + 6 * P, &ops, NULL);
    check(r1.mm == &mm_a && r1.owner == &owner && r1.seq == 0, "a range is registered");
    ncalls = 0;
    mmn_notify(&mm_a, MMN_PROTECT, VA + 3 * P, VA + 5 * P);
    check(ncalls == 2 &&
              (had(0, &r1, MMN_PROTECT, VA + 3 * P, VA + 4 * P) ||
               had(1, &r1, MMN_PROTECT, VA + 3 * P, VA + 4 * P)) &&
              (had(0, &r2, MMN_PROTECT, VA + 3 * P, VA + 5 * P) ||
               had(1, &r2, MMN_PROTECT, VA + 3 * P, VA + 5 * P)) &&
              r1.seq == 1 && r2.seq == 1,
          "a change over both ranges calls each with the part it shares");
    ncalls = 0;
    mmn_notify(&mm_a, MMN_UNMAP, VA + 6 * P, VA + 8 * P);
    mmn_notify(&mm_a, MMN_DROP, VA, VA);
    mmn_notify(&mm_b, MMN_UNMAP, VA, VA + 8 * P);
    check(ncalls == 0 && r2.seq == 1,
          "a change past the ranges, an empty one or one in another space calls none");
    mmn_notify(&mm_a, MMN_DROP, VA + 5 * P, VA + 9 * P);
    check(ncalls == 1 && had(0, &r2, MMN_DROP, VA + 5 * P, VA + 6 * P), "a change over the end");

    mmn_register(&mm_a, &r3, VA, VA + P, &once_ops, NULL);
    ncalls = 0;
    mmn_notify(&mm_a, MMN_UNMAP, VA, VA + 8 * P);
    check(ncalls == 3 && !mmn_live(&r3), "a range that leaves in its own call ends the walk no "
                                         "sooner");
    ncalls = 0;
    mmn_notify(&mm_a, MMN_UNMAP, VA, VA + 8 * P);
    check(ncalls == 2, "and is called no more");
    mmn_unregister(&r3);
    check(r3.mm == NULL, "its owner's unregister lets the space's record go");
    mmn_unregister(&r2);
    mmn_unregister(&r2);
    ncalls = 0;
    mmn_notify(&mm_a, MMN_TRUNCATE, VA, VA + 8 * P);
    check(ncalls == 1 && had(0, &r1, MMN_TRUNCATE, VA, VA + 4 * P),
          "an unregistered range, twice over, is called no more");

    mmn_register(&mm_a, &r2, 0, 0, &ops, NULL);
    ncalls = 0;
    mmn_notify(&mm_a, MMN_UNMAP, 0, ~(uintptr_t)0);
    check(ncalls == 1, "an empty range hears no change");
    ncalls = 0;
    mmn_release(&mm_a);
    check(ncalls == 2 && mm_a.notify == NULL && !mmn_live(&r1) && !mmn_live(&r2) &&
              (had(0, &r1, MMN_RELEASE, VA, VA + 4 * P) ||
               had(1, &r1, MMN_RELEASE, VA, VA + 4 * P)) &&
              (had(0, &r2, MMN_RELEASE, 0, 0) || had(1, &r2, MMN_RELEASE, 0, 0)),
          "the end calls each range with MMN_RELEASE and its whole range, and takes it off");
    mmn_unregister(&r1);
    mmn_unregister(&r2);
    ncalls = 0;
    mmn_notify(&mm_a, MMN_UNMAP, VA, VA + 8 * P);
    check(ncalls == 0, "after the end no range is called");
}

/* A device object of two pages above the counted frames. */
#define DEV_FRAME (FRAMES + 16u)

static int dev_obj;

/** The device's frame for page `pgoff`. */
static int dev_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    (void)obj;
    if (pgoff >= 4) {
        return -1;
    }
    *phys = (uintptr_t)(DEV_FRAME + pgoff) * PAGE_SIZE;
    return 0;
}

/** Nothing. */
static void dev_put(void *obj)
{
    (void)obj;
}

static const struct vm_device_ops dev_ops = {dev_page, dev_put, NULL, 0, NULL};

/** A fork's write-protection, a write's copy and a device's taking back of
 * its pages are told. The copy and the taking back, made by a holder of
 * the regions' lock to read, count themselves under way across the notice
 * (`mmn_change_begin`), as Linux's mmu_notifier_invalidate_range_start and
 * _end bracket them (mm/memory.c:3384, 3460); the fork, under the
 * write lock, does not. */
static void paging_rows(void)
{
    struct mmn_range ra, rd;
    vma_t vma;
    uint32_t changes;

    check(vm_insert(&mm_a.vm, VA, VA + 4 * P, RW, VM_ANON) == 0 &&
              resolve_held(&mm_a, VA, 1, ~(uintptr_t)0) == 1 &&
              resolve_held(&mm_a, VA + P, 1, ~(uintptr_t)0) == 1,
          "two pages of a private region are written");
    k_memset(&vma, 0, sizeof(vma));
    vma.end = 4 * P;
    vma.prot = RW;
    vma.type = VM_SHARED;
    check(vm_device_map(&vma, &dev_ops, &dev_obj, VM_PROT_UC) == 0 &&
              vm_insert_file(&mm_a.vm, VD, VD + 4 * P, vma.prot, vma.type, vma.file, vma.pgoff) ==
                  0,
          "a device's four pages are mapped");
    vm_file_put(vma.file);
    check(resolve_held(&mm_a, VD + 2 * P, 1, ~(uintptr_t)0) == 1, "a device page faults in");

    mmn_register(&mm_a, &ra, VA, VA + 4 * P, &ops, NULL);
    mmn_register(&mm_a, &rd, VD, VD + 4 * P, &ops, NULL);
    ncalls = 0;
    changes = mm_a.changes;
    check(paging_fork_copy(&mm_a, &dir_b) == 0 && vm_copy(&mm_b.vm, &mm_a.vm) == 0, "fork copies");
    check(ncalls == 1 && had(0, &ra, MMN_PROTECT, VA, VA + 4 * P),
          "the fork tells the private region's write-protection, and not the shared device's");
    check(calls[0].changing == 0 && mm_a.changes == changes,
          "the fork, under the write lock, counts no page change");
    ncalls = 0;
    check(resolve_held(&mm_a, VA + P, 1, ~(uintptr_t)0) == 1 &&
              had(0, &ra, MMN_COW, VA + P, VA + 2 * P) && ncalls == 1,
          "a write to a shared page copies it and tells its page");
    check(calls[0].changing == 1 && mm_a.changing == 0 && mm_a.changes == changes + 1,
          "the copy is counted under way at its notice and finished after its entry");
    check(resolve_held(&mm_b, VA, 1, ~(uintptr_t)0) == 1 && ncalls == 1,
          "a copy in the child tells the parent's range nothing");
    check(resolve_held(&mm_a, VA, 1, ~(uintptr_t)0) == 1 && ncalls == 1 &&
              !(pte_of(&dir_a, VA) & PTE_COW),
          "a write to a page now the parent's alone makes no copy and tells nothing");

    ncalls = 0;
    changes = mm_a.changes;
    paging_zap_device(&dev_obj, 1, 2);
    check(ncalls == 1 && had(0, &rd, MMN_TRUNCATE, VD + P, VD + 3 * P) &&
              pte_of(&dir_a, VD + 2 * P) == 0,
          "a device's taking back of two pages tells their range and unmaps them");
    check(calls[0].changing == 1 && mm_a.changing == 0 && mm_a.changes == changes + 1,
          "the taking back is counted under way at its notice and finished after its unmap");
    mmn_release(&mm_a);
}

/* A shrinker that holds frames and frees what it is asked for. */
struct holder {
    struct mem_shrinker s; /* first, so that the shrinker is the record */
    uintptr_t frames[256];
    uint32_t held;
    uint32_t asked, last_want;
    int last_sleep;
};

static struct holder sh1, sh2;

/** Free up to `want` frames of those held. */
static uint32_t shrink(struct mem_shrinker *s, uint32_t want, int may_sleep)
{
    struct holder *h = (struct holder *)s;
    uint32_t n = 0;

    h->asked++;
    h->last_want = want;
    h->last_sleep = may_sleep;
    while (n < want && h->held > 0) {
        free_frame(h->frames[--h->held]);
        n++;
    }
    return n;
}

/** Fill `h` with `n` frames. */
static void hold(struct holder *h, uint32_t n)
{
    while (h->held < n) {
        h->frames[h->held++] = alloc_frame();
    }
}

/** Take frames until fewer than the min mark are free; they go in `taken`,
 * whose count is returned. */
static uint32_t drain(uintptr_t *taken, uint32_t most)
{
    uint32_t n = 0;

    while (n < most && frame_free_count() >= mem_wmark_min()) {
        taken[n++] = alloc_frame();
    }
    return n;
}

/** The pages of mapped files that no entry maps, half of the file side's here
 * and the file side half of the batch, are asked for a quarter of it while swap
 * takes the rest, for all of it when nothing else can, and for a part still
 * when the lists have as many pages as the files hold. */
static void unmapped_rows(void)
{
    static uintptr_t taken[FRAMES];
    uint32_t n = drain(taken, FRAMES), i, batch;
    size_t before = frame_free_count();

    proc_a_cred.euid = 1000;
    irq_on = in_call = 1;
    batch = mem_wmark_high() - before < 32u ? (uint32_t)(mem_wmark_high() - before) : 32u;
    held_files = 8192;
    listed_files = 4096;
    mem_balance();
    check(unmapped_asked == batch, "without swap the unmapped pages are asked for a whole batch");
    swap_on = 1;
    mem_balance();
    check(unmapped_asked == batch / 4u, "with swap for their part of the file side's share");
    listed_files = held_files;
    unmapped_asked = 0;
    for (i = 0; i < 8u; i++) {
        mem_balance();
    }
    check(unmapped_asked != 0 && unmapped_asked <= batch / 8u,
          "and for a small part when the lists seem to have every page");
    held_files = listed_files = 0;
    swap_on = irq_on = in_call = 0;
    proc_a_cred.euid = 0;
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
}

/* The frames that the page lists were last asked for, and those of them that
 * their file lists were. */
static uint32_t lists_asked, lists_files;

/** Nothing, from page lists that keep what they were asked for, at whose file
 * pages the scan looks as far as it may. */
static uint32_t lists_scan(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    lists_asked = sc->want;
    lists_files = sc->file;
    files_looked += sc->scan;
    sc->scanned = sc->scan;
    return 0;
}

/** The file page cache is asked for its part of the file side's share by all
 * its pages and may let go as many and no more, and the page lists make up on
 * their file lists what it fell short of, so that the anonymous lists are asked
 * for their own part alone. A frame that the cache and the lists both have
 * counts once in what reclaim could free. */
static void share_rows(void)
{
    static struct mem_shrinker lists = MEM_SHRINKER_INIT("lists", NULL, lists_scan, NULL);
    static uintptr_t taken[FRAMES];
    uint32_t n = drain(taken, FRAMES), i, batch;
    size_t before = frame_free_count();

    mem_shrinker_register(&lists);
    proc_a_cred.euid = 1000;
    irq_on = in_call = swap_on = 1;
    batch = mem_wmark_high() - before < 32u ? (uint32_t)(mem_wmark_high() - before) : 32u;
    cached_files = 2048;
    listed_files = 3072;
    file_frames = 4096;
    mem_balance();
    check(cache_asked == batch / 4u && cache_turns == cache_asked,
          "the cache is asked for its part of the file side and passes no more pages");
    check(lists_asked == batch && lists_files == batch / 2u,
          "the file lists owe what the cache did not give, and the anonymous ones their own part");
    cached_files++;
    cache_gives = batch / 4u;
    mem_balance();
    check(lists_asked == batch - batch / 4u && lists_files == batch / 4u,
          "and the rest of the file side when it gave its part");
    mem_shrinker_unregister(&lists);
    swap_on = irq_on = in_call = 0;
    proc_a_cred.euid = 0;
    cached_files = (uint32_t)(mem_wmark_high() - before) - 1u;
    listed_files = held_files = file_frames = cached_files;
    check(mem_reclaim_tiny(), "a file's frame counts once in what reclaim could free");
    listed_files = held_files = file_frames = ++cached_files;
    check(!mem_reclaim_tiny(), "and one more reaches the high watermark");
    listed_files = held_files = file_frames = cached_files = 0;
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
}

/* The looks that `anon_scan` still takes, one a call. */
static uint32_t anon_looks;

/** Nothing, from anonymous lists whose pages all stay. */
static uint32_t anon_scan(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    sc->scanned = anon_looks != 0;
    anon_looks -= anon_looks != 0;
    return 0;
}

/** One turn of kswapd over a table of `locked` locked pages and, behind them,
 * `clean` of the `n` frames of `taken`, the file's lock held with `held`, for
 * that many ticks when it is above 1: the frames it gave back, with the passes
 * of the walk and the ticks waited in `walk`. */
static uint32_t kswapd_turn(uint32_t locked, uint32_t clean, uintptr_t *taken, uint32_t n, int held)
{
    process_t *p = current_proc;

    k_memset(&walk, 0, sizeof(walk));
    walk.locked = locked;
    walk.clean = clean;
    walk.frames = taken + n - clean;
    walk.held = held != 0;
    walk.unlock_after = held > 1 ? (uint32_t)held : 0u;
    held_files = locked + clean;
    current_proc = kswapd_proc;
    kswapd_ran = 0;
    if (setjmp(kswapd_waits) == 0) {
        kswapd_entry();
    }
    current_proc = p;
    held_files = 0;
    return clean - walk.clean;
}

/* The locked pages of kswapd's rows: sixteen of its batches of 512 entries, the
 * last one not full, come over them. */
#define LOCKED 8000u

/** Every frame is the group's. */
static int any_group(int group, const void *arg)
{
    (void)group;
    (void)arg;
    return 1;
}

/** A reclaim for a memory group at its limit, over `walk`: it takes the pages
 * behind a run of locked ones, also when its walk begins behind them and so
 * ends once with nothing; it waits for a file's lock until the tick it is
 * given; and it ends with no wait when there is nothing to take. The frames it
 * gives back leave the `*n` of `taken`. */
static void group_rows(uintptr_t *taken, uint32_t *n)
{
    static struct filemap_hand hand;
    struct mem_target t;
    uint64_t until = model_ticks + 2u * TICK_HZ;

    k_memset(&t, 0, sizeof(t));
    t.in = any_group;
    t.files = 1;
    t.hand = &hand;
    k_memset(&walk, 0, sizeof(walk));
    walk.locked = LOCKED;
    walk.clean = 8;
    walk.frames = taken + *n - 8;
    walk.at = LOCKED + 8u;
    check(mem_reclaim_in_whole(&t, 4, until) == 4 && walk.clean == 4 && walk.turns == 0,
          "a group's reclaim goes on past the first end of its walk to the pages it wants");
    walk.held = 1;
    walk.unlock_after = 5;
    check(mem_reclaim_in_whole(&t, 4, until) == 4 && walk.clean == 0 && walk.turns == 5,
          "and waits for the lock of a file");
    *n -= 8;
    check(mem_reclaim_in_whole(&t, 4, until) == 0 && walk.turns == 5,
          "with no page it ends at once");
    walk.clean = 3;
    walk.frames = taken + *n - 3;
    check(mem_reclaim_in_whole(&t, 4, until) == 3 && walk.turns == 5,
          "a group with fewer pages than it wants gives those");
    *n -= 3;
    walk.held = 1;
    walk.unlock_after = 0;
    until = model_ticks + 7u;
    check(mem_reclaim_in_whole(&t, 4, until) == 0 && walk.turns == 5u + 7u,
          "and while a lock stays held it waits until the tick it was given");
    walk.held = 0;
}

/** kswapd's turn goes on past the batches that give nothing to the clean pages
 * behind a run of locked ones, on lists that hold no page; it asks for them too
 * when the file side's share is nothing, and it ends when there are none or
 * none can be reached. Batches that give nothing divide by the kinds' sizes
 * alone at once, and beside a file whose lock is held once the file lists have
 * turned. */
static void kswapd_rows(void)
{
    static struct mem_shrinker lists = MEM_SHRINKER_INIT("lists", NULL, lists_scan, NULL);
    static uintptr_t taken[FRAMES];
    static struct mem_shrinker anon = MEM_SHRINKER_INIT("anon", NULL, anon_scan, NULL);
    static process_t thread;
    uint32_t n, want, got, i;

    n = drain(taken, FRAMES);
    irq_on = 1;
    kswapd_proc = &thread;
    mem_start();
    want = (uint32_t)(mem_wmark_high() - frame_free_count());
    got = kswapd_turn(LOCKED, want, taken, n, 0);
    n -= got;
    check(got == want && frame_free_count() == mem_wmark_high(),
          "kswapd's turn goes past a run of locked pages to the clean ones behind it");
    n += drain(taken + n, FRAMES - n);
    want = (uint32_t)(mem_wmark_high() - frame_free_count());
    swap_on = 1;
    file_share = 0;
    anon_looks = 1000;
    mem_shrinker_register(&anon);
    got = kswapd_turn(LOCKED, want, taken, n, 0);
    n -= got;
    check(got == want, "and does so when the files' share of a batch comes to nothing");
    swap_on = 0;
    mem_shrinker_unregister(&anon);
    file_share = LRU_SHARE_ONE / 2u;
    n += drain(taken + n, FRAMES - n);
    check(kswapd_turn(LOCKED, 0, taken, n, 0) == 0 && walk.passes == 32,
          "with none behind it the turn ends once the walk has come round");
    check(kswapd_turn(LOCKED, 1, taken, n, 1) == 0 && walk.turns == TICK_HZ / 10u,
          "and after a tenth of a second over a file whose lock stays held");
    want = (uint32_t)(mem_wmark_high() - frame_free_count());
    got = kswapd_turn(0, want, taken, n, 3);
    n -= got;
    check(got == want && walk.turns == 3, "whose pages it takes once the lock is let go");
    n += drain(taken + n, FRAMES - n);
    mem_shrinker_register(&lists);
    listed_files = 4096;
    files_looked = 0;
    equal_at = NOT_YET;
    (void)kswapd_turn(LOCKED, 0, taken, n, 0);
    check(equal_at != 0 && equal_at < listed_files,
          "a batch that gives nothing has the next ones divide by the kinds' sizes alone");
    files_looked = 0;
    equal_at = NOT_YET;
    (void)kswapd_turn(LOCKED, 0, taken, n, 1);
    check(equal_at >= listed_files && equal_at < 2u * listed_files,
          "and beside a file whose lock is held once the file lists have turned");
    listed_files = files_looked = 0;
    mem_shrinker_unregister(&lists);
    group_rows(taken, &n);
    kswapd_proc = NULL;
    mem_start();
    irq_on = 0;
    k_memset(&walk, 0, sizeof(walk));
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
}

/** Without swap a few buffers beside many pages of mapped files are asked for
 * their part of a batch while the pages give frames and in every batch of
 * kswapd's, so that the buffers that say where a file lies stay in memory while
 * its pages turn over, and for all of it once a round of direct reclaim has
 * found no frame. */
static void buffer_rows(void)
{
    static uintptr_t taken[FRAMES];
    static process_t thread;
    uint32_t n = drain(taken, FRAMES), i, got;

    cached_buffers = 64;
    proc_a_cred.euid = 1000;
    irq_on = in_call = 1;
    held_files = 8192;
    walk.frames = taken + n - 64u;
    walk.clean = 64;
    buffers_asked = 0;
    mem_balance();
    n -= 64u - walk.clean;
    check(walk.clean < 64u && buffers_asked <= 1u,
          "without swap a few buffers are not asked for a batch that mapped files' pages give");
    n += drain(taken + n, FRAMES - n);
    walk.clean = 0;
    buffers_asked = 0;
    mem_balance();
    check(buffers_asked > 1u, "and are asked for all of it when a direct round found no frame");
    proc_a_cred.euid = 0;
    in_call = 0;
    kswapd_proc = &thread;
    mem_start();
    buffers_asked = 0;
    got = kswapd_turn(LOCKED, 0, taken, n, 1);
    check(got == 0 && walk.passes != 0 && buffers_asked <= 1u,
          "but not by kswapd, whose batches give nothing while a file's lock is held");
    kswapd_proc = NULL;
    mem_start();
    irq_on = 0;
    cached_buffers = 0;
    k_memset(&walk, 0, sizeof(walk));
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
}

/** Direct reclaim, below the min mark, asks the shrinkers, the last
 * registered first, for what the caches did not give, one batch of 32
 * frames at most and short of the high mark, and lets none sleep, since
 * only kswapd writes back; above the min mark none is asked. The model's
 * thread is an ordinary user's meanwhile, since one with privilege takes
 * from the reserve without reclaiming while half of it is left
 * (`reserve_entitled`). */
static void shrinker_rows(void)
{
    static uintptr_t taken[FRAMES];
    uint32_t n, i;
    size_t before, batch;

    proc_a_cred.euid = 1000;
    sh1.s.shrink = shrink;
    sh2.s.shrink = shrink;
    mem_shrinker_register(&sh1.s);
    mem_shrinker_register(&sh2.s);
    hold(&sh1, 200);
    hold(&sh2, 8);
    mem_balance();
    check(sh1.asked == 0 && sh2.asked == 0, "above the min mark no shrinker is asked");

    n = drain(taken, FRAMES);
    check(frame_free_count() < mem_wmark_min(), "free frames are below the min mark");
    before = frame_free_count();
    batch = mem_wmark_high() - before < 32u ? mem_wmark_high() - before : 32u;
    logged = 0;
    irq_on = in_call = 1;
    mem_balance();
    check(sh2.asked == 1 && sh2.held == 0 && sh2.last_sleep == 0 && sh1.asked == 1 &&
              sh1.last_want == sh2.last_want - 8 && sh2.last_want == batch,
          "the last registered is asked first, and the other for the rest of a batch, and"
          " neither may sleep");
    check(frame_free_count() == before + batch && logged == 1,
          "a direct reclaim gives back one batch and says what it got");

    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
    hold(&sh1, 200);
    hold(&sh2, 8);
    n = drain(taken, FRAMES);
    irq_on = 0;
    sh1.asked = sh2.asked = 0;
    mem_balance();
    check(sh2.asked == 1 && sh2.last_sleep == 0 && sh1.asked == 1 && sh1.last_sleep == 0,
          "from a fault no shrinker may sleep");
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
    mem_shrinker_unregister(&sh2.s);
    n = drain(taken, FRAMES);
    sh1.asked = sh2.asked = 0;
    mem_balance();
    check(sh2.asked == 0 && sh1.asked >= 1,
          "the first of two on the list, once unregistered, is asked no more, and the other is");
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
    mem_shrinker_unregister(&sh1.s);
    mem_shrinker_unregister(&sh1.s);
    while (sh1.held > 0) {
        free_frame(sh1.frames[--sh1.held]);
    }
    while (sh2.held > 0) {
        free_frame(sh2.frames[--sh2.held]);
    }
    n = drain(taken, FRAMES);
    sh1.asked = 0;
    mem_balance();
    check(sh1.asked == 0, "an unregistered shrinker is asked no more");
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
    proc_a_cred.euid = 0;
}

/** The protection keys are off in the host test, as on a processor without
 * them. */
int fpu_pkeys(void)
{
    return 0;
}

/** PKRU with the keys off. */
uint32_t fpu_pkru(void)
{
    return 0;
}

/** Run every row; 0 when each passes, 1 otherwise. */
/* ---- faults that let the regions' lock go across a fill ---- */

#define VF (WIN_BASE + 2 * SPAN)
#define VZ (WIN_BASE + 3 * SPAN)

static int race_fills, race_inner;

/**
 * The fill of a file whose first read lets a second fault of the same page
 * run meanwhile, as another thread's would while the first sleeps in the
 * disk with the regions' lock let go: the second backs the page first.
 */
static int race_fill(struct vm_file *f, uint32_t pgoff, uintptr_t phys)
{
    (void)f;
    (void)pgoff;
    (void)phys;
    if (race_fills++ == 0) {
        race_inner = resolve_held(&mm_a, VF, 0, ~(uintptr_t)0);
    }
    return 0;
}

static struct vm_file race_file = {1, race_fill, NULL, NULL, NULL, NULL, NULL};

static int zobj, zap_calls;

/** The device's page, whose first call takes the object's pages back from
 * every space, as a driver's move of the page would on another thread
 * between the call and the fault's mapping. */
static int zap_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    (void)obj;
    if (zap_calls++ == 0) {
        paging_zap_device(&zobj, 0, 4);
    }
    *phys = (uintptr_t)(DEV_FRAME + 2u + pgoff) * PAGE_SIZE;
    return 0;
}

static const struct vm_device_ops zap_ops = {zap_page, dev_put, NULL, 0, NULL};

/** Two faults of one page interleaved across a file's fill map the page
 * once, the later finding it backed and giving its own frame back; and a
 * fault whose device's page was taken back during its call maps nothing
 * from that call and asks again. */
static void lock_rows(void)
{
    uint32_t free_before = (uint32_t)frame_free_count();
    uint32_t zaps;
    pte_t e;
    vma_t vma;
    int rc;

    check(vm_insert_file(&mm_a.vm, VF, VF + 2 * P, VM_PROT_READ, VM_FILE, &race_file, 0) == 0,
          "a file's two pages are mapped");
    rc = resolve_held(&mm_a, VF, 0, ~(uintptr_t)0);
    e = pte_of(&dir_a, VF);
    check(rc == 1 && race_inner == 1 && race_fills == 2 && (e & PTE_P),
          "two faults of one page across the fill both resolve, the page present");
    check(frame_free_count() == free_before - 1u && frame_word(PTE_ADDR(e)) == 1u,
          "the page is mapped once, and the frame of the fault that lost is free again");
    check(!mmap_held(&mm_a, 0), "no hold of the regions' lock is left");

    k_memset(&vma, 0, sizeof(vma));
    vma.end = 4 * P;
    vma.prot = RW;
    vma.type = VM_SHARED;
    check(vm_device_map(&vma, &zap_ops, &zobj, VM_PROT_UC) == 0 &&
              vm_insert_file(&mm_a.vm, VZ, VZ + 4 * P, vma.prot, vma.type, vma.file, vma.pgoff) ==
                  0,
          "a device's four pages are mapped");
    vm_file_put(vma.file);
    zaps = mm_a.zaps;
    rc = resolve_held(&mm_a, VZ, 1, ~(uintptr_t)0);
    check(rc == 1 && zap_calls == 2 && mm_a.zaps == zaps + 1u &&
              PTE_ADDR(pte_of(&dir_a, VZ)) == (uintptr_t)(DEV_FRAME + 2u) * PAGE_SIZE,
          "a page taken back during the device's call is asked for again before it is mapped");
    check(!mmap_held(&mm_a, 0), "no hold of the regions' lock is left after the zap");
}

/* ---- a device object mapped whole at its first fault ---- */

/* Four regions of 70 pages of the whole object, which `device_map_rest`
 * maps in a batch of 64 and one of 6, and its region of two pages in A and
 * B for the zap walk. */
#define WPAGES 70u
#define W1     (VF + 8 * P)
#define W2     (VF + 96 * P)
#define W3     (VF + 192 * P)
#define W4     (VF + 288 * P)
#define WW     (VZ + 16 * P)

/* What the object's page does: there are pages below `whole_end`, and the
 * call for page `whole_at` zaps the object (`WHOLE_ZAP`) or unmaps the last
 * four pages of W4 (`WHOLE_CUT`), once. */
enum { WHOLE_NONE, WHOLE_ZAP, WHOLE_CUT };

static int wobj, whole_do;
static uint32_t whole_end, whole_at, whole_calls;

/** The whole object's frame for page `pgoff`, past the counted frames, and
 * the change `whole_do` names on the call for `whole_at`. */
static int whole_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    (void)obj;
    whole_calls++;
    if (pgoff >= whole_end) {
        return -1;
    }
    if (whole_do != WHOLE_NONE && pgoff == whole_at) {
        if (whole_do == WHOLE_ZAP) {
            paging_zap_device(&wobj, 0, 1024);
        } else {
            mmap_write_lock(&mm_a);
            vm_remove(&mm_a.vm, W4 + (WPAGES - 4) * P, W4 + WPAGES * P);
            unmap_user_range(&mm_a, W4 + (WPAGES - 4) * P, W4 + WPAGES * P);
            mmap_unlock(&mm_a);
        }
        whole_do = WHOLE_NONE;
    }
    *phys = (uintptr_t)(DEV_FRAME + 8u + pgoff) * PAGE_SIZE;
    return 0;
}

static const struct vm_device_ops whole_ops = {whole_page, dev_put, NULL, 1, NULL};

/** How many of the `n` pages from `va` in `dir` are mapped to the whole
 * object's frames for pages `pgoff` on. */
static uint32_t whole_mapped(page_dir_t *dir, uintptr_t va, uint32_t pgoff, uint32_t n)
{
    uint32_t i, got = 0;

    for (i = 0; i < n; i++) {
        pte_t e = pte_of(dir, va + i * P);

        if ((e & PTE_P) && PTE_ADDR(e) == (uintptr_t)(DEV_FRAME + 8u + pgoff + i) * PAGE_SIZE) {
            got++;
        }
    }
    return got;
}

extern struct mm *host_busy;
extern void (*host_wait)(struct mm *mm);

static int wait_rc;

/** What A's thread does while the walk waits for B's lock: it touches the
 * object again, whose fault finds what the object lends by then. */
static void refault_a(struct mm *mm)
{
    (void)mm;
    wait_rc = resolve_held(&mm_a, WW, 1, ~(uintptr_t)0);
}

/**
 * The first fault of a whole object maps its region; an object that ends
 * early leaves the rest to their faults; a zap during a batch's calls maps
 * nothing of the batch; and a region cut short during the calls maps only
 * what remains of it.
 */
static void whole_rows(void)
{
    uint32_t zaps;
    vma_t vma;

    k_memset(&vma, 0, sizeof(vma));
    vma.end = WPAGES * P;
    vma.prot = RW;
    vma.type = VM_SHARED;
    check(vm_device_map(&vma, &whole_ops, &wobj, VM_PROT_UC) == 0 &&
              vm_insert_file(&mm_a.vm, W1, W1 + WPAGES * P, vma.prot, vma.type, vma.file, 0) == 0 &&
              vm_insert_file(&mm_a.vm, W2, W2 + WPAGES * P, vma.prot, vma.type, vma.file, 0) == 0 &&
              vm_insert_file(&mm_a.vm, W3, W3 + WPAGES * P, vma.prot, vma.type, vma.file, 0) == 0 &&
              vm_insert_file(&mm_a.vm, W4, W4 + WPAGES * P, vma.prot, vma.type, vma.file, 0) == 0 &&
              vm_insert_file(&mm_a.vm, WW, WW + 2 * P, vma.prot, vma.type, vma.file, 0) == 0 &&
              vm_insert_file(&mm_b.vm, WW, WW + 2 * P, vma.prot, vma.type, vma.file, 0) == 0,
          "a whole object is mapped in four regions of 70 pages, and two pages in A and B");
    vm_file_put(vma.file);

    whole_end = 1024;
    whole_calls = 0;
    check(resolve_held(&mm_a, W1 + 5 * P, 0, ~(uintptr_t)0) == 1 &&
              whole_mapped(&dir_a, W1, 0, WPAGES) == WPAGES && whole_calls == 1 + WPAGES,
          "the first fault maps the whole region, in two batches after its own page");

    whole_end = 40;
    check(resolve_held(&mm_a, W2 + 3 * P, 0, ~(uintptr_t)0) == 1 &&
              whole_mapped(&dir_a, W2, 0, 40) == 40 && pte_of(&dir_a, W2 + 40 * P) == 0,
          "an object that ends early has its pages mapped up to its end and no further");
    check(resolve_held(&mm_a, W2 + 50 * P, 0, ~(uintptr_t)0) == 0 &&
              pte_of(&dir_a, W2 + 50 * P) == 0,
          "and a page past its end faults to nothing");
    if (current_proc) {
        current_proc->bus_fault = 0;
    }

    whole_end = 1024;
    whole_do = WHOLE_ZAP;
    whole_at = 66;
    zaps = mm_a.zaps;
    check(resolve_held(&mm_a, W3 + P, 1, ~(uintptr_t)0) == 1 && whole_do == WHOLE_NONE &&
              mm_a.zaps == zaps + 1u && whole_mapped(&dir_a, W3, 0, WPAGES) == 0 &&
              whole_mapped(&dir_a, W1, 0, WPAGES) == 0,
          "a zap during the second batch's calls unmaps the first and maps nothing of the"
          " second");
    check(!mmap_held(&mm_a, 0), "no hold of the regions' lock is left after the zap");

    whole_do = WHOLE_CUT;
    whole_at = 65;
    zaps = mm_a.zaps;
    check(resolve_held(&mm_a, W4, 1, ~(uintptr_t)0) == 1 && whole_do == WHOLE_NONE &&
              mm_a.zaps == zaps && whole_mapped(&dir_a, W4, 0, WPAGES - 4) == WPAGES - 4 &&
              vm_find(&mm_a.vm, W4 + (WPAGES - 4) * P) == NULL &&
              pte_of(&dir_a, W4 + (WPAGES - 4) * P) == 0,
          "a region cut short during the second batch's calls has what remains of it mapped");
    check(!mmap_held(&mm_a, 0), "no hold of the regions' lock is left after the cut");
}

/** A zap walk that waits for one space's lock goes on from there: a space
 * it zapped before, which faulted the object in during the wait, keeps what
 * that fault found, since an object changes what it lends before it asks for
 * the walk. */
static void walk_rows(void)
{
    uint32_t zaps, zaps_b;

    check(resolve_held(&mm_a, WW, 1, ~(uintptr_t)0) == 1 &&
              resolve_held(&mm_b, WW, 1, ~(uintptr_t)0) == 1 &&
              whole_mapped(&dir_a, WW, 0, 2) == 2 && whole_mapped(&dir_b, WW, 0, 2) == 2,
          "A and B map the object's two pages");
    zaps = mm_a.zaps;
    zaps_b = mm_b.zaps;
    wait_rc = -2;
    host_busy = &mm_b;
    host_wait = refault_a;
    paging_zap_device(&wobj, 0, 1024);
    host_wait = NULL;
    check(wait_rc == 1 && host_busy == NULL && mm_a.zaps == zaps + 1u && mm_b.zaps == zaps_b + 1u &&
              (pte_of(&dir_a, WW) & PTE_P) && pte_of(&dir_b, WW) == 0,
          "a walk that waits for B's lock zaps B and leaves A what its new fault found");
    paging_zap_device(&wobj, 0, 1024);
    check(pte_of(&dir_a, WW) == 0 && pte_of(&dir_a, WW + P) == 0, "and the next walk zaps A of it");
    check(!mmap_held(&mm_a, 0) && !mmap_held(&mm_b, 0),
          "no hold of the regions' lock is left after the walk");
}

/* ---- the reap of a victim's space that a reader holds ---- */

#define VO (VZ + 64 * P)

/* A file of two pages, a memfd's or a disk file's, which its share lends
 * and its release frees, as a memfd's last put frees its memory. */
struct pages_file {
    struct vm_file vf; /* first, so that the file is the record */
    uintptr_t frames[2];
    uint32_t released;
};

/** Lend page `pgoff` of the file, with a reference for the mapping. */
static int pages_share(struct vm_file *f, uint32_t pgoff, uintptr_t *phys, uint32_t prot)
{
    struct pages_file *pf = (struct pages_file *)f;

    (void)prot;
    if (pgoff >= 2) {
        return -ENXIO;
    }
    *phys = pf->frames[pgoff];
    frame_ref(*phys);
    return 0;
}

/** Free the file's pages: no one has the file any more. */
static void pages_release(struct vm_file *f)
{
    struct pages_file *pf = (struct pages_file *)f;

    free_frame(pf->frames[0]);
    free_frame(pf->frames[1]);
    pf->released++;
}

static struct pages_file memfd, disk;
static struct tgroup tg_a, tg_b;

/** Give `pf` two pages and map it shared at `at` in B, its only holder,
 * with both pages faulted in. */
static int pages_map(struct pages_file *pf, uintptr_t at)
{
    pf->vf.refs = 1;
    pf->vf.share = pages_share;
    pf->vf.release = pages_release;
    pf->frames[0] = alloc_frame();
    pf->frames[1] = alloc_frame();
    if (vm_insert_file(&mm_b.vm, at, at + 2 * P, VM_PROT_READ, VM_SHARED, &pf->vf, 0) != 0) {
        return 0;
    }
    vm_file_put(&pf->vf);
    return resolve_held(&mm_b, at, 0, ~(uintptr_t)0) == 1 &&
           resolve_held(&mm_b, at + P, 0, ~(uintptr_t)0) == 1;
}

/** One choice of a victim anywhere, as `mem_balance` makes it, with the
 * victim's group in `*group`: `mem_oom_kill_in`'s answer, or -1 when the
 * choice waits for an earlier victim's pages. */
static int choice(int *group)
{
    int rc;

    if (!mem_oom_begin(NULL, NULL)) {
        return -1;
    }
    rc = mem_oom_kill_in(OOM_NO_PROGRESS, NULL, NULL, group);
    mem_oom_end();
    return rc;
}

/* What a choice answered while B's space was being reaped, what one answered a
 * second into the reap, and how often the range was called. */
static int amid_rc, late_rc, amid_calls;

/** Choose a victim, with A to be had, while the space of `r` is reaped, as a
 * program that finds memory short on another processor does, and a second
 * later, with none to be had. */
static void choose_amid(struct mmn_range *r, int event, uintptr_t start, uintptr_t end)
{
    int group;

    (void)r;
    (void)start;
    (void)end;
    if (event == MMN_DROP) {
        oom_target = &proc_a;
        amid_rc = choice(&group);
        amid_calls++;
        oom_target = NULL;
        model_ticks += TICK_HZ;
        late_rc = choice(&group);
        oom_target = &proc_b;
    }
}

static const struct mmn_ops amid_ops = {choose_amid};

/**
 * The killer ends B, whose space holds a written private region, a memfd
 * mapped shared and a disk file mapped shared. While B sleeps and its regions'
 * lock refuses the reap, a choice waits a second and ends no other process. B
 * lets the space go, but a reader of its memory still holds it. The next choice
 * reaps the space: the private pages are freed, the memfd's region is removed
 * and the memfd's pages with it, since the region had the last reference, and
 * the disk file's region, whose pages are the file cache's, stays. A choice
 * made meanwhile waits, for a second at most. Once reaped, the space is waited
 * for no more.
 */
static void reap_rows(void)
{
    static struct mmn_range range;
    uintptr_t priv;
    int rc, group = -1;

    model_shmem = &memfd.vf;
    check(vm_insert(&mm_b.vm, VO, VO + 2 * P, RW, VM_ANON) == 0 &&
              resolve_held(&mm_b, VO, 1, ~(uintptr_t)0) == 1 && pages_map(&memfd, VO + 4 * P) &&
              pages_map(&disk, VO + 8 * P),
          "B writes a private page and maps a memfd and a disk file shared, each with two"
          " pages in");
    priv = PTE_ADDR(pte_of(&dir_b, VO));
    check(frame_word(memfd.frames[0]) == 2u && frame_word(memfd.frames[1]) == 2u,
          "each memfd page has the file's reference and the mapping's");

    tg_b.threads = &proc_b;
    proc_b.tg = &tg_b;
    proc_b.tgid = 2;
    proc_b.state = PROC_READY;
    oom_target = &proc_b;
    rc = choice(&group);
    check(rc == 1 && group == 0 && mm_b.oom_victim && oom_signals == 1, "the killer ends B");

    model_ticks = 100;
    proc_b.uninterruptible = 1;
    mmap_read_lock(&mm_b);
    oom_target = &proc_a;
    rc = choice(&group);
    model_ticks += TICK_HZ - 1;
    check(rc == -1 && choice(&group) == -1 && oom_signals == 1 && !mm_b.reaped,
          "while B sleeps and its regions' lock is taken, a choice waits and does not end A");
    oom_target = NULL;
    model_ticks++;
    check(choice(&group) == 0, "after a second it waits for B no more");
    oom_target = &proc_b;
    mmap_unlock(&mm_b);
    proc_b.uninterruptible = 0;

    proc_b.mm = NULL;
    mmn_register(&mm_b, &range, VO, VO + P, &amid_ops, NULL);
    rc = choice(&group);
    mmn_unregister(&range);
    check(rc == -1 && mm_b.reaped && mm_b.reap_over && !mmap_held(&mm_b, 0),
          "once B has let its space go to a reader, the next choice reaps the space and waits");
    check(amid_calls == 1 && amid_rc == -1 && oom_signals == 1,
          "a choice made while the space is reaped waits too, and does not end A");
    check(late_rc == 0, "nor does one wait for a reap longer than a second");
    check(vm_find(&mm_b.vm, VO) != NULL && pte_of(&dir_b, VO) == 0 && frame_word(priv) == 0u,
          "the private page is freed and its region stays");
    check(vm_find(&mm_b.vm, VO + 4 * P) == NULL && memfd.released == 1 &&
              frame_word(memfd.frames[0]) == 0u && frame_word(memfd.frames[1]) == 0u,
          "the memfd's region is removed, and its pages freed with the memfd");
    check(vm_find(&mm_b.vm, VO + 8 * P) != NULL && (pte_of(&dir_b, VO + 8 * P) & PTE_P) &&
              disk.released == 0 && frame_word(disk.frames[0]) == 2u,
          "the disk file's region stays, with its pages");

    rc = choice(&group);
    check(rc == 0 && oom_signals == 1,
          "the reaped space is waited for no more, and no other process is ended");
    oom_target = NULL;
    model_shmem = NULL;
}

/** A fault of A's that the heap refused a page table: the process ended for it,
 * or -1. */
static int heap_fault(void)
{
    heap_ended = -1;
    mem_heap_refused(1);
    (void)mem_oom_fault();
    return heap_ended;
}

/** A call of A's that the heap refused a stack: `mem_call_wait`'s answer, with
 * the process ended for it in `heap_ended`, or -1, and the ticks waited in
 * `throttled`. The victim ends in the tick `ends` of them. */
static int heap_call(uint32_t ends)
{
    uint64_t since = 0;

    heap_ended = -1;
    throttled = 0;
    ends_at = ends;
    mem_heap_refused(5);
    return mem_call_wait(&since);
}

/* The processes the heap's rows may end, and what they are. */
static process_t heap_procs[HEAPERS];
static struct tgroup heap_tg[HEAPERS];
static struct mm heap_mm[HEAPERS];

/** Which refusals are waited for, and whom a fault ends: the process with the
 * most page tables, then, a second later, the one with the most threads. */
static void heap_fault_rows(void)
{
    mem_heap_refused(10);
    check(proc_a.heap_refused == 0 && !proc_a.call_refused,
          "a refused run of ten pages is waited for by nobody");
    mem_heap_refused(9);
    check(proc_a.heap_refused == 9 && proc_a.call_refused, "one of nine is");

    heap.buffers = 200;
    check(heap_fault() == -1 && heap.buffers == 0,
          "a fault takes clean buffers back and ends nobody while they make room");
    heap.run = 0;
    check(heap_fault() == 1 && heap_mm[1].oom_victim,
          "with none the process with the most page tables is ended, not the largest");
    check(heap_fault() == -1, "the next fault waits for it");
    heap_mm[1].reaped = heap_mm[1].reap_over = 1;
    check(heap_fault() == -1, "once its pages are back too, since its tables are not");
    model_ticks += TICK_HZ;
    check(heap_fault() == 2, "a second later the one whose threads' stacks take the most is ended");
    heap_mm[2].oom_victim = MM_OOM_ENDED;
    mem_oom_freed(&heap_mm[2]);
}

/** A call that the heap refused a stack: whom it ends, when it goes on and when
 * it fails. */
static void heap_call_rows(void)
{
    uint32_t tries;

    heap.room = 3;
    heap.opens = 1;
    check(heap_call(0) == 1 && heap_ended == -1 && heap.opens == 0,
          "a call that finds the free pages scattered opens a run of the reserve");
    heap.run = 0;
    check(heap_call(3) == 1 && heap_ended == 3 && throttled == 3,
          "with none to open it ends the next process, by the adjustment, and waits for its end");
    heap.room = 100;
    proc_a.heap_tries = 0;
    for (tries = 0; tries < 16; tries++) {
        if (heap_call(0) != 1 || heap_ended != -1 || throttled != (tries != 0)) {
            break;
        }
    }
    check(tries == 16, "a call that finds its run each time asks again, a tick later, 16 times");
    heap.room = 65536u / 16u;
    check(heap_call(0) == 0 && heap_ended == -1,
          "and then fails when a sixteenth of the heap is free, more than a call needs");
    heap.room = 100;
    check(heap_call(2) == 1 && heap_ended == 0 && throttled == 2,
          "but has room made for it when less is");
    heap.run = 0;
    proc_a.heap_tries = 0;
    check(heap_call(0) == 0 && heap_ended == -1, "with nobody left to end a call fails");
    check(heap_fault() == -1 && !heap_mm[4].oom_victim,
          "and a fault goes on, and the spared one stays");
}

/**
 * The kernel heap with no addresses left. The first process has the most
 * memory, the second the most page tables, the third the most threads, whose
 * stacks count, and the fourth few of each but an adjustment that weighs by the
 * heap; the fifth is spared.
 */
static void heap_rows(void)
{
    static const uint32_t tables[HEAPERS] = {20, 700, 10, 5, 900};
    uint32_t i;

    for (i = 0; i < HEAPERS; i++) {
        heaper_tables[i] = tables[i];
        heap_mm[i].dir = &heaper_dir[i];
        heap_mm[i].users = 1;
        heap_procs[i].mm = &heap_mm[i];
        heap_procs[i].tg = &heap_tg[i];
        heap_procs[i].tgid = 10 + (int)i;
        heap_procs[i].state = PROC_READY;
        heap_procs[i].next = i + 1 < HEAPERS ? &heap_procs[i + 1] : NULL;
        heap_tg[i].threads = &heap_procs[i];
    }
    heaper_dir[0].resident = 100000;
    heap_mm[2].users = 60;
    heap_tg[3].oom_score_adj = 5;
    heap_tg[4].oom_score_adj = OOM_SCORE_ADJ_MIN;
    proc_b.next = heap_procs;
    heapers = heap_procs;
    irq_on = 1;
    proc_a.call_refused = 0;
    heap_fault_rows();
    heap_call_rows();
    proc_b.next = NULL;
    heapers = NULL;
    ending = NULL;
    irq_on = 0;
    proc_a.call_refused = 0;
    heaper_dir[0].resident = 0;
    k_memset(&heap, 0, sizeof(heap));
}

/** A call that was refused memory and not marked asks again after a turn of
 * reclaim and a tick, for four seconds; one that a refusal marked does not,
 * since it waits as it returns (`mem_call_wait`). The caller has no claim on
 * the reserve, so that its reclaim begins at the min mark. */
static void ask_rows(void)
{
    static uintptr_t taken[FRAMES];
    uint32_t n = drain(taken, FRAMES), i;
    uint64_t since = 0;

    proc_a_cred.euid = 1000;
    irq_on = in_call = 1;
    proc_a.call_refused = 0;
    model_ticks++;
    throttled = cache_asked = 0;
    cached_files = file_frames = held_files = listed_files = 2048;
    check(mem_ask_again(&since) == 1 && since == model_ticks && throttled != 0 && cache_asked != 0,
          "a refused call that is not marked asks again after reclaim and a tick");
    model_ticks += 4u * TICK_HZ - 1u;
    check(mem_ask_again(&since) == 1, "until four seconds are over");
    model_ticks++;
    throttled = cache_asked = 0;
    check(mem_ask_again(&since) == 0 && throttled == 0 && cache_asked == 0,
          "and then fails at once");
    since = 0;
    proc_a.call_refused = 1;
    check(mem_ask_again(&since) == 0 && since == 0 && throttled == 0,
          "a call that a refusal marked waits as it returns");
    proc_a.call_refused = 0;
    cached_files = file_frames = held_files = listed_files = 0;
    irq_on = in_call = 0;
    proc_a_cred.euid = 0;
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
}

/** What a request of root's that finds no frame at all marks, from the call
 * itself, from a reclaim it began and in a swapoff. No frame is free. */
static void no_frame_marks(void)
{
    proc_a.call_refused = 0;
    check(alloc_frame() == 0 && proc_a.call_refused == CALL_NO_FRAME,
          "a call of root's that finds no frame free is marked");
    proc_a.call_refused = 0;
    check(alloc_frames(4) == 0 && proc_a.call_refused == CALL_NO_FRAME, "for a run too");
    proc_a.call_refused = 0;
    check(alloc_frame_below(PAGE_SIZE * 64u) == 0 && proc_a.call_refused == CALL_NO_FRAME,
          "and for a frame below a limit");
    proc_a.call_refused = 0;
    proc_a.reclaiming = 1;
    check(alloc_frame() == 0 && proc_a.call_refused == 0,
          "a request of the reclaim it began marks nothing");
    proc_a.reclaiming = 0;
    proc_a.swapoff = 1;
    check(alloc_frame() == 0 && proc_a.call_refused == 0, "nor does one of a swapoff");
    proc_a.swapoff = 0;
}

/** A call of root's that found no frame free runs again after a turn of reclaim
 * and a tick, for four seconds from its first wait, and then fails, whatever is
 * free by then; the wait for the reserve has no such end, but for a page that
 * the call was to bring in. The reserve is that
 * of a machine of 32 MiB, since the pool's own is less than the frames it keeps
 * for the devices. */
static void no_frame_rows(void)
{
    static uintptr_t taken[FRAMES];
    uint32_t n = 0, i;
    uint64_t since = 0;
    uintptr_t managed = _managed_frames;

    while ((taken[n] = alloc_frame()) != 0) {
        n++;
    }
    _managed_frames = 4u * FRAMES;
    irq_on = in_call = 1;
    no_frame_marks();
    model_ticks++;
    throttled = cache_asked = 0;
    cached_files = file_frames = held_files = listed_files = 1024;
    proc_a.call_refused = CALL_NO_FRAME;
    check(mem_call_wait(&since) == 1 && since == model_ticks && throttled != 0 && cache_asked != 0,
          "the call runs again after reclaim and a tick");
    model_ticks += 4u * TICK_HZ - 1u;
    check(mem_call_wait(&since) == 1, "until four seconds are over");
    model_ticks++;
    throttled = cache_asked = 0;
    check(mem_call_wait(&since) == 0 && throttled == 0 && cache_asked == 0,
          "and then fails at once");
    cached_files = file_frames = held_files = listed_files = 0;
    for (i = 0; i < n; i++) {
        free_frame(taken[i]);
    }
    proc_a.call_refused = CALL_REFUSED;
    check(mem_call_wait(&since) == 1, "one that waits for the reserve has no such end");
    since = 0;
    proc_a.call_refused = CALL_PAGE | EIO << CALL_ERRNO_SHIFT;
    check(mem_call_wait(&since) == 1 && since == model_ticks,
          "one refused a page it was to bring in waits as that one");
    model_ticks += 4u * TICK_HZ;
    check(mem_call_wait(&since) == 0, "and fails once four seconds are over");
    proc_a.call_refused = 0;
    check(alloc_frames(FRAMES) == 0 && proc_a.call_refused == 0,
          "a run that is lacking while many frames are free marks nothing");
    _managed_frames = managed;
    irq_on = in_call = 0;
}

/** A page of a file counts once in what programs can still have, whether the
 * file page cache has it, a mapped file's table, both, or a mapping alone. */
static void file_frames_rows(void)
{
    size_t none = mem_available();

    check(mem_file_frames() == 0, "no page of a file is counted where none is");
    cached_files = 10;
    check(mem_file_frames() == 10, "with the lists off the cache's pages count");
    file_frames = 25;
    held_files = 25;
    listed_files = 20;
    check(mem_file_frames() == 25, "a page the cache lends to a table counts once");
    check(mem_available() == none + 25, "and programs can have it");
    cached_files = 0;
    check(mem_file_frames() == 25, "a page counts on when the cache lets it go");
    listed_files = 30;
    check(mem_file_frames() == 30, "a mapping's own copy counts beside the tables' pages");
    file_frames = held_files = listed_files = 0;
    check(mem_available() == none, "and none is left");
}

/** Run the rows, or with `--lock-only` the faults that let the regions' lock
 * go and the walk that waits for one, alone. */
int main(int argc, char **argv)
{
    model_start(NAME);
    tg_a.threads = &proc_a; /* the frame allocator reads the thread group's exit */
    proc_a.tg = &tg_a;
    if (argc == 2 && __builtin_strcmp(argv[1], "--lock-only") == 0) {
        lock_rows();
        whole_rows();
        walk_rows();
        return model_end();
    }
    notify_rows();
    paging_rows();
    shrinker_rows();
    unmapped_rows();
    share_rows();
    ask_rows();
    no_frame_rows();
    file_frames_rows();
    kswapd_rows();
    buffer_rows();
    lock_rows();
    whole_rows();
    walk_rows();
    reap_rows();
    heap_rows();
    return model_end();
}
