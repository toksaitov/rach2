/*
 * pressure.c: the targets, the reserve and reclaim, as pressure.h says.
 */

#include "../lib/kirq.h"
#include "pressure.h"

#include "../arch/arch.h"
#include "../svctimer.h"
#include "../fs/bcache.h"
#include "../fs/dcache.h"
#include "../fs/debugfs.h"
#include "../fs/procfs.h"
#include "../fs/synthfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/tgroup.h"
#include "../proc/wait_queue.h"
#include "../timer.h"
#include "filecache.h"
#include "kheap.h"
#include "filemap.h"
#include "lru.h"
#include "mm.h"
#include "notify.h"
#include "pagecache.h"
#include "paging.h"
#include "psi.h"
#include "regions.h"
#include "shmem.h"
#include "swap.h"
#include "zswap.h"

/* The interrupt depth while no process is current, as at boot. While one is,
 * the depth is kept in its record instead: a handler that switches to another
 * process is left only when the process it interrupted runs again, so the
 * count belongs to that process. */
static volatile uint32_t irq_depth;

/* The registered shrinkers, the last registered first, as Linux keeps its own
 * (mm/shrinker.c): a walk reads the list in a read section of RCU and holds a
 * shrinker by its `users` while it calls it (`shrinker_first`), and
 * `shrinkers_lock` is for who changes the list. An unregistering waits on
 * `shrinkers_wq` for the calls under way. */
static struct mem_shrinker *shrinkers;
static struct spinlock shrinkers_lock = SPINLOCK_INIT_NAMED("shrinkers");
static wait_queue_t shrinkers_wq;

/* The registered controller's charges, or NULL. */
static const struct mem_charge_ops *charge_ops;

/* The lock of what reclaim counts, by any number of threads at once: the
 * counts since boot here and below, each source's counts and marks
 * (`struct mem_shrinker`), what the file side owes (`file_carry`) and the
 * windows of the log. Held for a few steps, and no lock is taken under it. */
static struct spinlock counts_lock = SPINLOCK_INIT_NAMED("reclaim_counts");

/* The frames direct reclaim and kswapd gave back, the victims chosen, in all
 * and for each reason, and the allocations refused with no victim to end.
 * Under `counts_lock`. */
static uint64_t reclaimed_frames, kswapd_frames, oom_kills;
static uint64_t oom_kills_by[OOM_REASONS], oom_refused;

/* The reasons as the kernel log names them, in the order of their OOM_
 * values. */
static const char *const oom_reason_names[OOM_REASONS] = {
    "stall", "no progress", "out of memory", "memory.max", "swap", "kernel heap"};

/* The choice of a victim, one at a time, as Linux's oom_lock (mm/oom_kill.c):
 * only ever tried for (`mem_oom_begin`), since the caller may hold locks that
 * the thread that has it waits for. `oom_chosen` counts the victims, under
 * it: a choice that waited for an earlier victim's pages compares it, so that
 * it ends none beside one chosen meanwhile. */
static struct mutex oom_lock;
static volatile uint32_t oom_chosen;

/* The space of the last victim ended for the kernel heap, its record held, or
 * NULL, and the tick of its kill, under `oom_lock`. What it gives the heap, its
 * page tables above all, comes back as its last user frees it and not at a
 * reap, after which `mem_oom_begin` waits for it no more. */
static struct mm *heap_victim;
static uint64_t heap_victim_at;

/* The spaces of the victims whose pages a choice waits for, the newest
 * first, under `oom_spaces_lock`: each from its kill until its last user has
 * freed it (`mem_oom_freed`) or a reap has taken its private pages, the
 * list holding its record (`mm_hold`). */
static struct mm *oom_spaces;
static struct spinlock oom_spaces_lock = SPINLOCK_INIT_NAMED("oom_spaces");

/* How long a choice waits for a space while the space's regions' lock refuses
 * its reap, and again while a reap is under way: a second, as Linux's reaper
 * tries ten times a tenth of a second apart before it sets MMF_OOM_SKIP
 * (mm/oom_kill.c). */
#define OOM_REAP_WAIT TICK_HZ

/* SWAP_CLUSTER_MAX, the frames a batch of reclaim asks for: a direct
 * reclaim's one batch before the allocation that asked for it goes on, and
 * each of kswapd's, between which it gives way to other threads
 * (mm/vmscan.c). */
#define RECLAIM_BATCH 32u

/* MAX_RECLAIM_RETRIES (mm/internal.h): the turns in a row that give nothing
 * back after which kswapd is woken no more until frames come back, as
 * Linux counts `kswapd_failures`, and the direct reclaims in a row without
 * progress after which, with OOM_STALL_TICKS gone, a victim is chosen. */
#define RECLAIM_RETRIES 16u

/* The batches in a row that may give nothing in a reclaim for pages read ahead
 * (`reclaim_ahead_to`). The pages of a window touched once each go at their
 * second look, and a batch judges a quarter of the longest window. */
#define AHEAD_MISSES 4u

/* The entries each source may look at in one batch, those it keeps
 * included: kswapd's, and a direct reclaim's, which runs in the thread that
 * allocates and so looks at fewer. */
#define KSWAPD_SCAN 512u
#define DIRECT_SCAN 128u

/* The batches a reclaim for a memory group makes at most in a call
 * (`mem_reclaim_in`), each source looking at KSWAPD_SCAN entries a batch,
 * since its scans pass over the frames of every other group. */
#define GROUP_PASSES 8u

/* The sources such a reclaim asks: the file cache, the pages of mapped files
 * that no entry maps, and the page lists. */
#define GROUP_CACHE    0
#define GROUP_UNMAPPED 1
#define GROUP_LISTS    2
#define GROUP_SOURCES  3

/* The most frames a fault needs at once: one for a page of a file that is not
 * in memory, and one for the private copy that a store makes of it. */
#define FAULT_NEEDS 2u

/* The refusals at a group's memory.max in a row, each after which the group
 * gave pages back, at which an instruction that has not ended meanwhile stands
 * (`refused_row`): twice the pages of a gather of 16 elements that all cross a
 * page's end, more than any other needs. */
#define STAND_REFUSALS 64u

/* The ticks in a row that a turn of kswapd rests for such pages, a tenth of a
 * second, Linux's VMSCAN_THROTTLE_WRITEBACK. */
#define KSWAPD_BUSY_RESTS (TICK_HZ / 10u)

/* How long a direct reclaim that got nothing waits for kswapd's progress,
 * a tick, as Linux's VMSCAN_THROTTLE_NOPROGRESS waits a jiffy; and how long
 * a caller of `mem_reclaim`, whose allocation failed, waits for kswapd's
 * writeback, a tenth of a second, as VMSCAN_THROTTLE_WRITEBACK
 * (reclaim_throttle, mm/vmscan.c). */
#define THROTTLE_TICKS           1u
#define THROTTLE_WRITEBACK_TICKS (TICK_HZ / 10u)

/* The turn of a thread refused a frame (`frame_turn`), in frames it may
 * take just above the reserve while they are kept; and how long a refusal
 * at the reserve keeps them, which covers the tick a refused thread waits
 * before it tries again (`mem_oom_fault`, `mem_call_wait`). */
#define FRAME_TURN       32u
#define FRAME_KEEP_TICKS 4u

/* The oom_score_adj at or below which a process is never the one the reserve
 * itself is kept from (`rank_first`): the installed system's late value,
 * which logind and the system bus have, and the -1000 of tailscaled, rdpd,
 * journald and sshd's listener (nix/memory). */
#define RESERVE_SPARED_ADJ (-500)

/* How many seconds after a thread of a space last asked for a frame the
 * reserve's ranking still counts the space (`rank_note`): a runaway refused
 * at the reserve asks again within ticks, and one waiting out a long reclaim
 * within seconds, so that it stays first to its kill. */
#define RANK_RECENT 8u

/* How long direct reclaim must have made no progress, beside the
 * RECLAIM_RETRIES reclaims, before it chooses a victim: a second, so that a
 * burst kills nothing and only a stall that lasts does. */
#define OOM_STALL_TICKS TICK_HZ

/* The rule of a sustained stall (`stall_note`), systemd-oomd's limit on a
 * unit's memory pressure as Fedora sets it: the full pressure of a unit, a
 * group right below the root or the programs in the root group itself
 * (`psi_units_judge`), over ten seconds at STALL_FULL_PCT per cent or more for
 * STALL_TICKS, read once a second, while memory is short and the working set is
 * thrown out, each seen within the last STALL_WINDOW, and over the STALL_TICKS
 * the working set read back at a STALL_REFAULT_PART of memory at least, or left
 * with no frame to come back to. Short is the free count under the low
 * watermark at some tick, or under the high watermark while kswapd reclaims
 * toward it: the allocation that takes the count under the low watermark wakes
 * kswapd, which keeps it between the two marks while the working set is thrown
 * out, so that a tick seldom finds it under the low one. Thrown out is a page
 * of the working set read back, or a second with the free count under the min
 * watermark at some tick and no page sent to swap, written to an area or stored
 * in zswap's pool, or a second in which a user page found no free frame at all;
 * no frame to come back to is one of the last two within every STALL_WINDOW of
 * the STALL_TICKS. The free count is a sample of one tick, which a batch of
 * reclaim or of the swap writer lifts past a mark for a moment, so it is judged
 * over the window of the pressure itself. A burst that gives its memory back
 * does not last that long, a load that writes its memory out as it goes reads
 * none of it back and has its free count under the min watermark only while it
 * writes to swap, and a working set that no longer fits, whose pages reclaim
 * evicts and the faults read straight back or wait for frames that reclaim
 * gives a few at a time, does both. A second in which reclaim sent out at least
 * memory's frames over STALL_SENT_PART, and STALL_PROGRESS_PART times as many
 * pages as were read back from swap, with no second of the last STALL_WINDOW
 * that left the working set without a frame, is one of progress, which starts
 * the rule's time again. A load that fills memory holds the pressure over the
 * limit while it fills, and reads back a few pages of the programs beside it
 * while it writes its own out, one for every 35 or more it sends; a working set
 * that no longer fits reads back one for every 3 to 7 it sends, each to be sent
 * out again. The file pages read back do not count, since the programs beside a
 * load that fills memory read theirs back as often as a thrash does. A page
 * counts once as it leaves for swap, written to an area or stored in the pool,
 * and not again when the pool writes it to its slot. Once swap is full the
 * slots that pages read back free let a few pages a second go out, where a load
 * that fills memory sends some 14,000 a second to the LENOVO's disk; the part
 * is a 256th of memory over ten seconds. */
#define STALL_FULL_PCT      50u
#define STALL_TICKS         (20u * TICK_HZ)
#define STALL_WINDOW        (10u * TICK_HZ)
#define STALL_REFAULT_PART  256u
#define STALL_PROGRESS_PART 16u
#define STALL_SENT_PART     2560u

/* The rule of swap nearly full (`stall_note`), systemd-oomd's SwapUsedLimit of
 * 90%: a reading that finds more than SWAP_FULL_TENTHS of swap's slots used and
 * of memory too, by what /proc/meminfo's MemAvailable leaves (`mem_available`),
 * makes a victim due at once, chosen among the spaces that hold more than a
 * twentieth of swap, as systemd-oomd chooses among the groups that hold over 5%
 * of it (`mem_oom_kill_in`). A runaway fills swap as it fills memory, and each
 * page it sends out is progress to the rule of a sustained stall, whose time
 * starts only once swap is full and nothing more goes out; in its 20 s the
 * runaway takes every frame reclaim gives back, and the desktop beside it takes
 * no input. A machine whose memory has room loses nothing, whatever its swap
 * holds, as pages that no program has used for days leave it full while the
 * free count passes under a watermark each second. After a victim, or none, the
 * rule waits until a reading finds swap under the limit again, since pages in
 * swap that no process owns, a tmpfs file's, would otherwise end a process each
 * second. */
#define SWAP_FULL_TENTHS 9u

/* Linux's vm.min_free_kbytes: the kilobytes from the reserve up to the min
 * watermark, int_sqrt(16 x the managed kilobytes) clamped to 128 and 262144
 * at boot (calculate_min_free_kbytes, mm/page_alloc.c:6699), or what root
 * wrote since; -1 until `wmark_setup` first runs. */
static long min_free_kbytes = -1;

/* Linux's vm.watermark_scale_factor: the distance from the min watermark to
 * the low one, and from the low to the high, in ten-thousandths of the
 * managed frames, or a quarter of min_free_kbytes when that is more
 * (__setup_per_zone_wmarks, mm/page_alloc.c:6587). */
static long watermark_scale_factor = 10;

/* The min, low and high watermarks in free frames, each the reserve plus
 * Linux's own, since the reserve is no memory an ordinary allocation may
 * have: below the low one kswapd reclaims up to the high one, and below the
 * min one the allocation reclaims for itself. Set by `wmark_setup`. */
static size_t wmark_min, wmark_low, wmark_high;

/* kswapd: its record, its sleep, a wake it has not taken yet, and the
 * turns in a row that gave nothing back. */
static process_t *kswapd;
static wait_queue_t kswapd_wq;
static volatile int kswapd_woken;
static volatile uint32_t kswapd_failures;
/* The frames past the high watermark that kswapd's next turn gives back for a
 * window read ahead (`mem_reclaim_ahead`), the most a reader asked for since
 * the last turn. Written without a lock: a lost write leaves one window's
 * frames to its reader. */
static volatile uint32_t kswapd_ahead;
/* Whether kswapd is in a turn's reclaim, for the stall rule's sign that
 * memory is short (`stall_note`). */
static volatile int kswapd_busy;

/* The watch over the free count (`watch_run`), and the free count below which
 * a frame taken starts it at once (`mem_watch_low`), as a page the kernel heap
 * takes while it is short does whatever the count: 0 while it looks at every
 * tick, the low watermark while it looks once a second. Written with an
 * exchange, read under the frames' lock. */
static void watch_run(void);
static struct svc_timer watch = SVC_TIMER_INIT(watch_run);
volatile uint32_t mem_watch_below;

/* The lock of the rules by which a shortage of memory ends a process, which the
 * watch judges in its timer beside the threads that reclaim: the row of direct
 * reclaims without progress, the sustained stall and swap nearly full. Under it
 * the counts of the page lists and of the caches are read. */
static struct spinlock rules_lock = SPINLOCK_INIT_NAMED("mem_rules");

/* The turns kswapd has taken since boot, for /proc/vmstat's pageoutrun;
 * the direct reclaims in a row that made no progress, a row the free count's
 * return ends (`short_over`), the pages of the working set read back in the
 * row that its reclaims have not made up for (`direct_progress`), and the
 * tick the first of them ran at, these three under `rules_lock`;
 * the entries direct reclaim and kswapd have looked at; and the direct
 * reclaims that waited for kswapd, under `counts_lock` as the turns are. */
static uint64_t kswapds;
static volatile uint32_t direct_failures;
static volatile uint32_t direct_owed;
static uint64_t stall_since;
static uint64_t scanned_direct, scanned_kswapd, throttles;

/* The processes in a direct reclaim (`direct_enter`), by atomic steps. */
static volatile unsigned int direct_active;

/* The rule of a sustained stall (`stall_note`): the tick of its last reading,
 * the working set read back and the pages sent to swap by then, and whether a
 * tick since found memory short and the free count under the min watermark; the
 * last second with a tick that found memory short, by the reading at its end,
 * and whether the last one had one; the last readings that found the
 * working set read back, found a second under the min watermark with nothing
 * sent to swap, and found a second in which a user page had no frame; the count
 * of the rule's restarts, from 1, by which a unit's hold is known to have ended
 * (`struct psi_hold`); what the reading that made a victim due found, for the
 * log, with the unit, and its rule, OOM_STALL or OOM_SWAP; and whether one is
 * due. Under `rules_lock`, but for `stall_bare`, which `mem_frames_ran_out`
 * sets in any context, and the first look at `stall_due`. */
static uint64_t stall_read_at, stall_last, stall_out;
static int stall_short, stall_scant, stall_lately;
static volatile int stall_bare;
static uint64_t stall_short_at, stall_back_at, stall_scant_at, stall_bare_at;
static uint32_t stall_round = 1;
static uint32_t due_full, due_ticks, due_unit;
static uint64_t due_refaults, due_swap_used, due_swap_total;
static int due_starved, due_reason;
static volatile int stall_due;
/* The unit whose victim is chosen for OOM_STALL (`oom_consider`). Under
 * `oom_lock`. */
static uint32_t stall_unit;
/* Whether the rule of swap nearly full may make a victim due, from a
 * reading that found swap under its limit to the next victim it chooses.
 * Under `rules_lock`. */
static int swap_armed = 1;
/* The pages sent out, each once, and the anonymous pages read back by the
 * last reading, for the test of progress (`stall_progress`). Under
 * `rules_lock`. */
static uint64_t stall_sent, stall_sent_back;

/* The refusals logged in the window that began at `refuse_start`, and
 * those held back since: at most 10 in 5 seconds, as reclaim's records.
 * Under `counts_lock`. */
static uint64_t refuse_start;
static uint32_t refuse_count, refuse_held;

/* Throttled allocators sleep on `throttle_wq` until kswapd's next
 * productive batch moves `kswapd_progress`, the free count reaches the min
 * watermark, or their time is up. A process sleeps its memory.high penalty
 * on `high_wq`, and one that rests for reclaim (`mem_reclaim_turn`) on
 * `turn_wq`, which only the timer ends. */
static wait_queue_t throttle_wq, high_wq, turn_wq;
static volatile uint32_t kswapd_progress;

/* The tick, its low 32 bits, until which the frames just above the reserve
 * are kept for threads with a turn (`mem_may_take`). Written by any
 * processor without a lock; a lost write keeps them a tick less. */
static volatile uint32_t frames_kept_until;

/* The reserve's ranking (`rank_note`): the number of its current second,
 * from 1 so that a new space's 0 never matches, and the tick of its last
 * reading. The watch's, but read by any thread that takes a frame. */
static volatile uint32_t rank_second = 1;
static uint64_t rank_read_at;

/* The frames within memory.low that the rounds of all threads passed over
 * since the free count was last at the min watermark, less LOW_GIVES for each
 * frame those rounds gave back (`low_worn`). Under `counts_lock`, but for the
 * first look. */
#define LOW_GIVES 16u
static volatile uint32_t low_passed;

/* The rounds of the sources, by any thread, that met their request: each
 * starts every thread's count of short rounds again (`mem_low_state`,
 * `reclaim_batch`). Moved by an atomic step. */
static volatile unsigned int low_epoch;
static struct mem_low_state boot_low;

/** The calling reclaim's memory.low state, even if its scan sleeps. */
static struct mem_low_state *low_state(void)
{
    return current_proc ? &current_proc->reclaim_low : &boot_low;
}

void mem_reclaim_busy(void)
{
    low_state()->busy++;
}

void mem_reclaim_sent(uint32_t pages)
{
    low_state()->sent += pages;
}

/* The working set read back as kswapd, which alone reads its own, and as
 * direct reclaim, under `rules_lock`, last read it (`reclaim_churn`). */
struct churn_seen {
    uint64_t working; /* the pages of the working set read back by then */
    uint64_t back;    /* all pages read back whose eviction was remembered */
};
static struct churn_seen kswapd_refaults, direct_refaults;

