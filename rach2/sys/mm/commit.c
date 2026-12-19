/*
 * commit.c: the policy of committed memory, as commit.h describes it. The
 * count it judges is vm.c's (`vm_commit_pages`).
 */

#include "commit.h"

#include "../fs/synthfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../proc/process.h"
#include "../timer.h"
#include "paging.h"
#include "swap.h"
#include "vm.h"

/* The largest value a /proc/sys file of an unsigned long takes, LONG_MAX. */
#define COMMIT_LONG_MAX ((long)(~0ul >> 1))

/* Linux's ceilings of the two reserves, SZ_8K and SZ_128K kilobytes. */
#define ADMIN_RESERVE_MAX_KB 8192ul
#define USER_RESERVE_MAX_KB  131072ul

/* Kilobytes in a page. */
#define PAGE_KB (PAGE_SIZE / 1024u)

/* Linux's DEFAULT_RATELIMIT_INTERVAL and DEFAULT_RATELIMIT_BURST, for the
 * line a refusal logs: ten lines in five seconds. */
#define REFUSAL_WINDOW (5u * TICK_HZ)
#define REFUSAL_BURST  10u

int vm_overcommit_memory = OVERCOMMIT_GUESS;
/* vm.overcommit_ratio and vm.overcommit_kbytes; a write of either sets the
 * other to 0, as Linux's overcommit_ratio_handler and
 * overcommit_kbytes_handler do. */
static int overcommit_ratio = 50;
static unsigned long overcommit_kbytes;
/* vm.admin_reserve_kbytes and vm.user_reserve_kbytes (`commit_start`). */
static unsigned long admin_reserve_kbytes;
static unsigned long user_reserve_kbytes;

/* The start of the window of refusals logged and the lines logged in it. */
static uint64_t refusal_start;
static uint32_t refusal_lines;

uintptr_t commit_limit(void)
{
    unsigned long total = (unsigned long)frame_total_count();
    unsigned long ratio = (unsigned long)overcommit_ratio;

    if (overcommit_kbytes) {
        return (uintptr_t)(overcommit_kbytes / PAGE_KB + swap_total_pages());
    }
    /* Linux's total * ratio / 100, in parts that do not overflow on i686,
     * and the swap. */
    return (uintptr_t)(total / 100u * ratio + total % 100u * ratio / 100u + swap_total_pages());
}

/** Log that the calling process was refused `pages`, Linux's line from
 * __vm_enough_memory, at most REFUSAL_BURST times in REFUSAL_WINDOW. */
static void commit_refused(uintptr_t pages)
{
    uint64_t now = tick_count();

    if (now - refusal_start >= REFUSAL_WINDOW) {
        refusal_start = now;
        refusal_lines = 0;
    }
    if (refusal_lines >= REFUSAL_BURST) {
        return;
    }
    refusal_lines++;
    klog(KLOG_WARN, "memory", "commit: pid %d (%s): not enough memory for %lu kib",
         current_proc ? (int)current_proc->pid : 0, current_proc ? current_proc->comm : "kernel",
         (unsigned long)pages * PAGE_KB);
}

int commit_check(const struct vm_space *vm, uintptr_t pages, long pending)
{
    uintptr_t committed = vm_commit_pages();
    long allowed;

    if (vm_overcommit_memory == OVERCOMMIT_ALWAYS) {
        return 0;
    }
    if (vm_overcommit_memory == OVERCOMMIT_GUESS) {
        if (pages <= (uintptr_t)frame_total_count() + swap_total_pages()) {
            return 0;
        }
        commit_refused(pages);
        return -ENOMEM;
    }
    if (pending >= 0) {
        committed += (uintptr_t)pending;
    } else {
        committed = committed > (uintptr_t)-pending ? committed - (uintptr_t)-pending : 0;
    }
    allowed = (long)commit_limit();
    if (current_proc && !proc_privileged(current_proc)) {
        allowed -= (long)(admin_reserve_kbytes / PAGE_KB);
    }
    if (vm) {
        unsigned long size = (unsigned long)(vm_total(vm) / PAGE_SIZE) / 32u;
        unsigned long reserve = user_reserve_kbytes / PAGE_KB;

        allowed -= (long)(size < reserve ? size : reserve);
    }
    if (allowed > 0 && pages < (uintptr_t)allowed && committed < (uintptr_t)allowed - pages) {
        return 0;
    }
    commit_refused(pages);
    return -ENOMEM;
}

