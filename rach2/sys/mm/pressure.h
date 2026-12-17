/*
 * pressure: what memory the caches may hold, what is kept back, and who
 * gives frames up when they run short.
 *
 * The page cache and the buffer cache together have a target of a quarter
 * of managed memory, half each, which is the most either grows to; they
 * take frames as they fill and give them back under pressure: when free
 * frames fall below the low mark, reclaim evicts clean cached pages and
 * buffers and, from a system call, writes dirty ones back, then asks the
 * shrinkers drivers registered, until the free count is above the high
 * mark or nothing is left to give. It runs before
 * the allocation that needed the room: in fork, exec, mmap and brk, and
 * before a user page is backed for a fault or a copy. After a refused user
 * fault has dropped its address-space locks, `mem_oom_fault` reclaims clean
 * frames and chooses a victim if the caller's usable pools are still empty.
 * The allocators themselves never sleep.
 *
 * A reserve, a thirty-second of managed memory, is kept for the kernel's
 * own completion and writeback and for an administrator: a frame taken on
 * behalf of a process without privilege (`proc_privileged`) is refused once
 * the free count is inside the reserve, so a user that has used everything
 * else finds its fork refused with ENOMEM while root can still log in and
 * act. Interrupt handlers and the kernel outside any process take from the
 * reserve. The size is enough for a login: on the console that is a fork by
 * init and the pages two programs touch, and a machine of 128 MiB keeps
 * back 4 MiB.
 */
#ifndef _PRESSURE_H_
#define _PRESSURE_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"

#define OOM_SCORE_ADJ_MIN (-1000)
#define OOM_SCORE_ADJ_MAX 1000

struct process;

struct mem_pressure_counts {
    size_t charged;     /* managed frames currently in use */
    uint64_t reclaimed; /* frames returned by direct reclaim since boot */
    uint64_t oom_kills; /* address spaces selected since boot */
};

/** Read the system-wide pressure counters. The caller holds the big lock. */
void mem_pressure_counts(struct mem_pressure_counts *counts);

/** The Linux 6.12 /proc/PID/oom_score of `p`. The big lock is held. */
unsigned long mem_oom_score(const struct process *p);

/** Set `p`'s OOM adjustment and that of other processes sharing its space.
 * The big lock is held. Returns 0, -EINVAL for a value outside the range,
 * or -EACCES below the privileged floor without CAP_SYS_RESOURCE. */
int mem_oom_adjust(struct process *p, int value);

/** Register /proc/PID/oom_score at boot (component.h). */
void mem_start(void);

/** Handle a refused user fault, with the big lock held and no other lock:
 * a fault a group's memory.max refused ends a victim inside the group
 * (`mem_charge_ops`), another reclaims and ends a victim anywhere. The
 * instruction can retry after reclaim or while a victim exits. */
void mem_oom_fault(void);

/** Frames the caches together aim to hold at most while memory is short, a
 * quarter of what the frame allocator manages; the buffer cache and the
 * page cache are each given half. */
size_t mem_cache_target(void);

/** Frames kept back for the kernel and root, a thirty-second of what the
 * frame allocator manages. */
size_t mem_reserve_frames(void);

/**
 * Whether a frame may be taken now: 1 unless the free count is at or below
 * the reserve and the caller acts for a process without privilege that is
 * neither reclaiming nor exiting as an OOM victim. An interrupt handler
 * and the kernel outside any process may always take one. `user_page` says
 * the frame is for a user page rather than a kernel object, both refused
 * alike.
 */
int mem_may_take(int user_page);

/*
 * A driver's memory that reclaim may take back, as Linux's struct shrinker:
 * a GPU driver's purgeable buffers, whose contents the program said it can
 * lose. `shrink` frees up to `want` frames of it and returns how many it
 * freed; `may_sleep` is 1 only from a system call with interrupts on, and
 * with 0 it must not sleep, since reclaim also runs inside a page fault.
 * The record is the driver's, embedded in its own, and is called under the
 * big kernel lock.
 */
struct mem_shrinker {
    uint32_t (*shrink)(struct mem_shrinker *s, uint32_t want, int may_sleep);
    struct mem_shrinker *next; /* the next registered, kept by pressure.c */
};

/** Register `s`, which reclaim then asks after the caches, the later
 * registered first; `s` must not be registered already. */
void mem_shrinker_register(struct mem_shrinker *s);