/* The records of reclaim logged in the window that began at `log_start`,
 * and those held back since: at most 10 in 5 seconds, as kheap limits its
 * refusals. Under `counts_lock`. */
static uint64_t log_start;
static uint32_t log_count, log_held;

/** Linux's int_sqrt: the integer square root of `n`, by bits, with no
 * division. */
static unsigned long isqrt(unsigned long n)
{
    unsigned long m = 1ul << (sizeof(unsigned long) * 8u - 2u), root = 0, b;

    while (m > n) {
        m >>= 2;
    }
    while (m != 0) {
        b = root + m;
        root >>= 1;
        if (n >= b) {
            n -= b;
            root += m;
        }
        m >>= 2;
    }
    return root;
}

/** Set the watermarks from min_free_kbytes and watermark_scale_factor, the
 * first from the managed memory if no one has set it, under a lock, as Linux's
 * setup_per_zone_wmarks has one, since two writes may set them at once. The
 * scale is taken without a 64-bit division, which the i686 kernel has no helper
 * for. */
static void wmark_setup(void)
{
    static struct spinlock lock = SPINLOCK_INIT_NAMED("wmark");
    size_t total = frame_total_count(), min, step;
    unsigned long kib = (unsigned long)total * (PAGE_SIZE / 1024u);
    uint32_t flags = spin_lock_irqsave(&lock);
    long scale = watermark_scale_factor;

    if (min_free_kbytes < 0) {
        min_free_kbytes = (long)isqrt(kib * 16u);
        min_free_kbytes = min_free_kbytes < 128      ? 128
                          : min_free_kbytes > 262144 ? 262144
                                                     : min_free_kbytes;
    }
    min = (size_t)((unsigned long)min_free_kbytes / (PAGE_SIZE / 1024u));
    step = total / 10000u * (size_t)scale + total % 10000u * (size_t)scale / 10000u;
    if (step < min / 4u) {
        step = min / 4u;
    }
    wmark_min = mem_reserve_frames() + min;
    wmark_low = wmark_min + step;
    wmark_high = wmark_low + step;
    spin_unlock_irqrestore(&lock, flags);
}

/** The watermarks, set first at the first use. */
static void wmark_ready(void)
{
    if (wmark_high == 0) {
        wmark_setup();
    }
}

/** /proc/sys/vm/min_free_kbytes: its value. */
static long min_free_get(struct userns *uns)
{
    (void)uns;
    wmark_ready();
    return min_free_kbytes;
}

/** A write sets the value and the watermarks again, as Linux's
 * min_free_kbytes_sysctl_handler does, without the boot's clamp. */
static int min_free_set(struct userns *uns, long v)
{
    (void)uns;
    min_free_kbytes = v;
    wmark_setup();
    return 0;
}

/** /proc/sys/vm/watermark_scale_factor: its value. */
static long scale_get(struct userns *uns)
{
    (void)uns;
    return watermark_scale_factor;
}

/** A write sets the value and the watermarks again. */
static int scale_set(struct userns *uns, long v)
{
    (void)uns;
    watermark_scale_factor = v;
    wmark_setup();
    return 0;
}

static const struct sysctl_def min_free_def = {"vm/min_free_kbytes", 0644,         SYSCTL_INT,  0,
                                               0x7FFFFFFF,           min_free_get, min_free_set};
static const struct sysctl_def scale_def = {
    "vm/watermark_scale_factor", 0644, SYSCTL_INT, 1, 3000, scale_get, scale_set};

void mem_pressure_counts(struct mem_pressure_counts *counts)
{
    uint32_t flags;

    counts->charged = frame_total_count() - frame_free_total();
    flags = spin_lock_irqsave(&counts_lock);
    counts->reclaimed = reclaimed_frames;
    counts->reclaimed_kswapd = kswapd_frames;
    counts->scanned = scanned_direct;
    counts->scanned_kswapd = scanned_kswapd;
    counts->throttled = throttles;
    counts->kswapd_runs = kswapds;
    counts->oom_kills = oom_kills;
    k_memcpy(counts->oom_kills_by, oom_kills_by, sizeof(oom_kills_by));
    counts->oom_refused = oom_refused;
    spin_unlock_irqrestore(&counts_lock, flags);
}

/** Add 1 to `*n`, one of the counts under `counts_lock`. */
static void count_one(uint64_t *n)
{
    uint32_t flags = spin_lock_irqsave(&counts_lock);

    ++*n;
    spin_unlock_irqrestore(&counts_lock, flags);
}

void mem_shrinker_register(struct mem_shrinker *s)
{
    uint32_t flags = spin_lock_irqsave(&shrinkers_lock);

    s->users = 1u; /* the list's */
    s->next = shrinkers;
    rcu_assign_pointer(shrinkers, s);
    spin_unlock_irqrestore(&shrinkers_lock, flags);
}

/** Whether no walk holds the unregistered shrinker `arg`; the condition of
 * its unregistering's wait. */
static int shrinker_idle(void *arg)
{
    return ((const struct mem_shrinker *)arg)->users == 0;
}

/** Drop a hold of `s`, and wake who unregisters it when it was the last. */
static void shrinker_put(struct mem_shrinker *s)
{
    if (ref_put(&s->users)) {
        wq_wake_all(&shrinkers_wq);
    }
}

/** The place of `s` on the list, or the list's end. `shrinkers_lock` is
 * held. */
static struct mem_shrinker **shrinker_link(const struct mem_shrinker *s)
{
    struct mem_shrinker **link = &shrinkers;

    while (*link && *link != s) {
        link = &(*link)->next;
    }
    return link;
}

/* It leaves the list only once no walk holds it, as Linux's shrinker_free
 * takes it off, so that a walk that comes back from its call finds the next one
 * by it; a walk that finds it meanwhile passes it over (`shrinker_from`). */
void mem_shrinker_unregister(struct mem_shrinker *s)
{
    struct mem_shrinker **link;
    uint32_t flags = spin_lock_irqsave(&shrinkers_lock);
    int listed = *shrinker_link(s) == s;

    spin_unlock_irqrestore(&shrinkers_lock, flags);
    if (!listed) {
        return;
    }
    shrinker_put(s);
    (void)wq_wait_event_nointr(&shrinkers_wq, shrinker_idle, s);
    flags = spin_lock_irqsave(&shrinkers_lock);
    link = shrinker_link(s);
    rcu_assign_pointer(*link, s->next);
    spin_unlock_irqrestore(&shrinkers_lock, flags);
    synchronize_rcu();
    s->next = NULL;
}

/** The first shrinker from `s` on that is not being unregistered, held, or
 * NULL. In a read section of RCU, which it leaves. */
static struct mem_shrinker *shrinker_from(struct mem_shrinker *s)
{
    while (s && !ref_get_live(&s->users)) {
        s = rcu_dereference(struct mem_shrinker, s->next);
    }
    rcu_read_unlock();
    return s;
}

/** The first registered shrinker, held until `shrinker_next` or
 * `shrinker_put`, so that the caller may call it and sleep, or NULL. */
static struct mem_shrinker *shrinker_first(void)
{
    rcu_read_lock();
    return shrinker_from(rcu_dereference(struct mem_shrinker, shrinkers));
}

/** Let go of `s` and hold the shrinker after it, or NULL past the last. */
static struct mem_shrinker *shrinker_next(struct mem_shrinker *s)
{
    struct mem_shrinker *next;

    rcu_read_lock();
    next = rcu_dereference(struct mem_shrinker, s->next);
    shrinker_put(s);
    return shrinker_from(next);
}

void irq_enter(void)
{
    if (current_proc) {
        current_proc->irq_depth++;
    } else {
        irq_depth++;
    }
}

void irq_leave(void)
{
    if (current_proc) {
        current_proc->irq_depth--;
    } else {
        irq_depth--;
    }
}

int in_interrupt(void)
{
    return current_proc ? current_proc->irq_depth > 0 : irq_depth > 0;
}

size_t mem_cache_target(void)
{
    return frame_total_count() / 4u;
}

size_t mem_reserve_frames(void)
{
    size_t reserve = frame_total_count() / 32u;
    size_t limit = (64u * 1024u * 1024u) / PAGE_SIZE;

    return reserve < limit ? reserve : limit;
}

size_t mem_wmark_min(void)
{
    wmark_ready();
    return wmark_min;
}

size_t mem_wmark_low(void)
{
    wmark_ready();
    return wmark_low;
}

size_t mem_wmark_high(void)
{
    wmark_ready();
    return wmark_high;
}

size_t mem_file_frames(void)
{
    size_t held = lru_file_frames(), cached = filecache_pages(), listed;
    struct shmem_counts tables;
    struct lru_counts lists;

    lru_counts(&lists);
    shmem_counts(&tables);
    listed = lists.pages[LRU_INACTIVE_FILE] + lists.pages[LRU_ACTIVE_FILE];
    return pc_resident() + (held > cached ? held : cached) +
           (listed > tables.disk ? listed - tables.disk : 0);
}

size_t mem_available(void)
{
    size_t kept = mem_wmark_high();
    size_t frames =
        frame_free_total() + bcache_resident() + mem_file_frames() + kheap_reclaimable();

    return frames > kept ? frames - kept : 0;
}

/** Mark the current thread's system call as refused a frame, for
 * `mem_call_wait`, unless it reads pages back for swapoff, whose shortage
 * fails the swapoff (`process.h`, `swapoff`). */
static void call_refused(void)
{
    if (current_proc && !in_interrupt() && !current_proc->swapoff) {
        current_proc->call_refused = CALL_REFUSED;
    }
}

void mem_no_frame(uint32_t count)
{
    if (current_proc && !in_interrupt() && !current_proc->swapoff && !current_proc->reclaiming &&
        (count == 1u || frame_free_count() <= mem_reserve_frames() / 2u)) {
        current_proc->call_refused = CALL_NO_FRAME;
    }
}

/* The longest run of the kernel heap's pages that a fault or a system call
 * waits for: the eight of Linux's PAGE_ALLOC_COSTLY_ORDER, and a stack's
 * guard. */
#define HEAP_WAIT_RUN 9u

void mem_heap_refused(uint32_t count)
{
    if (current_proc && !in_interrupt() && count <= HEAP_WAIT_RUN) {
        current_proc->heap_refused = count;
        call_refused();
    }
}

void mem_frames_ran_out(void)
{
    stall_bare = 1;
    call_refused();
}

static int oom_system_task(const process_t *p);

/** Whether the process of `p` is one the reserve's ranking spares: pid 1, a
 * kernel thread, or one at RESERVE_SPARED_ADJ or below. */
static int rank_spared(const process_t *p)
{
    return p->tg->oom_score_adj <= RESERVE_SPARED_ADJ || oom_system_task(p);
}

/** Whether the current thread's space ranks first among those that ask for
 * frames (`rank_note`) and its process is not one the ranking spares. */
static int rank_first(const process_t *p)
{
    return p->mm && p->mm->rank_first == rank_second && !rank_spared(p);
}

/** Mark the current thread's space as one that asks for frames, for the
 * reserve's ranking: a frame given or refused. A refused fault asks again
 * within ticks, so a runaway that waits at the reserve stays marked. */
static void rank_count(void)
{
    struct mm *mm = current_proc && !in_interrupt() ? current_proc->mm : NULL;

    if (mm) {
        mm->rank_asked = rank_second;
    }
}

/**
 * The free count at or below which the current thread is refused a frame,
 * or 0 when it is never refused one; `user_page` is nonzero for a user page
 * of a fault from user mode (`in_fault`).
 *
 * An interrupt handler, the kernel outside any process, a process that is
 * reclaiming, since the writeback a reclaim starts needs requests, and one
 * on its way out, whose exit gives its memory back, as Linux lets an
 * exiting task reach the reserves (oom_reserves_allowed), take from all of
 * the reserve. So do a privileged process's frames but the user pages of
 * its faults: the pages a system call takes, exec's and the file cache's
 * among them, so that a login starts its shell beside a runaway without
 * waiting for reclaim. A fault from user mode has no such right, as Linux
 * gives root none for user pages.
 *
 * Of the rest, the whole reserve is kept from the space that ranks first,
 * the one the rule of a sustained stall would end of those that asked for
 * frames in the last seconds (`rank_note`), and from swapoff's reading back,
 * whose shortage fails the swapoff, and only its lower half from every
 * other thread. A runaway, whose faults would otherwise take each frame the
 * swap writer gives back before a program that waits for one, so waits for
 * reclaim at the reserve, while sshd's new processes, tailscaled and logind
 * take their frames below it, as Linux's direct reclaim throttles the task
 * that allocates and not the others. The lower half stays above the quarter
 * where TCP drops a SYN (`tcp.c`).
 */
static size_t reserve_floor(int user_page)
{
    const process_t *p = current_proc;
    size_t reserve = mem_reserve_frames();

    if (in_interrupt() || !p || p->reclaiming || (p->mm && p->mm->oom_victim) || p->tg->exiting) {
        return 0;
    }
    if (proc_privileged(p) && !p->swapoff && !(user_page && p->in_fault)) {
        return 0;
    }
    return p->swapoff || rank_first(p) ? reserve : reserve / 2u;
}

/** Whether the frames just above a floor are kept for the threads with a
 * turn: a refusal at a floor came within FRAME_KEEP_TICKS. */
static int frames_kept(void)
{
    return (int32_t)(frames_kept_until - (uint32_t)tick_count()) > 0;
}

/** The frames above a floor kept for threads with a turn while a refusal
 * keeps them, a sixteenth of the reserve. */
static size_t keep_frames(void)
{
    return mem_reserve_frames() / 16u;
}

/** `may_take`'s answer by the frames the pool has free now. */
static int pool_gives(int user_page, size_t *floor, int *turn)
{
    size_t free = frame_free_count();

    *floor = reserve_floor(user_page);
    *turn = 0;
    if (*floor == 0 || free > *floor + keep_frames()) {
        return 1;
    }
    if (free <= *floor) {
        return 0;
    }
    if (!frames_kept()) {
        return 1;
    }
    *turn = 1;
    return current_proc->frame_turn > 0;
}

/** Whether the current thread may take a frame now, as `mem_may_take`
 * answers without its marks; `*floor` is the thread's (`reserve_floor`),
 * and `*turn` says that only the thread's turn can let it, the frames just
 * above the floor being kept. A thread the pool refuses is judged again once
 * the frames on the processors' lists are back in it, by whoever's drain. */
static int may_take(int user_page, size_t *floor, int *turn)
{
    if (pool_gives(user_page, floor, turn)) {
        return 1;
    }
    (void)paging_lists_drain();
    return pool_gives(user_page, floor, turn);
}

/** `may_take`'s answer, with its marks: a frame given or refused counts
 * toward the space's rank (`rank_count`), and a refusal gives the thread a
 * turn of FRAME_TURN frames, and one at the floor itself keeps a sixteenth
 * of the reserve above each floor for such turns for FRAME_KEEP_TICKS, in
 * which a thread with no turn left is refused below it. Frames come back
 * from the swap writer as its writes end, a few hundred at a time, and
 * whoever asks first takes them: a program that takes memory without pause
 * asks at once and a refused thread a tick later, so without turns the
 * first takes them all and the others wait for its end. Linux's direct
 * reclaim frees most pages for the caller itself, as zswap stores them;
 * here only the writer frees them. */
int mem_may_take(int user_page)
{
    size_t floor;
    int turn;

    if (may_take(user_page, &floor, &turn)) {
        if (turn) {
            current_proc->frame_turn--;
        }
        rank_count();
        return 1;
    }
    rank_count();
    current_proc->frame_turn = FRAME_TURN;
    if (frame_free_count() <= floor) {
        frames_kept_until = (uint32_t)tick_count() + FRAME_KEEP_TICKS;
    }
    call_refused();
    return 0;
}

int mem_would_take(int user_page)
{
    size_t floor;
    int turn;

    return may_take(user_page, &floor, &turn);
}

/** The buffer cache as a source. */
static uint32_t bcache_source(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    return bcache_scan(sc->want, sc->scan, sc->may_sleep, &sc->written, &sc->scanned, &sc->same);
}

/** The buffer cache's count of changes (`bcache_changes`). */
static uint64_t bcache_source_changes(struct mem_shrinker *s)
{
    (void)s;
    return bcache_changes();
}

/** The file cache as a source. */
static uint32_t filecache_source(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    return filecache_scan(sc->want, sc->turn, sc->scan, &sc->scanned, &sc->same);
}

/** The file cache's changes, and every frame whose last user entry went,
 * since a page of the cache that a program mapped is freed only then. */
static uint64_t filecache_source_changes(struct mem_shrinker *s)
{
    struct lru_counts lru;

    (void)s;
    lru_counts(&lru);
    return filecache_changes() + lru.unmapped;
}

/** The disk page cache as a source: a pass short of `want` has looked at
 * each page it holds, and its walk always starts at the first slot. */
static uint32_t pagecache_source(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    uint32_t held = pc_resident(), freed;

    (void)s;
    sc->same = 1;
    if (held == 0) {
        return 0;
    }
    freed = pc_shrink(sc->want, sc->may_sleep, &sc->written);
    sc->scanned = freed < sc->want ? held : freed;
    return freed;
}

/** The disk page cache's count of changes (`pc_changes`). */
static uint64_t pagecache_source_changes(struct mem_shrinker *s)
{
    (void)s;
    return pc_changes();
}

/* The rounds over the files' tables that the walk of their unmapped pages has
 * ended, by any thread. */
static volatile uint32_t unmapped_rounds;

/** The pages of mapped ext2 files that no entry maps, as a source. */
static uint32_t unmapped_source(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    uint32_t freed;
    int ended;

    (void)s;
    freed = filemap_scan(sc->want, sc->scan, &sc->scanned, &ended, &sc->same);
    if (ended) {
        (void)ref_add(&unmapped_rounds, 1u);
    }
    return freed;
}

/** The count of the frames whose last user entry went, which such a page
 * joins as it becomes one. */
static uint64_t unmapped_source_changes(struct mem_shrinker *s)
{
    struct lru_counts lru;

    (void)s;
    lru_counts(&lru);
    return lru.unmapped;
}

/* The caches, and the pages of mapped files that are on no list, the last,
 * which reclaim asks before the registered shrinkers. */
#define CACHE_SOURCES    4
#define FILECACHE_SOURCE 1
#define UNMAPPED_SOURCE  3
static struct mem_shrinker cache_sources[CACHE_SOURCES] = {
    MEM_SHRINKER_INIT("bcache", NULL, bcache_source, bcache_source_changes),
    MEM_SHRINKER_INIT("filecache", NULL, filecache_source, filecache_source_changes),
    MEM_SHRINKER_INIT("pagecache", NULL, pagecache_source, pagecache_source_changes),
    MEM_SHRINKER_INIT("unmapped", NULL, unmapped_source, unmapped_source_changes)};

/* What the rounds of one batch of reclaim share: the entries each source
 * may look at, and those the file page cache may let go for the frames it is
 * asked for now (`cache_turn`); whether it may write back and sleep, kswapd's;
 * whether the frames are for pages read ahead, which only other pages of files
 * outside memory.low make room for; whether the frames go to the two kinds of
 * pages by their sizes alone (`lru_file_share`'s `equal`); and the dirty
 * entries written back and the entries looked at so far, which the reclaim's
 * thread alone adds up. */
struct reclaim_ask {
    uint32_t scan;
    uint32_t turn;
    int can_write;
    int ahead;
    int equal;
    uint32_t written;
    uint64_t scanned;
};

