/*
 * pressure: what memory the caches may hold, what is kept back, and who
 * gives frames up when they run short.
 *
 * The caches' target is a quarter of managed memory. The buffer cache grows
 * to half of it at most, and the page cache of a KRFFS root to all of it, or
 * to half the DMA pool when that is less; the file cache takes what free
 * memory is left down to the high watermark. They give frames back under
 * pressure, as Linux's zones do at their watermarks: below the low watermark
 * kswapd, a kernel thread, evicts clean cached pages and buffers, writes
 * dirty ones back and asks the shrinkers drivers registered, a batch at a
 * time with way given between, until the free count is at the high watermark
 * or a whole round gives nothing. Each source looks at a bounded number of
 * entries in a batch, those it keeps included, and one that looked at all it
 * had and gave nothing is passed over until it says something changed
 * (`changes`), so no pass walks an unchanged list again. An allocation that
 * finds the count below the min watermark reclaims a small batch for itself
 * first, writing nothing back, as Linux's direct reclaim leaves writeback to
 * kswapd: in fork, exec, mmap and brk, and before a user page is backed for a
 * fault or a copy. One that gets nothing back waits a tick for kswapd's
 * progress, with no lock of its own held, as Linux's reclaim_throttle. Only
 * when such reclaims have given nothing back, or only the working set's
 * refaults, sixteen times in a row and for a second, with the count still
 * below min, does the caller choose a victim, as Linux's allocator calls the
 * OOM killer once its retries make no progress, and the next victim waits for
 * the last one's pages. After a refused user fault has dropped its address-
 * space locks, `mem_oom_fault` reclaims clean frames and chooses a victim if
 * the caller's usable pools are still empty. The allocators themselves never
 * sleep.
 *
 * Reclaim takes no lock over its whole: kswapd and any number of processes
 * that reclaim for themselves run at once, as in Linux's mm/vmscan.c, each
 * source under its own locks, and a page is one scan's from the time it leaves
 * its list. One thread at a time chooses a victim (`mem_oom_begin`), and
 * another that comes meanwhile waits a tick and tries its allocation again.
 *
 * The watermarks lie above the reserve: min is the reserve plus
 * vm.min_free_kbytes, int_sqrt(16 x managed KiB) at boot, and low and high
 * each a step above the one before, vm.watermark_scale_factor ten-
 * thousandths of managed memory or a quarter of min_free_kbytes, whichever
 * is more. A machine of 16 GiB has them at about 528, 544 and 561 MiB.
 *
 * A reserve, a thirty-second of managed memory, is kept for the kernel's
 * own completion and writeback, for reclaim, for an administrator and for
 * a process on its way out. The process whose space the rule of a
 * sustained stall would end first, of those that asked for frames in the
 * last seconds, is refused every frame of it, and the others its lower
 * half: a frame of a process without privilege (`proc_privileged`)
 * and a user page of any process's fault from user mode, unless the
 * process is reclaiming or exiting. So a runaway waits for reclaim at the
 * reserve while the services beside it still take their frames, a dying
 * process can still finish, and root's login, whose system calls take from
 * all of it, starts its shell. A process at an oom_score_adj of -500 or
 * below, as the installed system runs tailscaled, logind and the bus, is
 * never the one kept from the whole reserve. Interrupt handlers and the
 * kernel outside any process take from the reserve. The size is enough for
 * a login: on the console that is a fork by init and the pages two
 * programs touch, and a machine of 128 MiB keeps back 4 MiB. A thread
 * refused a frame is given a turn at those reclaim gives back before a
 * thread that was not.
 */
#ifndef _PRESSURE_H_
#define _PRESSURE_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"

#define OOM_SCORE_ADJ_MIN (-1000)
#define OOM_SCORE_ADJ_MAX 1000

/* Why a victim is chosen, or an allocation refused when none may be, as the
 * kernel log names it and /proc/vmstat counts it. */
#define OOM_STALL       0 /* "stall": a sustained stall (`mem_watch_low`) */
#define OOM_NO_PROGRESS 1 /* "no progress": reclaims gave nothing (`mem_balance`) */
#define OOM_EXHAUSTED   2 /* "out of memory": a fault found no frame left */
#define OOM_MEMORY_MAX  3 /* "memory.max": a group's limit (`mem_charge_ops`) */
#define OOM_SWAP        4 /* "swap": swap and memory nearly full (pressure.c) */
#define OOM_HEAP        5 /* "kernel heap": the heap's addresses are used up */
#define OOM_REASONS     6

/* What a thread's system call was refused (`call_refused` in its record):
 * what its process waits for until it may have it; a frame of the kernel's
 * when none was free at all, for which the call asks for a while
 * (`mem_call_wait`); or a page that the call was to bring in, as mlock's or
 * that of another process, for which it waits as for the first and no longer
 * than for the second. Above the two bits of the kind is the errno that the
 * program is told instead of ENOMEM once the wait is over in vain, 0 for
 * none (`call_refused_as`). */
#define CALL_REFUSED     1u
#define CALL_NO_FRAME    2u
#define CALL_PAGE        3u
#define CALL_KIND        3u
#define CALL_ERRNO_SHIFT 2

/* What a memory.max is to the thread's frames (`limit_past` in its record). */
#define LIMIT_NONE    0u
#define LIMIT_REFUSED 1u /* one refused it a frame */
#define LIMIT_PASS    2u /* they are charged past one that refuses them */

