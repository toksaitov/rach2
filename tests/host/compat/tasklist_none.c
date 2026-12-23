/* The list lock of the processes (proc/process.h) for a host test of one
 * thread, whose list nothing else changes. */
#include "proc/process.h"

/** Take the list lock as a reader: nothing to wait for. */
uint32_t tasklist_read_lock(void)
{
    return 0;
}

/** Let go of nothing: `tasklist_read_lock` took nothing. */
void tasklist_read_unlock(uint32_t flags)
{
    (void)flags;
}
