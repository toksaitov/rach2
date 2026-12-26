/*
 * fatchange.c: the ordered writes of a change of names on FAT32 and exFAT, and
 * their undo, as fatchange.h says.
 */

#include "fatchange.h"

#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "bcache.h"
#include "refused.h"

void fat_change_begin(struct fat_change *c, struct block_device *dev, const char *type)
{
    c->dev = dev;
    c->type = type;
    c->n = 0;
    c->stuck = 0;
}

int fat_change_add(struct fat_change *c, uint64_t off, uint32_t len)
{
    struct fat_spot *s = &c->s[c->n];
    struct bbuf *b = bcache_get(c->dev, off / BCACHE_BLOCK_BYTES);
    uint32_t at = (uint32_t)(off % BCACHE_BLOCK_BYTES);
    int rc = -EIO;

    if (!b) {
        return rc;
    }
    if (at + len <= b->bytes) {
        s->off = off;
        s->len = len;
        k_memcpy(s->old, b->data + at, len);
        k_memcpy(s->now, s->old, len);
        c->n++;
        rc = 0;
    }
    bcache_release(b);
    return rc;
}

int fat_put_back(struct block_device *dev, const char *type, uint64_t off, const uint8_t *old,
                 uint32_t len)
{
    struct bbuf *b = bcache_get(dev, off / BCACHE_BLOCK_BYTES);
    int rc = -EIO, late;

    if (b) {
        k_memcpy(b->data + off % BCACHE_BLOCK_BYTES, old, len);
        bcache_dirty_entry(b);
        bcache_release(b);
        rc = bcache_sync_block(dev, off / BCACHE_BLOCK_BYTES);
    }
    late = bcache_flush(dev);
    rc = rc != 0 ? rc : late;
    if (rc != 0) {
        klog(KLOG_WARN, type, "undo: an entry not written (%d); the volume needs a check", rc);
    }
    return rc;
}

int fat_change_write(struct fat_change *c, int durable)
{
    int rc = 0, done;

    for (done = 0; rc == 0 && done < c->n; done++) {
        const struct fat_spot *s = &c->s[done];
        struct bbuf *b = bcache_get(c->dev, s->off / BCACHE_BLOCK_BYTES);

        if (!b) {
            rc = -EIO;
            break; /* this place has its old bytes */
        }
        k_memcpy(b->data + s->off % BCACHE_BLOCK_BYTES, s->now, s->len);
        refused_none(b, (uint32_t)(s->off % BCACHE_BLOCK_BYTES), s->len);
        rc = bcache_write_beside(b);
        bcache_release(b);
        if (rc == 0 && (durable || done + 1 < c->n)) {
            rc = bcache_flush(c->dev);
        }
    }
    while (rc != 0 && done-- > 0) {
        const struct fat_spot *s = &c->s[done];

        if (fat_put_back(c->dev, c->type, s->off, s->old, s->len) != 0) {
            c->stuck = 1;
        }
    }
    return rc;
}
