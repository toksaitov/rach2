/*
 * The wait for reclaim of work whose loss outlasts its thread, on the host,
 * where the heap is never short: over at once (pressure.h).
 */

#include "mm/pressure.h"

int mem_work_wait(uint64_t *since)
{
    (void)since;
    return 0;
}
