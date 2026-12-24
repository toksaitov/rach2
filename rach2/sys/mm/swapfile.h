/*
 * swapfile.h: swapon(2) and swapoff(2), which add and take away the swap
 * areas of swap.h from a partition or a file, and the rows of /proc/swaps.
 */

#ifndef RACH2_MM_SWAPFILE_H
#define RACH2_MM_SWAPFILE_H

#include "../lib/kint.h"

/* The flags of swapon(2), as Linux's <linux/swap.h> numbers them. */
#define SWAP_FLAG_PREFER        0x8000
#define SWAP_FLAG_PRIO_MASK     0x7fff
#define SWAP_FLAG_DISCARD       0x10000
#define SWAP_FLAG_DISCARD_ONCE  0x20000
#define SWAP_FLAG_DISCARD_PAGES 0x40000

/* The longest name /proc/swaps shows for an area. */
#define SWAP_PATH_MAX 256

/** A row of /proc/swaps. */
struct swap_row {
    char path[SWAP_PATH_MAX]; /* as swapon was given it */
    int partition;            /* 1 for a block device, 0 for a file */
    uint64_t size_kib;        /* the slots swap may use, header and bad pages left out */
    uint64_t used_kib;
    int prio;
};

/**
 * Add the swap area of Linux's format at `path`, a block device or a
 * regular file on a file system that maps its blocks, with the flags of
 * swapon(2). The discard flags are accepted and do nothing. 0 or a
 * negative errno: -EINVAL for a bad header, another kind of file or a file
 * with holes, -EBUSY for an area already on or a claimed partition, -EPERM
 * once every area is in use, -ETXTBSY for a file open for writing.
 * Process context; sleeps, and needs no big lock.
 */
int swap_on(const char *path, int flags);

/**
 * Take the swap area at `path` away, reading every page it holds back into
 * memory first. 0, -EINVAL when `path` is no area, -ENOMEM when the commit
 * policy refuses the area's pages before any is read, as Linux's does, or
 * memory has no room for them, -EINTR on a signal, or -EIO when a page
 * cannot be read; on an error the area stays on and takes pages again, the
 * pages read back staying in memory. Process context; sleeps. Needs no big
 * lock, which it holds only to find the area.
 */
int swap_off(const char *path);

/**
 * Fill `row` for the area in slot `i` of 0 to SWAP_AREAS - 1. 1 when the
 * slot holds an area, 0 when it is empty. Waits for no swapon or swapoff.
 */
int swap_area_row(int i, struct swap_row *row);

#endif