struct process;
struct mm;

struct mem_pressure_counts {
    size_t charged;                     /* managed frames currently in use */
    uint64_t reclaimed;                 /* frames direct reclaim returned since boot */
    uint64_t reclaimed_kswapd;          /* frames kswapd returned since boot */
    uint64_t scanned;                   /* entries direct reclaim looked at */
    uint64_t scanned_kswapd;            /* entries kswapd looked at */
    uint64_t throttled;                 /* direct reclaims that waited for kswapd */
    uint64_t kswapd_runs;               /* turns kswapd took since boot */
    uint64_t oom_kills;                 /* address spaces selected since boot */
    uint64_t oom_kills_by[OOM_REASONS]; /* of them, for each reason */
    uint64_t oom_refused;               /* allocations refused with no victim to end */
};

/** Read the system-wide pressure counters. Any context but an interrupt. */
void mem_pressure_counts(struct mem_pressure_counts *counts);

/** The Linux 6.12 /proc/PID/oom_score of `p`, whose record the caller holds. */
unsigned long mem_oom_score(const struct process *p);

/** Set `p`'s OOM adjustment and that of other processes sharing its space.
 * The caller holds `p`'s record and no spinlock. Returns 0, -EINVAL for a value
 * outside the range, or -EACCES below the privileged floor without
 * CAP_SYS_RESOURCE. */
int mem_oom_adjust(struct process *p, int value);

/** Register /proc/PID/oom_score at boot (component.h). */
void mem_start(void);

/** Handle a refused user fault, with no lock held: a fault a group's
 * memory.max refused has the group give pages back, those of files and to swap
 * others, or ends a victim inside it (`mem_charge_ops`); another reclaims a
 * batch, waiting a tick for kswapd when that gave nothing, and ends a victim
 * anywhere when the stall has lasted (`mem_watch_low`), or once reclaim has
 * made no progress for a second with no frame left and no pages being written
 * to swap (`swap_writeback_wait`), whose writes free frames. A fault that the
 * kernel heap had no run of pages for, as a page table (`mem_heap_refused`),
 * has clean buffers taken back, and when there are none ends the process whose
 * end gives the heap the most, which is waited for before another is ended.
 * Returns 1 when the group made room: the frames the fault needs are charged,
 * one more than at its last refusal, FAULT_NEEDS at the most, and the caller
 * resolves it again at once, which takes them (`mem_charge`), and
 * `refused_row` in its record has counted the refusal. With the row at
 * STAND_REFUSALS a victim is ended whatever the group could give. 0 otherwise,
 * after which the instruction retries, after reclaim, while the writes go on,
 * or while a victim exits. The caller ends the fault with `mem_fault_end`. */
int mem_oom_fault(void);

/** Give back the frames charged ahead for the current thread's fault that it
 * did not take, as it ends, whatever came of it. Any context that may charge.
 */
void mem_fault_end(void);

/**
 * Wait for memory for a system call of the current process, or an entry of
 * io_uring it submits, that failed with ENOMEM after a frame or a run of the
 * kernel heap's pages was refused it (`call_refused` in its record), as
 * `mem_oom_fault` waits for a refused fault: reclaim, the end of a victim when
 * reclaim makes no progress, and a wait of a tick for kswapd, until the reserve
 * no longer refuses the process a frame or the heap has the run. Returns 1 when
 * the call or the entry should run again, as Linux's
 * allocator waits in reclaim and fails no small allocation; 0 once the process
 * is a victim or on its way out or SIGKILL is pending, when the heap is short
 * and no process may be ended for it or none would help, and at once for one
 * reading pages back for swapoff, whose shortage fails the swapoff.
 *
 * A call that found no frame free for the kernel, CALL_NO_FRAME, has one turn
 * of reclaim and a tick's wait, and runs again for four seconds at most from
 * its first wait, whose tick is kept in `*since`, 0 before it. The reserve
 * refuses its process nothing, so no count of free frames says when the call
 * would do, and one that needs more than there is gives all back as it fails
 * and would run again for ever. One refused a page that it was to bring in,
 * CALL_PAGE, waits as the others and has the same four seconds, after which it
 * fails as it would at once: no process may be ended for a page that a
 * privileged process asks for while every frame is held by one that is spared.
 *
 * With interrupts on and no regions' lock or spinlock. May sleep.
 */
int mem_call_wait(uint64_t *since);

/**
 * Whether a system call that the kernel heap refused memory, and that has given
 * back all it had, asks again: once reclaim has had a turn (`mem_balance`) and
 * a tick has passed, for four seconds at most from the first refusal, whose
 * tick is kept in `*since`, 0 before it. It is for a refusal that marks no
 * call, as that of a long run of the heap's pages. 0 for a call that is marked
 * (`call_refused`), which waits by `mem_call_wait` as it returns, for a process
 * that is ending, and once the time is over. With no lock held that reclaim or
 * the end of a process takes. May sleep.
 */
int mem_ask_again(uint64_t *since);

/**
 * `mem_ask_again` for the core file of the current process, whatever refused
 * it: the process is ending while it writes the file, at which the other waits
 * give up. 0 once a SIGKILL is pending for the thread or the process is a
 * victim, which end the dump, and once four seconds have passed since the
 * request's first refusal. With no lock held that reclaim takes. May sleep.
 */
