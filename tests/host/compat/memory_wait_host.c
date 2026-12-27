/*
 * The waits for memory of a driver's probe on the host: reclaim's, for work
 * whose loss outlasts its thread (pressure.h), and the heap request made again
 * until it is met (sysfs.h), each ended as the test says.
 */

#include "fs/sysfs.h"
#include "mm/kheap.h"
#include "mm/pressure.h"
#include "memory_wait_host.h"

int (*memory_wait_host)(void);

int mem_work_wait(uint64_t *since)
{
    (void)since;
    return memory_wait_host ? memory_wait_host() : 0;
}

void *sysfs_memory(size_t size)
{
    void *p;

    do {
        p = kzalloc(size);
    } while (!p && mem_work_wait(NULL));
    return p;
}
