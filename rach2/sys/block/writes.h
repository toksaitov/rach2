/*
 * writes.h: several writes of one caller on a disk at once.
 *
 * `block_request` sends a write and sleeps until the disk has answered it. A
 * caller with many writes that may reach the disk in any order sends each and
 * sleeps only when it has as many out as a set holds, as Linux's writeback
 * submits its bios and waits for them at the end. No write of a set is ordered
 * against another. What must follow one, a flush among them, is sent once
 * `block_writes_end` has given that write back.
 */
#ifndef _BLOCK_WRITES_H_
#define _BLOCK_WRITES_H_

#include "../lib/kint.h"
#include "../proc/wait_queue.h"
#include "block.h"

/* The most writes a set has out: two fewer than a device's share of the
 * request pool, which are left to whoever reads or commits meanwhile. */
#define BLOCK_WRITES_MOST 6

/* The writes a caller has out, each in a place of its own. The set is on the
 * caller's stack, and each request wakes its queue, so the caller ends every
 * write before the set goes. Only its caller uses it. */
struct block_writes {
    block_device_t *device;
    int n;                                        /* the writes out */
    struct block_request *out[BLOCK_WRITES_MOST]; /* by place, NULL for a free one */
    wait_queue_t wq;
};

/**
 * Make `set` empty, for writes to `device`: 1, or 0 when the device or the
 * caller cannot have several out, and the caller writes with `block_request`.
 * A device can that takes requests and answers them later; a caller can that
 * may sleep.
 */
int block_writes_open(struct block_writes *set, block_device_t *device);

/**
 * Take a request for a write of `count` sectors at `lba`, at most the device's
 * `block_max_sectors`, and give in `*data` the buffer that the caller fills
 * before it sends the write (`block_writes_send`), which it does next.
 *
 * With no write out it sleeps for room in the pool of requests as
 * `block_request` does. With one out it does not: the room may be what an
 * answered write of the set still has, and two such callers would wait for
 * each other.
 *
 * @return the write's place; -EAGAIN when the set or the pool has no room, for
 *         the caller to end a write and ask again; -ENOMEM, with no write out,
 *         when the heap has no buffer of that length, for the caller to write
 *         with `block_request`, which asks for shorter ones; or -EIO, as
 *         `block_request` gives it.
 */
int block_writes_begin(struct block_writes *set, uint64_t lba, uint32_t count, uint8_t **data);

/**
 * Send the write at `place` with the request `flags` of `block_request_flags`,
 * and return without waiting for it: 0, or -EIO when the device refused it and
 * the place is free again.
 */
int block_writes_send(struct block_writes *set, int place, uint32_t flags);

/**
 * End one write that the disk has answered, or that was given up on past its
 * deadlines: its place, free again, with 0 or -errno in `*status`. The writes
 * end in the order the disk answers them. When none has been answered, sleep
 * for one with `wait` set. -1 with none out, or without `wait` with none
 * answered.
 */
int block_writes_end(struct block_writes *set, int wait, int *status);

#endif