int mem_core_wait(uint64_t *since);

/**
 * `mem_call_wait` for work whose loss outlasts its thread, as a mount's place
 * or the message that gives a daemon a file back: a thread that is ending, or
 * one of the kernel's, whom the other waits send away, sleeps a tick at a time
 * for four seconds at most, as Linux's allocator ends a thread's wait for a
 * page neither for SIGKILL nor for its exit. `since` NULL sets no limit, for
 * work that nobody does again: it then waits whatever refused the request, and
 * only for a victim of the OOM killer is the answer 0, as Linux's allocator
 * fails one. 0 at once with interrupts off, as at the start of the kernel. With
 * no spinlock held and no lock that reclaim takes. May sleep.
 */
int mem_work_wait(uint64_t *since);

/** Have the group of the calling process, a call of which was just refused a
 * page for the file cache, give pages back when it is at its memory.max: 1
 * when it has room now, and the caller asks again, 0 when it is not at its
 * limit or had none to give, after which a victim inside it may have been
 * ended. A loop device's transfer (`device_io`) that the limit refused has 1
 * then too, and its frames to its end are charged past the limit: its caller
 * holds locks that the victim may wait for, may be the victim, or may be in a
 * group of which nobody may be ended, and the write is not to fail. Linux
 * charges the worker's page to the caller's group as well, and waits for the
 * victim's end.
 * With no spinlock held. May sleep. */
int mem_limit_room(void);

/** `mem_call_wait` for a user page that a call's pre-fault was refused a frame
 * for (`vm_prefault_range`), whose next resolution takes the frames that a
 * group at its memory.max has charged for it, as `mem_oom_fault` says. */
int mem_page_wait(void);

/**
 * Mark the current thread as refused a run of `count` pages by the kernel
 * heap, which has no such run though frames may be free: i686's heap has 256
 * MiB of addresses whatever the memory. Its page fault (`mem_oom_fault`), or
 * its system call when that fails with ENOMEM (`mem_call_wait`), then waits for
 * the heap: clean buffers are taken back for it (`mem_heap_room`), and once
 * that gives nothing the process whose end gives the heap the most is ended. A
 * run of more than HEAP_WAIT_RUN pages marks nothing, since nobody is ended for
 * one, as Linux's allocator fails a request past PAGE_ALLOC_COSTLY_ORDER, and
 * nor does a request of an interrupt handler. The request itself is refused all
 * the same, since it may come under any lock. Any context.
 */
void mem_heap_refused(uint32_t count);

/** Frames the caches together aim to hold at most while memory is short, a
 * quarter of what the frame allocator manages. The buffer cache is given
 * half of it. The disk page cache may take all of it (`init_pagecache`),
 * since it holds pages only on a machine whose root is a KRFFS volume, which
 * the buffer cache does not serve. */
size_t mem_cache_target(void);

/** Frames kept back for the kernel and root, a thirty-second of what the
 * frame allocator manages, at most 64 MiB. */
size_t mem_reserve_frames(void);

/** The min, low and high watermarks, in free frames: each is the reserve
 * plus Linux's watermark of the same name, which vm.min_free_kbytes and
 * vm.watermark_scale_factor set (__setup_per_zone_wmarks). */
size_t mem_wmark_min(void);
size_t mem_wmark_low(void);
size_t mem_wmark_high(void);

/**
 * The frames that hold pages of files on disks, each once: those of the page
 * caches, those that only the table of a mapped file still holds, since the
 * file page cache may let go of a page that a program maps, and a private
 * mapping's own copies of pages of a file that has no table, as far as the file
 * lists show more pages than the tables hold. Linux's two file lists hold them
 * all, a locked page aside, which counts here. Any context.
 */
size_t mem_file_frames(void);

/**
 * The frames programs can still have without swap, /proc/meminfo's
 * MemAvailable: the free ones, those of the buffer cache, those of files' pages
 * (`mem_file_frames`) and those of the heap's freed runs, all of which reclaim
 * gives back, as Linux's si_mem_available adds its reclaimable kernel memory,
 * less the high watermark, the reserve among it, which no program is given, as
 * Linux takes off `totalreserve_pages`; never below 0. Linux keeps back up to
 * half of the caches as well, for the working set they hold, which here would
 * move the figure as frames pass between the free count and the caches, and the
 * leak probes judge it across such moves. Any context.
 */
size_t mem_available(void);

/* The free count below which a frame taken calls `mem_watch_low`: 0 while the
 * watch looks at every tick already, and nothing need call it. */
extern volatile uint32_t mem_watch_below;

/**
 * Have the watch over the free count look at the next tick, since a frame was
 * taken with fewer than `mem_watch_below` free, or the kernel heap took a page
 * with less than one in KHEAP_LOW_SHARE of its region left (kheap.c), whose
 * room the free count says nothing of. The watch has a timer of its own
 * (pressure.c, `watch_run`), which looks once a second while memory is
 * plentiful, at every tick from here until the free count is back at the high
 * watermark, and ten times a second while the heap alone is short. Any
 * context, under the frames' lock or the heap's.
 *
 * It wakes kswapd if the free count is below the low watermark, for an
 * allocation that passed no `mem_short`, and judges the rule of a sustained
 * stall, as systemd-oomd judges each unit by its own memory pressure with
 * Fedora's limit of 50% for 20 s: once a unit's full pressure over ten seconds
 * (`psi_units_judge`) has stood at 50% or more for 20 s, with the free count
 * under the low watermark, or under the high one while kswapd reclaims, and the
 * working set thrown out within every 10 s of them, a page of it read back
 * (workingset_activate_anon and _file, `lru_counts`) or a second under the min
 * watermark with nothing sent to swap, and over the 20 s read back at a 256th
 * of memory at least or left with such a second within every 10 s, a victim in
 * that unit is due, and kswapd or the next caller of `mem_balance` ends it.
 */