/** Whether the source `s`, whose count of changes is `changes`, is passed
 * over by a pass that may write or not, `can_write`: its last such pass gave
 * nothing and would look at the same entries again. Counts it, and otherwise
 * clears the mark. */
static int source_skipped(struct mem_shrinker *s, uint64_t changes, int can_write)
{
    uint32_t flags = spin_lock_irqsave(&counts_lock);
    int skipped = s->idle[can_write] && s->changes && changes == s->idle_at[can_write];

    if (skipped) {
        s->counts.skipped++;
    } else {
        s->idle[can_write] = 0;
    }
    spin_unlock_irqrestore(&counts_lock, flags);
    return skipped;
}

/**
 * Ask the source `s` for `want` frames, `file` of them of the page lists'
 * file lists (`struct mem_shrink_control`), letting it look at `a->scan`
 * entries; returns the frames it freed and adds what it wrote back to
 * `a->written` and what it looked at to `a->scanned`. A source that gave
 * nothing on its last pass, which would look at the same entries again, is
 * not asked while its `changes` stands where it stood before that pass, nor
 * marked so when it passed over frames within memory.low, which the round
 * may take next. Of two passes at once that gave nothing the later mark
 * stands, and a change after either moves the count past it. The source runs
 * with no lock of reclaim's held, so any number of threads may be in it.
 */
static uint32_t source_ask(struct mem_shrinker *s, uint32_t want, uint32_t file,
                           struct reclaim_ask *a)
{
    struct mem_shrink_control sc;
    struct mem_low_state *low = low_state();
    uint64_t changes = s->changes ? s->changes(s) : 0;
    uint32_t freed, start, took, flags;
    uint32_t passed = low->passed;
    int can_write = a->can_write;

    if (source_skipped(s, changes, can_write)) {
        return 0;
    }
    k_memset(&sc, 0, sizeof(sc));
    sc.want = want;
    sc.file = file;
    sc.turn = a->turn;
    sc.scan = a->scan;
    sc.may_sleep = can_write;
    low->passed = 0;
    start = timer_now_us();
    if (s->scan) {
        freed = s->scan(s, &sc);
    } else {
        freed = s->shrink(s, want, can_write);
        sc.scanned = freed ? freed : 1u;
        sc.same = 1;
    }
    took = timer_now_us() - start;
    flags = spin_lock_irqsave(&counts_lock);
    s->counts.time_us += took;
    s->counts.calls++;
    s->counts.scanned += sc.scanned;
    s->counts.freed += freed;
    s->counts.written += sc.written;
    if (freed == 0) {
        s->counts.fruitless++;
        /* The pass counts them through `low_state` (`mem_frame_protected`). */
        if (sc.same && s->changes && low_state()->passed == 0) {
            s->idle[can_write] = 1;
            s->idle_at[can_write] = changes;
        }
    }
    spin_unlock_irqrestore(&counts_lock, flags);
    low->passed += passed;
    a->written += sc.written;
    a->scanned += sc.scanned;
    return freed;
}

/** The pages of mapped ext2 files that no entry maps, for their part of the
 * file side's share, since nothing counts them: the frames the files' tables
 * hold less the pages on the file lists, which are too many when a file without
 * a table has pages there, and so an eighth of those frames at the least, by
 * which the walk is asked and finds what there is. */
static size_t unmapped_pages(void)
{
    struct shmem_counts files;
    struct lru_counts lru;
    size_t listed, least;

    shmem_counts(&files);
    lru_counts(&lru);
    listed = lru.pages[LRU_INACTIVE_FILE] + lru.pages[LRU_ACTIVE_FILE];
    least = files.disk / 8u;
    return files.disk > listed + least ? files.disk - listed : least;
}

/** The frames that files have in memory, mapped or not, each once: the file
 * page cache lends its own to a mapped file's table (`lru_file_frames`). While
 * the lists are off, which count them, what the larger of the two holds. */
static size_t files_held(void)
{
    struct shmem_counts files;
    size_t held = lru_file_frames(), cached = filecache_pages();

    shmem_counts(&files);
    held = held > cached ? held : cached;
    return held > files.disk ? held : files.disk;
}

/** The file page cache's pages that no entry maps, for the file side's size:
 * the lists have the others, and counted twice they would make the anonymous
 * side seem half of what it is and the inactive file pages never few beside the
 * active ones. Nothing counts them, so they are the frames of files that are
 * neither on the file lists nor unmapped in a file's table, and an eighth of
 * the cache's pages at the least, as `unmapped_pages` has it. */
static size_t cached_unmapped(void)
{
    size_t cached = filecache_pages(), held = files_held(), other;
    struct shmem_counts files;
    struct lru_counts lru;

    shmem_counts(&files);
    lru_counts(&lru);
    other = lru.pages[LRU_INACTIVE_FILE] + lru.pages[LRU_ACTIVE_FILE];
    other = files.disk > other ? files.disk : other;
    held = held > other ? held - other : 0;
    held = held > cached / 8u ? held : cached / 8u;
    return held < cached ? held : cached;
}

/** The pages of the source `i` of `cache_sources` that reclaim counts with the
 * file lists (`lru_file_share`), as /proc/meminfo counts the caches' in Buffers
 * and Cached. */
static size_t cache_pages(int i)
{
    switch (i) {
    case 0:
        return bcache_resident();
    case FILECACHE_SOURCE:
        return cached_unmapped();
    case 2:
        return pc_resident();
    default:
        return unmapped_pages();
    }
}

/** The pages reclaim could give back: the file lists and the caches, and
 * the anonymous lists while swap has a slot free (`lru_anon_reclaimable`),
 * as Linux's zone_reclaimable_pages counts them; and the heap's runs that
 * freed objects left mapped (`kheap_reclaimable`), the frames of the buffers
 * kswapd's turn has just freed among them, which only kswapd's call of the
 * heap's shrinker gives back, as Linux's allocator drains its per-CPU lists
 * (drain_all_pages) before it judges zone_reclaimable_pages against min. The
 * pages of files that no entry maps are on no list: what the files hold
 * (`files_held`) beyond the pages of files that the lists have, locked ones
 * among them, which is never too many. */
static size_t reclaimable_frames(void)
{
    size_t n, listed, held = files_held();
    struct lru_counts c;

    lru_counts(&c);
    n = c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE] + kheap_reclaimable();
    listed = c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE] + c.pages[LRU_UNEVICTABLE];
    if (lru_anon_reclaimable()) {
        n += c.pages[LRU_INACTIVE_ANON] + c.pages[LRU_ACTIVE_ANON];
    }
    n += bcache_resident() + pc_resident();
    return n + (held > listed ? held - listed : 0);
}

/* What each source of the file side owes of a frame from the batches before,
 * in 1/LRU_SHARE_ONE frames: the caches', in their order, then the whole
 * side's (`file_part`). Under `counts_lock`. */
static uint32_t file_carry[CACHE_SOURCES + 1];

/** The frames of a batch of `want` that a source of the file side, which
 * holds `size` of the side's `file` pages, owes of the side's `share`
 * (`lru_file_share`), with what comes to less than a frame carried in
 * `*carry` to the next batch. */
static uint32_t file_part(uint32_t want, uint32_t share, size_t size, size_t file, uint32_t *carry)
{
    uint64_t owed;

    if (size == 0 || file == 0) {
        return 0;
    }
    owed = (uint64_t)want * tick_div64((uint64_t)share * size, file, NULL) + *carry;
    *carry = (uint32_t)owed & (LRU_SHARE_ONE - 1u);
    return (uint32_t)(owed >> LRU_SHARE_SHIFT);
}

/* The pages that the scan of an inactive list judges for each frame asked for,
 * at the most (`lru_shrink`), which the file page cache may let go as well once
 * a batch gave nothing. */
#define TURN_LOOKS 4u

/**
 * The pages the file page cache may let go for the `part` frames it owes
 * (`filecache_scan`'s `turn`). As many: `part` is the cache's size in the file
 * side's, mapped pages and all, so its order turns once while the lists' scans
 * take as many pages as they hold, which look at each page twice at the most.
 * After a batch that gave nothing (`a->equal`) as many as the lists judge then,
 * so that kswapd's turn, which ends once those have gone round twice
 * (`reclaim_depth`), has seen the cache's pages too. And all it may look at
 * while the thread's rounds fall short with pages within memory.low about,
 * which `protect_scan` counts on.
 */
static uint32_t cache_turn(uint32_t part, const struct reclaim_ask *a)
{
    if (low_state()->scanned != 0) {
        return a->scan;
    }
    return a->equal ? part * TURN_LOOKS : part;
}

/* The names one batch of kswapd's looks at (`names_ask`): with one for each
 * frame the batch asks for, a machine of 16 GiB has looked at a full cache
 * once by the time kswapd took back 256 MiB. */
#define NAMES_SCAN RECLAIM_BATCH

/* The name cache's line of /sys/kernel/debug/reclaim, which counts names
 * given back in place of frames. */
static struct mem_shrinker names_source = MEM_SHRINKER_INIT("names", NULL, NULL, NULL);

/**
 * Have the name cache give back old names (`dcache_shrink`), in each of
 * kswapd's batches whatever the other sources give, as Linux's shrink_node
 * calls shrink_slab beside the page lists: the names are no page of a list,
 * and would otherwise keep their memory while a program's pages went. The
 * inodes freed leave their frames to the heap's shrinker, so the batch counts
 * none here.
 */
static void names_ask(void)
{
    struct mem_shrinker_counts *c = &names_source.counts;
    uint32_t start = timer_now_us(), seen, given, took, flags;

    given = dcache_shrink(NAMES_SCAN, &seen);
    took = timer_now_us() - start;
    flags = spin_lock_irqsave(&counts_lock);
    c->time_us += took;
    c->calls++;
    c->scanned += seen;
    c->freed += given;
    if (given == 0) {
        c->fruitless++;
    }
    spin_unlock_irqrestore(&counts_lock, flags);
}

/**
 * Ask the caches, the unmapped pages of mapped files after them, and then each
 * registered shrinker until `want` frames came back, the page lists last;
 * returns how many came back. Each of the first four is asked for its part of
 * the file side's share (`lru_file_share`, with `a->equal`), by its size, and
 * the page lists for what that leaves of the share, of their file lists, and
 * for the rest of `want`, the anonymous side's own share, of their anonymous
 * ones, so that every source of the file side turns over at one rate, as
 * Linux's page cache and its buffers age on the same file lists. The file page
 * cache's part is by all its pages, those that entries map too, since its order
 * has them all, and it lets go as many and no more (`cache_turn`): most give
 * no frame, which their file lists then owe. Asked of the anonymous lists
 * instead, what the caches fell short of sent a program's memory to swap beside
 * any large read through a mapping, whatever share the file side had. Were
 * the unmapped pages asked for all of `want`, a file that a program reads
 * through a moving window would go while cold anonymous pages stood; after a
 * batch that gave nothing they are asked for one frame at the least, since
 * kswapd's turn waits for their walk to come round.
 *
 * While the anonymous lists cannot be reclaimed (`lru_anon_reclaimable`), the
 * share is all of `want`, and the page lists are asked for whatever the four
 * did not give. Were the buffer cache asked for all of `want` first, the few
 * buffers that say where a mapped file lies would go at each batch, and each
 * read of that file would wait for them under the file's lock, which keeps
 * reclaim from its pages: the batches would then give nothing and take those
 * buffers again. Only a round of direct reclaim that found no frame asks the
 * four in their order for all of `want`, since a program may be ended after it;
 * kswapd goes on past its rounds that give nothing (`reclaim_to`). The name
 * cache is asked first in a round that may write, kswapd's (`names_ask`).
 */
static uint32_t sources_round(uint32_t want, struct reclaim_ask *a)
{
    struct mem_shrinker *s;
    size_t size[CACHE_SOURCES], caches = 0, lists;
    uint32_t got = 0, share, owed[CACHE_SOURCES], part, side, flags;
    int i;

    if (a->can_write) {
        names_ask();
    }
    for (i = 0; i < CACHE_SOURCES; i++) {
        size[i] = cache_pages(i);
        caches += size[i];
    }
    share = lru_file_share(caches, a->equal, &lists);
    share = a->ahead ? LRU_SHARE_ONE : share;
    flags = spin_lock_irqsave(&counts_lock);
    size[FILECACHE_SOURCE] = filecache_pages();
    for (i = 0; i < CACHE_SOURCES; i++) {
        owed[i] = file_part(want, share, size[i], caches + lists, &file_carry[i]);
    }
    side = file_part(want, share, 1, 1, &file_carry[CACHE_SOURCES]);
    spin_unlock_irqrestore(&counts_lock, flags);
    for (i = 0; i < CACHE_SOURCES; i++) {
        part = owed[i] < want - got ? owed[i] : want - got;
        if (i == UNMAPPED_SOURCE && part == 0 && a->equal && got < want) {
            part = 1;
        }
        if (part != 0) {
            a->turn = cache_turn(part, a);
            got += source_ask(&cache_sources[i], part, 0, a);
        }
    }
    for (s = shrinker_first(); s; s = shrinker_next(s)) {
        if (got >= want) {
            shrinker_put(s);
            break;
        }
        got += source_ask(s, want - got, side > got ? side - got : 0, a);
    }
    if (got == 0 && !a->can_write && !a->ahead && !lru_anon_reclaimable()) {
        a->turn = a->scan;
        for (i = 0; i < CACHE_SOURCES && got < want; i++) {
            got += source_ask(&cache_sources[i], want - got, 0, a);
        }
    }
    return got;
}

/** The `scan`s of short rounds, added up, after which the sources have
 * looked at each entry of the file cache and of the page lists they scan
 * twice, as a page an entry reached is judged again before it goes: a round
 * lets the file cache's scan look at `scan` entries and the page lists' at
 * `scan` of the file lists or, while swap takes pages, at half of it on each
 * kind's; the unevictable list is not scanned. */
static uint64_t protect_scan(uint32_t scan)
{
    struct lru_counts c;
    uint64_t lists;

    lru_counts(&c);
    lists = c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE];
    if (swap_active()) {
        lists = 2u * (lists + c.pages[LRU_INACTIVE_ANON] + c.pages[LRU_ACTIVE_ANON]);
    }
    return 2u * (filecache_pages() + lists + scan);
}

/**
 * Count a round that passed over `passed` frames within memory.low and gave
 * back `got`, and say whether the frames outside memory.low are worn out: with
 * the free count under the min watermark all the while, the rounds of all
 * threads passed over as many protected frames as two looks at every entry come
 * to (`protect_scan`), past LOW_GIVES for each frame they gave back. A round
 * that gives back what faults read a moment ago meets its request and starts
 * every thread's own count again: with nothing else left outside memory.low,
 * the programs beside a runaway lived on such frames, the runaway waited at the
 * reserve, and the protected frames, which nothing took, counted as frames
 * reclaim could give back, so that no process was ended. Such rounds pass over
 * some 50 protected frames and more for each frame they get. Linux calls the
 * pressure critical when reclaim gets fewer than one page in 20 it looks at
 * (vmpressure_level_critical, mm/vmpressure.c).
 */
static int low_worn(uint32_t passed, uint32_t got, uint32_t scan)
{
    uint64_t need, sum, paid = (uint64_t)got * LOW_GIVES;
    int over = frame_free_count() >= wmark_min;
    uint32_t flags;

    if (passed == 0 && low_passed == 0) {
        return 0;
    }
    need = protect_scan(scan);
    flags = spin_lock_irqsave(&counts_lock);
    sum = over ? 0 : (uint64_t)low_passed + passed;
    sum = sum > paid ? sum - paid : 0;
    low_passed = (uint32_t)(sum < need ? sum : need);
    spin_unlock_irqrestore(&counts_lock, flags);
    return sum >= need;
}

/* The counts of the inactive lists' scans at which a turn of kswapd has
 * looked at each page of the lists twice, and that of the rounds of the walk of
 * mapped files' unmapped pages as it stood (`reclaim_depth`). */
struct reclaim_depth {
    uint64_t file, anon;
    uint32_t rounds;
};

/** Whether the walk of mapped files' unmapped pages has nothing more to show a
 * turn whose depth is `d`: it ended the round it was in and a whole one after
 * it, no file has a page, or its last writing pass found nothing to take and
 * nothing has changed since, after which it is not asked (`source_skipped`).
 * Rounds are counted and not entries, since a file whose lock is held is passed
 * over at one look, however many pages it has. */
static int unmapped_walked(const struct reclaim_depth *d)
{
    struct mem_shrinker *s = &cache_sources[UNMAPPED_SOURCE];
    struct shmem_counts files;
    uint64_t changes = s->changes(s);
    uint32_t flags;
    int idle;

    shmem_counts(&files);
    flags = spin_lock_irqsave(&counts_lock);
    idle = s->idle[1] && s->idle_at[1] == changes;
    spin_unlock_irqrestore(&counts_lock, flags);
    return files.disk == 0 || idle || unmapped_rounds - d->rounds >= 2u;
}

/**
 * Set `d` from the lists as they stand: twice the pages of each kind, past
 * the scans so far, since a page an entry reached is judged again before it
 * goes, and a page reaches its second look only once the whole list has
 * turned. Anonymous pages count only while swap has a free slot, as Linux
 * scans them only then (can_reclaim_anon_pages). The lists say nothing of the
 * pages of mapped files that no entry maps, which the walk of the files' tables
 * may come to only behind a long run of locked ones, on no list that is
 * scanned: by the lists alone each turn ended after two batches, and the OOM
 * killer ended a program while 100 MiB of clean pages stood behind 280 locked.
 */
static void reclaim_depth(struct reclaim_depth *d)
{
    struct lru_counts c;
    struct swap_counts s;

    lru_counts(&c);
    swap_counts(&s);
    d->file = c.scan_file + 2u * ((uint64_t)c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE]);
    d->anon = c.scan_anon;
    if (swap_active() && s.free != 0) {
        d->anon += 2u * ((uint64_t)c.pages[LRU_INACTIVE_ANON] + c.pages[LRU_ACTIVE_ANON]);
    }
    d->rounds = unmapped_rounds;
}

/** Whether the scans since `reclaim_depth` set `d` reached it. */
static int reclaim_depth_reached(const struct reclaim_depth *d)
{
    struct lru_counts c;

    lru_counts(&c);
    return c.scan_file >= d->file && c.scan_anon >= d->anon && unmapped_walked(d);
}