/** Take `s` off the list; nothing for one that is not on it. */
void mem_shrinker_unregister(struct mem_shrinker *s);

/**
 * Give the caches' frames back while the free count is below the high mark,
 * an eighth of managed memory, or until they give nothing: the buffer
 * cache's first, then the file cache's, then the page cache's, then each
 * registered shrinker's. Dirty ones are written back, which sleeps, only
 * from a system call with interrupts on. Returns how many frames came back.
 * `mem_balance` calls it only below the low mark.
 */
uint32_t mem_reclaim(void);

/** `mem_reclaim` if the free count is below the low mark, a sixteenth of
 * managed memory, and the caller is not an interrupt handler; for the
 * callers about to allocate: fork, exec, mmap, brk and the backing of a
 * user page. */
void mem_balance(void);

/** Whether `mem_balance` would reclaim now: the free count is below the
 * low mark and the caller is not an interrupt handler. A fault asks first,
 * so that it lets its regions' lock go only when the caches will run. */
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
 *   reaches `oom`. It takes only the controller's spinlock, and runs with or
 *   without the big lock.
 * charge_to: charge `pages` frames to `id`, for a huge page that takes the
 *   place of frames charged to it, as `charge` charges the caller's group:
 *   0, or -1 when a group's memory.max at or above `id` refuses them. It
 *   takes the scheduler's lock and the controller's spinlock.
 * uncharge: give back `pages` frames charged to `id`, from any context,
 *   with the frame allocator's lock held.
 * oom: for a refused fault, with the big lock: 1 when the calling process's
 *   group is at its limit and the file cache's reclaim has made room, or a
 *   victim inside it has been chosen or is still exiting; 0 to leave the
 *   fault to the machine's own path.
 */
struct mem_charge_ops {
    int (*charge)(uint32_t pages);
    int (*charge_to)(int id, uint32_t pages);
    void (*uncharge)(int id, uint32_t pages);
    int (*oom)(void);
};

/**
 * Drop up to `want` clean pages of the file cache, the least recently used
 * first, whatever the free count: the reclaim a memory group's limit asks
 * for before it ends a victim, since the cache's pages stay charged to the
 * group that read them, as Linux's try_to_free_mem_cgroup_pages. The pages
 * may be any group's. Returns the frames freed. With the big lock held.
 */
uint32_t mem_reclaim_cache(uint32_t want);

/** Register the controller's charges at boot, and make the frame
 * allocator's table of the charge of each frame. Returns 0 or -ENOMEM. */
int mem_charge_register(const struct mem_charge_ops *ops);

/** `charge` of the registered controller, or 0 before one registers. */
int mem_charge(uint32_t pages);

/** `charge_to` of the registered controller: 0, also for an `id` of 0 and
 * before a controller registers, or -1 when a limit refuses the pages. */
int mem_charge_to(int id, uint32_t pages);

/** `uncharge` of the registered controller, nothing for an `id` of 0. */
void mem_uncharge(int id, uint32_t pages);

/** Whether a victim that `mem_oom_kill_in` or `mem_oom_kill_all_in` ended
 * is still exiting, its pages not all back, among the processes for which
 * `member` answers nonzero, every process for a NULL `member`, with the big
 * lock held. */
int mem_oom_dying_in(int (*member)(const struct process *p, const void *arg), const void *arg);

/**
 * Choose a victim as `mem_oom_fault` does, among the processes for which
 * `member` answers nonzero, every process for a NULL `member`, and end it,
 * with the big lock held. Returns 2 when one was ended, with its record in
 * `*victim` when `victim` is not NULL, 1 when an earlier victim among them
 * is still exiting, and 0 when none may be ended.
 */
int mem_oom_kill_in(int (*member)(const struct process *p, const void *arg), const void *arg,
                    const struct process **victim);

/** End every process that `mem_oom_kill_in` could choose among those for
 * which `member` answers nonzero, as memory.oom.group asks, with the big
 * lock held. Returns how many were ended. */
unsigned int mem_oom_kill_all_in(int (*member)(const struct process *p, const void *arg),
                                 const void *arg);

/** Count one level of interrupt entered, for `in_interrupt`. */
void irq_enter(void);

/** Count one level of interrupt left. */
void irq_leave(void);

/** Whether the processor is in an interrupt handler, by the depth
 * `irq_enter` and `irq_leave` keep: the current process's while one is
 * current, and the kernel's own while none is. */
int in_interrupt(void);

#endif /* _PRESSURE_H_ */