void mem_watch_low(void);

/**
 * Whether a frame may be taken now: 1 unless the caller acts for a process
 * without privilege that is neither reclaiming nor exiting, as an OOM
 * victim or of its own accord, and the free count is at or below its
 * floor: the reserve for the process whose space ranks first, the one the
 * rule of a sustained stall would end of those that asked for frames in the
 * last seconds, unless its oom_score_adj is -500 or below, and for one
 * reading pages back for swapoff, and half the reserve for any other. A
 * privileged process is refused the same way a user page, `user_page`
 * nonzero, for a fault from user mode (`in_fault`), and any other frame
 * never. An interrupt handler and the kernel outside any process may always
 * take one. A frame given or refused marks the space for the ranking. A
 * refusal gives the thread a turn (`frame_turn` in its record) and marks
 * its system call (`call_refused`, `mem_call_wait`); a refusal at the floor
 * also keeps a sixteenth of the reserve above each floor for a few ticks,
 * in which those refused at that floor take a frame there only with a
 * turn, and each such frame uses one of it.
 */
int mem_may_take(int user_page);

/** `mem_may_take`'s answer, with no turn given or used and no call marked,
 * for a caller that asks whether it would be refused. */
int mem_would_take(int user_page);

/** Note that a user page found no free frame at all, the reserve spent,
 * for the rule of a sustained stall (`stall_note`), and mark the process's
 * system call as refused (`mem_call_wait`). Any context. */
void mem_frames_ran_out(void);

/**
 * Mark the current thread's system call as one that found no frame for the
 * kernel (CALL_NO_FRAME), though the reserve refuses its process none. `count`
 * is what it asked for: more than one, or one below a limit, `count` 0, may be
 * lacking while many frames are free, and marks the call only when the free
 * count is where a process without privilege is refused, since reclaim makes no
 * run. The request fails at once all the same, whoever makes it: the call waits
 * only as it returns (`mem_call_wait`), with nothing held. Marks nothing for an
 * interrupt handler, for a thread that is reclaiming, whose requests are not
 * the call's, and in a swapoff. Any context.
 */
void mem_no_frame(uint32_t count);

/*
 * A driver's memory that reclaim may take back, as Linux's struct shrinker:
 * a GPU driver's purgeable buffers, whose contents the program said it can
 * lose, or a cache's clean entries. The record is the driver's, embedded in
 * its own. Its calls come from any number of threads at once, with no lock of
 * reclaim's held.
 *
 * shrink: free up to `want` frames and return how many were freed;
 *   `may_sleep` is 1 only for kswapd, and with 0 it must not sleep, since
 *   reclaim also runs inside a page fault. Reclaim calls it when `scan` is
 *   NULL, for a shrinker whose memory is a few entries freed whole.
 * name: what /sys/kernel/debug/reclaim calls it.
 * scan: free up to `sc->want` frames, looking at no more than `sc->scan`
 *   entries, those it keeps included, as Linux's scan_objects looks at
 *   nr_to_scan; set `sc->scanned` and `sc->written`, and `sc->same` when a
 *   pass made at once would look at the same entries again: its walk starts
 *   from the same place, or it looked at every entry it has. Returns the
 *   frames freed. `sc->may_sleep` is as `may_sleep` above.
 * changes: a count that moves whenever an entry may have become freeable,
 *   or NULL. A pass that gave nothing with `same` set leaves the shrinker
 *   alone until the count moves.
 * last: free what `scan` leaves for its owner's next use and return how many
 *   frames came back, before a victim is chosen, as Linux's out_of_memory
 *   asks its oom_notify_list; or NULL. It may neither sleep nor wait for a
 *   lock.
 *
 * The rest is reclaim's own.
 */
struct mem_shrink_control {
    uint32_t want;    /* frames asked for */
    uint32_t file;    /* of them, those the page lists ask of their file
                       * lists, the rest of the anonymous ones (lru.h) */
    uint32_t turn;    /* the most entries the file page cache lets go for them,
                       * those whose frames stay in use too (filecache.h) */
    uint32_t scan;    /* the most entries to look at */
    uint32_t scanned; /* entries looked at, set by `scan` */
    uint32_t written; /* dirty entries written back, set by `scan` */
    int may_sleep;    /* 1 for kswapd, which may sleep and write back */
    int same;         /* set by `scan`; see above */
};

/* What reclaim has asked of one source since boot, for
 * /sys/kernel/debug/reclaim. */
struct mem_shrinker_counts {
    uint64_t calls;     /* passes made */
    uint64_t scanned;   /* entries looked at */
    uint64_t freed;     /* frames given back */
    uint64_t written;   /* dirty entries written back */
    uint64_t fruitless; /* passes that gave nothing */
    uint64_t skipped;   /* passes not made, since nothing changed */
    uint64_t time_us;   /* microseconds spent in its passes */
};