/**
 * One batch of `want` frames as `a` says: rounds of the sources that pass
 * over frames within memory.low, and when they gave too few, in direct
 * reclaim, one that takes them, as Linux's do_try_to_free_pages retries
 * with memcg_low_reclaim only once its whole pass gave nothing
 * (mm/vmscan.c, the return of nr_reclaimed before the memcg_low_skipped
 * retry) and kswapd's balance_pgdat never does. A
 * round that did not meet the request but passed such frames over, which
 * go to the young end, adds what it was let look at to the thread's count
 * of short rounds, of this batch and those before it (`low->scanned`),
 * until they have looked at every entry of the file cache and the page
 * lists twice (`protect_scan`), so that frames past the protected ones are
 * found first. The count is the thread's own, as Linux's retry follows the
 * caller's own pass: kswapd's fruitless rounds, which never take protected
 * frames, do not bring direct reclaim to take them. kswapd, the caller
 * that writes, makes its rounds again until then and gives up; direct
 * reclaim makes one round a batch and, once its count is reached, takes the
 * protected frames and starts its count again, as each of Linux's
 * do_try_to_free_pages calls makes its whole pass before memcg_low_reclaim.
 * While the frames outside memory.low are worn out (`low_worn`), it takes the
 * protected ones after each such round, whatever its count.
 * In the stall suite's capacity case, where the caches gave a frame or two
 * a round outside memory.low, every batch after the count took protected
 * frames and fed the holder with them, 647 breaches in 20 s, until the
 * rule of a sustained stall ended it. A round by any thread that meets
 * its request starts every thread's count again (`low_epoch`) and ends
 * its batch. A few frames freed and read back by faults must not keep
 * restarting the count while the allocator remains short. While
 * pages wait for their writes to swap, whose frames go when the writes end,
 * a fruitless round ends the batch with nothing and is not counted, as
 * Linux's reclaim waits on writeback before it turns to memcg_low_reclaim;
 * the choice of a victim waits for those writes too (`mem_balance`).
 */
static uint32_t reclaim_batch_round(struct mem_low_state *low, uint32_t want, struct reclaim_ask *a)
{
    struct swap_counts swapped;
    uint64_t need = 0;
    uint32_t got, freed;
    int worn;

    for (;;) {
        low->passed = 0;
        got = sources_round(want, a);
        /* The round counts them through `low_state` (`mem_frame_protected`). */
        worn = low_worn(low_state()->passed, got, a->scan);
        if (got >= want) {
            (void)ref_add(&low_epoch, 1u);
            return got;
        }
        if ((got != 0 && a->can_write) || a->ahead) {
            return got;
        }
        if (low_state()->passed == 0) {
            return got;
        }
        swap_counts(&swapped);
        if (swapped.writeback != 0) {
            return got;
        }
        if (need == 0) {
            need = protect_scan(a->scan);
        }
        if (low->epoch != low_epoch) {
            low->epoch = low_epoch;
            low->scanned = 0;
        }
        low->scanned += a->scan;
        if (!a->can_write) {
            if (!worn && low->scanned < need) {
                return got;
            }
            break;
        }
        if (low->scanned >= need) {
            return 0;
        }
        sched_give_way();
    }
    low->override = 1;
    freed = sources_round(want - got, a);
    low->override = 0;
    low->scanned = 0;
    if (freed != 0 && charge_ops && charge_ops->low_breached) {
        charge_ops->low_breached();
    }
    return got + freed;
}

/** Reclaim one batch of `want` frames as `a` says, adding to its counts,
 * preserving a containing round's memory.low state but for the
 * thread's count of short rounds, which is the thread's own. */
static uint32_t reclaim_batch(uint32_t want, struct reclaim_ask *a)
{
    struct mem_low_state *low = low_state(), saved = *low;
    uint32_t got;

    low->passed = 0;
    low->override = 0;
    got = reclaim_batch_round(low, want, a);
    saved.epoch = low->epoch;
    saved.scanned = low->scanned;
    saved.busy = low->busy;
    *low = saved;
    return got;
}

int mem_frame_protected(uintptr_t phys)
{
    const struct mem_target *t = current_proc ? current_proc->reclaim_for : NULL;
    struct mem_low_state *low = low_state();
    int id;

    if (t) {
        return !t->in(paging_frame_group(phys), t->arg);
    }
    if (low->override || !charge_ops || !charge_ops->protected) {
        return 0;
    }
    id = paging_frame_group(phys);
    if (id > 0 && charge_ops->protected(id)) {
        low->passed++;
        return 1;
    }
    return 0;
}

int mem_frame_low(uintptr_t phys)
{
    int id = paging_frame_group(phys);

    return id > 0 && charge_ops && charge_ops->protected && charge_ops->protected(id);
}

int mem_reclaim_group(void)
{
    return current_proc && current_proc->reclaim_for;
}

int mem_swap_kept(uintptr_t phys)
{
    int id = paging_frame_group(phys);

    return id > 0 && charge_ops && !charge_ops->swap_room(id);
}

/* What a reclaim for a group may still look at: the entries of each source, and
 * how often its walk of the unmapped pages has come to the end of the files,
 * after the second of which it has seen each file whole, wherever it began. */
struct group_depth {
    uint32_t left[GROUP_SOURCES];
    uint32_t ends;
};

/**
 * One scan of `source` for the group `t`, for up to `want` frames within what
 * is left of its entries in `d`, from which it takes what it looked at. A scan
 * that looked at nothing ends them, but for the walk of the unmapped pages,
 * which may stand behind the last file as it begins and ends at its second end.
 * Returns the frames freed. The scan of the lists gives way as it goes, since
 * the caller holds nothing.
 */
static uint32_t group_scan(const struct mem_target *t, int source, uint32_t want,
                           struct group_depth *d)
{
    uint32_t *left = &d->left[source], seen = 0, freed, file, flags;
    uint32_t scan = *left < KSWAPD_SCAN ? *left : KSWAPD_SCAN;
    int same, ended, over;

    if (source == GROUP_CACHE) {
        freed = filecache_scan(want, want, scan, &seen, &same);
        over = seen == 0;
    } else if (source == GROUP_UNMAPPED) {
        freed = filemap_scan_group(t->hand, want, scan, &seen, &ended);
        d->ends += (uint32_t)ended;
        over = d->ends >= 2u;
    } else {
        /* The lists are every group's, so their sizes and costs say nothing
         * of this one's; the file lists' share is vm.swappiness's alone. */
        file = t->files ? LRU_FILES_ALONE : want - want * (uint32_t)vm_swappiness / 200u;
        freed = lru_shrink(want, file, scan, 1, &seen);
        over = seen == 0;
    }
    *left = over || seen >= *left ? 0 : *left - seen;
    flags = spin_lock_irqsave(&counts_lock);
    scanned_direct += seen;
    spin_unlock_irqrestore(&counts_lock, flags);
    return freed;
}

/**
 * Take back up to `want` frames of the group `t`, looking at no more than `d`
 * says, a batch of each source at a time, those on their way to swap counted
 * (`mem_reclaim_sent`). Beside the page lists it looks at the group's oldest
 * compressed pages, the more of them the more of its memory they take
 * (`pooled`), and writes them to the area (`swap_pool_reclaim`), so that pages
 * long unused do not keep those in use out of memory; and when nothing else
 * gives any they are asked for all of it. Once some came back it ends after as
 * many rounds as those take and GROUP_PASSES more: its caller sees whether they
 * are enough, and the rest of a depth of whole lists would only look for more.
 * Returns the frames freed, and the pages of memory that left the pool.
 */
static uint32_t group_reclaim(const struct mem_target *t, uint32_t want, struct group_depth *d)
{
    uint32_t got = 0, ask, freed, flags, rounds = 0, had = 0, sent = low_state()->sent;
    uint32_t back = 0;
    uint32_t most = want / RECLAIM_BATCH + GROUP_PASSES;
    unsigned long pflags;
    int i;

    psi_memstall_limit_enter(&pflags);
    current_proc->reclaiming++;
    current_proc->reclaim_for = t;
    while (had < want && (had == 0 || rounds < most) &&
           (d->left[GROUP_CACHE] | d->left[GROUP_UNMAPPED] | d->left[GROUP_LISTS]) != 0) {
        ask = want - had < RECLAIM_BATCH ? want - had : RECLAIM_BATCH;
        freed = 0;
        for (i = 0; i < GROUP_SOURCES && freed < ask; i++) {
            if (i == GROUP_LISTS && t->pooled) {
                back += swap_pool_reclaim(t->in, t->arg, (ask - freed) * t->pooled / MEM_POOLED, 0);
            }
            if (d->left[i] != 0) {
                freed += group_scan(t, i, ask - freed, d);
                sched_give_way();
            }
        }
        got += freed;
        had = got + back + (low_state()->sent - sent);
        rounds++;
    }
    if (had == 0 && t->pooled) {
        back = swap_pool_reclaim(t->in, t->arg, 0, want);
    }
    current_proc->reclaim_for = NULL;
    current_proc->reclaiming--;
    flags = spin_lock_irqsave(&counts_lock);
    reclaimed_frames += got;
    spin_unlock_irqrestore(&counts_lock, flags);
    psi_memstall_limit_leave(&pflags);
    return got + back;
}

uint32_t mem_reclaim_in(const struct mem_target *t, uint32_t want)
{
    struct group_depth d;
    int i;

    if (!current_proc || want == 0) {
        return 0;
    }
    for (i = 0; i < GROUP_SOURCES; i++) {
        d.left[i] = GROUP_PASSES * KSWAPD_SCAN;
    }
    d.ends = 0;
    return group_reclaim(t, want, &d);
}

/** Two looks at each page, since one that an entry reached is judged again
 * before it goes: the lists' twice over, as a scan of them for a group shares
 * its looks between the active list and the inactive one. */
uint32_t mem_reclaim_in_whole(const struct mem_target *t, uint32_t want, uint64_t until)
{
    struct lru_counts c;
    struct group_depth d;
    uint32_t got, busy, sent;

    if (!current_proc || want == 0) {
        return 0;
    }
    for (;;) {
        lru_counts(&c);
        busy = low_state()->busy;
        sent = low_state()->sent;
        d.left[GROUP_CACHE] = 2u * filecache_pages() + KSWAPD_SCAN;
        d.left[GROUP_UNMAPPED] = 0xFFFFFFFFu; /* to the second end */
        d.left[GROUP_LISTS] =
            4u * (uint32_t)(c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE]) +
            2u * KSWAPD_SCAN;
        if (!t->files) {
            d.left[GROUP_LISTS] +=
                4u * (uint32_t)(c.pages[LRU_INACTIVE_ANON] + c.pages[LRU_ACTIVE_ANON]);
        }
        d.ends = 0;
        got = group_reclaim(t, want, &d);
        if (got != 0 || signal_kill_pending()) {
            return got;
        }
        if (swap_pending_in(t->in, t->arg)) {
            return (uint32_t)swap_writeback_wait();
        }
        if (low_state()->sent != sent) {
            return 1; /* written and freed by now */
        }
        if (low_state()->busy == busy || tick_count() >= until) {
            return 0;
        }
        mem_reclaim_turn();
    }
}

/** Log a reclaim that gave `got` frames back, `written` of them written back,
 * from `before` free: at most 10 such lines in 5 seconds, with the count of
 * those held back on the next. */
static void reclaim_log(uint32_t got, uint32_t written, size_t before)
{
    uint64_t now = tick_count();
    uint32_t held = 0, flags = spin_lock_irqsave(&counts_lock);
    int due;

    if (now - log_start >= 5u * TICK_HZ) {
        log_start = now;
        log_count = 0;
    }
    due = log_count < 10u;
    if (due) {
        log_count++;
        held = log_held;
        log_held = 0;
    } else {
        log_held++;
    }
    spin_unlock_irqrestore(&counts_lock, flags);
    if (!due) {
        return;
    }
    klog(KLOG_INFO, "memory",
         "reclaim: %d frames from the caches, %d written back, %ld free before", (int)got,
         (int)written, (long)before);
    if (held != 0) {
        klog(KLOG_INFO, "memory", "reclaim: %d records held back", (int)held);
    }
}

/** Count a batch of kswapd's or of direct reclaim that gave `freed` frames and
 * looked at `scanned` entries. */
static void batch_count(int is_kswapd, uint32_t freed, uint64_t scanned)
{
    uint32_t flags = spin_lock_irqsave(&counts_lock);

    if (is_kswapd) {
        kswapd_frames += freed;
        scanned_kswapd += scanned;
    } else {
        reclaimed_frames += freed;
        scanned_direct += scanned;
    }
    spin_unlock_irqrestore(&counts_lock, flags);
}

/** Whether the scans of the file lists have looked at as many pages as those
 * lists had at the first call for `*until`, which is 0 before it. */
static int files_turned(uint64_t *until)
{
    struct lru_counts c;

    lru_counts(&c);
    if (*until == 0) {
        *until = c.scan_file;
        *until += c.pages[LRU_INACTIVE_FILE] + c.pages[LRU_ACTIVE_FILE];
    }
    return c.scan_file >= *until;
}

/**
 * Give frames back in batches of RECLAIM_BATCH, each source looking at no
 * more than `scan` entries a batch, until the free count reaches `target`,
 * `most` came back or a batch gave nothing; returns how many came back.
 * `give_way` lets other threads run between two batches
 * (`sched_give_way`). Only kswapd writes dirty entries back.
 * Frames another thread gives back let kswapd be woken again, as Linux's
 * shrink_node clears `kswapd_failures`. The caller stalls on memory
 * meanwhile (psi.h).
 *
 * kswapd goes on past a batch that gave nothing until the lists have been
 * looked at twice and the walk of mapped files' unmapped pages has come round
 * (`reclaim_depth`), as Linux's balance_pgdat lowers its priority to whole
 * lists before it counts a failure: a page a program has touched once goes only
 * at its second look, so a runaway's pages give nothing until the list has
 * turned. Each batch after one that gave nothing divides its frames between the
 * kinds by their sizes alone (`lru_file_share`'s `equal`), as Linux scans at
 * its last priority, until a batch gives frames again. But a batch that passed
 * over pages that a short wait gives, those still being read or still to be
 * written (`mem_reclaim_busy`), does not say that the files have nothing, so
 * batches go on as before until the file lists have turned once
 * (`files_turned`): else a program's memory goes to swap while the files' old
 * pages stand. A batch that gave nothing
 * while pages wait for the swap writer waits for its next run instead (Linux's
 * VMSCAN_THROTTLE_WRITEBACK) and counts toward no depth, since the frames
 * come back once written. A turn that has looked at everything and passed over
 * such pages of files rests a tick and looks again, KSWAPD_BUSY_RESTS times in
 * a row at the most: with nothing else to take, a large write beside a program
 * short of memory made turn after turn fail while the file's clean pages stood.
 * The end of the reclaim takes the snapshot of the working set read back
 * (`lru_snapshot_refaults`).
 *
 * The calling process is marked as reclaiming meanwhile, so that the
 * requests a writeback needs come from the reserve even when the caller
 * itself may not take from it: the writeback is what the reserve is kept
 * for. Any number of threads reclaim at once, each source under its own locks.
 */
static uint32_t reclaim_to(size_t target, uint32_t most, uint32_t scan, int give_way)
{
    size_t before = frame_free_count(), free;
    uint32_t got = 0, want, freed;
    int is_kswapd = current_proc && current_proc == kswapd;
    unsigned long pflags;
    struct reclaim_depth depth;
    struct reclaim_ask ask;
    int deep = 0;
    uint32_t busy = 0, rests = 0, passed;
    uint64_t start, turn = 0;

    psi_memstall_enter(&pflags);
    if (current_proc) {
        current_proc->reclaiming++;
    }
    k_memset(&ask, 0, sizeof(ask));
    ask.scan = scan;
    ask.can_write = is_kswapd;
    while (got < most && (free = frame_free_count()) < target) {
        want = target - free < (size_t)RECLAIM_BATCH ? (uint32_t)(target - free) : RECLAIM_BATCH;
        if (want > most - got) {
            want = most - got;
        }
        start = ask.scanned;
        passed = low_state()->busy;
        freed = reclaim_batch(want, &ask);
        batch_count(is_kswapd, freed, ask.scanned - start);
        if (freed == 0) {
            if (!is_kswapd || ask.scanned == start) {
                break;
            }
            ask.equal |= low_state()->busy == passed || files_turned(&turn);
            if (swap_writeback_wait()) {
                continue;
            }
            if (deep && reclaim_depth_reached(&depth)) {
                if (low_state()->busy == busy || rests == KSWAPD_BUSY_RESTS) {
                    break;
                }
                rests++;
                deep = 0;
                mem_reclaim_turn();
            }
            if (!deep) {
                busy = low_state()->busy;
                reclaim_depth(&depth);
                deep = 1;
            }
            sched_give_way();
            continue;
        }
        ask.equal = 0;
        turn = 0;
        rests = 0;
        got += freed;
        if (is_kswapd) {
            kswapd_progress++;
            wq_wake_all(&throttle_wq);
        }
        if (!give_way) {
            break;
        }
        sched_give_way();
    }
    if (current_proc) {
        current_proc->reclaiming--;
    }
    lru_snapshot_refaults();
    if (!is_kswapd && got != 0) {
        kswapd_failures = 0;
    }
    if (got) {
        reclaim_log(got, ask.written, before);
    }
    psi_memstall_leave(&pflags);
    return got;
}

/**
 * Give back up to `most` frames until `target` are free, as `reclaim_to` does,
 * for pages read ahead, which nobody waits for yet: the pages of files alone
 * are asked, nothing is written, by kswapd either, and AHEAD_MISSES batches in
 * a row that gave nothing end it, as Linux's balance_pgdat reclaims for a
 * boosted watermark without writing or swapping and gives up early
 * (mm/vmscan.c). The stall shows in the pressure files, and the rule of a
 * sustained stall leaves it out: four readers of files larger than memory spend
 * half their time so, and none lacks a page.
 */
static uint32_t reclaim_ahead_to(size_t target, uint32_t most, uint32_t scan)
{
    size_t before = frame_free_count(), free;
    uint32_t got = 0, misses = 0, want, freed;
    int is_kswapd = current_proc && current_proc == kswapd;
    unsigned long pflags;
    struct reclaim_ask ask;
    uint64_t start;

    psi_memstall_limit_enter(&pflags);
    if (current_proc) {
        current_proc->reclaiming++;
    }
    k_memset(&ask, 0, sizeof(ask));
    ask.scan = scan;
    ask.ahead = 1;
    while (got < most && misses < AHEAD_MISSES && (free = frame_free_count()) < target) {
        want = most - got < RECLAIM_BATCH ? most - got : RECLAIM_BATCH;
        want = target - free < (size_t)want ? (uint32_t)(target - free) : want;
        start = ask.scanned;
        freed = reclaim_batch(want, &ask);
        batch_count(is_kswapd, freed, ask.scanned - start);
        misses = freed != 0 ? 0 : misses + 1u;
        got += freed;
        if (freed != 0) {
            if (is_kswapd) {
                kswapd_progress++;
                wq_wake_all(&throttle_wq);
            }
            sched_give_way();
        }
    }
    if (current_proc) {
        current_proc->reclaiming--;
    }
    lru_snapshot_refaults();
    if (got != 0) {
        if (!is_kswapd) {
            kswapd_failures = 0;
        }
        reclaim_log(got, 0, before);
    }
    psi_memstall_limit_leave(&pflags);
    return got;
}

/** Whether a throttled allocator may go on; its wait's condition. */
static int throttle_done(void *arg)
{
    const uint64_t *until = arg;

    return tick_count() >= until[0] || kswapd_progress != (uint32_t)until[1] ||
           (until[2] == 0 && frame_free_count() >= wmark_min);
}

/**
 * Wait up to `ticks` for kswapd's next productive batch, as Linux's
 * reclaim_throttle, stalled on memory meanwhile. Not in a kernel thread,
 * which kswapd may need, nor with interrupts off, where the caller only
 * gives way. A refused allocation waits even above min. A fatal signal ends
 * the wait.
 */
