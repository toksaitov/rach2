/*
 * commit: the policy of committed memory, Linux's overcommit accounting
 * (mm/util.c, Documentation/mm/overcommit-accounting.rst): whether a call
 * that would commit more memory may, by vm.overcommit_memory.
 */
#ifndef _COMMIT_H_
#define _COMMIT_H_

#include "../lib/kint.h"

struct vm_space;

/* The values of vm.overcommit_memory, Linux's: refuse only a charge
 * larger than memory and swap together, allow every charge, or keep the
 * committed memory under CommitLimit (`commit_limit`). */
#define OVERCOMMIT_GUESS  0
#define OVERCOMMIT_ALWAYS 1
#define OVERCOMMIT_NEVER  2

/* vm.overcommit_memory, OVERCOMMIT_GUESS at boot; procfs reads and writes
 * it, from 0 to 2. */
extern int vm_overcommit_memory;

/** CommitLimit, in pages: vm.overcommit_kbytes when it is not 0, and
 * otherwise vm.overcommit_ratio percent of managed memory, with the pages
 * of the swap areas on added (`swap_total_pages`). */
uintptr_t commit_limit(void);

/**
 * Whether the calling process may commit `pages` more pages, Linux's
 * __vm_enough_memory: 0, or -ENOMEM, which the kernel logs at most ten
 * times in five seconds. `pending` is the pages of the same change that
 * `vm_commit_pages` does not count yet, those of the regions a fork or an
 * mprotect passed before this one, or, below 0, those it counts that are
 * about to go, an exec's old image's. Under OVERCOMMIT_ALWAYS every charge
 * fits; under OVERCOMMIT_GUESS one of more pages than managed memory and
 * swap hold does not; under OVERCOMMIT_NEVER the committed pages, the
 * pending ones and the charge must stay below CommitLimit, less
 * vm.admin_reserve_kbytes for a caller without CAP_SYS_ADMIN and less the
 * lower of vm.user_reserve_kbytes and a thirty-second of `vm`'s size, the
 * address space the charge is for, which may be NULL. The charge is not
 * made: the regions' changes count their own (vm.h).
 */
int commit_check(const struct vm_space *vm, uintptr_t pages, long pending);

/** `commit_check` for memory that no region counts, which it charges to
 * `vm_commit_pages` when it fits: 0 or -ENOMEM. `vm_commit_add` with the
 * negative count gives the charge back. */
int commit_take(const struct vm_space *vm, uintptr_t pages);

/** Register vm.overcommit_ratio, vm.overcommit_kbytes,
 * vm.admin_reserve_kbytes and vm.user_reserve_kbytes in /proc/sys, and set
 * the two reserves from the free memory, as Linux's init_admin_reserve and
 * init_user_reserve do. Called once at boot (component.h). */
void commit_start(void);

#endif /* _COMMIT_H_ */