struct mem_shrinker {
    uint32_t (*shrink)(struct mem_shrinker *s, uint32_t want, int may_sleep);
    struct mem_shrinker *next; /* the next registered, kept by pressure.c */
    const char *name;
    uint32_t (*scan)(struct mem_shrinker *s, struct mem_shrink_control *sc);
    uint64_t (*changes)(struct mem_shrinker *s);
    int idle[2];                       /* direct and background passes gave nothing */
    uint64_t idle_at[2];               /* `changes` before each pass */
    struct mem_shrinker_counts counts; /* since boot */
    uint32_t (*last)(struct mem_shrinker *s);
    volatile unsigned int users; /* the list's hold, while registered, and the
                                  * walks that call it now */
};

/* The initializer of a shrinker's record, reclaim's own members zero;
 * `scan` and `changes` may be NULL, and `last` is set after it. */
#define MEM_SHRINKER_INIT(name, shrink, scan, changes) \
    {(shrink), NULL, (name), (scan), (changes), {0, 0}, {0, 0}, {0, 0, 0, 0, 0, 0, 0}, NULL, 0}

/**
 * Sleep until the next tick, for a thread that found no memory to take and
 * leaves the processor to kswapd and to those who write pages out, before it
 * looks again. No signal ends the sleep. The caller holds no lock that reclaim
 * needs and no spinlock; with interrupts off it returns at once.
 */
void mem_reclaim_turn(void);

/** Register `s`, which reclaim then asks after the caches, the later
 * registered first; `s` must not be registered already. */
void mem_shrinker_register(struct mem_shrinker *s);

/** Take `s` off the list and wait until no call of it is under way, after which
 * the record is its owner's to free; nothing for one that is not on the list.
 * It sleeps, and is not called from a shrinker's own call. */
void mem_shrinker_unregister(struct mem_shrinker *s);

/**
 * Reclaim one batch of at most 32 frames below the high watermark, without
 * writeback. Wake kswapd and wait up to a tenth of a second for its progress
 * if the batch gave nothing or free memory remains below min. Returns the
 * frames reclaimed. For a caller whose allocation failed.
 */
uint32_t mem_reclaim(void);

/**
 * Make room for `frames` pages that a reader is about to have read ahead: give
 * back what the free count lacks of them above the min watermark, as the
 * allocations of Linux's read-ahead reclaim for themselves, and have kswapd
 * give back as many past the high one when as large a window after this would
 * not fit. Only clean pages of files go, none within memory.low, and it may end
 * short: the window is then shorter. Returns the frames reclaimed. The caller
 * holds no lock that reclaim needs and may be switched out; nothing is waited
 * for.
 */
uint32_t mem_reclaim_ahead(uint32_t frames);

/**
 * `mem_reclaim`, but its batch below `frames` frames above the reserve when
 * that is more than the high watermark: for a caller that waits for a large
 * allocation which the free count must hold beside the reserve, as an ext2
 * check's workspace (`fat_walk_acquire`), and calls it again until it has
 * the room. In a process or not. May sleep.
 */
uint32_t mem_reclaim_room(size_t frames);

/**
 * For the callers about to allocate, fork, exec, mmap, brk and the backing
 * of a user page: end the victim of a sustained stall when one is due
 * (`mem_watch_low`); below the low watermark, wake kswapd; below the min one,
 * reclaim a batch of frames first, waiting a tick for kswapd when that gave
 * nothing, and choose a victim when such reclaims have made no progress
 * sixteen times in a row over a second. With no spinlock held; nothing in an
 * interrupt handler. May sleep.
 */
void mem_balance(void);

/** Whether `mem_balance` would do more than wake kswapd, which this does as
 * well below the low watermark: a victim is due, or memory is below the min
 * watermark. It needs no lock, so that a caller asks before it lets go of one
 * of its own for `mem_balance`. */
int mem_balance_due(void);

/** Whether `mem_balance` would reclaim now: the free count is below the
 * min watermark and the caller is not an interrupt handler; below the low
 * one it wakes kswapd. A fault asks first, so that it lets its regions'
 * lock go only when the caches will run. */
int mem_short(void);