int commit_take(const struct vm_space *vm, uintptr_t pages)
{
    int rc = commit_check(vm, pages, 0);

    if (rc == 0) {
        vm_commit_add((long)pages);
    }
    return rc;
}

/** vm.overcommit_ratio, for /proc/sys. */
static long ratio_get(struct userns *uns)
{
    (void)uns;
    return overcommit_ratio;
}

/** Set vm.overcommit_ratio to `v`, which makes vm.overcommit_kbytes 0. */
static int ratio_set(struct userns *uns, long v)
{
    (void)uns;
    overcommit_ratio = (int)v;
    overcommit_kbytes = 0;
    return 0;
}

/** vm.overcommit_kbytes, for /proc/sys. */
static long kbytes_get(struct userns *uns)
{
    (void)uns;
    return (long)overcommit_kbytes;
}

/** Set vm.overcommit_kbytes to `v`, which makes vm.overcommit_ratio 0. */
static int kbytes_set(struct userns *uns, long v)
{
    (void)uns;
    overcommit_kbytes = (unsigned long)v;
    overcommit_ratio = 0;
    return 0;
}

/** vm.admin_reserve_kbytes, for /proc/sys. */
static long admin_get(struct userns *uns)
{
    (void)uns;
    return (long)admin_reserve_kbytes;
}

/** Set vm.admin_reserve_kbytes to `v`. */
static int admin_set(struct userns *uns, long v)
{
    (void)uns;
    admin_reserve_kbytes = (unsigned long)v;
    return 0;
}

/** vm.user_reserve_kbytes, for /proc/sys. */
static long user_get(struct userns *uns)
{
    (void)uns;
    return (long)user_reserve_kbytes;
}

/** Set vm.user_reserve_kbytes to `v`. */
static int user_set(struct userns *uns, long v)
{
    (void)uns;
    user_reserve_kbytes = (unsigned long)v;
    return 0;
}

/* The files, as Linux 6.12.115 defines them (mm/util.c, mm/mmap.c):
 * overcommit_ratio by `proc_dointvec`, with no bounds, and the three others
 * by `proc_doulongvec_minmax`. */
static const struct sysctl_def commit_defs[] = {
    {"vm/overcommit_ratio", 0644, SYSCTL_INT, -0x7FFFFFFFL - 1, 0x7FFFFFFFL, ratio_get, ratio_set},
    {"vm/overcommit_kbytes", 0644, SYSCTL_ULONG, 0, COMMIT_LONG_MAX, kbytes_get, kbytes_set},
    {"vm/admin_reserve_kbytes", 0644, SYSCTL_ULONG, 0, COMMIT_LONG_MAX, admin_get, admin_set},
    {"vm/user_reserve_kbytes", 0644, SYSCTL_ULONG, 0, COMMIT_LONG_MAX, user_get, user_set}};

void commit_start(void)
{
    unsigned long free_kb = (unsigned long)frame_free_count() * PAGE_KB;
    unsigned i;

    admin_reserve_kbytes =
        free_kb / 32u < ADMIN_RESERVE_MAX_KB ? free_kb / 32u : ADMIN_RESERVE_MAX_KB;
    user_reserve_kbytes = free_kb / 32u < USER_RESERVE_MAX_KB ? free_kb / 32u : USER_RESERVE_MAX_KB;
    for (i = 0; i < sizeof(commit_defs) / sizeof(commit_defs[0]); i++) {
        int rc = sysctl_register(&commit_defs[i]);

        if (rc != 0) {
            klog(KLOG_ERR, "memory", "refused: %s: %d", commit_defs[i].path, rc);
        }
    }
}
