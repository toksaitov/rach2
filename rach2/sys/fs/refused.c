/*
 * refused.c: a file's data that the disk refuses, for the types that wait for
 * a file's data before anything on the volume counts it, as refused.h says.
 */

#include "refused.h"

#include "bcache.h"

void refused_none(struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t first = at / BLOCK_SECTOR_SIZE;
    uint32_t end = (at + len + BLOCK_SECTOR_SIZE - 1) / BLOCK_SECTOR_SIZE;

    bcache_data(b, first * BLOCK_SECTOR_SIZE, (end - first) * BLOCK_SECTOR_SIZE, 0, 0);
}

void refused_dirty(struct bbuf *b, uint64_t from, uint32_t bytes, uint32_t file, uint32_t owner)
{
    uint64_t base = b->blk * BCACHE_BLOCK_BYTES, end = from + bytes - base;
    uint32_t at = from > base ? (uint32_t)(from - base) : 0;
    uint32_t len = (end < b->bytes ? (uint32_t)end : b->bytes) - at;

    bcache_data(b, at, len, file, 0);
    bcache_dirty_part(b, at, len, owner);
}

/** The `refusal` of `bcache_refusals`: the volume goes on, and the call whose
 * sync this is finds the data refused (`refused_settle`). */
static int go_on(void *arg)
{
    (void)arg;
    return 1;
}

/* With no `names` there is no memory to take, so the call cannot fail. */
void refused_begin(struct block_device *dev)
{
    (void)bcache_refusals(dev, go_on, 0, 0);
}

void refused_end(struct block_device *dev)
{
    (void)bcache_refusals(dev, 0, 0, 0);
}

int refused_settle(struct block_device *dev, uint32_t mine, void (*tell)(void *arg, uint32_t file),
                   void *arg)
{
    uint64_t upto;
    uint32_t file = 0;
    int lost = 0;

    if (bcache_refused(dev, &upto) == 0) {
        return 0;
    }
    while ((file = bcache_refused_file(dev, file)) != 0) {
        if (file == mine) {
            lost = 1;
        } else {
            tell(arg, file);
        }
        bcache_refused_end(dev, file, upto);
    }
    return lost;
}