/*
 * The memory controller's charges of user frames (proc/controllers/memory.c),
 * which the frame allocator makes as it gives a user frame out and takes back
 * as the frame is freed, as Linux charges a folio to a memory cgroup. A charge
 * is named by its group's id, from 1 to 65535.
 *
 * charge: charge `pages` frames to the calling process's group: the id, 0
 *   when nothing is charged (no process, or a kernel thread), or -1 when a
 *   group's memory.max refuses them, after which the fault that wanted them
 *   reaches `oom`. It takes only the controller's spinlock.
 * charge_to: charge `pages` frames to `id`, for a huge page that takes the
 *   place of frames charged to it, as `charge` charges the caller's group:
 *   0, or -1 when a group's memory.max at or above `id` refuses them. It
 *   takes the scheduler's lock and the controller's spinlock.
 * uncharge: give back `pages` frames charged to `id`, from any context,
 *   with the frame allocator's lock held.
 * charge_swapin: charge the frame for a page that comes back from swap to
 *   `id`, the group its slot is charged to, or as `charge` does once that group
 *   has been removed: the id charged, or -1 when a limit refuses it. A kernel
 *   thread's and swapoff's are charged past the limit, since the page has to
 *   come back, and the group's next fault makes room.
 * oom: for a refused fault or call, whose next try needs `pages` frames at
 *   once in `group`, or with 0 in the calling process's group: MEM_LIMIT_ROOM
 *   when that group was at its limit and has room for them now, having given
 *   pages of files back or sent others to swap (`mem_reclaim_in_whole`), and
 *   then, unless `id` is NULL, they are charged to the group whose id is in
 *   `*id`; MEM_LIMIT_WAIT when a victim inside it has been chosen or is still
 *   exiting, with nothing taken back when `stands` is nonzero; MEM_LIMIT_NONE
 *   to leave the fault to the machine's own path.
 * group_of: the id of the group of the process `p`, whose frames `charge`
 *   charges there. It takes no lock and is called under spinlocks.
 * protected: whether the frames charged to `id` lie within memory.low, of
 *   their group and of each group above it but the root, so that reclaim
 *   passes them over while it finds other frames. From inside a source's
 *   walk, under its locks; it takes the controller's spinlock.
 * low_breached: reclaim found nothing but protected frames and took them,
 *   as Linux's memcg_low_reclaim; count the event.
 * high_delay: the calling process took `pages` in charge batches while its
 *   group or one above it was past memory.high or memory.swap.high
 *   (`memcg_high` in its record): reclaim the own frames of those past
 *   memory.high (`mem_reclaim_in`) and return the ticks it should sleep,
 *   Linux's penalty, or 0. With interrupts on, at the process's return to user
 *   mode.
 * swap_charge: charge a slot of swap to `id`, which keeps the group's record
 *   until `swap_uncharge`, also once the group is removed: 0, or -1 when a
 *   memory.swap.max at or above `id` refuses it. These two, `swap_count` and
 *   `pool_charge` come under the swap lock or the pool's and take only the
 *   controller's spinlock.
 * swap_refused: count that a page of `id` was refused a slot in
 *   memory.swap.events, for a memory.swap.max when `limit` is nonzero, or for
 *   want of a free slot. With neither of those locks held.
 * swap_room: whether a page of `id` may be given a slot, as far as
 *   memory.swap.max says. As `protected` is called.
 * swap_count: add `n` to the count `what` of memory.stat, a MEM_SWAP_ value.
 * pool_charge: `pages` more pages of `id` lie in the pool, or fewer, in
 *   `bytes` more bytes, which count as the group's memory (zswap.h). Never
 *   refused, as Linux's obj_cgroup_charge_zswap forces it.
 * pool_room: whether the pool may take another page of `id`, as far as
 *   memory.zswap.max says: 1; 0 when the group or one above it is at its limit,
 *   and a page of the group's written back may make room; or -1 when that limit
 *   is 0 and it never may.
 * pool_only: whether the pages of `id`, or with 0 those of no group, may lie in
 *   the pool but never on an area, since memory.zswap.writeback is 0 there or
 *   above, as Linux's mem_cgroup_zswap_writeback_enabled asks; not while the
 *   pool is off. These two are called as `protected` is.
 */
#define MEM_LIMIT_NONE 0
#define MEM_LIMIT_WAIT 1
#define MEM_LIMIT_ROOM 2
struct mem_charge_ops {
    int (*charge)(uint32_t pages);
    int (*charge_to)(int id, uint32_t pages);
    int (*charge_swapin)(int id);
    void (*uncharge)(int id, uint32_t pages);
    int (*oom)(int group, uint32_t pages, int *id, int stands);
    int (*group_of)(const struct process *p);
    int (*protected)(int id);
    void (*low_breached)(void);
    uint32_t (*high_delay)(uint32_t pages);
    int (*swap_charge)(int id);
    void (*swap_uncharge)(int id);
    void (*swap_refused)(int id, int limit);
    int (*swap_room)(int id);
    void (*swap_count)(int id, int what, int32_t n);
    void (*pool_charge)(int id, int32_t pages, int32_t bytes);
    int (*pool_room)(int id);
    int (*pool_only)(int id);
};

/* The counts of `swap_count`, each a line of memory.stat: the frames in the
 * swap cache, swapcached; the pages read from an area and written to one,
 * pswpin and pswpout; and the pages the pool gave back, took and moved to an
 * area, zswpin, zswpout and zswpwb. */
#define MEM_SWAP_CACHED 0
#define MEM_SWAP_IN     1
#define MEM_SWAP_OUT    2
#define MEM_POOL_IN     3
#define MEM_POOL_OUT    4
#define MEM_POOL_BACK   5
#define MEM_SWAP_COUNTS 6

/* The frames asked of the lists that `pooled` of struct mem_target is for. */
#define MEM_POOLED 256u

/*
 * The frames a reclaim for a memory group may take: those whose group's id
 * `in` answers nonzero for, given `arg` (`mem_reclaim_in`).
 */
struct filemap_hand;
struct mem_target {
    int (*in)(int group, const void *arg);
    const void *arg;
    int files;                 /* pages of files alone, and no anonymous page to swap */
    uint32_t pooled;           /* its compressed pages looked at for each MEM_POOLED
                                * frames asked of its lists */
    struct filemap_hand *hand; /* the group's place in the files' pages (filemap.h) */
};