static void reclaim_throttle(uint32_t ticks, int refused)
{
    uint64_t until[3];
    unsigned long pflags;

    if (!current_proc || proc_is_kthread(current_proc) || !kirq_enabled() || in_interrupt()) {
        sched_give_way();
        return;
    }
    until[0] = tick_count() + ticks;
    until[1] = kswapd_progress;
    until[2] = refused;
    count_one(&throttles);
    psi_memstall_enter(&pflags);
    (void)proc_wait_set(until[0], 0, 0, 0);
    (void)wq_wait_event_killable(&throttle_wq, throttle_done, until, "reclaim_throttle");
    (void)proc_wait_set(0, 0, 0, 0);
    psi_memstall_leave(&pflags);
}

/** Whether the tick `*arg` has come; `mem_reclaim_turn`'s condition. */
static int turn_done(void *arg)
{
    return tick_count() >= *(const uint64_t *)arg;
}

void mem_reclaim_turn(void)
{
    uint64_t until;

    if (!current_proc || !kirq_enabled() || in_interrupt()) {
        return;
    }
    until = tick_count() + 1u;
    (void)proc_wait_set(until, 0, 0, 0);
    (void)wq_wait_event_nointr(&turn_wq, turn_done, &until);
    (void)proc_wait_set(0, 0, 0, 0);
}

/** Wake kswapd, unless it is awake already or the last RECLAIM_RETRIES
 * turns in a row gave nothing back, as Linux's wakeup_kswapd leaves a node
 * whose `kswapd_failures` reached MAX_RECLAIM_RETRIES to direct reclaim.
 * Any context. */
static void kswapd_wake(void)
{
    if (!kswapd || kswapd_woken || kswapd_failures >= RECLAIM_RETRIES) {
        return;
    }
    kswapd_woken = 1;
    wq_wake_all(&kswapd_wq);
}

/** One direct batch, below the high watermark or below `frames` above the
 * reserve when that is more, with kswapd woken to write back; a batch that
 * gave nothing, or left the free count below min, waits for its progress. */
uint32_t mem_reclaim_room(size_t frames)
{
    size_t room;
    uint32_t got;

    wmark_ready();
    kswapd_wake();
    room = mem_reserve_frames() + frames;
    got = reclaim_to(room < wmark_high ? wmark_high : room, RECLAIM_BATCH, DIRECT_SCAN, 0);
    if (got == 0 || frame_free_count() < wmark_min) {
        reclaim_throttle(THROTTLE_WRITEBACK_TICKS, 1);
    }
    return got;
}

/** One direct batch below the high watermark (`mem_reclaim_room`). */
uint32_t mem_reclaim(void)
{
    return mem_reclaim_room(0);
}

/** The pages of the working set read back since boot: those whose recent
 * eviction the refault history found (`lru_refault`), Linux's
 * workingset_activate_anon and workingset_activate_file. Any context. */
static uint64_t working_set_read_back(void)
{
    struct lru_counts c;

    lru_counts(&c);
    return c.activate_file + c.activate_anon;
}

int mem_reclaim_tiny(void)
{
    return frame_free_count() + reclaimable_frames() < wmark_high;
}

int mem_kswapd_failed(void)
{
    return !kswapd || kswapd_failures != 0;
}

/** The working set read back since `*seen`, which moves to now: what a
 * reclaim gave back that came back at once, so that reclaim that only
 * churns the working set makes no progress. A page counts whose eviction was
 * recent, within the size of the active lists (`lru_refault`); while
 * reclaim has only a few pages left (`mem_reclaim_tiny`), whose active list
 * may be empty, every page whose eviction the history holds. */
static uint64_t reclaim_churn(struct churn_seen *seen)
{
    struct churn_seen now;
    struct lru_counts c;
    uint64_t churn;

    lru_counts(&c);
    now.working = c.activate_file + c.activate_anon;
    now.back = c.refault_file + c.refault_anon;
    churn = mem_reclaim_tiny() ? now.back - seen->back : now.working - seen->working;
    *seen = now;
    return churn;
}

/* The tick from which a short heap may wake kswapd again, so that a cache
 * with no buffer to give is asked ten times a second. */
#define HEAP_TICKS (TICK_HZ / 10u)
static uint64_t heap_next;

/** Whether the kernel heap's region is nearly full, or has refused a run of
 * pages (`kheap_refused`), while the buffer cache, whose pages come from it,
 * has some to give. The free frames say nothing of
 * it: the region is an eighth of memory, and the cache may hold half of it
 * while a request of the heap is refused. With nothing past what the cache
 * keeps (`bcache_heap_spare`) no wake of kswapd helps the heap, and kswapd,
 * which reclaims frames up to the high watermark at each, would throw out the
 * last file pages ten times a second with the free count above the low one,
 * where it otherwise sleeps. */
static int heap_short(void)
{
    return (kheap_lacks(KHEAP_LOW_SHARE) != 0 || kheap_refused(0)) && bcache_heap_spare() != 0;
}

/** Wake kswapd for the kernel heap when it is short. Whether it was, which
 * has the watch look again after HEAP_TICKS. */
static int heap_note(void)
{
    uint64_t now = tick_count();

    if (!heap_short()) {
        return 0;
    }
    if (now >= heap_next) {
        heap_next = now + HEAP_TICKS;
        kswapd_wake();
    }
    return 1;
}

/**
 * Take clean buffers back from the buffer cache until the heap has its room
 * (KHEAP_ROOM_SHARE), when it is low, and leave the cache what it keeps
 * (`bcache_heap_spare`): RECLAIM_BATCH at a time with way given between, as
 * `reclaim_to` does, until a batch gives nothing.
 * A batch looks at each buffer once at most, and so writes none back: the
 * search for a dirty victim walks the cache from its oldest buffer for each,
 * and beside the removal of 2 GB of files it looked a billion times and kept
 * the writers waiting for minutes. The flusher cleans the dirty ones. kswapd's.
 */
static void heap_balance(void)
{
    struct reclaim_ask ask;
    uint32_t want, spare, freed;
    uint64_t start;

    if (!heap_short()) {
        return;
    }
    (void)kheap_refused(1);
    k_memset(&ask, 0, sizeof(ask));
    ask.can_write = 1;
    while ((want = kheap_lacks(KHEAP_ROOM_SHARE)) != 0 && (spare = bcache_heap_spare()) != 0) {
        want = want < spare ? want : spare;
        ask.scan = bcache_resident();
        start = ask.scanned;
        freed = source_ask(&cache_sources[0], want < RECLAIM_BATCH ? want : RECLAIM_BATCH, 0, &ask);
        batch_count(1, freed, ask.scanned - start);
        if (freed == 0) {
            break;
        }
        sched_give_way();
    }
}

/* The buffers `mem_heap_room` asks for at a time. */
#define HEAP_ROOM_BATCH 128u

uint32_t mem_heap_room(void)
{
    struct reclaim_ask ask;
    uint32_t spare = bcache_heap_spare(), freed;

    if (spare == 0) {
        return 0;
    }
    k_memset(&ask, 0, sizeof(ask));
    ask.scan = bcache_resident();
    freed =
        source_ask(&cache_sources[0], spare < HEAP_ROOM_BATCH ? spare : HEAP_ROOM_BATCH, 0, &ask);
    batch_count(0, freed, ask.scanned);
    return freed;
}

static void stall_act(void);

/** Whether kswapd has a wake to take; its wait's condition. */
static int kswapd_due(void *arg)
{
    (void)arg;
    return kswapd_woken;
}

/**
 * kswapd0: sleep until woken, then give frames back up to the high
 * watermark, RECLAIM_BATCH at a time with way given between, as
 * Linux's kswapd balances a node from the low watermark up to the high one
 * (balance_pgdat, mm/vmscan.c). The thread is marked inside a call, as the
 * writeback flusher is, so that the writes reclaim starts may sleep. Each
 * productive batch wakes the throttled allocators. Past the high watermark a
 * turn gives back the frames of a window that a reader will want next
 * (`kswapd_ahead`), as a turn of Linux's goes on to a boosted watermark once.
 */
static void kswapd_main(void)
{
    uint32_t got, failures, ahead;

    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&kswapd_wq, kswapd_due, NULL);
        kswapd_woken = 0;
        if (stall_due) {
            stall_act();
        }
        current_proc->in_syscall = 1;
        heap_balance();
        (void)reclaim_churn(&kswapd_refaults);
        kswapd_busy = 1;
        failures = kswapd_failures;
        ahead = kswapd_ahead;
        kswapd_ahead = 0;
        got = reclaim_to(wmark_high, 0xFFFFFFFFu, KSWAPD_SCAN, 1);
        if (ahead != 0) {
            got += reclaim_ahead_to(wmark_high + ahead, ahead, KSWAPD_SCAN);
        }
        kswapd_busy = 0;
        current_proc->in_syscall = 0;
        count_one(&kswapds);
        if ((got == 0 || got <= reclaim_churn(&kswapd_refaults)) &&
            frame_free_count() < wmark_low) {
            /* Nothing when a direct reclaim's progress cleared it meanwhile. */
            (void)arch_atomic_cmpxchg(&kswapd_failures, failures, failures + 1u);
        } else {
            kswapd_failures = 0;
        }
        wq_wake_all(&throttle_wq);
    }
}

/** Mark the reclaim of the last turns as good again once the free count
 * is back at the high watermark, as Linux clears `kswapd_failures` when a
 * node is balanced again. */
static void kswapd_note(size_t free)
{
    if (free < wmark_low) {
        kswapd_wake();
    } else if (free >= wmark_high) {
        kswapd_failures = 0;
    }
}

/** Whether the free count `free` ends a row of direct reclaims without
 * progress: it is back at the min watermark, and while reclaim has only a few
 * pages left (`mem_reclaim_tiny`), with the frames the row owes the working
 * set above it, or at the low one. A thrash of the last few file pages lifts it
 * to min for a moment with each page reclaim takes, until the page is read
 * back. Under `rules_lock`. */
static int short_over(size_t free)
{
    if (free < wmark_min) {
        return 0;
    }
    return free >= wmark_low || free >= wmark_min + direct_owed || !mem_reclaim_tiny();
}

/** End the row of direct reclaims without progress. Under `rules_lock`. */
static void row_end(void)
{
    direct_failures = 0;
    direct_owed = 0;
}

/** End the row of direct reclaims without progress when the free count is
 * back (`short_over`), or has stood at the min watermark or above for
 * OOM_STALL_TICKS, so that a shortage does not inherit an earlier one's
 * failures and their first tick. The watch's, which looks at the row without
 * the lock first, since there is none on a machine with memory to spare. */
static void short_note(size_t free)
{
    static uint64_t under; /* the last look that found it under min */
    uint64_t now = tick_count();

    if (free < wmark_min) {
        under = now;
    } else if (direct_failures != 0 || direct_owed != 0) {
        spin_lock(&rules_lock);
        if (short_over(free) || now - under >= OOM_STALL_TICKS) {
            row_end();
        }
        spin_unlock(&rules_lock);
    }
}

/** Keep this reading's pages sent out, `sent`, each counted once as it left
 * for swap, and anonymous pages read back from swap and the pool, `back`,
 * and say whether the second since the last reading was one of progress, as
 * the rule's comment says: reclaim sent out a STALL_SENT_PART of memory or
 * more, STALL_PROGRESS_PART times the pages read back or more, and no second
 * of the last STALL_WINDOW had the working set left without a frame, the
 * last such second being `bare`. `sent` falls back for a moment by the pages
 * the pool is writing to their slots, which the pool counts at their load
 * and the writer at their write. The watch's, under `rules_lock`. */
static int stall_progress(uint64_t now, uint64_t sent, uint64_t back, uint64_t bare)
{
    uint64_t sent0 = stall_sent, back0 = stall_sent_back;

    stall_sent = sent;
    stall_sent_back = back;
    return sent > sent0 && sent - sent0 >= frame_total_count() / STALL_SENT_PART &&
           sent - sent0 >= STALL_PROGRESS_PART * (back - back0) && now - bare >= STALL_WINDOW;
}

/** Record the signs the second that ends at `now` saw, for `stall_note`:
 * memory short, the working set read back, `read` pages in all, the free
 * count under the min watermark with none of `out`, the pages sent out in
 * all, sent, and a user page with no frame; then start the next second's. */
static void stall_mark(uint64_t now, uint64_t read, uint64_t out)
{
    stall_lately = stall_short;
    if (stall_short) {
        stall_short_at = now;
    }
    if (read != stall_last) {
        stall_back_at = now;
    }
    if (stall_scant && out == stall_out) {
        stall_scant_at = now;
    }
    if (stall_bare) {
        stall_bare_at = now;
    }
    stall_short = 0;
    stall_scant = 0;
    stall_bare = 0;
    stall_last = read;
    stall_out = out;
}

/** Wake kswapd to end the victim that is due. Not under `rules_lock`, which
 * `unit_judge` takes under a lock that a wake takes. */
static void stall_wake(void)
{
    if (kswapd) {
        kswapd_woken = 1;
        wq_wake_all(&kswapd_wq);
    }
}

/** Whether `left` of `total` is so little that more than SWAP_FULL_TENTHS is
 * used. */
static int nearly_full(uint64_t left, uint64_t total)
{
    return left * 10u < total * (10u - SWAP_FULL_TENTHS);
}

/** Judge the rule of swap nearly full, with swap's counts in `swapped` and
 * `available` frames for programs to have (`mem_available`), as
 * SWAP_FULL_TENTHS says: 1 when it made a victim due, which ends the reading.
 * The watch's, under `rules_lock`. */
static int swap_note(const struct swap_counts *swapped, size_t available)
{
    if (!nearly_full(swapped->free, swapped->total)) {
        swap_armed = 1;
        return 0;
    }
    if (!swap_armed || stall_due || !nearly_full(available, frame_total_count())) {
        return 0;
    }
    swap_armed = 0;
    due_reason = OOM_SWAP;
    due_swap_used = swapped->total - swapped->free;
    due_swap_total = swapped->total;
    stall_due = 1;
    return 1;
}

/* What the rules judge once a second (`stall_note`), read before `rules_lock`
 * is taken, and what the machine's reading says to the units'. */
struct stall_reading {
    uint64_t now;               /* the tick of the reading */
    uint64_t read;              /* the pages of the working set read back */
    uint64_t sent;              /* the pages sent out for swap, each once */
    struct swap_counts swapped; /* swap's counts, the pool's stores among those
                                 * sent out */
    struct zswap_counts pooled; /* the pool's */
    uint64_t bare;              /* the last second with no frame to come back to */
    int calm;                   /* no unit's time runs */
    int fresh;                  /* a unit's time may start */
    int made;                   /* a rule made a victim due */
};

/**
 * Judge what the rule of a sustained stall asks of the machine at the reading
 * `r`, as pressure.h says of `mem_watch_low`, for `unit_judge`. No unit's time
 * runs (`calm`) at a reading that finds no look that found memory short, or
 * neither sign of the working set thrown out, within the last STALL_WINDOW, or
 * a second of progress (`stall_progress`), or that swap is nearly full, which
 * makes a victim due at once instead, as SWAP_FULL_TENTHS says, and which no
 * later reading of the stall cancels. A unit's time starts only at a reading
 * that finds a sign of its own second (`fresh`), so that a load that held the
 * pressure past the limit while it wrote memory out does not bring its time to
 * a stall that follows. The free count under the min watermark with nothing
 * sent to swap, or a user page that found no frame at all, stands for the
 * working set thrown out though little of it is read back: the faults that
 * would read it wait for frames, and the few that reclaim gives each second,
 * writing a few pages to swap, end every row of direct reclaims without
 * progress before it is long enough to choose a victim (`direct_reclaim`). A
 * second with no frame keeps the time but does not start it, which a load that
 * spends the reserve as it fills memory would otherwise do before any of the
 * working set is thrown out. The watch's, under `rules_lock`.
 */
static void stall_judge(struct stall_reading *r)
{
    uint64_t now = r->now, sign;
    int progress;

    stall_mark(now, r->read, r->swapped.pswpout);
    r->fresh = stall_back_at == now || stall_scant_at == now;
    r->bare = stall_scant_at > stall_bare_at ? stall_scant_at : stall_bare_at;
    sign = stall_back_at > r->bare ? stall_back_at : r->bare;
    progress = stall_progress(now, r->sent, r->swapped.pswpin + r->pooled.zswpin, r->bare);
    r->calm = now - stall_short_at >= STALL_WINDOW || now - sign >= STALL_WINDOW || progress;
    r->made = 0;
}

/** Whether the hold `h` of a unit has lasted STALL_TICKS at the reading `r`,
 * and over that time the working set was read back at a STALL_REFAULT_PART of
 * memory at least, or left with no frame to come back to. */
static int unit_over(const struct psi_hold *h, const struct stall_reading *r)
{
    uint64_t held = r->now - h->since, part = frame_total_count() / STALL_REFAULT_PART;

    return held >= STALL_TICKS && (h->starved || (r->read - h->base) * STALL_TICKS >= part * held);
}

/**
 * Judge the rule of a sustained stall for the unit `unit`, whose figure is
 * `full` per cent, at the reading `arg`, once `stall_judge` has judged the
 * machine's part of it: `psi_units_judge` calls it for each. The unit's time,
 * in `*h`, starts again at a reading that finds its figure under
 * STALL_FULL_PCT. The figure is the unit's own, as systemd-oomd reads it: the
 * machine's counts kswapd, which reclaims for a program that keeps running,
 * and a stall in one unit is hidden there by the work of another. A victim due
 * is one of the unit (`stall_act`), and the first unit found over the limit
 * has it. A victim chosen for the machine's shortage for any reason starts
 * every unit's time again (`oom_kill`): the averages hold for some seconds the
 * stall its end relieved, and the rule ended a second program a few seconds
 * after reclaim's victim of no progress. The watch's, under the groups' lock
 * of psi.c; takes `rules_lock`.
 */
static void unit_judge(uint32_t unit, uint32_t full, struct psi_hold *h, void *arg)
{
    struct stall_reading *r = arg;

    spin_lock(&rules_lock);
    if (r->calm || full < STALL_FULL_PCT || (h->round != stall_round && !r->fresh)) {
        h->round = 0;
        if (due_reason == OOM_STALL && due_unit == unit) {
            stall_due = 0;
        }
    } else if (h->round != stall_round) {
        h->round = stall_round;
        h->since = r->now;
        h->base = r->read;
        h->starved = 1;
    } else {
        if (r->now - (r->bare > h->since ? r->bare : h->since) >= STALL_WINDOW) {
            h->starved = 0;
        }
        if (!stall_due && unit_over(h, r)) {
            due_reason = OOM_STALL;
            due_unit = unit;
            due_full = full;
            due_ticks = (uint32_t)(r->now - h->since);
            due_refaults = r->read - h->base;
            due_starved = h->starved;
            stall_due = 1;
            r->made = 1;
        }
    }
    spin_unlock(&rules_lock);
}

/** Note what the free count `free` says of the second under way, and judge the
 * rules once it is over (`stall_judge`). The watch's. */
