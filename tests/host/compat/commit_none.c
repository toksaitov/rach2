/* The overcommit policy for a host test (mm/commit.h) that judges no charge:
 * every charge fits, as under overcommit_memory 1, and none is counted. */
#include "../../../rach2/sys/mm/commit.h"

int vm_overcommit_memory = OVERCOMMIT_ALWAYS;

/** CommitLimit: none, with no memory managed. */
uintptr_t commit_limit(void)
{
    return 0;
}

/** Whether `pages` fit: always. */
int commit_check(const struct vm_space *vm, uintptr_t pages, long pending)
{
    (void)vm;
    (void)pages;
    (void)pending;
    return 0;
}

/** Charge `pages`: always taken, and counted nowhere. */
int commit_take(const struct vm_space *vm, uintptr_t pages)
{
    (void)vm;
    (void)pages;
    return 0;
}