/**
 * Whether reclaim should pass over the frame at `phys` now: the calling
 * thread reclaims for a memory group and the frame is charged outside it
 * (`mem_reclaim_in`), or the frame is charged to a group within its
 * memory.low (`protected`) and the round under way has not yet found every
 * other source empty. A source asks before it judges a frame, and so before
 * it reads the frame's accessed bits. Takes the controller's lock.
 */
int mem_frame_protected(uintptr_t phys);

/** Whether the calling thread reclaims for a memory group
 * (`mem_reclaim_in`). Any context. */
int mem_reclaim_group(void);

/**
 * Whether reclaim should leave the anonymous page at `phys` where it is, since
 * its group is at its memory.swap.max, as Linux's can_reclaim_anon_pages leaves
 * a memory cgroup's anonymous lists unscanned: a page of a group whose
 * memory.swap.max is 0 is never tried. Takes the controller's lock.
 */
int mem_swap_kept(uintptr_t phys);

/** Note that the calling thread's reclaim sent `pages` pages to swap whose
 * frames were not free when its scan ended: they are, and their charge gone,
 * once the writer has written them. Any context. */
void mem_reclaim_sent(uint32_t pages);

/**
 * Note that the calling thread's reclaim passed over a page that a short wait
 * gives: one that is being read, or one that the flusher has been asked to
 * write. A turn of kswapd and a reclaim at a group's memory.max that found
 * nothing else rest and look again before they give up. Any context.
 */
void mem_reclaim_busy(void);

/**
 * Whether the free frames and every page reclaim could give back come to
 * less than the high watermark, which no reclaim then reaches, as Linux's
 * file_is_tiny finds the file pages too few to reclaim from
 * (prepare_scan_control, mm/vmscan.c). A reading of the moment. Any context
 * but under the lists' or the heap's lock.
 */
int mem_reclaim_tiny(void);

/**
 * Whether kswapd's last turn gave nothing back, or no kswapd runs. Until
 * then a direct batch that gave nothing says little: it looks at a few
 * entries at the tail of the lists, and kswapd's turn at whole lists, as
 * each round of Linux's direct reclaim does. A reading of the moment. Any
 * context.
 */
int mem_kswapd_failed(void);

/**
 * Whether the frame at `phys` is charged to a group within its memory.low,
 * whatever reclaim is under way: what the file cache asks before it gives
 * its least recently used page's frame to a new page (`fc_record`). Any
 * context but an interrupt; takes the controller's lock.
 */
int mem_frame_low(uintptr_t phys);

/**
 * Take back up to `want` frames charged inside the group `t` names, from the
 * file cache, from the pages of mapped files that no program has in its tables
 * (`filemap_scan_group`) and from the page lists, an anonymous page to swap
 * while an area takes pages, unless `t` asks for files' pages alone, and its
 * compressed pages as `pooled` of `t` says (`swap_pool_reclaim`), whatever the
 * free count, as Linux's try_to_free_mem_cgroup_pages reclaims a memory
 * cgroup's own lists. The scans pass over every other frame to the young end,
 * and over no frame for memory.low, which guards only against the machine's
 * reclaim; they look at no more than GROUP_PASSES batches of entries. The
 * caller stalls on memory meanwhile. Returns the frames freed, and the pages of
 * memory that compressed pages gave back, which leaves out an anonymous page
 * whose write to swap has only begun: its frame goes, and its charge with it,
 * once the write ends. Such a page counts against `want` all the same, so that
 * a slow disk is not sent the whole group for a few pages. With interrupts on,
 * in a process that holds no spinlock; other threads may run between and in the
 * scans. `t->in` is called under the sources' locks.
 */
uint32_t mem_reclaim_in(const struct mem_target *t, uint32_t want);

/**
 * `mem_reclaim_in` for a group at its memory.max: with nothing back it goes on
 * until every page of each source was looked at twice, as a round of Linux's
 * try_charge_memcg goes through a group's whole lists, and then until the tick
 * `until` while pages stay only for a short wait (`mem_reclaim_busy`). While
 * pages of the group are on their way to swap (`swap_pending_in`) it waits for
 * the writer instead, however slow the disk, as Linux's reclaim_throttle waits
 * for writeback, and gives up after a second in which nothing was written. A
 * SIGKILL ends it. Returns the frames freed, 1 at least when the writer moved.
 */
uint32_t mem_reclaim_in_whole(const struct mem_target *t, uint32_t want, uint64_t until);

/**
 * At the return to user mode of a process whose charges went past
 * memory.high or memory.swap.high (WORK_MEMHIGH): reclaim for its group and
 * sleep the penalty the controller gives, at most two seconds, as Linux's
 * mem_cgroup_handle_over_high. With interrupts on.
 */
void mem_high_return(void);

/**
 * Take a batch of clean buffers back from the buffer cache, whose pages are
 * the kernel heap's, for a caller whose request the heap has just refused and
 * who asks again after it, as Linux's allocator reclaims directly before it
 * fails. The heap itself never does, since a request may come under any lock.
 * Returns the buffers given back, 0 when the cache has none past those it
 * keeps (`bcache_heap_spare`). Writes nothing and does not sleep. With no
 * spinlock held.
 */
uint32_t mem_heap_room(void);

/** Register the controller's charges at boot, and make the frame
 * allocator's table of the charge of each frame. Returns 0 or -ENOMEM. */
int mem_charge_register(const struct mem_charge_ops *ops);

