/*
 * refused.h: what FAT32, exFAT and KRFFS do when the disk refuses a write of a
 * file's data: the call that wrote it fails, the file has the error, and the
 * volume goes on.
 *
 * The cache sets such data aside (`bcache_refusals`). These types write a
 * file's data and wait for it before a cluster, a size or a length counts it,
 * so the call that finds its data refused leaves that undone, and no name on
 * the volume leads to a block that has another file's old bytes. A block that
 * was the file's before keeps its older bytes, as on Linux. So the data can be
 * given up at once.
 */
#ifndef REFUSED_H
#define REFUSED_H

#include "../lib/kint.h"

struct bbuf;
struct block_device;

/** Say that the bytes [`at`, `at` + `len`) of the held buffer `b`, just stored
 * or about to be, are the volume's own and no file's data, with the rest of the
 * sectors they are in: a write of them that the disk refuses is the volume's
 * failure. */
void refused_none(struct bbuf *b, uint32_t at, uint32_t len);

/** Mark for writeback, for `owner` (`bcache_dirty_part`), what the held buffer
 * `b` has of the cluster of `bytes` bytes at byte `from` of the device, some of
 * which has just been stored, as data of `file`, a number of the type's own
 * that is not 0. */
void refused_dirty(struct bbuf *b, uint64_t from, uint32_t bytes, uint32_t file, uint32_t owner);

/** Have a write of a file's data that `dev`, just mounted writable, refuses
 * cost that file alone: a type marks each store with whose data it is
 * (`refused_dirty`), or that it is none (`refused_none`), and settles after
 * each sync (`refused_settle`). */
void refused_begin(struct block_device *dev);

/** End what `refused_begin` began, or nothing, at the unmount. */
void refused_end(struct block_device *dev);

/**
 * Give up the data of files that `dev` has refused so far, after a sync and
 * under the lock that every change of the volume holds. `tell` is called with
 * `arg` for each file but `mine`, by the number its data was marked with, and
 * may sleep. 1 when data of `mine`, unless it is 0, was among it, which the
 * caller then tells, or 0.
 */
int refused_settle(struct block_device *dev, uint32_t mine, void (*tell)(void *arg, uint32_t file),
                   void *arg);

#endif
