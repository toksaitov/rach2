/*
 * jbd2_tx.c: the running transaction of a journal: handles, leave to change a
 * block, frozen copies and room (jbd2.h).
 */

#include "jbd2.h"
#include "../lib/kerrno.h"

int jbd2_start(struct jbd2 *j, struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    (void)j;
    (void)h;
    (void)blocks;
    (void)revokes;
    return -EOPNOTSUPP;
}

int jbd2_extend(struct jbd2_handle *h, uint32_t blocks, uint32_t revokes)
{
    (void)h;
    (void)blocks;
    (void)revokes;
    return -EOPNOTSUPP;
}

void jbd2_stop(struct jbd2_handle *h)
{
    (void)h;
}

int jbd2_access(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    (void)h;
    (void)b;
    (void)at;
    (void)len;
    (void)fresh;
    return -EOPNOTSUPP;
}

void jbd2_dirty(struct jbd2_handle *h, struct bbuf *b, uint32_t at, uint32_t len)
{
    (void)h;
    (void)b;
    (void)at;
    (void)len;
}

int jbd2_forget(struct jbd2_handle *h, uint64_t blk)
{
    (void)h;
    (void)blk;
    return -EOPNOTSUPP;
}

int jbd2_data_add(struct jbd2_handle *h, uint64_t file, uint64_t first, uint64_t last)
{
    (void)h;
    (void)file;
    (void)first;
    (void)last;
    return -EOPNOTSUPP;
}