/** `charge` of the registered controller, or 0 before one registers. The
 * frames charged ahead for the thread's fault are taken first
 * (`mem_oom_fault`), and their group's id is returned. */
int mem_charge(uint32_t pages);

/** `charge_to` of the registered controller: 0, also for an `id` of 0 and
 * before a controller registers, or -1 when a limit refuses the pages. */
int mem_charge_to(int id, uint32_t pages);

/** `charge_swapin` of the registered controller, as `mem_charge` for one frame
 * of a page whose slot is charged to `id`: a refusal names that group to the
 * wait for memory that follows (`limit_group` in the thread's record). */
int mem_charge_swapin(int id);

/** `swap_charge`, `swap_uncharge`, `swap_refused`, `swap_count`, `pool_charge`
 * and `pool_room` of the registered controller; for an `id` of 0 they charge
 * and count nothing and refuse nothing. */
int mem_swap_charge(int id);
void mem_swap_uncharge(int id);
void mem_swap_refused(int id, int limit);
void mem_swap_count(int id, int what, int32_t n);
void mem_pool_charge(int id, int32_t pages, int32_t bytes);
int mem_pool_room(int id);

/** `pool_only` of the registered controller, or 0 before one registers. Any
 * context but an interrupt; takes the controller's lock. */
int mem_pool_only(int id);

/** `uncharge` of the registered controller, nothing for an `id` of 0. */
void mem_uncharge(int id, uint32_t pages);

/*
 * The choice of a victim is made among the processes whose memory group
 * `member` answers nonzero for, given the group's id (`group_of`) and `arg`,
 * and waits for the earlier victims whose group it answers nonzero for when
 * they were ended; a NULL `member` takes every process and every victim.
 */

/**
 * Begin a choice of a victim among `member`'s processes, which one thread at a
 * time makes, Linux's oom_lock: 1 with the choice the caller's, to end with
 * `mem_oom_end`, or 0 when the caller is to wait and try its allocation again,
 * since the pages of an earlier victim among them are still to come back or
 * another thread chooses. An earlier victim's do while a process that uses its
 * space can run to its end, its last user is freeing it, or a reap gives them
 * back, for a second at most, has just done so or waits a second at most for
 * the space's regions' lock (`mem_oom_reap`). The reap may sleep; the choice is
 * only tried for, so the caller may hold a lock that another chooser waits for.
 * With no spinlock held, in a process.
 */
int mem_oom_begin(int (*member)(int group, const void *arg), const void *arg);

/** End the choice `mem_oom_begin` began. */
void mem_oom_end(void);

/**
 * Choose a victim as `mem_oom_fault` does among `member`'s processes and end
 * it for `reason`, an OOM_ value, in a choice the caller began. Returns 1 when
 * one was ended, with the id of its group in `*group` when `group` is not NULL,
 * and 0 when none may be ended. The kernel log records
 * the victim with its sizes and the reason, and for 0 the calling process,
 * whose allocation is refused, but for OOM_STALL and OOM_SWAP, which refuse
 * none; at most 10 such refusals in 5 seconds are logged, every one counted.
 */
int mem_oom_kill_in(int reason, int (*member)(int group, const void *arg), const void *arg,
                    int *group);

/** End every process that `mem_oom_kill_in` could choose among `member`'s,
 * as memory.oom.group asks, for `reason`, in a choice the caller began.
 * Returns how many were ended. */
unsigned int mem_oom_kill_all_in(int reason, int (*member)(int group, const void *arg),
                                 const void *arg);

/**
 * Free the pages of `mm` that no one else needs once its users end, as
 * Linux's __oom_reap_task_mm frees a victim's whatever else holds the
 * space: the private pages of every region but device memory, which is the
 * device's, the ranges drivers registered hearing of it first (MMN_DROP);
 * and each region of a file in memory, a memfd's, a tmpfs file's, shared
 * anonymous memory's or a System V segment's, shared or private, is
 * removed as munmap removes it (`regions_unmap`), so that the file's pages
 * go once no one else has the file. Linux's reaper leaves those regions,
 * but there swap takes such pages and here nothing does, so a reader that
 * held the space would keep them out of the killer's sight. A shared
 * region of a disk file stays, its pages the file cache's to give back. The
 * space backs no page again (`struct mm`'s `reaped`), so a holder that
 * touches it, or a dying thread, finds no page, as Linux's MMF_UNSTABLE
 * makes the space. The regions' lock is held to write, so that no fault
 * backs a page during the walk; with `try` it is not waited for. The
 * caller holds a user's count of `mm`, with interrupts on
 * and its thread marked in a call (`in_syscall`), and releases the files of
 * the removed regions after, holding no regions' lock (`mm_reap`). 1 when
 * the space is reaped, 0 when `try` found the lock taken.
 */
int mem_oom_reap(struct mm *mm, int try);

/** Take the space `mm`, whose last user has freed its pages, off the list
 * of the victims' spaces that a choice waits for; nothing for one that is not
 * on it. With no spinlock held. */
void mem_oom_freed(struct mm *mm);

/** Count one level of interrupt entered, for `in_interrupt`. */
void irq_enter(void);

/** Count one level of interrupt left. */
void irq_leave(void);

/** Whether the processor is in an interrupt handler, by the depth
 * `irq_enter` and `irq_leave` keep: the current process's while one is
 * current, and the kernel's own while none is. */
int in_interrupt(void);

#endif /* _PRESSURE_H_ */