static void stall_note(size_t free)
{
    uint64_t now = tick_count();
    struct stall_reading r;
    size_t available;

    if (free < wmark_low || (kswapd_busy && free < wmark_high)) {
        stall_short = 1;
    }
    if (free < wmark_min) {
        stall_scant = 1;
    }
    if (now - stall_read_at < TICK_HZ) {
        return;
    }
    stall_read_at = now;
    r.now = now;
    r.read = working_set_read_back();
    swap_counts(&r.swapped);
    zswap_counts(&r.pooled);
    r.sent = r.swapped.pswpout + r.pooled.zswpout - r.pooled.zswpwb;
    r.swapped.pswpout += r.pooled.zswpout;
    available = mem_available();
    spin_lock(&rules_lock);
    stall_judge(&r);
    if (swap_note(&r.swapped, available)) {
        r.calm = 1;
        r.made = 1;
    }
    spin_unlock(&rules_lock);
    psi_units_judge(unit_judge, &r);
    if (r.made) {
        stall_wake();
    }
}

/** Start the stall rule's time again in every unit, with no victim due. */
static void stall_restart(void)
{
    uint32_t flags = spin_lock_irqsave(&rules_lock);

    stall_round++;
    stall_due = 0;
    spin_unlock_irqrestore(&rules_lock, flags);
}

/** Whether the ranking of the second `second` takes the space `mm` of `p`,
 * which it meets for the first time: one that asked for a frame lately and
 * that no choice has ended or spares. */
static int rank_takes(struct mm *mm, const process_t *p, uint32_t second)
{
    if (mm->rank_scored == second) {
        return 0;
    }
    mm->rank_scored = second;
    return mm->rank_asked != 0 && second - mm->rank_asked < RANK_RECENT && !mm->oom_victim &&
           !p->tg->exiting && !rank_spared(p);
}

/**
 * Rank the spaces once a second from the watch: of those a thread of which
 * asked for a frame in the last RANK_RECENT seconds (`rank_count`), the one
 * the rule of a sustained stall would end first ranks first for the next
 * second, the one the whole reserve is kept from (`reserve_floor`). Its
 * measure is the stall rule's (`oom_badness`), the pages the space holds in
 * memory and in swap, each oom_score_adj point weighing a thousandth of
 * memory, less the pages of its tables, whose count walks them. So a
 * runaway stays first while it asks, through the minute or more in which
 * swap is full and its faults are refused, and the space that waits at the
 * reserve is the one the rule ends. A spared process (`rank_spared`) never
 * ranks.
 */
static void rank_note(void)
{
    uint64_t now = tick_count();
    uint32_t second = rank_second, list, flags;
    size_t total = frame_total_count();
    int64_t best = 0, score;
    const process_t *p;
    struct mm *first = NULL, *mm;

    if (now - rank_read_at < TICK_HZ) {
        return;
    }
    rank_read_at = now;
    list = tasklist_read_lock();
    proc_for_each(p)
    {
        flags = task_lock(p);
        mm = p->mm;
        if (mm && p->state != PROC_UNUSED && rank_takes(mm, p, second)) {
            score = (int64_t)(mm_resident(mm) + mm_swapents(mm)) +
                    (int64_t)p->tg->oom_score_adj * (int64_t)(total / 1000u);
            if (!first || score > best) {
                best = score;
                mm_hold(mm);
                mm_unhold(first);
                first = mm;
            }
        }
        task_unlock(p, flags);
    }
    tasklist_read_unlock(list);
    if (first) {
        first->rank_first = second + 1u;
        mm_unhold(first);
    }
    rank_second = second + 1u;
}

/** Look at the free count for the rules that a shortage of memory starts, the
 * function of `watch`, with interrupts off, and ask for the next look: at the
 * next tick while the free count is under the high watermark or a row of direct
 * reclaims without progress is open, after HEAP_TICKS while the kernel heap is
 * short, and in a second otherwise. The free count, and the heap's room when it
 * was found, are read again once the limit of `mem_watch_low` stands, so that a
 * frame or a page of the heap taken before it is not missed. */
static void watch_run(void)
{
    size_t free = frame_free_count();
    uint32_t wait;

    rank_note();
    wait = heap_note() ? HEAP_TICKS : TICK_HZ;
    kswapd_note(free);
    short_note(free);
    stall_note(free);
    if (free < wmark_high || direct_failures != 0) {
        svc_timer_in(&watch, 1);
        return;
    }
    svc_timer_in(&watch, wait);
    (void)arch_atomic_xchg(&mem_watch_below, (uint32_t)wmark_low);
    if (frame_free_count() < wmark_low || (wait == TICK_HZ && heap_short())) {
        mem_watch_low();
    }
}

void mem_watch_low(void)
{
    if (arch_atomic_xchg(&mem_watch_below, 0u) != 0) {
        svc_timer_in(&watch, 1);
    }
}

/* What a rule that made a victim due found (`due_full` and on), copied for the
 * log. */
struct stall_found {
    int reason;    /* OOM_STALL or OOM_SWAP */
    uint32_t unit; /* the unit that stalls, for OOM_STALL */
    uint32_t full; /* its memory's full pressure, per cent */
    uint32_t ticks;
    uint64_t refaults, swap_used, swap_total;
    int starved;
};

/** Whether the shortage that made a victim due is over. Swap's is once swap or
 * memory is no longer nearly full, by `swapped` and `available` as `swap_note`
 * reads them: the victim of another rule may have given its memory back since,
 * before its swap. A stall's is with the free count at twice the high
 * watermark, which only a program's end or a file's leaves, or at the mark with
 * memory short at no look of the second the rule read last nor since. The mark
 * alone does not say so: kswapd, which asks here, has often just brought the
 * count to it for programs that take it all again. Under `rules_lock`. */
static int shortage_over(const struct swap_counts *swapped, size_t available)
{
    size_t free = frame_free_count();

    if (due_reason == OOM_SWAP) {
        return !nearly_full(swapped->free, swapped->total) ||
               !nearly_full(available, frame_total_count());
    }
    return free >= 2u * wmark_high || (free >= wmark_high && !stall_lately && !stall_short);
}

/** Whether a victim is due (`stall_note`), with what its rule read in `*d`.
 * Once the shortage is over, with the processors' lists given back, none is;
 * the rule stays held, or swap's armed, for the next reading to judge. */
static int stall_take(struct stall_found *d)
{
    struct swap_counts swapped;
    size_t available;
    uint32_t flags;
    int due;

    if (!stall_due) {
        return 0;
    }
    (void)paging_lists_drain();
    swap_counts(&swapped);
    available = mem_available();
    flags = spin_lock_irqsave(&rules_lock);
    if (stall_due && shortage_over(&swapped, available)) {
        stall_due = 0;
        if (due_reason == OOM_SWAP) {
            swap_armed = 1;
        }
    }
    due = stall_due;
    d->reason = due_reason;
    d->unit = due_unit;
    d->full = due_full;
    d->ticks = due_ticks;
    d->refaults = due_refaults;
    d->swap_used = due_swap_used;
    d->swap_total = due_swap_total;
    d->starved = due_starved;
    spin_unlock_irqrestore(&rules_lock, flags);
    return due;
}

static int oom_end_any(int reason);

/**
 * End the victim of a sustained stall, or of swap nearly full, when one is due
 * (`stall_take`), and log what the rule read first. A stall's victim is one of
 * the unit that stalls, as systemd-oomd chooses below the unit it judges.
 * While an earlier victim's pages are still to come back, the choice waits for
 * them, and while another thread chooses, it is left to that one
 * (`mem_oom_begin`), after which the rule is asked again whether a victim is
 * still due. A victim, or none that may be ended, starts the rule's time
 * again, so that the next waits for another STALL_TICKS. A shortage that is
 * over ends no process, as systemd-oomd ends no unit whose memory nothing
 * reclaims: the averages hold a stall for some seconds after its end, and the
 * loads that brought it may have ended already.
 */
static void stall_act(void)
{
    struct stall_found d;

    if (!stall_take(&d) || !mem_oom_begin(NULL, NULL)) {
        return;
    }
    if (stall_take(&d)) {
        if (d.reason == OOM_SWAP) {
            klog(KLOG_WARN, "memory",
                 "oom: swap: %lu of %lu MiB used, %ld frames free, the low mark %ld",
                 (unsigned long)(d.swap_used >> (20 - PAGE_SHIFT)),
                 (unsigned long)(d.swap_total >> (20 - PAGE_SHIFT)), (long)frame_free_count(),
                 (long)wmark_low);
        } else {
            klog(KLOG_WARN, "memory",
                 "oom: stall: full %d%% over 10 s, held %d s, %lu pages of the working set "
                 "read back, %ld frames free, the %s mark %ld",
                 (int)d.full, (int)(d.ticks / TICK_HZ), (unsigned long)d.refaults,
                 (long)frame_free_count(), d.starved ? "min" : "low",
                 (long)(d.starved ? wmark_min : wmark_low));
        }
        stall_unit = d.unit;
        if (oom_end_any(d.reason) == 0) {
            klog(KLOG_WARN, "memory", "oom: %s: no process may be ended",
                 oom_reason_names[d.reason]);
        }
        stall_restart();
    }
    mem_oom_end();
}

int mem_short(void)
{
    size_t free;

    if (in_interrupt()) {
        return 0;
    }
    wmark_ready();
    free = frame_free_count();
    kswapd_note(free);
    return free < wmark_min;
}

/**
 * Choose a victim anywhere for `reason`, OOM_NO_PROGRESS or OOM_EXHAUSTED,
 * unless an earlier one is waited for or another thread chooses
 * (`mem_oom_begin`), or the shortage ended while the caller came here: the
 * free count is back at the high watermark, or frames are to be had again.
 * Another thread's victim may have given its pages back in between, as Linux's
 * allocator tries once more under oom_lock, at the high watermark, to catch a
 * parallel kill (__alloc_pages_may_oom, mm/page_alloc.c).
 */
static void balance_kill(int reason)
{
    int over;

    if (!mem_oom_begin(NULL, NULL)) {
        return;
    }
    if (reason == OOM_EXHAUSTED) {
        over = !paging_frames_exhausted();
    } else {
        (void)paging_lists_drain();
        over = frame_free_count() >= wmark_high;
    }
    if (!over) {
        swap_log_counts();
        (void)oom_end_any(reason);
    }
    mem_oom_end();
}

/** `reclaim_churn` for direct reclaim. */
static uint64_t direct_churn(void)
{
    uint32_t flags = spin_lock_irqsave(&rules_lock);
    uint64_t churn = reclaim_churn(&direct_refaults);

    spin_unlock_irqrestore(&rules_lock, flags);
    return churn;
}

/** Enter a direct reclaim: 1, or 0 while as many processes are in one as the
 * machine has processors. A scan does not sleep, so more could not run, and
 * each may take from the reserve; the rest wait for kswapd instead, as Linux
 * throttles direct reclaim while too many pages are isolated
 * (too_many_isolated). */
static int direct_enter(void)
{
    unsigned int n, most = (unsigned int)smp_cpu_count();

    do {
        n = direct_active;
        if (n >= most) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(&direct_active, n, n + 1u) != n);
    return 1;
}

uint32_t mem_reclaim_ahead(uint32_t frames)
{
    size_t free;
    uint32_t got = 0;

    wmark_ready();
    free = frame_free_count();
    if (free < wmark_min + frames && direct_enter()) {
        got = reclaim_ahead_to(wmark_min + frames, frames, DIRECT_SCAN);
        (void)ref_put(&direct_active);
    }
    if (free < wmark_min + 2u * (size_t)frames) {
        if (kswapd_ahead < frames) {
            kswapd_ahead = frames;
        }
        kswapd_wake();
    }
    return got;
}

/**
 * Whether a direct reclaim that gave `got` frames made progress, when the
 * working set read back `churn` pages since the last one: `got` is more than
 * those, and while reclaim has only a few pages left, `tiny`, than those and
 * what the row's earlier reclaims left owed, which it makes less otherwise.
 * Each reclaim judged alone, a thrash that takes one file page and reads one
 * back showed progress whenever a reclaim ran twice between two reads. What
 * is owed stays under RECLAIM_BATCH, so that a whole batch with nothing read
 * back is progress whatever came before it. With more pages to reclaim each
 * reclaim is judged alone, and a row that owes any ends. Under `rules_lock`.
 */
static int direct_progress(uint32_t got, uint64_t churn, int tiny)
{
    uint64_t owed;

    if (!tiny) {
        if (direct_owed != 0) {
            row_end();
        }
        return got > churn;
    }
    owed = direct_owed + churn;
    if (got > owed) {
        return 1;
    }
    owed -= got;
    direct_owed = owed < RECLAIM_BATCH ? (uint32_t)owed : RECLAIM_BATCH - 1u;
    return 0;
}

/**
 * Reclaim RECLAIM_BATCH frames for a process that needs memory, as Linux's
 * direct reclaim asks for SWAP_CLUSTER_MAX, and say whether to choose a victim.
 * A reclaim makes progress when it gave back more frames than the working set
 * read back since the last direct reclaim (`reclaim_churn`) and the row still
 * owes (`direct_progress`), as kswapd's turn is judged by its own: Linux's
 * did_some_progress counts any frame, but reclaim that only
 * churns the working set keeps no program running, and Linux's MGLRU ends it
 * with the OOM killer when the working set of lru_gen_min_ttl cannot be kept.
 * With swap full, case 3's guest freed file pages that came straight back,
 * 71,566 in three rounds, and answered no SSH probe for up to 24 s before each
 * runaway's kill. One without waits a tick for kswapd. After RECLAIM_RETRIES
 * reclaims in a row without progress, by any process, over at least
 * OOM_STALL_TICKS, with the count still short (`short_over`), below the min
 * watermark or, with only a few pages left to reclaim, less than a batch above
 * it, it returns 1,
 * as Linux's should_reclaim_retry gives up after MAX_RECLAIM_RETRIES loops
 * without progress and the allocator calls the OOM killer. A short burst, which
 * reclaim keeps up with, never does. A caller that `direct_enter` turns away
 * only waits for kswapd, which counts neither way. While kswapd's last turn did
 * not fail, it returns 0 too: a direct reclaim looks at a few entries at the
 * tail alone, where Linux's looks at whole lists before it counts no progress,
 * and kswapd's turn looks at them for it (`reclaim_to`).
 *
 * A reclaim without progress returns 1 at once, whatever came before it, when
 * the free count and every page reclaim could give back
 * (`reclaimable_frames`) come to less than the min watermark, as Linux's
 * should_reclaim_retry gives up when no zone could reach it even with all
 * of zone_reclaimable_pages back. Once swap is full nothing else ends the
 * shortage: kswapd's turn ends only at a batch that gives nothing, and in
 * case 3's guest, with 20 pages on the file lists and the free count at the
 * reserve, the caches gave it a few frames a batch for 20 s, which kept its
 * failures at 0 and every program waiting until the rule of a sustained
 * stall chose the runaway.
 *
 * The free count leaves out the frames on the processors' lists, so a reclaim
 * without progress gives those back before it is judged, as Linux's drains
 * them before it tries the allocation again (mm/page_alloc.c:4522).
 */
static int direct_reclaim(void)
{
    uint32_t got, flags;
    uint64_t churn;
    int tiny, over = 0, worn;

    if (!direct_enter()) {
        reclaim_throttle(THROTTLE_TICKS, 0);
        return 0;
    }
    got = reclaim_to(wmark_high, RECLAIM_BATCH, DIRECT_SCAN, 0);
    (void)ref_put(&direct_active);
    churn = direct_churn();
    tiny = mem_reclaim_tiny();
    if ((tiny || got <= churn) && !short_over(frame_free_count())) {
        (void)paging_lists_drain();
    }
    flags = spin_lock_irqsave(&rules_lock);
    if (direct_progress(got, churn, tiny) || short_over(frame_free_count())) {
        over = 1;
    } else if (frame_free_count() + reclaimable_frames() < wmark_min) {
        over = -1;
    } else if (direct_failures++ == 0) {
        stall_since = tick_count();
    }
    if (over != 0) {
        row_end();
    }
    spin_unlock_irqrestore(&rules_lock, flags);
    if (over != 0) {
        return over < 0;
    }
    reclaim_throttle(THROTTLE_TICKS, 0);
    flags = spin_lock_irqsave(&rules_lock);
    worn = direct_failures >= RECLAIM_RETRIES && tick_count() - stall_since >= OOM_STALL_TICKS &&
           !short_over(frame_free_count()) && (mem_kswapd_failed() || tiny);
    if (worn) {
        row_end();
    }
    spin_unlock_irqrestore(&rules_lock, flags);
    return worn;
}

/** Whether the caller may take from the reserve without reclaiming first
 * while more than half of it is left: one never refused a frame
 * (`reserve_floor`), a process with privilege outside a fault from user
 * mode and swapoff's reading back, as the login and the kernel's helpers
 * run, one that reclaims and one on its way out. */
static int reserve_entitled(void)
{
    return reserve_floor(1) == 0 && frame_free_count() > mem_reserve_frames() / 2u;
}

int mem_balance_due(void)
{
    return stall_due || mem_short();
}

/** A victim of a sustained stall is ended first when one is due
 * (`stall_act`). Below the min watermark the caller reclaims for itself,
 * and chooses a victim when reclaim has made no progress
 * (`direct_reclaim`) and no pages are being written to swap
 * (`swap_writeback_wait`), whose writes free frames, as `mem_oom_fault`
 * does; a victim whose pages are still to come back is waited for instead
 * (`mem_oom_begin`). A caller the reserve is kept for only wakes kswapd
 * while it lasts, and swapoff's reading back chooses no victim: its
 * shortage fails the swapoff (`process.h`, `swapoff`). */
void mem_balance(void)
{
    if (stall_due && current_proc && !current_proc->swapoff) {
        stall_act();
    }
    if (!mem_short() || !current_proc || reserve_entitled()) {
        return;
    }
    if (direct_reclaim() && !current_proc->swapoff && !swap_writeback_wait()) {
        balance_kill(OOM_NO_PROGRESS);
    }
}

/** Whether `mem_high_return`'s sleep is over; its wait's condition. */
static int high_done(void *arg)
{
    return tick_count() >= *(const uint64_t *)arg;
}

void mem_high_return(void)
{
    uint32_t pages = current_proc->memcg_high, ticks;
    uint64_t until;
    unsigned long pflags;

    current_proc->memcg_high = 0;
    if (pages == 0 || !charge_ops || !charge_ops->high_delay || current_proc->tg->exiting) {
        return;
    }
    ticks = charge_ops->high_delay(pages);
    if (ticks == 0) {
        return;
    }
    until = tick_count() + ticks;
    psi_memstall_limit_enter(&pflags);
    (void)proc_wait_set(until, 0, 0, 0);
    (void)wq_wait_event_killable(&high_wq, high_done, &until, "memcg_high");
    (void)proc_wait_set(0, 0, 0, 0);
    psi_memstall_limit_leave(&pflags);
}

/** Whether `p` is process 1 or a kernel thread. */
static int oom_system_task(const process_t *p)
{
    return p->tgid == 1 || proc_is_kthread(p);
}

/** Whether `p` or a process sharing its space must be spared. */
static int oom_protected(const process_t *p)
{
    return oom_system_task(p) || p->tg->oom_score_adj == OOM_SCORE_ADJ_MIN;
}

/** The thread with an address space for `p`'s process, with its record's
 * lock held and the flags for `task_unlock` in `*flags`, or NULL with none:
 * Linux's find_lock_task_mm. The leader can have exited while other threads
 * still use the space. The caller holds the list lock. */
