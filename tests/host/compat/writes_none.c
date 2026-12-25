/*
 * writes_none.c: the block layer's sets of writes (block/writes.h) for a host
 * test whose devices answer each write in the call: none can be opened, so the
 * buffer cache sends one write at a time and calls nothing else here.
 */

#include "block/writes.h"
#include "lib/kerrno.h"

int block_writes_open(struct block_writes *set, block_device_t *device)
{
    __builtin_memset(set, 0, sizeof(*set));
    set->device = device;
    return 0;
}

int block_writes_begin(struct block_writes *set, uint64_t lba, uint32_t count, uint8_t **data)
{
    (void)set;
    (void)lba;
    (void)count;
    (void)data;
    return -EIO;
}

int block_writes_send(struct block_writes *set, int place, uint32_t flags)
{
    (void)set;
    (void)place;
    (void)flags;
    return -EIO;
}

int block_writes_end(struct block_writes *set, int wait, int *status)
{
    (void)set;
    (void)wait;
    (void)status;
    return -1;
}
