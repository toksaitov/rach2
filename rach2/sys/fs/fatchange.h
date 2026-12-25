/*
 * fatchange: a change of names on a FAT32 or an exFAT volume, as the few places
 * of the volume it writes. Each place is on the medium before the next is
 * written, and a write that fails has them all put back, so that a stick that
 * is pulled or that fails part of the way shows a state its driver chose. What
 * the places are, and their order, stays with the driver.
 */
#ifndef _FATCHANGE_H_
#define _FATCHANGE_H_

#include "../lib/kint.h"

struct block_device;

/** The most places one change writes: the entries of two names, and the `..`
 * of two directories that change parent. */
#define FAT_CHANGE_SPOTS 4

/** The most bytes of a place: the file entry and the stream entry of an exFAT
 * set, which one write replaces. */
#define FAT_SPOT_BYTES 64

/* A place that a change writes, in one sector. */
struct fat_spot {
    uint64_t off; /* byte offset on the volume */
    uint32_t len;
    uint8_t old[FAT_SPOT_BYTES]; /* its bytes before the change */
    uint8_t now[FAT_SPOT_BYTES]; /* the bytes the change gives it */
};

struct fat_change {
    struct block_device *dev;
    const char *type; /* the driver's name in the log */
    struct fat_spot s[FAT_CHANGE_SPOTS];
    int n;
    int stuck; /* it failed, and the medium may have a part of it all the same */
};

/** Start the change `c` on `dev`, with no place yet, for the driver `type`. */
void fat_change_begin(struct fat_change *c, struct block_device *dev, const char *type);

/**
 * Add the `len` bytes at the byte `off` of the volume to `c`, their new value
 * the present one, for the caller to edit in `now`. Every place is added before
 * one is written, so that a block that cannot be read fails the change with
 * nothing written.
 *
 * @return 0, or -EIO.
 */
int fat_change_add(struct fat_change *c, uint64_t off, uint32_t len);

/**
 * Write the places of `c` in their order, each on the medium before the next is
 * written, and the last one too with `durable`. One block is held at a time, so
 * that a write through a loop device leaves the file system under it the holds
 * its own write takes (`BCACHE_HOLD_MAX`).
 *
 * A write or a flush that fails has what was written put back by
 * `fat_put_back`, the last place first, so that a stop on the way back shows no
 * state that one on the way there does not. A place that cannot be put back is
 * recorded in `stuck`.
 *
 * @return 0, or the first -errno.
 */
int fat_change_write(struct fat_change *c, int durable);

/**
 * Give the `len` bytes at the byte `off` of the volume of `dev`, in one sector,
 * their old value `old` back after a write that failed: in the cache, marked
 * dirty, so that the names in memory reach their files again and no later sync
 * brings the new bytes, and at once on the medium, since a stick may be pulled
 * next. The block is written whatever write of the device failed before
 * (`bcache_sync_block`).
 *
 * @return 0, or -errno, recorded in the log for the driver `type`: the block
 *         waits, dirty, for the next sync when it is its write that failed, and
 *         the volume, which the driver marked dirty before its change, for the
 *         next mount's check.
 */
int fat_put_back(struct block_device *dev, const char *type, uint64_t off, const uint8_t *old,
                 uint32_t len);

#endif