static const process_t *oom_lock_thread(const process_t *p, uint32_t *flags)
{
    const process_t *t;

    *flags = task_lock(p);
    if (p->mm) {
        return p;
    }
    task_unlock(p, *flags);
    tgroup_for_each(t, p->tg)
    {
        *flags = task_lock(t);
        if (t->mm) {
            return t;
        }
        task_unlock(t, *flags);
    }
    return NULL;
}

/** `oom_lock_thread` for the thread to score for `p`, or NULL, with no lock
 * held, when the process is ineligible. */
static const process_t *oom_candidate(const process_t *p, uint32_t *flags)
{
    const process_t *t;

    if (oom_protected(p)) {
        return NULL;
    }
    t = oom_lock_thread(p, flags);
    if (t && (!t->mm->dir || t->mm->reaped || t->vfork_waiting)) {
        task_unlock(t, *flags);
        t = NULL;
    }
    return t;
}

/** Set the adjustment of `tg` and, for a privileged writer, its floor. */
static void oom_set_adjustment(struct tgroup *tg, int value, int privileged)
{
    tg->oom_score_adj = (int16_t)value;
    if (privileged) {
        tg->oom_score_adj_min = (int16_t)value;
    }
}

/* The writes of the adjustments, one at a time, Linux's oom_adj_mutex
 * (fs/proc/base.c), so that of two on one space every process that shares it
 * gets the same one, and none sets a value below a floor that rose
 * meanwhile. */
static struct mutex oom_adjust_lock;

int mem_oom_adjust(struct process *p, int value)
{
    int privileged = ns_capable(current_proc, NULL, CAP_SYS_RESOURCE);
    const process_t *t, *q;
    struct mm *mm = NULL;
    uint32_t list, flags;

    if (value < OOM_SCORE_ADJ_MIN || value > OOM_SCORE_ADJ_MAX) {
        return -EINVAL;
    }
    mutex_lock(&oom_adjust_lock);
    if (value < p->tg->oom_score_adj_min && !privileged) {
        mutex_unlock(&oom_adjust_lock);
        return -EACCES;
    }
    oom_set_adjustment(p->tg, value, privileged);
    list = tasklist_read_lock();
    t = oom_lock_thread(p, &flags);
    if (t) {
        if (!p->vfork_waiting && t->mm->users != 1) {
            mm = t->mm;
            mm_hold(mm);
        }
        task_unlock(t, flags);
    }
    if (mm) {
        proc_for_each(q)
        {
            if (q->mm == mm && q->tg != p->tg && !oom_system_task(q) && !q->vfork_waiting) {
                oom_set_adjustment(q->tg, value, privileged);
            }
        }
    }
    tasklist_read_unlock(list);
    mutex_unlock(&oom_adjust_lock);
    mm_unhold(mm);
    return 0;
}

/** Linux 6.12's badness in pages: the resident pages, the swap entries and
 * the page tables. The caller holds the record's lock. */
static int64_t oom_badness(const process_t *p, size_t total)
{
    struct mm *mm = p->mm;
    unsigned long pages = mm_resident(mm) + mm_swapents(mm) + mmu_user_table_pages(mm->dir);

    return (int64_t)pages + (int64_t)p->tg->oom_score_adj * (int64_t)(total / 1000u);
}

/** The pages of the kernel heap that the end of `p`'s process gives back, as
 * far as its space tells: the page tables and the directory, a stack with its
 * guard and a record for each thread, and the regions. What its descriptors
 * hold is not counted, as Linux's badness does not count it either. The
 * adjustment weighs as in `oom_badness`, by the heap's addresses in place of
 * memory. The caller holds the record's lock. */
static int64_t oom_heap_pages(const process_t *p)
{
    const struct mm *mm = p->mm;
    unsigned long pages = mmu_user_table_pages(mm->dir) + 2u;

    pages += (unsigned long)mm->users * (KERNEL_STACK_SIZE / PAGE_SIZE + 2u);
    pages += (unsigned long)mm->vm.cap * sizeof(vma_t) / PAGE_SIZE;
    return (int64_t)pages + (int64_t)p->tg->oom_score_adj * (int64_t)(kheap_most_pages() / 1000u);
}

unsigned long mem_oom_score(const struct process *p)
{
    uint32_t flags, list = tasklist_read_lock();
    const process_t *t = oom_candidate(p, &flags);
    size_t total = frame_total_count();
    int64_t points = 0, scaled;

    if (t) {
        points = oom_badness(t, total) * 1000;
        task_unlock(t, flags);
    }
    tasklist_read_unlock(list);
    if (!t || total == 0) {
        return 0;
    }
    scaled = (int64_t)tick_div64(points < 0 ? (uint64_t)-points : (uint64_t)points, total, NULL);
    return (unsigned long)((1000 + (points < 0 ? -scaled : scaled)) * 2 / 3);
}

/** Append /proc/PID/oom_score of the process or thread `p` to `t`: 0, or
 * -ENOENT once it is gone. */
static int oom_score_show(struct procfs_text *t, const struct process *p)
{
    if (p->state == PROC_UNUSED) {
        return -ENOENT;
    }
    procfs_put_u64(t, mem_oom_score(p));
    procfs_put_char(t, '\n');
    return 0;
}

/* /proc/PID/oom_score, in each process's directory and each thread's, as
 * Linux's `proc_oom_score` (fs/proc/base.c) gives it. */
static const struct proc_file_def oom_score_def = {"oom_score", oom_score_show};

/* The text of /sys/kernel/debug/reclaim as it is made: `len` counts every
 * byte, those past `cap` too, so that a call with no buffer sizes it. */
struct reclaim_text {
    char *buf;
    uint32_t cap;
    uint32_t len;
};

/** Append `s` to `t`. */
static void rt_str(struct reclaim_text *t, const char *s)
{
    for (; *s; s++, t->len++) {
        if (t->buf && t->len < t->cap) {
            t->buf[t->len] = *s;
        }
    }
}

/** Append a space and `v` in decimal to `t`, by subtracting powers of ten,
 * since i686's kernel has no 64-bit division. */
static void rt_dec(struct reclaim_text *t, uint64_t v)
{
    uint64_t powers[20];
    char digit[2] = {0, 0};
    int n, shown = 0;

    powers[0] = 1u;
    for (n = 1; n < 20; n++) {
        powers[n] = powers[n - 1] * 10u;
    }
    rt_str(t, " ");
    for (n = 19; n >= 0; n--) {
        for (digit[0] = '0'; v >= powers[n]; digit[0]++) {
            v -= powers[n];
        }
        if (digit[0] != '0' || shown || n == 0) {
            rt_str(t, digit);
            shown = 1;
        }
    }
}

/** Append the line of the source `s` to `t`. */
static void reclaim_row(struct reclaim_text *t, const struct mem_shrinker *s)
{
    uint32_t flags = spin_lock_irqsave(&counts_lock);
    struct mem_shrinker_counts c = s->counts;

    spin_unlock_irqrestore(&counts_lock, flags);
    rt_str(t, s->name ? s->name : "shrinker");
    rt_dec(t, c.calls);
    rt_dec(t, c.scanned);
    rt_dec(t, c.freed);
    rt_dec(t, c.written);
    rt_dec(t, c.fruitless);
    rt_dec(t, c.skipped);
    rt_dec(t, c.time_us);
    rt_str(t, "\n");
}

/** /sys/kernel/debug/reclaim: a header, then a line for each source, the
 * caches first, then the name cache, and then the shrinkers in the order
 * reclaim asks them. */
static int32_t reclaim_show(void *data, char *buf, uint32_t cap)
{
    struct reclaim_text t;
    struct mem_shrinker *s;
    int i;

    (void)data;
    t.buf = buf;
    t.cap = cap;
    t.len = 0;
    rt_str(&t, "source calls scanned freed written fruitless skipped time_us\n");
    for (i = 0; i < CACHE_SOURCES; i++) {
        reclaim_row(&t, &cache_sources[i]);
    }
    reclaim_row(&t, &names_source);
    for (s = shrinker_first(); s; s = shrinker_next(s)) {
        reclaim_row(&t, s);
    }
    return (int32_t)t.len;
}

static const struct debugfs_text_ops reclaim_ops = {reclaim_show, NULL};

/** Also the watermarks' files under /proc/sys/vm, kswapd and
 * /sys/kernel/debug/reclaim. */
void mem_start(void)
{
    int rc = proc_file_register(&oom_score_def);

    if (rc != 0) {
        klog(KLOG_ERR, "memory", "refused: oom_score: %d", rc);
    }
    wmark_ready();
    if (sysctl_register(&min_free_def) != 0 || sysctl_register(&scale_def) != 0) {
        klog(KLOG_ERR, "memory", "refused: vm/min_free_kbytes or vm/watermark_scale_factor");
    }
    wait_queue_init_named(&kswapd_wq, "kswapd_wq");
    wait_queue_init_named(&throttle_wq, "reclaim_throttle_wq");
    wait_queue_init_named(&high_wq, "memcg_high_wq");
    wait_queue_init_named(&turn_wq, "reclaim_turn_wq");
    wait_queue_init_named(&shrinkers_wq, "shrinkers_wq");
    mutex_init(&oom_lock, "oom_lock");
    mutex_init(&oom_adjust_lock, "oom_adjust");
    if (debugfs_create_text("reclaim", 0444u, &reclaim_ops, NULL) != 0) {
        klog(KLOG_ERR, "memory", "refused: /sys/kernel/debug/reclaim");
    }
    kswapd = kthread_create("kswapd0", kswapd_main);
    if (!kswapd) {
        klog(KLOG_ERR, "memory", "refused: kswapd0: no record");
    }
    svc_timer_in(&watch, 1);
    klog(KLOG_INFO, "memory", "watermarks: min %ld low %ld high %ld frames, reserve %ld",
         (long)wmark_min, (long)wmark_low, (long)wmark_high, (long)mem_reserve_frames());
}

/** Whether every process sharing `mm` may be killed with its owner. The
 * caller holds the list lock. */
static int oom_may_kill_space(const struct mm *mm)
{
    const process_t *p;

    if (mm->users == 1) {
        return 1;
    }
    proc_for_each(p)
    {
        if (p->mm == mm && oom_protected(p)) {
            return 0;
        }
    }
    return 1;
}

/** The id of `p`'s memory group, or 0 before a controller registers. */
static int oom_group_of(const process_t *p)
{
    return charge_ops ? charge_ops->group_of(p) : 0;
}

/* A victim chosen: the thread, with a reference to its record; its space,
 * with a hold of the record alone; its score; and the pages of its tables,
 * which are read while the thread keeps them. All 0 for none. */
struct oom_choice {
    process_t *thread;
    struct mm *mm;
    int64_t score;
    unsigned long tables;
};

/** Let go of what `c` holds, which is then no choice. */
static void oom_choice_drop(struct oom_choice *c)
{
    if (c->thread) {
        proc_ref_put(c->thread);
    }
    mm_unhold(c->mm);
    k_memset(c, 0, sizeof(*c));
}

/** Make the process that the record `p` stands for the choice `c` if it may be
 * ended for `reason` among `member`'s (`mem_oom_kill_in`), for OOM_STALL among
 * those of the unit `stall_unit`, and scores above the choice so far, for
 * OOM_HEAP by what the heap gets back. The caller holds the list lock. */
static void oom_consider(process_t *p, int reason, int (*member)(int group, const void *arg),
                         const void *arg, struct oom_choice *c)
{
    const process_t *t;
    int64_t score;
    uint32_t flags;

    if (!signal_process_target(p) || p->tg->exiting || (member && !member(oom_group_of(p), arg)) ||
        (reason == OOM_STALL && !psi_unit_holds(stall_unit, p))) {
        return;
    }
    t = oom_candidate(p, &flags);
    if (!t) {
        return;
    }
    if (!t->mm->oom_victim &&
        (reason != OOM_SWAP || mm_swapents(t->mm) * 20u > swap_total_pages())) {
        score = reason == OOM_HEAP ? oom_heap_pages(t) : oom_badness(t, frame_total_count());
        if ((!c->thread || score > c->score) && oom_may_kill_space(t->mm)) {
            oom_choice_drop(c);
            c->thread = (process_t *)(unsigned long)t;
            proc_ref_get(c->thread);
            c->mm = t->mm;
            mm_hold(c->mm);
            c->score = score;
            c->tables = mmu_user_table_pages(t->mm->dir);
        }
    }
    task_unlock(t, flags);
}

/** End the victim `c` and other processes using its space for `reason`, and
 * put the space on the list a choice waits for, unless its last user has freed
 * it since the choice (`mm_end_files`): the word that says it is a victim's and
 * its place on the list change in one hold of the list's lock, so that a last
 * user that reads the word finds the space there. A thread group takes the
 * signal once, even during a fork. The caller has the choice
 * (`mem_oom_begin`). */
static void oom_kill(const struct oom_choice *c, int reason)
{
    const process_t *victim = c->thread;
    struct mm *mm = c->mm;
    struct k_siginfo info = {0};
    process_t *p;
    uint32_t flags;

    flags = spin_lock_irqsave(&oom_spaces_lock);
    mm->oom_group = oom_group_of(victim);
    mm->reap_since = 0;
    if (arch_atomic_cmpxchg(&mm->oom_victim, 0, MM_OOM_VICTIM) == 0) {
        mm_hold(mm);
        mm->oom_next = oom_spaces;
        oom_spaces = mm;
    }
    spin_unlock_irqrestore(&oom_spaces_lock, flags);
    oom_chosen++;
    count_one(&oom_kills);
    count_one(&oom_kills_by[reason]);
    if (reason != OOM_MEMORY_MAX) {
        stall_restart();
    }
    if (reason == OOM_HEAP) {
        mm_hold(mm);
        mm_unhold(heap_victim);
        heap_victim = mm;
        heap_victim_at = tick_count();
    }
    info.code = SI_KERNEL;
    klog(KLOG_WARN, "memory",
         "oom: killed pid %d (%s), reason %s, %lu kib resident, %lu kib swapped, "
         "%lu kib page tables, oom_score_adj %d",
         victim->tgid, victim->comm, oom_reason_names[reason],
         mm_resident(mm) * (PAGE_SIZE / 1024u), mm_swapents(mm) * (PAGE_SIZE / 1024u),
         c->tables * (PAGE_SIZE / 1024u), victim->tg->oom_score_adj);
    flags = tasklist_read_lock();
    proc_for_each(p)
    {
        if (signal_process_target(p)) {
            const process_t *t;

            tgroup_for_each(t, p->tg)
            {
                if (t->mm == mm) {
                    signal_post_multi(p, SIGKILL, &info);
                    break;
                }
            }
        }
    }
    tasklist_read_unlock(flags);
}

/** The ticks for which a choice has waited for a reap of `mm`, from now on when
 * it is the first to wait or, with `begins`, when a reap begins. */
static uint64_t reap_waited(struct mm *mm, int begins)
{
    uint32_t flags = spin_lock_irqsave(&oom_spaces_lock);
    uint64_t now = tick_count(), waited;

    if (begins || mm->reap_since == 0) {
        mm->reap_since = now;
    }
    waited = now - mm->reap_since;
    spin_unlock_irqrestore(&oom_spaces_lock, flags);
    return waited;
}

/** A region removed whole keeps every other region where it is
 * (`vm_detach`), so the next one is taken before the removal. */
int mem_oom_reap(struct mm *mm, int try)
{
    vma_t *r, *next;

    if (!try) {
        mmap_write_lock(mm);
    } else if (!mmap_write_trylock(mm)) {
        return 0;
    }
    if (!mm->reaped) {
        (void)reap_waited(mm, 1);
        k_barrier();
        mm->reaped = 1;
        paging_zap_note(mm);
        for (r = vm_first(&mm->vm); r; r = next) {
            next = vm_next(r);
            if (r->prot & VM_PROT_IO) {
                continue;
            }
            if (filemap_in_memory(r->file)) {
                (void)regions_unmap(mm, r->start, r->end);
            } else if (r->type != VM_SHARED) {
                mmn_notify(mm, MMN_DROP, r->start, r->end);
                unmap_user_range(mm, r->start, r->end);
            }
        }
        k_barrier();
        mm->reap_over = 1;
    }
    mmap_unlock(mm);
    return 1;
}

/**
 * Whether the pages of the victim's space `mm` are still to come back: 1
 * while a process that uses it can run to its end or its last user frees
 * it, or while a reap takes them, 0 once a reap has. A reap of 460 MiB lasts
 * some milliseconds, in which memory is as short as before. A space that only
 * holders keep, a reader of the victim's memory or khugepaged, or whose every
 * user sleeps, is reaped now, as Linux's reaper reaps it whatever holds it,
 * and the answer is 1 so that the fault tries again with the pages back. A
 * thread that waits in reclaim counts as asleep until it runs again, though
 * SIGKILL has woken it. A choice waits OOM_REAP_WAIT at most from the first
 * reap the regions' lock refuses, since its holder may never let it go, and as
 * long from the start of one, which a device that maps the pages may hold up;
 * the pages a longer one has given back end the shortage themselves.
 *
 * The reap may sleep, so the caller has no choice of a victim begun. The
 * caller may be a fault, which enters with interrupts off and outside any
 * call, so the reap runs with them on and the thread marked in a call, as
 * `fault_resolve` runs a resolution: its flush needs them, and so does a
 * write of a file that a last put releases (`block_request`), since the
 * holder may let go while the reap sleeps.
 */
static int oom_space_dying(struct mm *mm)
{
    const process_t *p;
    int reaped;
    uint32_t irq, in_call;

    if (mm->reap_over) {
        return 0;
    }
    if (mm->reaped) {
        return reap_waited(mm, 0) < OOM_REAP_WAIT;
    }
    irq = tasklist_read_lock();
    proc_for_each(p)
    {
        if (p->state != PROC_UNUSED && p->mm == mm && !p->uninterruptible) {
            break;
        }
    }
    tasklist_read_unlock(irq);
    if (p || !mm_get_live(mm)) {
        return 1;
    }
    irq = kirq_save();
    in_call = current_proc->in_syscall;
    current_proc->in_syscall = 1;
    arch_irq_enable();
    reaped = mem_oom_reap(mm, 1) || reap_waited(mm, 0) < OOM_REAP_WAIT;
    mm_put(mm);
    mm_reap();
    kirq_restore(irq);
    current_proc->in_syscall = in_call;
    return reaped;
}

/** The place of `mm` on the list of the victims' spaces, or the list's end.
 * `oom_spaces_lock` is held. */
static struct mm **oom_space_link(const struct mm *mm)
{
    struct mm **link = &oom_spaces;

    while (*link && *link != mm) {
        link = &(*link)->oom_next;
    }
    return link;
}

/** The first space from `mm` on along the list of the victims' whose pages are
 * still to come back and whose group `member` answers nonzero for, held, or
 * NULL. Takes the reaped ones it meets off the list. `oom_spaces_lock` is held;
 * `member` takes the controller's lock under it. */
static struct mm *oom_space_from(struct mm *mm, int (*member)(int group, const void *arg),
                                 const void *arg)
{
    struct mm *next;

    for (; mm; mm = next) {
        next = mm->oom_next;
        if (mm->reap_over) {
            *oom_space_link(mm) = next;
            mm_unhold(mm);
        } else if (!member || member(mm->oom_group, arg)) {
            mm_hold(mm);
            break;
        }
    }
    return mm;
}

