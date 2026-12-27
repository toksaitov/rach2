#ifndef _WRITEBACK_H_
#define _WRITEBACK_H_

#include "../lib/kint.h"
#include "../proc/work.h"

struct block_device;

/*
 * writeback: the flusher, a kernel thread that writes dirty data back to the
 * disks on Linux's policy (mm/page-writeback.c, fs/fs-writeback.c). Every
 * `dirty_writeback_centisecs` it writes back, without the disk's flush, what
 * has been dirty for `dirty_expire_centisecs` or longer: each file system's
 * own pending writes (`vfs_ops.writeback`), then the buffer cache's dirty
 * buffers (`bcache_writeback`). Once in each expiry period, before that,
 * it writes the pages of shared mappings and of the disk-backed window,
 * which keep no age, into their files; each file's mount keeps the tick
 * since which those stores may have been dirty (`vfs_writeback_aged`), and
 * a mount whose tick has expired is written whole in the same turn. When a
 * dirty mark leaves the buffer cache past its background threshold
 * (`bcache_dirty_level`), the thread is woken and writes the oldest buffers
 * back until the cache is under it again. A page of the disk-backed window
 * that goes dirty past the window's own background threshold
 * (`pc_dirty_level`) wakes it the same way, and it writes the window's dirty
 * pages back, a run at a time, until they are under it, with the disk's
 * flush after each run. The first dirty buffer of a clean cache wakes it
 * too, and while any buffer is dirty it wakes a 32nd of the expiry period
 * apart to read the cache's count of marks, which stands for the time a
 * buffer went dirty. Reclaim wakes it too when its batches meet nothing but
 * dirty buffers (`bcache_scan`), and it writes every one, whatever its age, as
 * Linux's flushers do for WB_REASON_VMSCAN.
 *
 * A volume on a loop device has a flusher of its own (`struct writeback_own`),
 * as each device has on Linux (`struct bdi_writeback`): its writes are writes
 * of a file, which wait for that file's volume and for memory, and one thread
 * for all would keep every other volume waiting behind them. The flusher asks
 * it for the same work at the same times, and reclaim asks it directly.
 *
 * Durability is the syncs': `fsync`, `fdatasync`, `sync`, `syncfs`, `msync`
 * with MS_SYNC, O_SYNC and O_DSYNC writes, an unmount and a shutdown write
 * what they promise and flush the disk's cache, whether or not the flusher
 * has written any of it. A stop of the machine loses at most what was
 * dirtied in the last expiry period and the interval after it, as on Linux,
 * and a 32nd of the period more, the spacing of the flusher's readings of
 * the cache's marks (writeback.c).
 */

/* /proc/sys/vm's dirty_expire_centisecs and dirty_writeback_centisecs, in
 * hundredths of a second, and dirtytime_expire_seconds, which Linux reads
 * for lazytime mounts and which nothing here does, since no mount keeps
 * times lazily. A writeback interval of 0 stops the periodic write-back,
 * and a negative one, which Linux keeps as unsigned, is that many
 * hundredths as an unsigned int; the background threshold still wakes the
 * thread. */
extern int dirty_expire_interval;
extern int dirty_writeback_interval;
extern int dirtytime_expire_interval;

/** Start the flusher; a failure to is logged and leaves the write-back to
 * eviction, to writers past the dirty limit and to the syncs. */
void writeback_init(void);

/** Wake the flusher for a look at the thresholds and the clock now, as
 * after a write of one of the settings. Does not sleep. */
void writeback_kick(void);

/** Have the next turn of the flusher of `dev`, a volume's device or NULL, which
 * this wakes, write the pages that shared mappings of its files stored into,
 * without waiting for their expiry, as Linux's reclaim wakes the flusher when
 * it meets dirty file pages (wakeup_flusher_threads, mm/vmscan.c). For reclaim;
 * any context but an interrupt, and it does not sleep. */
void writeback_kick_mapped(const struct block_device *dev);

/** The flusher of the volume on one device (`own` in block.h): two works, each
 * on a queue of its own. The write of a mapping's pages takes the file's lock,
 * which a writer may hold that waits for memory; Linux's flusher takes none for
 * them, and the buffers' write must not wait there. All of it but the queues
 * and `wanted` is under writeback.c's `own_lock`. */
struct writeback_own {
    struct work work;           /* the buffers' */
    struct work mapped;         /* that of the pages of shared mappings */
    struct workq *queue;        /* NULL until the first `writeback_own_start` */
    struct workq *mapped_queue; /* as `queue` */
    struct writeback_own *next; /* the list of all, which none leaves */
    /* What the next turn of `work` writes: what `vfs_writeback_by` takes, and
     * the oldest buffers down to the background threshold. */
    uint64_t before, since;
    int background;
    uint32_t wanted; /* the tick at which reclaim last asked for every buffer */
};

/** Make `own`, zeroed before its first start, ready for its device, with a
 * thread named `name` and one for the pages of mappings named `mapped`, which
 * stay: 0 or -ENOMEM, after which another start goes on. A start of one that is
 * ready does nothing. One start of an `own` at a time; process context, no lock
 * held. */
int writeback_own_start(struct writeback_own *own, const char *name, const char *mapped);

#endif