/**
 * Whether the pages of a victim among `member`'s are still to come back: a
 * process that uses its space can run to its end, its last user is freeing it,
 * or a reap gives them back, for a second at most, has just done so or waits a
 * second at most for the space's regions' lock (`mem_oom_reap`).
 *
 * `oom_space_dying` may sleep, so the walk holds the space's record across it
 * and not the list's lock: the space's last user may free it and
 * take it off the list (`mem_oom_freed`), or another walk may take it off
 * once reaped. The walk then starts again from the list's head, since its
 * place in the list is gone, as a space taken off never comes back on.
 */
static int oom_dying_in(int (*member)(int group, const void *arg), const void *arg)
{
    uint32_t flags = spin_lock_irqsave(&oom_spaces_lock);
    struct mm *mm = oom_space_from(oom_spaces, member, arg), *next;

    while (mm) {
        spin_unlock_irqrestore(&oom_spaces_lock, flags);
        if (oom_space_dying(mm)) {
            mm_unhold(mm);
            return 1;
        }
        flags = spin_lock_irqsave(&oom_spaces_lock);
        next = *oom_space_link(mm) ? mm->oom_next : oom_spaces;
        mm_unhold(mm);
        mm = oom_space_from(next, member, arg);
    }
    spin_unlock_irqrestore(&oom_spaces_lock, flags);
    return 0;
}

int mem_oom_begin(int (*member)(int group, const void *arg), const void *arg)
{
    uint32_t chosen = oom_chosen;

    if (oom_dying_in(member, arg) || !mutex_trylock(&oom_lock)) {
        return 0;
    }
    if (oom_chosen != chosen) {
        mutex_unlock(&oom_lock);
        return 0;
    }
    return 1;
}

void mem_oom_end(void)
{
    mutex_unlock(&oom_lock);
}

void mem_oom_freed(struct mm *mm)
{
    uint32_t flags = spin_lock_irqsave(&oom_spaces_lock);
    struct mm **link = oom_space_link(mm);
    int listed = *link != NULL;

    if (listed) {
        *link = mm->oom_next;
    }
    spin_unlock_irqrestore(&oom_spaces_lock, flags);
    if (listed) {
        mm_unhold(mm);
    }
}

/** Count the calling process's allocation refused for `reason`, since no
 * victim may be ended, and log it with the process's sizes: at most 10
 * lines in 5 seconds, with the count of those held back on the next, since
 * a refused fault tries again at once. */
static void oom_refuse(int reason)
{
    uint64_t now = tick_count();
    const process_t *p = current_proc;
    uint32_t held = 0, flags = spin_lock_irqsave(&counts_lock);
    int due;

    oom_refused++;
    if (now - refuse_start >= 5u * TICK_HZ) {
        refuse_start = now;
        refuse_count = 0;
    }
    due = refuse_count < 10u;
    if (due) {
        refuse_count++;
        held = refuse_held;
        refuse_held = 0;
    } else {
        refuse_held++;
    }
    spin_unlock_irqrestore(&counts_lock, flags);
    if (!due) {
        return;
    }
    klog(KLOG_WARN, "memory",
         "oom: refused pid %d (%s), reason %s, no process may be ended, %lu kib resident, "
         "%lu kib swapped, %ld frames free, %d records held back",
         p ? p->tgid : 0, p ? p->comm : "kernel", oom_reason_names[reason],
         p && p->mm ? mm_resident(p->mm) * (PAGE_SIZE / 1024u) : 0ul,
         p && p->mm ? mm_swapents(p->mm) * (PAGE_SIZE / 1024u) : 0ul, (long)frame_free_count(),
         (int)held);
}

/* The least time between two victims that the shrinkers' `last` spares, so
 * that a source refilled as fast as it is emptied cannot spare every one. */
#define LAST_SPARE_TICKS (10u * TICK_HZ)

/** Take what the shrinkers leave for their owners' next use, before a
 * victim is chosen for `reason`: whether the frames spare it. They do not
 * when the machine stalls or swap is full, which a few frames do not end.
 * The caller has the choice, which keeps the marks here. */
static int last_spares(int reason)
{
    static uint64_t spared_at;
    static int spared;
    struct mem_shrinker *s;
    uint32_t got = 0, n, flags;

    for (s = shrinker_first(); s; s = shrinker_next(s)) {
        if (s->last) {
            n = s->last(s);
            flags = spin_lock_irqsave(&counts_lock);
            s->counts.calls++;
            s->counts.freed += n;
            spin_unlock_irqrestore(&counts_lock, flags);
            got += n;
        }
    }
    if (got == 0 || reason == OOM_STALL || reason == OOM_SWAP ||
        (spared && tick_count() - spared_at < LAST_SPARE_TICKS)) {
        return 0;
    }
    spared = 1;
    spared_at = tick_count();
    return 1;
}

/** Choose the process that scores highest among those that may be ended for
 * `reason` among `member`'s, in `*c`, which the caller drops: whether there
 * is one. */
static int oom_choose(int reason, int (*member)(int group, const void *arg), const void *arg,
                      struct oom_choice *c)
{
    uint32_t flags = tasklist_read_lock();
    process_t *p;

    k_memset(c, 0, sizeof(*c));
    proc_for_each(p)
    {
        oom_consider(p, reason, member, arg, c);
    }
    tasklist_read_unlock(flags);
    return c->thread != NULL;
}

int mem_oom_kill_in(int reason, int (*member)(int group, const void *arg), const void *arg,
                    int *group)
{
    struct oom_choice c;

    lockdep_assert_held(&oom_lock);
    if (!oom_choose(reason, member, arg, &c)) {
        if (reason != OOM_STALL && reason != OOM_SWAP) {
            oom_refuse(reason);
        }
        return 0;
    }
    oom_kill(&c, reason);
    if (group) {
        *group = c.mm->oom_group;
    }
    oom_choice_drop(&c);
    return 1;
}

/** End a victim anywhere for `reason`, unless what the shrinkers' owners keep
 * for their next use gives frames that spare one (`last_spares`): 0 when none
 * may be ended. The caller has the choice (`mem_oom_begin`). */
static int oom_end_any(int reason)
{
    return last_spares(reason) || mem_oom_kill_in(reason, NULL, NULL, NULL);
}

/** Each is chosen as `mem_oom_kill_in` chooses one, the highest score first;
 * a space already ended is no choice, so the choices end. */
unsigned int mem_oom_kill_all_in(int reason, int (*member)(int group, const void *arg),
                                 const void *arg)
{
    struct oom_choice c;
    unsigned int n = 0;

    lockdep_assert_held(&oom_lock);
    while (oom_choose(reason, member, arg, &c)) {
        oom_kill(&c, reason);
        oom_choice_drop(&c);
        n++;
    }
    return n;
}

int mem_charge_register(const struct mem_charge_ops *ops)
{
    int rc = paging_charge_start();

    if (rc == 0) {
        charge_ops = ops;
    }
    return rc;
}

int mem_charge(uint32_t pages)
{
    int id;

    if (current_proc && current_proc->kept_pages >= pages) {
        current_proc->kept_pages -= pages;
        return current_proc->kept_group;
    }
    id = charge_ops ? charge_ops->charge(pages) : 0;
    if (id < 0 && pages == 1u) {
        current_proc->limit_group = 0;
        current_proc->limit_past = LIMIT_REFUSED;
        call_refused(); /* a huge page's place is taken by small ones */
    }
    return id;
}

int mem_charge_swapin(int id)
{
    int rc;

    if (id <= 0 || !charge_ops || !current_proc || current_proc->kept_pages != 0) {
        return mem_charge(1);
    }
    rc = charge_ops->charge_swapin(id);
    if (rc < 0) {
        current_proc->limit_group = id;
        current_proc->limit_past = LIMIT_REFUSED;
        call_refused();
    }
    return rc;
}

int mem_charge_to(int id, uint32_t pages)
{
    return charge_ops && id > 0 ? charge_ops->charge_to(id, pages) : 0;
}

void mem_uncharge(int id, uint32_t pages)
{
    if (charge_ops && id > 0) {
        charge_ops->uncharge(id, pages);
    }
}

int mem_swap_charge(int id)
{
    return charge_ops && id > 0 ? charge_ops->swap_charge(id) : 0;
}

void mem_swap_uncharge(int id)
{
    if (charge_ops && id > 0) {
        charge_ops->swap_uncharge(id);
    }
}

void mem_swap_refused(int id, int limit)
{
    if (charge_ops && id > 0) {
        charge_ops->swap_refused(id, limit);
    }
}

void mem_swap_count(int id, int what, int32_t n)
{
    if (charge_ops && id > 0) {
        charge_ops->swap_count(id, what, n);
    }
}

void mem_pool_charge(int id, int32_t pages, int32_t bytes)
{
    if (charge_ops && id > 0) {
        charge_ops->pool_charge(id, pages, bytes);
    }
}

int mem_pool_room(int id)
{
    return charge_ops && id > 0 ? charge_ops->pool_room(id) : 1;
}

int mem_pool_only(int id)
{
    return charge_ops && charge_ops->pool_only(id);
}

/** The group whose limit refused the calling thread its last frame, for
 * `oom` of the controller, which forgets it. */
static int limit_group_take(void)
{
    int id = current_proc->limit_group;

    current_proc->limit_group = 0;
    return id;
}

/** Whether the current thread's wait for memory is over without it: its
 * process is a victim or on its way out, or SIGKILL is pending for it. */
static int call_wait_ended(void)
{
    const process_t *p = current_proc;

    return p->tg->exiting || (p->mm && p->mm->oom_victim) || signal_kill_pending();
}

/** Whether what the last victim ended for the kernel heap holds of it is still
 * to come back, for which a choice waits OOM_REAP_WAIT at most. The caller has
 * the choice. */
static int heap_victim_left(void)
{
    if (heap_victim && (heap_victim->oom_victim == MM_OOM_ENDED ||
                        tick_count() - heap_victim_at >= OOM_REAP_WAIT)) {
        mm_unhold(heap_victim);
        heap_victim = NULL;
    }
    return heap_victim != NULL;
}

/** End the process whose end gives the kernel heap the most (`oom_heap_pages`),
 * unless an earlier victim is waited for, another thread chooses, or the heap
 * has a run of `want` pages by now, which spares nobody for a call that
 * `stands`: 1 when it has, 0 when the caller is to wait and look again, and -1
 * when no process may be ended. */
static int heap_kill(uint32_t want, int stands)
{
    uint32_t room;
    int rc = 0;

    if (!mem_oom_begin(NULL, NULL)) {
        return 0;
    }
    if (!heap_victim_left()) {
        if (!stands && kheap_finds(want, &room)) {
            rc = 1;
        } else if (!mem_oom_kill_in(OOM_HEAP, NULL, NULL, NULL)) {
            rc = -1;
        }
    }
    mem_oom_end();
    return rc;
}

/**
 * Make room in the kernel heap for a run of `want` pages that it refused a
 * fault or a call: clean buffers are taken back until the heap has one, or all
 * of them for a call that `stands` (`heap_wait`). Once there are none to take,
 * a run of the heap's reserve is opened when the free pages lie scattered
 * (`kheap_open_run`), and otherwise a victim is ended, whose stack is a run, as
 * Linux's __alloc_pages_may_oom ends one when a 32-bit kernel's low memory is
 * used up, whatever is free above it.
 * Returns 1 when the heap has the run, 0 when the caller is to wait a tick and
 * look again, and -1 when a call is to fail: no process may be ended, or it
 * stands with one page in KHEAP_LOW_SHARE free, more than any call needs.
 */
static int heap_reclaim(uint32_t want, int stands)
{
    uint32_t room;

    do {
        if (kheap_finds(want, &room) && !stands) {
            return 1;
        }
    } while (mem_heap_room() != 0);
    if (!stands && want > 1u && kheap_open_run()) {
        return 1;
    }
    if (stands && room >= kheap_region_pages() / KHEAP_LOW_SHARE) {
        return -1;
    }
    return heap_kill(want, stands);
}

/**
 * The wait of `frames_wait` for a run of pages that the kernel heap refused
 * (`heap_reclaim`): 1 when the caller is to ask again, 0 when a call is to fail
 * or the process ends.
 *
 * A call gives back what it had as it fails, so that one which needs more than
 * is free, as the fork of a process with many page tables, finds the run it was
 * refused here each time and is refused again. After RECLAIM_RETRIES such waits
 * it stands, and room is made for it all the same. Linux's fork keeps what it
 * has while its allocator waits.
 */
static int heap_wait(int fault)
{
    process_t *p = current_proc;
    uint32_t want = p->heap_refused, room;
    int stands = 0, got;

    p->heap_refused = 0;
    if (!fault && kheap_finds(want, &room)) {
        stands = ++p->heap_tries > RECLAIM_RETRIES;
        if (p->heap_tries > 1u) {
            reclaim_throttle(THROTTLE_TICKS, 1);
        }
    }
    while (!call_wait_ended()) {
        got = heap_reclaim(want, stands);
        if (got > 0 || (got < 0 && !fault)) {
            return got > 0;
        }
        stands = 0;
        reclaim_throttle(THROTTLE_TICKS, 1);
    }
    return 0;
}

/** The reclaim of a refused fault, `fault`, or call: a victim of a sustained
 * stall first when one is due, then the group's own path for a refusal of
 * memory.max (`mem_charge_ops`), or else, while the caller may take no frame, a
 * direct batch, and a victim anywhere once reclaim has made no progress with no
 * frame left and no pages being written to swap. Returns 1 when the group has
 * room now, so that the caller tries again at once: a wait of a tick for each
 * batch held a group that reads a file at its limit to some 30 MB a second. The
 * frames a fault needs are then charged ahead, for its next try alone: a fault
 * that a limit refuses once more needs one more than it had. One that still has
 * some was refused by the machine. An instruction that stands (STAND_REFUSALS)
 * has a victim ended instead. */
static int refused_reclaim(int fault)
{
    process_t *p = current_proc;
    int limit = MEM_LIMIT_NONE, id = 0;
    uint32_t needs = 1, want;

    if (stall_due) {
        stall_act();
    }
    if (p->heap_refused != 0) {
        want = p->heap_refused;
        p->heap_refused = 0;
        return heap_reclaim(want, 0) > 0;
    }
    if (fault && p->limit_needs != 0) {
        needs = p->limit_needs < FAULT_NEEDS ? p->limit_needs + 1u : FAULT_NEEDS;
    }
    if (charge_ops && p->kept_pages == 0) {
        limit = charge_ops->oom(limit_group_take(), needs, fault ? &id : NULL,
                                fault && p->refused_row >= STAND_REFUSALS);
    }
    if (limit == MEM_LIMIT_NONE && paging_frames_exhausted()) {
        wmark_ready();
        kswapd_wake();
        /* Pages on their way to swap free frames once written. */
        if (direct_reclaim() && paging_frames_exhausted() && !swap_writeback_wait()) {
            balance_kill(OOM_EXHAUSTED);
        }
    }
    if (limit != MEM_LIMIT_ROOM) {
        p->refused_row = 0;
        return 0;
    }
    if (fault) {
        p->refused_row++;
        p->reads_alone = 1;
        p->limit_needs = needs;
        p->kept_pages = needs;
        p->kept_group = id;
    }
    return 1;
}

int mem_oom_fault(void)
{
    if (current_proc->tg->exiting || current_proc->mm->oom_victim) {
        return 0;
    }
    if (refused_reclaim(1)) {
        return 1;
    }
    if (!current_proc->mm->oom_victim) {
        reclaim_throttle(THROTTLE_TICKS, 1);
        current_proc->sched_yielded = 1;
        schedule();
    }
    return 0;
}

void mem_fault_end(void)
{
    uint32_t pages = current_proc->kept_pages;

    current_proc->kept_pages = 0;
    current_proc->limit_needs = 0;
    current_proc->limit_group = 0;
    current_proc->reads_alone = 0;
    if (pages != 0) {
        mem_uncharge(current_proc->kept_group, pages);
    }
}

int mem_limit_room(void)
{
    process_t *p = current_proc;
    int rc;

    if (!charge_ops || !p || proc_is_kthread(p)) {
        return 0;
    }
    rc = charge_ops->oom(limit_group_take(), 1, NULL, 0);
    if (rc == MEM_LIMIT_WAIT && p->device_io != 0 && p->limit_past == LIMIT_REFUSED) {
        p->limit_past = LIMIT_PASS;
        return 1;
    }
    return rc == MEM_LIMIT_ROOM;
}

/* How long a call asks again in all (`ask_over`): twice what the choice of a
 * victim and the wait for its memory take. */
#define ASK_TICKS (2u * (OOM_STALL_TICKS + OOM_REAP_WAIT))

/** Whether ASK_TICKS have passed since the first turn of a call that asks again
 * for memory, whose tick is kept in `*since`, 0 before it. */
static int ask_over(uint64_t *since)
{
    uint64_t now = tick_count();

    if (*since == 0) {
        *since = now;
    }
    return now - *since >= ASK_TICKS;
}

/** `mem_page_wait` for a page that a pre-fault wants, `fault`, or
 * `mem_call_wait`, which ends without the frames once `ask_over` says so of
 * `since`, when that is not NULL. */
static int frames_wait(int fault, uint64_t *since)
{
    if (current_proc->swapoff || (since && ask_over(since))) {
        return 0;
    }
    if (current_proc->heap_refused != 0) {
        return heap_wait(fault);
    }
    do {
        if (call_wait_ended() || (since && ask_over(since))) {
            return 0;
        }
        if (refused_reclaim(fault)) {
            continue;
        }
        if (call_wait_ended()) {
            return 0;
        }
        reclaim_throttle(THROTTLE_TICKS, 1);
    } while (!mem_would_take(0));
    return !call_wait_ended();
}

int mem_page_wait(void)
{
    return frames_wait(1, NULL);
}

/** Give reclaim a turn and wait a tick: 1, or 0 once the time of the call that
 * asks again is over (`ask_over`). */
static int timed_turn(uint64_t *since)
{
    if (ask_over(since)) {
        return 0;
    }
    mem_balance();
    reclaim_throttle(THROTTLE_TICKS, 1);
    return 1;
}

/** `timed_turn` before the current process asks again for memory, 0 once it is
 * ending. */
static int ask_turn(uint64_t *since)
{
    return !call_wait_ended() && timed_turn(since);
}

int mem_call_wait(uint64_t *since)
{
    uint32_t kind = current_proc->call_refused & CALL_KIND;

    if (kind == CALL_NO_FRAME) {
        return ask_turn(since);
    }
    return frames_wait(0, kind == CALL_PAGE ? since : NULL);
}

int mem_ask_again(uint64_t *since)
{
    return current_proc && !current_proc->call_refused && ask_turn(since);
}

int mem_core_wait(uint64_t *since)
{
    const process_t *p = current_proc;

    return !(p->sig_pending & KSIG_BIT(SIGKILL)) && !(p->mm && p->mm->oom_victim) &&
           timed_turn(since);
}

int mem_work_wait(uint64_t *since)
{
    int kernel = proc_is_kthread(current_proc);
    uint64_t turn = 0;

    if (!kirq_enabled() || in_interrupt()) {
        return 0;
    }
    if (!kernel && (since || current_proc->call_refused) && mem_call_wait(since ? since : &turn)) {
        return 1;
    }
    if (since ? !(kernel || call_wait_ended()) || ask_over(since)
              : current_proc->mm && current_proc->mm->oom_victim) {
        return 0;
    }
    kswapd_wake();
    mem_reclaim_turn();
    return 1;
}
