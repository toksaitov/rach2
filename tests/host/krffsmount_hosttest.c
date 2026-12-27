/*
 * krffsmount_hosttest.c: the mounted KRFFS volume, rach2/sys/fs/krffsmount.c
 * over rach2/sys/fs/krffs.c, with the descriptor table of fd.c: the one record
 * of a node somebody holds, a read beside moves of its file, a directory
 * removed while it is held, O_PATH, the end of a removed file's watches,
 * writeback errors, the order of the clean flag, and the error a failed
 * creation returns, a directory whose identifier another directory has among
 * them, an fsync that writes one file, and a file's data that the disk refuses.
 *
 * host-deps: tests/host/compat/tick_none.c
 * host-deps: tests/host/compat/fown_none.c
 * host-deps: tests/host/compat/socket_none.c
 * host-deps: tests/host/compat/vfs_name_none.c
 * host-deps: rach2/sys/fs/fd.c rach2/sys/fs/lock.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/walkseq_host.c
 * host-deps: rach2/sys/fs/sleeplock.c tests/host/compat/spin_none.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 *
 * `vfs_ns_lock` runs the operation queued in `waiting` before it gives the
 * caller the lock, as another process would run while the caller slept, and
 * `bcache_get` the one in `copying` at the first block asked for without the
 * lock of the headers, as another would while a read copies its bytes.
 * `cached`, `device` and `medium` model the buffer cache, the device's write
 * cache and the bytes that survive a power loss, and `marked` and `refused`
 * whose data each sector of the cache is and which of it the device refused.
 *
 * The fixture tests/host/fixtures/krffs_open.c includes this file with
 * `KRFFS_OPEN_TEST` defined, which leaves out the lock, close and wait
 * functions that macro guards.
 */
/* A bound on the repair's index that the many-names row passes with a
   volume that fits the fixture, which the repair then searches in passes. */
#define KRFFS_REPAIR_NAMES 8u
#include "fs/krffs.c"
#include "fs/krffsmount.c"
#include "fs/refused.c"

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);
extern void exit(int status);

#define IMAGE_BYTES  65536u
#define IMAGE_BLOCKS (IMAGE_BYTES / BCACHE_BLOCK_BYTES)

static unsigned char cached[IMAGE_BYTES], device[IMAGE_BYTES], medium[IMAGE_BYTES];
static struct bbuf buffers[IMAGE_BLOCKS];
/* By sector: the number of the file whose data it is, as the driver said, or 0;
   and that number while the device has refused the data. `refusals_on` says
   that the driver asked for such a loss to be the file's alone. */
static uint32_t marked[IMAGE_BLOCKS][BCACHE_BLOCK_SECTORS];
static uint32_t refused[IMAGE_BLOCKS][BCACHE_BLOCK_SECTORS];
static int refusals_on;
/* The device refuses each sector that has this byte alone, unless it is 0, and
   each from `refuse_from` up to `refuse_to`, and counts them. */
static char refuse_byte;
static uint32_t refuse_from, refuse_to;
static int refused_sectors;
static struct vfs_mount mount;
static block_device_t disk;
static fd_table_t table;
static struct open_file *descs[3];
static void (*waiting)(void);
static void (*copying)(void);
/* The faults a row sets: `sync_error` and `flush_error` fail every sync or
   flush, `fail_flush_at` the flush of that count, and `fail_after_move` the
   first sync after the moved file's old node is free, counted in
   `syncs_after_free`. `flush_hook` runs at every flush. */
static int failures, depth, sync_error, flush_error, sync_calls, flush_calls;
static int check_clean_order, clean_writes, reuse_fd, truncating;
static int fail_after_move, syncs_after_free, fail_flush_at;
static int refuse_block = -1;
static int reclaim_error, recovery_active;
static int refuse_skip; /* matching gets before the one to fail */
/* Blocks copied from the cache to the device cache, by any of the syncs. */
static int block_writes;
static void (*flush_hook)(void);
static struct krffs_inode *close_at_unlink;
static uint64_t original; /* where the moved or removed file was at first */
/* The number of the file a row watches, or 0, and how often the watch took
   another, heard of a change of the file's links, and ended. */
static uint64_t watch_on;
/* The number of the file whose lost write was told last, or 0, moved with the
   file; how many were told; and how many were of a file nobody has. */
static uint64_t lost_file;
static int files_lost, nobody_lost;
static int watch_moves, watch_links, watch_ends;
static char payload[8192];
struct percpu cpu_table[NR_CPUS];

/** Count and print a failed row. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("krffsmount-hosttest: fail: %s\n", what);
        failures++;
    }
}

/* Set to have `kmalloc`, or the next `kzalloc`, refuse, as a kernel short of
 * memory does. */
static int kmalloc_refuses, kzalloc_refuses;

/** Allocate zeroed host storage, or NULL once for `kzalloc_refuses`. */
void *kzalloc(size_t size)
{
    if (kzalloc_refuses) {
        kzalloc_refuses = 0;
        return NULL;
    }
    return calloc(1, size);
}

/** Allocate host storage, zeroed as `kzalloc` does, or NULL while
 * `kmalloc_refuses`. */
void *kmalloc(size_t size)
{
    return kmalloc_refuses ? NULL : kzalloc(size);
}

/** Free a host allocation. */
void kfree(void *ptr)
{
    free(ptr);
}

/** Ignore diagnostics from the core. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** Ignore the core's debug listing. */
void console_printf(const char *format, ...)
{
    (void)format;
}

static int64_t clock_seconds = 1000;
static int64_t clock_nanoseconds;

/** Report the time set by the row. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = clock_seconds;
    *nanoseconds = clock_nanoseconds;
}

#ifndef KRFFS_OPEN_TEST
/** Run the operation queued in `waiting`, once, then take the lock. */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    void (*run)(void) = waiting;

    waiting = NULL;
    if (run) {
        run();
    }
    sleep_lock_take(&mnt->ns);
    depth++;
}

/** Require balanced mount locking. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    check(depth > 0, "balanced mount lock");
    depth--;
    sleep_lock_give(&mnt->ns);
}

/** The shutdown's take, which no row makes: the lock, kept. */
int vfs_ns_keep_until(struct vfs_mount *mnt, uint64_t until)
{
    (void)until;
    vfs_ns_lock(mnt);
    return 0;
}

#endif

/** The shutdown's entry of the boot root, which no row makes. */
int vfs_enter_sync(struct vfs_mount *mnt, struct vfs_ending *end)
{
    (void)mnt;
    (void)end;
    return 0;
}

/** The shutdown's wait for an unmount, which no row makes. */
int vfs_unmounts_wait(uint64_t deadline)
{
    (void)deadline;
    return 0;
}

/** The boot root's page cache, which no row has: nothing to write. */
int pc_sync_wait(void)
{
    check(0, "unexpected sync of the page cache");
    return 0;
}

/** The same. */
uint32_t pc_balance_dirty(void)
{
    check(0, "unexpected write to the page cache");
    return 0;
}

/** The same. */
void pc_on_failure(void (*failed)(int rc))
{
    (void)failed;
}

/* The write-back errors recorded, and the last. */
static int errors_kept, error_kept;

/** Count the error `err`, recorded for the syncs of `mnt` to report. */
void vfs_wb_err_set(struct vfs_mount *mnt, int err)
{
    (void)mnt;
    errors_kept++;
    error_kept = err;
}

/* How many times the volume reported a halt. */
static int halts;

/** The flags of a mount in one step (vfs.c), on one thread here. */
void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags)
{
    m->flags = (m->flags & ~mask) | (flags & mask);
}

/** Make the mount read-only for a fault and count it, as the VFS does.
 * Returns whether it was writable. */
int vfs_mount_stop(struct vfs_mount *base, int error)
{
    int wrote = !(base->flags & VFS_MS_RDONLY);

    base->flags |= VFS_MS_RDONLY;
    base->stops++;
    if (!base->write_error) {
        base->write_error = error;
    }
    return wrote;
}

/** Turn the halted mount read-only, as vfs.c turns it and its binds. */
void vfs_mount_halted(struct vfs_mount *base)
{
    halts++;
    base->flags |= VFS_MS_RDONLY;
}

/** Not reached: no description here has a detached tree of mounts. */
void vfs_tree_closed(struct mntns *ns)
{
    (void)ns;
}

#ifndef KRFFS_OPEN_TEST
/** Take a mount hold for a caller: none is counted here. */
void vfs_desc_open(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Release the open and the hold of the node at the description's last
 * close. */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    kv_release(mnt, handle);
    kv_put(mnt, node);
}

#endif

/** Initialize a queue that these rows never wait on. */
void wait_queue_init(wait_queue_t *wq)
{
    wq->head = NULL;
}

#ifndef KRFFS_OPEN_TEST
/** No row waits on a descriptor's queue. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

#endif

/** Ignore unused descriptor wakeups. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** Count a failed row, since no row waits for a lock, and return -1. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    check(0, "unexpected lock wait");
    return -1;
}

#ifndef KRFFS_OPEN_TEST
/** End the run: the test's one thread waits for a lock or a description that
 * it holds itself, which nothing can end. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    printf("krffsmount-hosttest: fail: a wait that nothing can end\n");
    exit(1);
}

/** The same. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *wchan)
{
    (void)wchan;
    return wq_wait_event_nointr(wq, cond, arg);
}

/** A broken rule of a sleeping lock ends the run. */
void k_panic(const char *message)
{
    printf("krffsmount-hosttest: panic: %s\n", message);
    exit(1);
}

/** The clock of the sleeping locks, which stands: no hold is timed. */
uint32_t timer_now_us(void)
{
    return 0;
}

/** The cycle counter, which stands too. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** A cycle is a microsecond here. */
uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

/** The one processor agrees with itself. */
int timer_cycles_agree(void)
{
    return 1;
}

#endif

/** Return one model cache block, after the operation queued in `copying` when
 * the caller has not the lock of the volume's headers. */
struct bbuf *bcache_get(block_device_t *dev, uint64_t blk)
{
    void (*run)(void) = copying;

    if (run && vol_of(&mount)->ring.state == SLEEP_LOCK_FREE) {
        copying = NULL;
        run();
    }
    check(dev == &disk && blk < IMAGE_BLOCKS, "cache block in volume");
    if (reclaim_error && --reclaim_error == 0) {
        dev->flags |= BLOCK_WRITE_FAILED;
        if (recovery_active) {
            dev->flags |= BLOCK_WRITES_HALTED;
        }
    }
    if (refuse_block >= 0 && blk == (uint64_t)refuse_block && refuse_skip-- == 0) {
        refuse_skip = 0;
        refuse_block = -1;
        return NULL;
    }
    return blk < IMAGE_BLOCKS ? &buffers[blk] : NULL;
}

/** Complete a pending last close when its name leaves the cache. */
void bcache_release(struct bbuf *b)
{
    (void)b;
    if (close_at_unlink && !cached[close_at_unlink->offset + KRFFS_FIELD_NAME]) {
        struct krffs_inode *n = close_at_unlink;

        close_at_unlink = NULL;
        kv_release(&mount, n);
    }
}

/** Record a pending cache write of the volume's own bytes; a tag the block has
 * stays, and no sector of it is a file's data any more. */
void bcache_dirty(struct bbuf *b)
{
    k_memset(marked[(b->data - cached) / BCACHE_BLOCK_BYTES], 0, sizeof(marked[0]));
    b->dirty = 1;
}

/** Say whose data the whole sectors from `at` on of a block are. */
void bcache_data(struct bbuf *b, uint32_t at, uint32_t len, uint32_t file, int fresh)
{
    uint32_t *of = marked[(b->data - cached) / BCACHE_BLOCK_BYTES];
    uint32_t i;

    check(len != 0 && (at | len) % BLOCK_SECTOR_SIZE == 0 && at + len <= b->bytes && !fresh,
          "marked data is whole sectors of its block");
    for (i = at / BLOCK_SECTOR_SIZE; i < (at + len) / BLOCK_SECTOR_SIZE; i++) {
        of[i] = file;
    }
}

/** Not reached: a KRFFS volume marks a block for its file (`volume_store`). */
void bcache_dirty_part(struct bbuf *b, uint32_t at, uint32_t len, uint64_t owner)
{
    (void)b;
    (void)at;
    (void)len;
    (void)owner;
    check(0, "unexpected mark of a part of a block");
}

/** Have a refused write of a file's data be that file's loss, or no longer. */
int bcache_refusals(block_device_t *dev, int (*refusal)(void *arg),
                    int (*names)(void *arg, uint64_t blk, int level, uint8_t *data), void *arg)
{
    check(dev == &disk && !names && !arg, "the refusals of the volume's device");
    refusals_on = refusal != NULL;
    return 0;
}

/** How many sectors have refused data. */
uint32_t bcache_refused(const block_device_t *dev, uint64_t *upto)
{
    uint32_t i, n = 0;

    (void)dev;
    for (i = 0; i < IMAGE_BLOCKS * BCACHE_BLOCK_SECTORS; i++) {
        n += refused[i / BCACHE_BLOCK_SECTORS][i % BCACHE_BLOCK_SECTORS] != 0;
    }
    *upto = 0;
    return n;
}

/** The next file above `after` with refused data, or 0. */
uint32_t bcache_refused_file(block_device_t *dev, uint32_t after)
{
    uint32_t i, best = 0;

    (void)dev;
    for (i = 0; i < IMAGE_BLOCKS * BCACHE_BLOCK_SECTORS; i++) {
        uint32_t file = refused[i / BCACHE_BLOCK_SECTORS][i % BCACHE_BLOCK_SECTORS];

        if (file > after && (best == 0 || file < best)) {
            best = file;
        }
    }
    return best;
}

/** Give up the refused data of `file`. */
void bcache_refused_end(block_device_t *dev, uint32_t file, uint64_t upto)
{
    uint32_t i;

    (void)dev;
    (void)upto;
    for (i = 0; i < IMAGE_BLOCKS * BCACHE_BLOCK_SECTORS; i++) {
        uint32_t *of = &refused[i / BCACHE_BLOCK_SECTORS][i % BCACHE_BLOCK_SECTORS];

        *of = *of == file ? 0 : *of;
    }
}

/** Record a pending cache write of a block of `owner` alone. */
void bcache_dirty_owned(struct bbuf *b, uint64_t owner)
{
    b->dirty = 1;
    b->owner = owner;
}

/** Whether the device refuses the sector `lba` with the bytes at `data`. */
static int refuse_sector(uint32_t lba, const unsigned char *data)
{
    uint32_t i = 0;
    int hit = lba >= refuse_from && lba < refuse_to;

    while (refuse_byte && i < BLOCK_SECTOR_SIZE && data[i] == (unsigned char)refuse_byte) {
        i++;
    }
    hit = hit || i == BLOCK_SECTOR_SIZE;
    refused_sectors += hit;
    return hit;
}

/** Copy block `i` to the device cache, clear its mark and tag, and count it in
 * `block_writes`. A sector the device refuses is that file's loss whose data it
 * is, and with none the volume's failure: -EIO with the block still dirty. */
static int write_block(unsigned i)
{
    uint32_t s;
    int rc = 0;

    for (s = 0; s < BCACHE_BLOCK_SECTORS; s++) {
        uint32_t at = i * BCACHE_BLOCK_BYTES + s * BLOCK_SECTOR_SIZE;

        if (!refuse_sector(at / BLOCK_SECTOR_SIZE, cached + at)) {
            k_memcpy(device + at, cached + at, BLOCK_SECTOR_SIZE);
        } else if (refusals_on && marked[i][s]) {
            refused[i][s] = marked[i][s];
        } else {
            disk.flags |= BLOCK_WRITE_FAILED;
            rc = -EIO;
        }
    }
    if (rc != 0) {
        return rc;
    }
    buffers[i].dirty = 0;
    buffers[i].owner = 0;
    block_writes++;
    return 0;
}

/** Write the dirty blocks tagged `owner`, or every dirty block for 0, with
 * no flush; -EIO with nothing written under `sync_error`. */
int bcache_sync_owned(block_device_t *dev, uint64_t owner)
{
    unsigned i;

    check(dev == &disk, "owned sync of the volume's device");
    if (sync_error) {
        return -EIO;
    }
    for (i = 0; i < IMAGE_BLOCKS; i++) {
        if (buffers[i].dirty && (owner == 0 || buffers[i].owner == owner) && write_block(i) != 0) {
            return -EIO;
        }
    }
    return 0;
}

/** Write block `blk` if it is dirty, whatever its tag, with no flush; -EIO
 * under `sync_error`. */
int bcache_sync_block(block_device_t *dev, uint64_t blk)
{
    check(dev == &disk && blk < IMAGE_BLOCKS, "block sync in volume");
    if (sync_error) {
        return -EIO;
    }
    return blk < IMAGE_BLOCKS && buffers[blk].dirty ? write_block((unsigned)blk) : 0;
}

/* Set by `bcache_halt_writes`: the cache writes none of the device's blocks. */
static int writes_halted;

/** The core halted the volume: no sync writes a block after this. */
void bcache_halt_writes(block_device_t *dev)
{
    dev->flags |= BLOCK_WRITES_HALTED;
    writes_halted = 1;
}

/** Mark the interval in which a failed cache victim stops the device. */
void bcache_recovering(block_device_t *dev, int active)
{
    check(dev == &disk, "set recovery on the claimed device");
    recovery_active = active;
}

/**
 * Copy the dirty blocks to the device cache. Fails with -EIO, keeping the
 * blocks dirty, after a halt (`writes_halted`), under `sync_error` or at the
 * fault `fail_after_move` sets.
 * With `check_clean_order`, a write of block 0 with the dirty flag clear
 * requires the earlier data on the medium, and is counted in
 * `clean_writes`.
 */
int bcache_sync_unflushed(block_device_t *dev)
{
    unsigned i;

    (void)dev;
    sync_calls++;
    if (writes_halted || (dev->flags & BLOCK_WRITES_HALTED)) {
        return -EIO;
    }
    if (fail_after_move && ((krffs_node_t *)(cached + original))->type == KRFFS_FREE_NODE &&
        ++syncs_after_free == 1) {
        fail_after_move = 0;
        return -EIO;
    }
    if (sync_error) {
        return -EIO;
    }
    for (i = 0; i < IMAGE_BLOCKS; i++) {
        if (buffers[i].dirty) {
            if (check_clean_order && i == 0 &&
                !(((krffs_node_t *)cached)->mode & KRFFS_MODE_DIRTY)) {
                check(medium[IMAGE_BYTES - 1] == 0x5a,
                      "earlier data reaches medium before clean flag");
                clean_writes++;
            }
            if (write_block(i) != 0) {
                return -EIO;
            }
        }
    }
    return 0;
}

/** A durable cache sync also flushes a write-through device on error. */
int bcache_sync(block_device_t *dev)
{
    int rc = bcache_sync_unflushed(dev);

    if (dev->flags & BLOCK_WRITE_THROUGH) {
        int flushed = bcache_flush(dev);

        return rc ? rc : flushed;
    }
    return rc;
}

/**
 * Run `flush_hook`, then copy the device cache to the medium; or, under
 * `flush_error` or at flush `fail_flush_at`, fail with -EIO and copy
 * nothing.
 */
int block_flush(block_device_t *dev)
{
    (void)dev;
    flush_calls++;
    if (flush_hook) {
        flush_hook();
    }
    if (flush_error || flush_calls == fail_flush_at) {
        return -EIO;
    }
    k_memcpy(medium, device, sizeof(medium));
    return 0;
}

/** The cache's flush, which records a failure against the mounts: here the
 * device's flush alone, since no row reads the record. */
int bcache_flush(block_device_t *dev)
{
    return block_flush(dev);
}

/** Discard a refused constructor's buffers without issuing device I/O. */
int bcache_drop(block_device_t *dev)
{
    unsigned i;
    int dirty = 0;

    check(dev == &disk, "discard the constructor's own device");
    for (i = 0; i < IMAGE_BLOCKS; i++) {
        dirty += buffers[i].dirty;
        buffers[i].dirty = 0;
        buffers[i].owner = 0;
    }
    k_memcpy(cached, device, sizeof(cached));
    writes_halted = 0;
    dev->flags &= ~(BLOCK_WRITE_FAILED | BLOCK_WRITES_HALTED);
    return dirty;
}

/**
 * Format a 64 KiB volume of a root and one free node, mount it through the
 * block backend of krffsmount.c, make a descriptor table, and clear the
 * faults and the counts.
 */
static void setup_on_phase(uint32_t phase)
{
    krffs_node_t *root = (krffs_node_t *)cached;
    krffs_node_t *space = (krffs_node_t *)(cached + sizeof(*root));
    unsigned i;

    k_memset(cached, 0, sizeof(cached));
    k_memset(&mount, 0, sizeof(mount));
    k_memset(&disk, 0, sizeof(disk));
    k_memset(buffers, 0, sizeof(buffers));
    k_memset(marked, 0, sizeof(marked));
    k_memset(refused, 0, sizeof(refused));
    refusals_on = refused_sectors = 0;
    refuse_byte = 0;
    refuse_from = refuse_to = 0;
    lost_file = 0;
    files_lost = nobody_lost = 0;
    depth = sync_error = flush_error = check_clean_order = clean_writes = 0;
    writes_halted = 0;
    waiting = copying = NULL;
    flush_hook = NULL;
    fail_flush_at = 0;
    refuse_block = -1;
    refuse_skip = 0;
    fail_after_move = syncs_after_free = block_writes = 0;
    root->magic = space->magic = KRFFS_FILE_SYSTEM_MAGIC;
    root->type = KRFFS_ROOT_NODE;
    root->mode = 0755;
    root->size = sizeof(*root);
    root->previous_node_size = IMAGE_BYTES - sizeof(*root);
    space->type = KRFFS_FREE_NODE;
    space->size = IMAGE_BYTES - sizeof(*root);
    space->previous_node_size = sizeof(*root);
    for (i = 0; i < IMAGE_BLOCKS; i++) {
        buffers[i].blk = i;
        buffers[i].data = cached + i * BCACHE_BLOCK_BYTES;
        buffers[i].bytes = BCACHE_BLOCK_BYTES;
    }
    k_memcpy(device, cached, sizeof(device));
    k_memcpy(medium, cached, sizeof(medium));
    disk.sector_size = BLOCK_SECTOR_SIZE;
    disk.sector_phase = phase;
    disk.sector_count = IMAGE_BYTES / BLOCK_SECTOR_SIZE;
    mount.type = &vfs_krffs_volume_type;
    sleep_lock_init(&mount.ns, NULL, SLEEP_LOCK_NS);
    check(krffs_volume_mount(&mount, &disk, 0, NULL) == 0, "mount fixture");
    check(fd_table_init(&table) == 0, "descriptor table");
    sync_calls = flush_calls = 0;
}

/** Set up an unshifted disk fixture. */
static void setup(void)
{
    setup_on_phase(0);
}

/** Whether the root directory alone has a record: the last hold of any other
 * node freed its own. */
static int records_gone(void)
{
    const struct krffs_inode *n = vol_of(&mount)->nodes;

    return n == mount.root && !n->next && n->refs == 1;
}

/** Close every description and release the mount. */
static void teardown(void)
{
    int i;

    for (i = 0; i < table.cap; i++) {
        if (fd_slot(&table, i)->ofd) {
            fd_free(&table, i);
        }
    }
    fd_table_free(&table);
    check(records_gone(), "the last holds free the records");
    check(depth == 0, "all mount locks released");
    kv_unmount(&mount);
}

/** Where the node of the record `node` is now. */
static uint64_t place_of(const void *node)
{
    return ((const struct krffs_inode *)node)->offset;
}

/** Create a fixture file, which nobody holds: its place. */
static uint64_t create(const char *name)
{
    uint64_t at = KRFFS_NO_NODE;
    void *node;

    vfs_ns_lock(&mount);
    check(kv_create(&mount, mount.root, name, 0644, &node) == 0, "create fixture file");
    at = place_of(node);
    kv_put(&mount, node);
    vfs_ns_unlock(&mount);
    return at;
}

/** The node of `name` in the volume's root, held. */
static void *look_up(const char *name)
{
    void *node = NULL;

    check(kv_lookup(&mount, mount.root, name, &node) == 0, "look up a fixture name");
    return node;
}

/** Open a description of `name` in the volume's root, "." for the root. */
static int open_name(const char *name)
{
    int fd = fd_alloc(&table);
    struct open_file *ofd;

    check(fd >= 0, "allocate fixture description");
    ofd = fd_slot(&table, fd)->ofd;
    ofd->vmnt = &mount;
    ofd->vnode = look_up(name);
    check(kv_open(&mount, ofd->vnode, 2, &ofd->fhandle) == 0, "open fixture node");
    return fd;
}

/** Open `name` in the volume's root with no description: the handle, for
 * `kv_release`. */
static void *open_handle(const char *name)
{
    void *node = look_up(name);
    void *handle = NULL;

    check(kv_open(&mount, node, 2, &handle) == 0, "open a fixture handle");
    kv_put(&mount, node);
    return handle;
}

/** Create a fixture file and open it. */
static int open_new(const char *name)
{
    create(name);
    return open_name(name);
}

/** Remove `name` from the volume's root under the mount's lock, as
 * `do_unlink` calls the type. */
static int unlink_name(const char *name)
{
    int rc;

    vfs_ns_lock(&mount);
    rc = kv_unlink(&mount, mount.root, name);
    vfs_ns_unlock(&mount);
    return rc;
}

/**
 * Write 4096 bytes to the target, which moves it from its first place, A, to a
 * new one, B; create a file that takes place A and open it; and create a file
 * after the target, so that it cannot grow in place again.
 */
static void first_move(void)
{
    k_memset(payload, 'B', 4096);
    check(kv_write(&mount, descs[0]->fhandle, payload, 4096, 0) == 4096, "first relocation");
    check(place_of(descs[0]->vnode) != original, "first relocation changes the place");
    check(create("reuse") == original, "the old place is another file's");
    reuse_fd = open_name("reuse");
    check(kv_write(&mount, fd_slot(&table, reuse_fd)->ofd->fhandle, "R", 1, 0) == 1,
          "write the file at the old place");
    create("block-b");
}

/**
 * Queue `first_move` to run when this call takes the lock, then write 8192
 * bytes or, with `truncating`, truncate to 8192, through the second
 * description: the file is at place B by the time the call has the lock.
 */
static void second_move(void)
{
    int rc;

    waiting = first_move;
    if (truncating) {
        rc = kv_truncate(&mount, descs[1]->fhandle, sizeof(payload), 1);
        check(rc == 0, "waiting truncation succeeds");
    } else {
        k_memset(payload, 'C', sizeof(payload));
        rc = kv_write(&mount, descs[1]->fhandle, payload, sizeof(payload), 0);
        check(rc == (int)sizeof(payload), "waiting write succeeds");
    }
}

/**
 * Check that a file keeps its one record through two moves while another file
 * takes its first place. A read through the third description has the file's
 * place and goes to copy its byte when `second_move` and `first_move` run, so
 * that the byte at that place is the other file's: it must read again at the
 * file's new place. The length is the second move's, and the file at the old
 * place keeps its own bytes. With `truncate`, the second move is a truncate.
 */
static void relocation(int truncate)
{
    struct vfs_stat st;
    char byte = 0;
    void *current;
    int i;

    setup();
    original = create("target");
    for (i = 0; i < 3; i++) {
        descs[i] = fd_slot(&table, open_name("target"))->ofd;
    }
    check(kv_write(&mount, descs[0]->fhandle, "A", 1, 0) == 1, "seed target");
    create("block-a");
    truncating = truncate;
    copying = second_move;
    check(kv_read(&mount, descs[2]->fhandle, &byte, 1, 0) == 1 && byte == 'B' && !copying,
          "a read whose file moved while it copied reads the file where it is now");
    check(kv_read(&mount, descs[2]->fhandle, &byte, 1, 0) == 1 && byte == 'B',
          "an open handle serves later calls after two moves");
    current = look_up("target");
    for (i = 0; i < 3; i++) {
        check(descs[i]->vnode == current && descs[i]->fhandle == current,
              "a lookup finds the record that every description has");
    }
    check(kv_getattr(&mount, current, &st) == 0 && st.size == sizeof(payload) &&
              place_of(current) != original,
          "second relocation updates target length");
    kv_put(&mount, current);
    check(kv_read(&mount, fd_slot(&table, reuse_fd)->ofd->fhandle, &byte, 1, 0) == 1 && byte == 'R',
          "the file at the old place keeps its own bytes");
    teardown();
}

/**
 * A listing whose last entry was removed, and its room given to another file,
 * goes on with the names after it and gives none twice: the place it stopped
 * at is no node's any more, but bytes of that file.
 */
static void listing_after_removal(void)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    void *handle;
    int fd;

    setup();
    create("a");
    create("b");
    create("c");
    fd = open_name(".");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    check(kv_readdir(&mount, handle, &cursor, &ent) == 1 && ent.name[0] == 'a' &&
              kv_readdir(&mount, handle, &cursor, &ent) == 1 && ent.name[0] == 'b',
          "listing row: the first two names");
    check(unlink_name("b") == 0 && unlink_name("a") == 0, "listing row: remove both");
    fd = open_new("x");
    k_memset(payload, 'x', sizeof(payload));
    check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, payload, sizeof(krffs_node_t), 0) ==
                  (int)sizeof(krffs_node_t) &&
              place_of(fd_slot(&table, fd)->ofd->vnode) + sizeof(krffs_node_t) == cursor - 1,
          "listing row: another file's bytes are where b was");
    check(kv_readdir(&mount, handle, &cursor, &ent) == 1 && ent.name[0] == 'c' &&
              kv_readdir(&mount, handle, &cursor, &ent) == 0,
          "a listing goes on after the names removed under it");
    teardown();
}

/** Watch the file at `at`, from no event on. */
static void watch(uint64_t at)
{
    watch_on = at + 1;
    watch_moves = watch_links = watch_ends = 0;
}

/** Make the directory `name` in `dir`, under the mount's lock: the node, held.
 */
static void *make_dir(void *dir, const char *name)
{
    void *node = NULL;

    vfs_ns_lock(&mount);
    check(kv_mkdir(&mount, dir, name, 0755) == 0 && kv_lookup(&mount, dir, name, &node) == 0,
          "make a fixture directory");
    vfs_ns_unlock(&mount);
    return node;
}

/** Remove the directory `name` of `dir` under the mount's lock, as `do_rmdir`
 * calls the type. */
static int remove_in(void *dir, const char *name)
{
    int rc;

    vfs_ns_lock(&mount);
    rc = kv_rmdir(&mount, dir, name);
    vfs_ns_unlock(&mount);
    return rc;
}

/** Whether `..` of `dir` is `up`. */
static int is_above(void *dir, const void *up)
{
    void *node = NULL;
    int rc = kv_lookup(&mount, dir, "..", &node);

    if (rc == 0) {
        kv_put(&mount, node);
    }
    return rc == 0 && node == up;
}

/** Whether nothing is found, listed or made in the removed directory `dir`. */
static int is_empty(void *dir)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    void *node;
    int none;

    vfs_ns_lock(&mount);
    none = kv_lookup(&mount, dir, "x", &node) == -ENOENT &&
           kv_create(&mount, dir, "x", 0644, &node) == -ENOENT &&
           kv_mkdir(&mount, dir, "x", 0755) == -ENOENT && kv_rmdir(&mount, dir, "x") == -ENOENT &&
           kv_unlink(&mount, dir, "x") == -ENOENT &&
           kv_rename(&mount, mount.root, "after", dir, "x") == -ENOENT;
    vfs_ns_unlock(&mount);
    return none && kv_readdir(&mount, dir, &cursor, &ent) == -ENOENT && kv_dir_removed(dir);
}

/**
 * A directory that somebody holds loses its name at its rmdir and keeps its
 * node, with no link, which takes new attributes. It has `.` and `..`, and
 * nothing is found or made in it. Another of its name, which has the same
 * identifier, is another directory, and the names in that one are not in the
 * first. The last put frees the node and ends the watches.
 */
static void removed_while_held(void)
{
    struct vfs_stat st;
    void *dir, *again, *node;
    uint64_t at;

    setup();
    dir = make_dir(mount.root, "d");
    at = place_of(dir);
    create("after");
    watch(at);
    check(remove_in(mount.root, "d") == 0, "an rmdir of a directory somebody holds removes it");
    check(remove_in(mount.root, "d") == -ENOENT, "and its name");
    check(kv_getattr(&mount, dir, &st) == 0 && st.nlink == 0 && st.ino == at + 1 &&
              (st.mode & 0170000) == KRFFS_S_IFDIR,
          "a removed directory has its number and no link");
    check(is_above(dir, mount.root) && is_empty(dir), "it has a .. and no name");
    st.mode = 0700;
    check(kv_setattr(&mount, dir, VFS_SET_MODE, &st) == 0 && kv_getattr(&mount, dir, &st) == 0 &&
              (st.mode & 07777) == 0700,
          "it takes a mode");
    check(kv_lookup(&mount, dir, ".", &node) == 0 && node == dir, "its . is itself");
    kv_put(&mount, node);

    again = make_dir(mount.root, "d");
    check(again != dir && place_of(again) != at, "another of its name is another directory");
    vfs_ns_lock(&mount);
    check(kv_create(&mount, again, "x", 0644, &node) == 0, "a file is made in that one");
    kv_put(&mount, node);
    vfs_ns_unlock(&mount);
    check(is_empty(dir), "which the removed one does not have");
    check(remove_in(mount.root, "d") == -ENOTEMPTY, "and which keeps that one");
    kv_put(&mount, again);
    check(watch_ends == 0, "the watches of a removed directory stay while it is held");
    kv_put(&mount, dir);
    check(watch_ends == 1, "and end with the last put");
    check(create("next") == at, "which frees its node");
    watch_on = 0;
    teardown();
}

/**
 * Each of a row of removed directories holds the one it was in, though nothing
 * else does, so that `..` climbs them all; the last put of the innermost frees
 * every node and every record, and the last put of one above frees none.
 */
static void removed_row(void)
{
    static const char *const names[3] = {"a", "b", "c"};
    void *dirs[4];
    uint64_t at[4];
    int i;

    setup();
    dirs[0] = mount.root;
    for (i = 1; i < 4; i++) {
        dirs[i] = make_dir(dirs[i - 1], names[i - 1]);
        at[i] = place_of(dirs[i]);
    }
    create("after");
    for (i = 3; i > 0; i--) {
        check(remove_in(dirs[i - 1], names[i - 1]) == 0, "remove each directory of the row");
    }
    kv_put(&mount, dirs[1]);
    kv_put(&mount, dirs[2]);
    check(is_above(dirs[3], dirs[2]) && is_above(dirs[2], dirs[1]) && is_above(dirs[1], mount.root),
          "a removed directory climbs through those it was in");
    check(create("next") != at[1], "which keep their nodes");
    kv_put(&mount, dirs[3]);
    check(records_gone(), "the last put of the innermost frees the records of all");
    check(create("first") == at[1], "and their nodes");
    teardown();
}

/** Read a directory through its open record and close that record. */
static void directory(void)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    int fd;

    setup();
    create("entry");
    fd = open_name(".");
    check(kv_readdir(&mount, fd_slot(&table, fd)->ofd->fhandle, &cursor, &ent) == 1 &&
              !__builtin_memcmp(ent.name, "entry", 6),
          "directory read resolves its open handle");
    check(kv_readdir(&mount, fd_slot(&table, fd)->ofd->fhandle, &cursor, &ent) == 0,
          "directory read reaches end");
    teardown();
}

/**
 * Give a file to an O_PATH description, which opens nothing, unlink it and
 * create another: the node keeps its place and its attributes, and the last
 * close frees the record and the node.
 */
static void unopened(void)
{
    struct open_file *ofd;
    struct vfs_stat st;
    uint64_t at;
    int fd;

    setup();
    fd = open_new("kept");
    check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, "K", 1, 0) == 1, "seed the file");
    fd_free(&table, fd);
    fd = fd_alloc(&table);
    ofd = fd_slot(&table, fd)->ofd;
    ofd->vmnt = &mount;
    ofd->vnode = look_up("kept");
    at = place_of(ofd->vnode);
    check(unlink_name("kept") == 0, "unlink a file with an O_PATH description");
    check(create("other") != at, "a node that a description has keeps its place");
    check(kv_getattr(&mount, ofd->vnode, &st) == 0 && st.size == 1 && st.nlink == 0,
          "and its attributes, with no link");
    fd_free(&table, fd);
    check(records_gone(), "the last close frees the record");
    check(create("again") == at, "and the unlinked node");
    teardown();
}

/**
 * The watches of a file follow it to the place that a write moves it to, which
 * is its number, and end once its name is gone: at the removal of a file nobody
 * has, which first tells of its links, and at the close of one that is open,
 * though its old name is another file's by then.
 */
static void watches_end(void)
{
    void *handle;
    int fd;

    setup();
    watch(create("closed"));
    check(unlink_name("closed") == 0 && watch_links == 1 && watch_ends == 1,
          "the watches of a closed file end at its removal");

    fd = open_new("open");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    watch(place_of(handle));
    create("behind");
    check(kv_write(&mount, handle, payload, 4096, 0) == 4096 && watch_moves > 0 &&
              watch_on == place_of(handle) + 1,
          "the watches of a file follow it to its new place");
    check(unlink_name("open") == 0 && watch_links == 0 && watch_ends == 0,
          "and stay with it when it is removed while it is open");
    create("open");
    check(watch_ends == 0, "beside a new file of its name");
    fd_free(&table, fd);
    check(watch_ends == 1, "until it is closed");
    watch_on = 0;
    teardown();
}

/**
 * Fail the first sync after a grow has moved the target and stored its old
 * node's type as free. A write counts the bytes in the live copy, and a
 * truncate returns EIO. Both leave a stamped copy on disk, where the record of
 * every open description is.
 */
static void failed_relocation(int truncate)
{
    void *current = NULL;
    krffs_node_t *copy;
    int i, rc;

    setup();
    original = create("target");
    for (i = 0; i < 3; i++) {
        descs[i] = fd_slot(&table, open_name("target"))->ofd;
    }
    check(kv_write(&mount, descs[0]->fhandle, "A", 1, 0) == 1, "seed failed relocation");
    create("block-a");
    fail_after_move = 1;
    clock_seconds++;
    k_memset(payload, 'F', sizeof(payload));
    rc = truncate ? kv_truncate(&mount, descs[0]->fhandle, sizeof(payload), 1)
                  : kv_write(&mount, descs[0]->fhandle, payload, sizeof(payload), 0);
    check(rc == (truncate ? -EIO : (int)sizeof(payload)) && syncs_after_free == 1,
          "a failed removal sync counts a visible write and fails a truncate");
    current = look_up("target");
    check(place_of(current) != original, "failed operation retains relocated node");
    copy = (krffs_node_t *)(medium + place_of(current));
    check(copy->type == KRFFS_RESERVED_NODE && copy->modification_time.seconds == clock_seconds &&
              copy->attribute_change_time.seconds == clock_seconds,
          "both timestamps reached the medium with the published copy");
    clock_seconds--;
    {
        char byte = 0;

        check(kv_read(&mount, descs[1]->fhandle, &byte, 1, sizeof(payload) - 1) == 1 &&
                  byte == (truncate ? 0 : 'F'),
              "the relocated node holds what the operation wrote");
    }
    for (i = 0; i < 3; i++) {
        check(descs[i]->vnode == current,
              "after a failed relocation a lookup finds the record of every description");
    }
    kv_put(&mount, current);
    teardown();
}

/**
 * Check the unmount's order of writes in four modes. A clean unmount (mode
 * 0) flushes before and after it clears the dirty flag, and the data is on
 * the medium before the flag is. A flush that fails before the clear (1)
 * returns `EIO` and leaves the flag set. On a read-only mount, an fsync (2)
 * or a sync (3) whose writeback fails returns `EIO` and keeps the block
 * dirty, a retry writes it, and the unmount leaves the dirty flag.
 */
static void durability(void)
{
    int mode;

    for (mode = 0; mode < 4; mode++) {
        setup();
        cached[IMAGE_BYTES - 1] = 0x5a;
        buffers[IMAGE_BLOCKS - 1].dirty = 1;
        check_clean_order = 1;
        if (mode == 1) {
            flush_error = 1;
            check(kv_prepare_unmount(&mount) == -EIO, "unmount returns pre-clear flush error");
            check(krffs_is_dirty(vol_of(&mount)->fs), "failed pre-clear flush retains dirty flag");
            check(clean_writes == 0, "failed pre-clear flush never writes clean flag");
        } else if (mode == 2 || mode == 3) {
            mount.flags |= VFS_MS_RDONLY;
            sync_error = 1;
            check((mode == 2 ? kv_fsync(&mount, NULL) : kv_sync(&mount)) == -EIO,
                  "read-only sync reports pending write failure");
            check(sync_calls == 1 && buffers[IMAGE_BLOCKS - 1].dirty,
                  "read-only sync attempts dirty writeback");
            sync_error = 0;
            check((mode == 2 ? kv_fsync(&mount, NULL) : kv_sync(&mount)) == 0,
                  "read-only sync retries successfully");
            check(!buffers[IMAGE_BLOCKS - 1].dirty && device[IMAGE_BYTES - 1] == 0x5a,
                  "read-only sync writes pending bytes");
            check(kv_prepare_unmount(&mount) == 0 && krffs_is_dirty(vol_of(&mount)->fs),
                  "read-only unmount retains dirty flag");
        } else {
            check(kv_prepare_unmount(&mount) == 0, "clean unmount succeeds");
            check(flush_calls == 2 && clean_writes == 1, "flush before and after clear");
            check(!(((krffs_node_t *)medium)->mode & KRFFS_MODE_DIRTY),
                  "clean flag reaches medium");
        }
        teardown();
    }
}

/**
 * Fail the unmount's second flush, the one after the clean flag is written,
 * with the data already durable. The unmount must return `EIO` and make the
 * mount read-only; a read still works, a write, a truncate and a create are
 * `EROFS`, and a sync can still finish the writeback.
 */
static void failed_clean_flush(void)
{
    void *node, *handle;
    char byte;
    int fd;

    setup();
    fd = open_new("retained");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    check(kv_write(&mount, handle, "D", 1, 0) == 1, "seed clean-flush fixture");
    fd_free(&table, fd);
    cached[IMAGE_BYTES - 1] = 0x5a;
    buffers[IMAGE_BLOCKS - 1].dirty = 1;
    check_clean_order = 1;
    flush_calls = 0;
    fail_flush_at = 2;
    check(kv_prepare_unmount(&mount) == -EIO, "unmount returns clean-flag flush error");
    check(flush_calls == 2 && clean_writes == 1 && medium[IMAGE_BYTES - 1] == 0x5a,
          "second flush fails after durable data and clean-flag write");
    check(!(((krffs_node_t *)device)->mode & KRFFS_MODE_DIRTY),
          "failed clean-flag flush leaves device cache clean");
    fail_flush_at = 0;
    check((mount.flags & VFS_MS_RDONLY) != 0 && mount.stops == 1,
          "failed clean-flag flush makes mount read-only, which a remount under way sees");
    fd = open_name("retained");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    check(kv_read(&mount, handle, &byte, 1, 0) == 1 && byte == 'D',
          "read after failed clean-flag flush succeeds");
    check(kv_write(&mount, handle, "X", 1, 0) == -EROFS,
          "write after failed clean-flag flush is refused");
    check(kv_truncate(&mount, handle, 0, 1) == -EROFS,
          "truncate after failed clean-flag flush is refused");
    vfs_ns_lock(&mount);
    check(kv_create(&mount, mount.root, "later", 0644, &node) == -EROFS,
          "create after failed clean-flag flush is refused");
    vfs_ns_unlock(&mount);
    check(kv_sync(&mount) == 0 && block_flush(&disk) == 0,
          "read-only mount can finish writeback after failed unmount");
    teardown();
}

/**
 * A creation tells a failing volume from a full one: a sync that fails
 * makes it `EIO`, and a volume a file has grown to fill makes it `ENOSPC`.
 */
static void creation_errors(void)
{
    void *node = NULL;
    int fd;

    setup();
    sync_error = 1;
    vfs_ns_lock(&mount);
    check(kv_mknod(&mount, mount.root, "fifo", KRFFS_S_IFIFO | 0600, 0, &node) == -EIO,
          "a creation whose sync the medium refuses is EIO");
    vfs_ns_unlock(&mount);
    sync_error = 0;
    fd = open_new("big");
    check(kv_truncate(&mount, fd_slot(&table, fd)->ofd->fhandle,
                      IMAGE_BYTES - 2 * sizeof(krffs_node_t) - 100, 1) == 0,
          "a file grows to fill the volume");
    vfs_ns_lock(&mount);
    check(kv_create(&mount, mount.root, "more", 0644, &node) == -ENOSPC,
          "a creation on a full volume is ENOSPC");
    vfs_ns_unlock(&mount);
    teardown();
}

/**
 * A node whose owner falls across a 4 KiB block is made with its maker's
 * ids: a spacer file places a FIFO at offset 3826, whose uid starts at byte
 * 4095, and the caller of uid and gid 1000 owns it once it has a name. A
 * chown that changes bytes on both sides of the block is stored, and so is
 * one that changes only the byte before it.
 */
static void owner_across(void)
{
    static struct cred maker_cred;
    static process_t maker = {.cred = &maker_cred};
    struct vfs_stat st;
    void *node = NULL;
    int fd;

    setup();
    fd = open_new("spacer");
    check(kv_truncate(&mount, fd_slot(&table, fd)->ofd->fhandle, 3826 - 2 * sizeof(krffs_node_t),
                      1) == 0,
          "a spacer places the next node");
    maker_cred.euid = maker_cred.egid = 1000;
    current_proc = &maker;
    vfs_ns_lock(&mount);
    check(kv_mknod(&mount, mount.root, "fifo", KRFFS_S_IFIFO | 0600, 0, &node) == 0 &&
              place_of(node) == 3826,
          "a FIFO is made across the block");
    vfs_ns_unlock(&mount);
    current_proc = NULL;
    check(kv_getattr(&mount, node, &st) == 0 && st.uid == 1000 && st.gid == 1000 &&
              (st.mode & 07777) == 0600,
          "a node made across a block has its maker's owner");
    st.uid = 0x01020304u;
    check(kv_setattr(&mount, node, VFS_SET_UID, &st) == 0 && kv_getattr(&mount, node, &st) == 0 &&
              st.uid == 0x01020304u,
          "a chown across the block boundary is stored");
    st.uid = 0x01020305u;
    check(kv_setattr(&mount, node, VFS_SET_UID, &st) == 0 && kv_getattr(&mount, node, &st) == 0 &&
              st.uid == 0x01020305u,
          "a chown of the byte before the boundary is stored");
    kv_put(&mount, node);
    teardown();
}

/**
 * A node made in a set-group-ID directory has the directory's group, as
 * Linux's `inode_init_owner` gives it, and a directory made there takes the
 * bit too; in a directory without the bit a node has its maker's group.
 */
static void setgid_group(void)
{
    static struct cred maker_cred;
    static process_t maker = {.cred = &maker_cred};
    struct vfs_stat st;
    void *dir = NULL, *node = NULL;

    setup();
    maker_cred.euid = maker_cred.egid = 1000;
    current_proc = &maker;
    vfs_ns_lock(&mount);
    check(kv_mkdir(&mount, mount.root, "sg", 0775) == 0 &&
              kv_lookup(&mount, mount.root, "sg", &dir) == 0,
          "a directory is made");
    vfs_ns_unlock(&mount);
    st.gid = 4242;
    st.mode = 02775;
    check(kv_setattr(&mount, dir, VFS_SET_GID, &st) == 0 &&
              kv_setattr(&mount, dir, VFS_SET_MODE, &st) == 0,
          "the directory takes group 4242 and the set-group-ID bit");
    vfs_ns_lock(&mount);
    check(kv_create(&mount, dir, "f", 0644, &node) == 0, "a file is made in it");
    vfs_ns_unlock(&mount);
    check(kv_getattr(&mount, node, &st) == 0 && st.uid == 1000 && st.gid == 4242 &&
              !(st.mode & 02000u),
          "a file made in a set-group-ID directory has its group");
    kv_put(&mount, node);
    vfs_ns_lock(&mount);
    check(kv_mkdir(&mount, dir, "d", 0755) == 0 && kv_lookup(&mount, dir, "d", &node) == 0,
          "a directory is made in it");
    vfs_ns_unlock(&mount);
    check(kv_getattr(&mount, node, &st) == 0 && st.gid == 4242 && (st.mode & 02000u),
          "a directory made in a set-group-ID directory has its group and the bit");
    kv_put(&mount, node);
    kv_put(&mount, dir);
    vfs_ns_lock(&mount);
    kzalloc_refuses = 1;
    check(kv_create(&mount, mount.root, "plain", 0644, &node) == -ENOMEM &&
              kv_lookup(&mount, mount.root, "plain", &node) == -ENOENT,
          "a creation that finds no memory for the file's record makes no file");
    check(kv_create(&mount, mount.root, "plain", 0644, &node) == 0, "a file is made in the root");
    vfs_ns_unlock(&mount);
    check(kv_getattr(&mount, node, &st) == 0 && st.gid == 1000,
          "a file made elsewhere has its maker's group");
    kv_put(&mount, node);
    current_proc = NULL;
    teardown();
}

/**
 * A directory whose identifier another directory has is `EINVAL`. `bC` and
 * `cb` hash alike, so the second in one directory would share the first
 * one's children, and the core fails it with `KRFFS_ETAKEN`, which the
 * volume reports as a name the file system cannot hold, not as a full or a
 * failing volume.
 */
static void taken_identifier(void)
{
    setup();
    vfs_ns_lock(&mount);
    check(kv_mkdir(&mount, mount.root, "bC", 0755) == 0, "a directory is made");
    check(kv_mkdir(&mount, mount.root, "cb", 0755) == -EINVAL,
          "a directory whose identifier another directory has is EINVAL");
    vfs_ns_unlock(&mount);
    teardown();
}

/** Rename `from` to `to` in the volume's root under the mount's lock, as
 * `do_rename` calls the type. */
static int rename_name(const char *from, const char *to)
{
    int rc;

    vfs_ns_lock(&mount);
    rc = kv_rename(&mount, mount.root, from, mount.root, to);
    vfs_ns_unlock(&mount);
    return rc;
}

/**
 * The refusals of unlink, rename and rmdir are the boot root's: a missing
 * name is ENOENT, an unlink of a directory EISDIR, a directory source EPERM,
 * a directory destination EISDIR and an rmdir of a file ENOTDIR. A rename of
 * an open file to its own name leaves it named, where taking the name off a
 * replaced file that is open would take it off the file that is moved.
 */
static void refusals(void)
{
    void *found;
    void *handle;

    setup();
    vfs_ns_lock(&mount);
    check(kv_mkdir(&mount, mount.root, "dir", 0755) == 0, "a directory is made");
    vfs_ns_unlock(&mount);
    create("file");
    check(unlink_name("absent") == -ENOENT, "an unlink of a missing name is ENOENT");
    check(unlink_name("dir") == -EISDIR, "an unlink of a directory is EISDIR");
    check(remove_in(mount.root, "absent") == -ENOENT, "an rmdir of a missing name is ENOENT");
    check(remove_in(mount.root, "file") == -ENOTDIR, "an rmdir of a file is ENOTDIR");
    check(rename_name("absent", "new") == -ENOENT, "a rename of a missing name is ENOENT");
    check(rename_name("dir", "new") == -EPERM, "a rename of a directory is EPERM");
    check(rename_name("file", "dir") == -EISDIR, "a rename over a directory is EISDIR");
    handle = open_handle("file");
    check(rename_name("file", "file") == 0, "a rename of an open file to its own name is 0");
    found = look_up("file");
    check(found == handle, "and the file keeps its name");
    kv_put(&mount, found);
    kv_release(&mount, handle);
    teardown();
}

/**
 * A rename over an open file that the core will refuse, here on an
 * unsettled mount whose barrier fails, answers EIO with the destination
 * still named, since the core's checks run before its name is taken off.
 */
static void refused_rename_keeps_destination(void)
{
    void *src;
    void *dst;
    void *handle;

    setup();
    create("src");
    create("dst");
    handle = open_handle("dst");
    vol_of(&mount)->fs->unsettled = 1;
    sync_error = 1;
    check(rename_name("src", "dst") == -EIO, "a rename the core refuses answers EIO");
    sync_error = 0;
    src = look_up("src");
    dst = look_up("dst");
    check(src && src != dst && dst == handle, "and both names are still there");
    kv_put(&mount, src);
    kv_put(&mount, dst);
    kv_release(&mount, handle);
    teardown();
}

/**
 * A mount the core halted, whose moved file's copy could not be withdrawn,
 * takes no change through the adapter until the next mount: an unlink of an
 * open file and a rename answer EROFS, and an fsync EIO, since the copy may
 * still be on the medium beside the file; and the halt stops the cache's
 * writes of the volume, so that a sync answers EIO, and records one EIO, which
 * syncfs reports.
 */
static void halted_refusals(void)
{
    void *handle;
    void *found;

    setup();
    create("file");
    handle = open_handle("file");
    vol_of(&mount)->fs->halted = 1;
    check(unlink_name("file") == -EROFS, "a halted mount refuses an unlink of an open file");
    check(rename_name("file", "other") == -EROFS, "and a rename");
    check(kv_fsync(&mount, handle) == -EIO, "and answers EIO to an fsync");
    vfs_ns_lock(&mount);
    check(kv_mknod(&mount, mount.root, "dev", 0020644, 0, &found) == -EROFS,
          "and answers EROFS to a device node before EPERM");
    vfs_ns_unlock(&mount);
    halts = 0;
    errors_kept = 0;
    vol_of(&mount)->fs->on_halt(vol_of(&mount)->fs);
    check(halts == 1 && (mount.flags & VFS_MS_RDONLY) && writes_halted,
          "a halt turns the mounts that show the volume read-only and halts its writes");
    check(errors_kept == 1 && error_kept == -EIO, "and records the blocks it keeps from the disk");
    check(kv_sync(&mount) == -EIO, "and the volume writes nothing back");
    mount.flags &= ~(uint32_t)VFS_MS_RDONLY;
    vol_of(&mount)->fs->halted = 0;
    writes_halted = 0;
    kv_release(&mount, handle);
    teardown();
}

/**
 * The volume takes its device's phase for its sector edges, and gives a
 * loop device over one of its files the phase of the file's first data
 * byte: the device's, plus the node's offset and its header.
 */
static void phase_reported(void)
{
    void *handle;
    uint64_t at;

    setup_on_phase(100);
    at = create("file");
    handle = open_handle("file");
    check(vol_of(&mount)->fs->sector_phase == 100, "the volume takes its device's phase");
    check(krffs_volume_ops.phase(handle) == (uint32_t)((100 + at + sizeof(krffs_node_t)) % 512),
          "and a file's phase adds the node's offset and its header");
    kv_release(&mount, handle);
    teardown();
}

/** The cache block that holds byte `at` of the volume. */
static unsigned block_of(uint64_t at)
{
    return (unsigned)(at / BCACHE_BLOCK_BYTES);
}

/**
 * An fsync writes one file. `one` and `other` each fill blocks of their own;
 * a chmod dirties `other`'s header and eight of its data blocks are left
 * dirty as a neighbour's writeback. A truncate of `one` to its current
 * length leaves its timestamps dirty. The fsync of
 * `one` writes its header block alone and leaves every block of `other`
 * dirty; the sync of the volume then writes them.
 */
static void owned_fsync(void)
{
    struct vfs_stat st;
    void *one, *other;
    unsigned i, first;
    int fd_one, fd_other;

    setup();
    fd_one = open_new("one");
    k_memset(payload, 'O', sizeof(payload));
    check(kv_write(&mount, fd_slot(&table, fd_one)->ofd->fhandle, payload, 4096, 0) == 4096,
          "fsync row: seed one");
    fd_other = open_new("other");
    for (i = 0; i < 4; i++) {
        check(kv_write(&mount, fd_slot(&table, fd_other)->ofd->fhandle, payload, sizeof(payload),
                       i * sizeof(payload)) == (int)sizeof(payload),
              "fsync row: seed other");
    }
    one = fd_slot(&table, fd_one)->ofd->vnode;
    other = fd_slot(&table, fd_other)->ofd->vnode;
    check(block_of(place_of(one) + sizeof(krffs_node_t) - 1) < block_of(place_of(other)),
          "fsync row: one's header shares no block with other");
    first = block_of(place_of(other) + sizeof(krffs_node_t)) + 1;
    check(kv_truncate(&mount, fd_slot(&table, fd_one)->ofd->fhandle, 4096, 1) == 0,
          "fsync row: stamp one at its current length");
    st.mode = 0600;
    check(kv_setattr(&mount, other, VFS_SET_MODE, &st) == 0, "fsync row: chmod other");
    for (i = first; i < first + 8; i++) {
        buffers[i].dirty = 1;
    }
    check(buffers[block_of(place_of(one))].dirty, "truncate leaves one's header dirty");
    block_writes = 0;
    check(kv_fsync(&mount, fd_slot(&table, fd_one)->ofd->fhandle) == 0, "fsync of one succeeds");
    check(block_writes == 1 && !buffers[block_of(place_of(one))].dirty,
          "fsync of one writes its header block alone");
    check(buffers[block_of(place_of(other))].dirty, "fsync of one leaves other's header");
    for (i = first; i < first + 8; i++) {
        check(buffers[i].dirty, "fsync of one leaves other's data blocks");
    }
    block_writes = 0;
    check(kv_sync(&mount) == 0 && block_writes == 9, "sync of the volume writes the rest");
    teardown();
}

/**
 * The tag follows the file. `target` moves when it grows past `wall`, a
 * filler takes its old place, and `tail` is made after it. A shrink then
 * leaves the backward link of `tail` dirty, tagged by the target's open
 * record. The fsync of `target` through the description it had before the
 * move writes that block and its new header, and leaves the header of
 * `bystander`, dirtied by a chmod, in a block of its own.
 */
static void owned_across_move(void)
{
    struct vfs_stat st;
    struct open_file *bystander;
    uint64_t at, link;
    int fd, fd_tail, fd_fill;

    setup();
    bystander = fd_slot(&table, open_new("bystander"))->ofd;
    fd = open_new("target");
    k_memset(payload, 'M', sizeof(payload));
    check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, payload, 4000, 0) == 4000,
          "move row: seed target");
    create("wall");
    check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, payload, 4096, 2 * 4096) == 4096,
          "move row: grow target to 3 blocks");
    at = place_of(fd_slot(&table, fd)->ofd->vnode);
    check(at > 4096, "move row: target moved past the first block");
    fd_fill = open_new("filler");
    check(kv_truncate(&mount, fd_slot(&table, fd_fill)->ofd->fhandle, 4000, 1) == 0,
          "move row: filler takes the old place");
    fd_tail = open_new("tail");
    link = place_of(fd_slot(&table, fd_tail)->ofd->vnode);
    check(link == at + sizeof(krffs_node_t) + 3 * 4096, "move row: tail follows target");
    check(kv_truncate(&mount, fd_slot(&table, fd)->ofd->fhandle, 100, 1) == 0 &&
              place_of(fd_slot(&table, fd)->ofd->vnode) == at,
          "move row: shrink in place");
    check(buffers[block_of(link)].dirty &&
              buffers[block_of(link)].owner == owner_of(fd_slot(&table, fd)->ofd->fhandle),
          "shrink tags tail's backward link with target's record");
    st.mode = 0600;
    check(kv_setattr(&mount, bystander->vnode, VFS_SET_MODE, &st) == 0,
          "move row: chmod bystander");
    check(block_of(place_of(bystander->vnode)) != block_of(at) &&
              block_of(place_of(bystander->vnode)) != block_of(link),
          "move row: bystander's header is in a block of its own");
    check(kv_fsync(&mount, fd_slot(&table, fd)->ofd->fhandle) == 0, "move row: fsync of target");
    check(!buffers[block_of(at)].dirty && !buffers[block_of(link)].dirty,
          "fsync after a move writes the new header and the tagged link");
    check(buffers[block_of(place_of(bystander->vnode))].dirty,
          "fsync after a move leaves an unrelated header");
    teardown();
}

/**
 * The link a shrink leaves dirty is written by its offset. `a` shrinks and
 * leaves the backward link of `b`, the next file, dirty under `a`'s record.
 * Then the tag is lost: with `reopen` 0, a truncate of `b` to the size it
 * has, which resizes nothing and reaches no sync point, retags the block as
 * `b`'s; with `reopen` 1, `a` is closed and opened again, under a new record
 * while `other`, made before the shrink, since a creation reaches a sync
 * point, holds the old one's memory. The fsync of `a` writes the
 * link all the same.
 */
static void shrink_link(int reopen)
{
    uint64_t at, link;
    struct krffs_inode *was;
    int fd_a, fd_b;

    setup();
    fd_a = open_new("a");
    k_memset(payload, 'S', sizeof(payload));
    check(kv_write(&mount, fd_slot(&table, fd_a)->ofd->fhandle, payload, 4000, 0) == 4000,
          "link row: seed a");
    fd_b = open_new("b");
    create("other");
    at = place_of(fd_slot(&table, fd_a)->ofd->vnode);
    link = place_of(fd_slot(&table, fd_b)->ofd->vnode) + KRFFS_FIELD_PREVIOUS;
    check(link - KRFFS_FIELD_PREVIOUS == at + sizeof(krffs_node_t) + 4000, "link row: b follows a");
    check(block_of(link) != block_of(at) &&
              block_of(link) != block_of(at + sizeof(krffs_node_t) - 1),
          "link row: b's link is not in a's header block");
    check(kv_truncate(&mount, fd_slot(&table, fd_a)->ofd->fhandle, 100, 1) == 0,
          "link row: shrink a");
    was = fd_slot(&table, fd_a)->ofd->fhandle;
    check(buffers[block_of(link)].dirty && buffers[block_of(link)].owner == owner_of(was),
          "link row: the shrink leaves b's link dirty under a's record");
    if (!reopen) {
        check(kv_truncate(&mount, fd_slot(&table, fd_b)->ofd->fhandle, 0, 1) == 0 &&
                  buffers[block_of(link)].dirty &&
                  buffers[block_of(link)].owner == owner_of(fd_slot(&table, fd_b)->ofd->fhandle),
              "link row: a truncate of b to its size retags the link as b's");
    } else {
        fd_free(&table, fd_a);
        open_name("other");
        fd_a = open_name("a");
        if (fd_slot(&table, fd_a)->ofd->fhandle == was) {
            /* The allocator gave the old record back: the tag still holds. */
            teardown();
            return;
        }
    }
    check(kv_fsync(&mount, fd_slot(&table, fd_a)->ofd->fhandle) == 0, "link row: fsync of a");
    check(!buffers[block_of(link)].dirty, "fsync of a shrunk file writes the next file's link");
    teardown();
}

/** After the free header reaches disk, refuse the link's second block. */
static void refuse_link_block(void)
{
    if (flush_calls == 2) {
        refuse_block = 1;
    }
}

/** A torn link makes removals walk forward and keeps the volume dirty. */
static void failed_link(void)
{
    krffs_mount_t *fs;
    krffs_node_t head;
    uint64_t a, b;
    int fd;
    void *handle;

    setup();
    fd = open_new("a");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    k_memset(payload, 'a', sizeof(payload));
    check(kv_write(&mount, handle, payload, 3048, 0) == 3048, "split link: seed a");
    a = place_of(handle);
    b = create("b");
    check(b + KRFFS_FIELD_PREVIOUS == BCACHE_BLOCK_BYTES - 1, "split link: b crosses a block");
    fs = vol_of(&mount)->fs;
    flush_calls = 0;
    flush_hook = refuse_link_block;
    check(kv_truncate(&mount, handle, 100, 1) == 0 && fs->stale_links, "split link: write failed");
    flush_hook = NULL;
    check(krffs_head(fs, b, &head) == 0 &&
              krffs_previous_offset(fs, b, &head) == a + sizeof(head) + 100,
          "split link: use the forward chain to find the new free node");
    check(kv_prepare_unmount(&mount) == 0 && (((krffs_node_t *)medium)->mode & KRFFS_MODE_DIRTY),
          "split link: unmount leaves the repair owed on disk");
    teardown();

    k_memcpy(cached, medium, IMAGE_BYTES);
    check(krffs_volume_mount(&mount, &disk, 0, NULL) == 0, "split link: dirty volume remounts");
    if (mount.priv) {
        check(krffs_chain_is_valid(vol_of(&mount)->fs), "split link: remount rebuilt the link");
        kv_unmount(&mount);
    }
}

/** A failed second shrink flush leaves the old extent and shortened data. */
static void failed_shrink_flush(void)
{
    krffs_mount_t *fs;
    krffs_node_t head;
    uint64_t at;
    int fd;
    void *handle;

    setup();
    fd = open_new("a");
    handle = fd_slot(&table, fd)->ofd->fhandle;
    k_memset(payload, 'a', sizeof(payload));
    check(kv_write(&mount, handle, payload, 4096, 0) == 4096, "shrink flush: seed a");
    at = place_of(handle);
    fs = vol_of(&mount)->fs;
    flush_calls = 0;
    fail_flush_at = 2;
    check(kv_truncate(&mount, handle, 100, 1) == -EIO && flush_calls == 2,
          "shrink flush: the failed header flush returns EIO");
    check(krffs_head(fs, at, &head) == 0 && head.size == sizeof(head) + 4096 &&
              head.data_size == 100 && krffs_chain_is_valid(fs),
          "shrink flush: the old extent and shorter length stay consistent");
    teardown();
}

/** Write a node's header into the fixture's cache: `type`, `size` bytes,
 * the link `previous`, and `name`, or none for NULL. */
static void place(uint32_t at, uint8_t type, uint32_t size, uint32_t previous, const char *name)
{
    krffs_node_t *head = (krffs_node_t *)(cached + at);

    head->magic = KRFFS_FILE_SYSTEM_MAGIC;
    head->type = type;
    head->size = size;
    head->previous_node_size = previous;
    head->mode = type == KRFFS_ROOT_NODE ? (uint16_t)(0755 | KRFFS_MODE_DIRTY) : 0644;
    if (name) {
        k_memcpy(head->name, name, k_strlen(name) + 1);
    }
}

/** Put the image built in the fixture's cache on the device and medium,
 * then mount it with the given sector phase. 0 or the mount's -errno. */
static int mount_cached(uint32_t phase)
{
    static unsigned char built[IMAGE_BYTES];

    k_memcpy(built, cached, sizeof(built));
    setup();
    teardown();
    k_memcpy(cached, built, sizeof(cached));
    k_memcpy(device, built, sizeof(device));
    k_memcpy(medium, built, sizeof(medium));
    disk.sector_phase = phase;
    return krffs_volume_mount(&mount, &disk, 0, NULL);
}

/**
 * Through the adapter, a volume takes its sector from the device, and a
 * merge whose size's low byte ends one sector and whose next byte starts
 * another, inside one block, keeps the free nodes apart.
 */
static void sector_merge(void)
{
    krffs_node_t head;
    int rc;

    k_memset(cached, 0, sizeof(cached));
    place(0, KRFFS_ROOT_NODE, 698, IMAGE_BYTES - 3000, NULL);
    place(698, KRFFS_RESERVED_NODE, 1025, 698, "victim");
    place(1723, KRFFS_FREE_NODE, 511, 1025, NULL);
    place(2234, KRFFS_RESERVED_NODE, 766, 511, "kept");
    place(3000, KRFFS_FREE_NODE, IMAGE_BYTES - 3000, 766, NULL);
    ((krffs_node_t *)cached)->mode = 0755;
    check(mount_cached(0) == 0 && vol_of(&mount)->fs->sector == BLOCK_SECTOR_SIZE,
          "sector merge: the volume takes the device's sector");
    if (!mount.priv) {
        return;
    }
    rc = unlink_name("victim");
    check(rc == 0 && krffs_head(vol_of(&mount)->fs, 698, &head) == 0 &&
              head.type == KRFFS_FREE_NODE && head.size == 0x401 &&
              krffs_chain_is_valid(vol_of(&mount)->fs),
          "sector merge: a merge whose size crosses a sector inside a block is not made");
    kv_unmount(&mount);
}

#define LOOP_FILE_DATA (2u * sizeof(krffs_node_t))
#define LOOP_CREATE    600u
#define LOOP_VICTIM    1008u
#define LOOP_RENAME    3869u

static uint8_t backing_image[IMAGE_BYTES + 2 * BLOCK_SECTOR_SIZE];
static uint8_t phase_created_name[KRFFS_FILE_NAME_BUFFER_SIZE];
static uint32_t phase_name_writes;

/**
 * Replay a loop flush on the physical sectors of the image file. Each
 * prefix must leave the inner ring walkable and any new name complete.
 * Count the physical sectors of the renamed file's name each flush changes.
 */
static void flush_physical_sectors(void)
{
    krffs_mount_t fs = {0};
    uint32_t end = LOOP_FILE_DATA + IMAGE_BYTES;
    uint32_t name = LOOP_FILE_DATA + LOOP_RENAME + KRFFS_FIELD_NAME;
    const uint8_t *created = backing_image + LOOP_FILE_DATA + LOOP_CREATE + KRFFS_FIELD_NAME;
    uint32_t sector;
    uint32_t changed = 0;

    fs.backend = &krffs_memory_backend;
    fs.ctx = backing_image + LOOP_FILE_DATA;
    fs.size = IMAGE_BYTES;
    for (sector = LOOP_FILE_DATA / BLOCK_SECTOR_SIZE * BLOCK_SECTOR_SIZE; sector < end;
         sector += BLOCK_SECTOR_SIZE) {
        uint32_t first = sector < LOOP_FILE_DATA ? LOOP_FILE_DATA : sector;
        uint32_t last = sector + BLOCK_SECTOR_SIZE;
        uint32_t i;
        int changed_name = 0;

        if (last > end) {
            last = end;
        }
        for (i = first; i < last; i++) {
            if (i >= name && i < name + KRFFS_FILE_NAME_BUFFER_SIZE &&
                backing_image[i] != device[i - LOOP_FILE_DATA]) {
                changed_name = 1;
            }
            backing_image[i] = device[i - LOOP_FILE_DATA];
        }
        changed += changed_name;
        check(krffs_chain_is_walkable(&fs), "loop phase: every physical sector prefix walks");
        check(created[0] == 0 || krffs_names_match(created, phase_created_name),
              "loop phase: every physical sector prefix leaves the new name empty or complete");
    }
    check(changed <= 1, "loop phase: each rename flush changes one sector of the name");
    phase_name_writes += changed;
}

/** Mount an image in an unaligned KRFFS extent and check both boundaries. */
static void loop_sector_phase(void)
{
    krffs_mount_t backing = {0};
    krffs_mount_t *fs;
    krffs_node_t *root = (krffs_node_t *)backing_image;
    krffs_node_t *image = (krffs_node_t *)(backing_image + sizeof(*root));
    krffs_node_t head;
    char old[231], new[231];
    void *created = NULL;
    uint32_t phase;
    uint32_t mid;
    int rc;

    k_memset(backing_image, 0, sizeof(backing_image));
    root->magic = image->magic = KRFFS_FILE_SYSTEM_MAGIC;
    root->type = KRFFS_ROOT_NODE;
    root->size = image->previous_node_size = sizeof(*root);
    root->previous_node_size = image->size = sizeof(backing_image) - sizeof(*root);
    image->type = KRFFS_RESERVED_NODE;
    image->data_size = IMAGE_BYTES;
    k_memcpy(image->name, "image", sizeof("image"));
    backing.backend = &krffs_memory_backend;
    backing.ctx = backing_image;
    backing.size = sizeof(backing_image);
    backing.sector = BLOCK_SECTOR_SIZE;
    check(krffs_chain_is_valid(&backing) && krffs_walk(&backing, "/image") == sizeof(*root),
          "loop phase: the outer KRFFS image contains the backing file");
    phase = krffs_file_phase(&backing, sizeof(*root));
    check(phase == LOOP_FILE_DATA % BLOCK_SECTOR_SIZE && phase != 0,
          "loop phase: sector zero starts inside a physical sector");

    k_memset(old, 'a', sizeof(old) - 1);
    k_memset(new, 'b', sizeof(new) - 1);
    old[sizeof(old) - 1] = new[sizeof(new) - 1] = '\0';
    k_memset(phase_created_name, 0, sizeof(phase_created_name));
    k_memset(phase_created_name, 'c', sizeof(old) - 1);
    k_memset(cached, 0, sizeof(cached));
    place(0, KRFFS_ROOT_NODE, LOOP_CREATE, IMAGE_BYTES - 4980, NULL);
    place(LOOP_CREATE, KRFFS_FREE_NODE, LOOP_VICTIM - LOOP_CREATE, LOOP_CREATE, NULL);
    place(LOOP_VICTIM, KRFFS_RESERVED_NODE, 1025, LOOP_VICTIM - LOOP_CREATE, "victim");
    place(2033, KRFFS_FREE_NODE, 511, 1025, NULL);
    place(2544, KRFFS_RESERVED_NODE, 1325, 511, "dest");
    ((krffs_node_t *)(cached + 2544))->mode = KRFFS_S_IFDIR | 0755;
    ((krffs_node_t *)(cached + 2544))->id = 0x1122334455667788ull;
    place(LOOP_RENAME, KRFFS_RESERVED_NODE, 1111, 1325, old);
    place(4980, KRFFS_FREE_NODE, IMAGE_BYTES - 4980, 1111, NULL);
    ((krffs_node_t *)cached)->mode = 0755;
    check(mount_cached(phase) == 0, "loop phase: mount fixture");
    if (!mount.priv) {
        return;
    }
    fs = vol_of(&mount)->fs;
    check(fs->sector_phase == phase, "loop phase: the inner mount takes the device phase");
    check(krffs_length_steps(fs, 992, 0x401, 0x600, &mid) == 0 && mid == 0x501,
          "loop phase: a length straddling the physical boundary takes a safe middle step");
    k_memcpy(backing_image + LOOP_FILE_DATA, medium, sizeof(medium));
    phase_name_writes = 0;
    flush_hook = flush_physical_sectors;

    vfs_ns_lock(&mount);
    rc = kv_create(&mount, mount.root, (const char *)phase_created_name, 0644, &created);
    check(rc == 0 && place_of(created) == LOOP_CREATE,
          "loop phase: create the name across a physical sector boundary");
    rc = kv_unlink(&mount, mount.root, "victim");
    check(rc == 0 && krffs_head(fs, LOOP_VICTIM, &head) == 0 && head.type == KRFFS_FREE_NODE &&
              head.size == 1025,
          "loop phase: a merge may not change bytes at backing offsets 2047 and 2048");
    rc = kv_rename(&mount, mount.root, old, mount.root, new);
    check(rc == 0 && phase_name_writes == 3,
          "loop phase: rename writes three pieces across sector and cache boundaries");
    vfs_ns_unlock(&mount);
    kv_put(&mount, created);
    flush_hook = NULL;
    check(krffs_chain_is_valid(fs), "loop phase: the live ring is valid");
    kv_unmount(&mount);
}

/**
 * A dirty volume of more names than the repair's index holds, with a torn
 * backward link and one name on two nodes, mounts writable with the link
 * rebuilt and the name on one node, found in passes over ranges of name
 * hashes, and clears its dirty flag at unmount. With no memory for the
 * index, it mounts with the link rebuilt, owes the check of names, and
 * keeps its dirty flag at unmount, so that fsck.krffs is still owed.
 */
static void owed_check(void)
{
    enum { NAMES = 10 };
    uint32_t node = sizeof(krffs_node_t) + 1;
    uint32_t end = sizeof(krffs_node_t) + NAMES * node;
    char name[3];
    int pass;
    int i;

    for (pass = 0; pass < 2; pass++) {
        k_memset(cached, 0, sizeof(cached));
        place(0, KRFFS_ROOT_NODE, sizeof(krffs_node_t), IMAGE_BYTES - end, NULL);
        for (i = 0; i < NAMES; i++) {
            name[0] = 'n';
            name[1] = (char)('0' + (i == NAMES - 1 ? 0 : i));
            name[2] = '\0';
            place(sizeof(krffs_node_t) + i * node, KRFFS_RESERVED_NODE, node,
                  i == 5   ? 0
                  : i == 0 ? sizeof(krffs_node_t)
                           : node,
                  name);
        }
        place(end, KRFFS_FREE_NODE, IMAGE_BYTES - end, node, NULL);
        kmalloc_refuses = pass;
        check(mount_cached(0) == 0, "owed check: a dirty volume of many names mounts");
        kmalloc_refuses = 0;
        if (!mount.priv) {
            return;
        }
        if (pass == 0) {
            check(vol_of(&mount)->writable && !vol_of(&mount)->fs->check_owed &&
                      krffs_chain_is_valid(vol_of(&mount)->fs) &&
                      ((krffs_node_t *)(medium + sizeof(krffs_node_t) + (NAMES - 1) * node))
                              ->name[0] == '\0',
                  "many names: its links are rebuilt and its repeated name found in passes");
            check(kv_prepare_unmount(&mount) == 0 &&
                      !(((krffs_node_t *)medium)->mode & KRFFS_MODE_DIRTY),
                  "and its dirty flag is cleared at unmount");
        } else {
            check(!vol_of(&mount)->writable && (mount.flags & VFS_MS_RDONLY) &&
                      vol_of(&mount)->fs->check_owed && krffs_chain_is_valid(vol_of(&mount)->fs),
                  "owed check: its links are rebuilt, the check of names is owed and the mount "
                  "is read-only");
            check(kv_prepare_unmount(&mount) == 0 &&
                      (((krffs_node_t *)medium)->mode & KRFFS_MODE_DIRTY),
                  "an owed check of names keeps the dirty flag at unmount");
        }
        kv_unmount(&mount);
    }
}

/**
 * A pass of the search for repeated names whose index fills exactly with
 * the nodes of its smallest hash, eight files named "a" of which two share
 * the root, with a larger hash left out, resolves them: every node of a
 * hash below the smallest left out is in the index.
 */
static void full_group(void)
{
    uint32_t node = sizeof(krffs_node_t) + 1;
    uint32_t end = sizeof(krffs_node_t) + 9 * node;
    krffs_node_t *first;
    krffs_node_t *second;
    int i;

    k_memset(cached, 0, sizeof(cached));
    place(0, KRFFS_ROOT_NODE, sizeof(krffs_node_t), IMAGE_BYTES - end, NULL);
    for (i = 0; i < 9; i++) {
        uint32_t at = sizeof(krffs_node_t) + i * node;

        place(at, KRFFS_RESERVED_NODE, node, i == 0 ? sizeof(krffs_node_t) : node,
              i == 8 ? "b" : "a");
        ((krffs_node_t *)(cached + at))->parent_id = i < 2 ? 0 : (uint64_t)i;
    }
    place(end, KRFFS_FREE_NODE, IMAGE_BYTES - end, node, NULL);
    check(mount_cached(0) == 0, "full group: a dirty volume of nine names mounts");
    if (!mount.priv) {
        return;
    }
    first = (krffs_node_t *)(medium + sizeof(krffs_node_t));
    second = (krffs_node_t *)(medium + sizeof(krffs_node_t) + node);
    check(!vol_of(&mount)->fs->check_owed && (first->name[0] == '\0') != (second->name[0] == '\0'),
          "full group: the repeated name that fills the index is resolved, and no check is owed");
    kv_unmount(&mount);
}

/**
 * A mount a failed write made read-only syncs the whole device at an fsync
 * of one file, since the failed sync point may have left any file's blocks
 * dirty: a block of nobody's is written with the file's header.
 */
static void owned_after_failure(void)
{
    int fd;

    setup();
    fd = open_new("lone");
    check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, "x", 1, 0) == 1, "failure row: seed");
    buffers[IMAGE_BLOCKS - 1].dirty = 1;
    mount.flags |= VFS_MS_RDONLY;
    check(kv_fsync(&mount, fd_slot(&table, fd)->ofd->fhandle) == 0 &&
              !buffers[IMAGE_BLOCKS - 1].dirty,
          "fsync on a mount made read-only writes every dirty block");
    teardown();
}

/** The count of inotify watches, which fd.c reads at a close: none. */
int inotify_watches;

/**
 * Do nothing: fd.c reports a description's close to inotify, and no row
 * watches.
 */
void inotify_desc(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
}

/** Whether the row has a watch. */
int inotify_mount_watched(const struct vfs_mount *mnt)
{
    (void)mnt;
    return watch_on != 0;
}

/** The file of the watch hears of a change of its links. */
void inotify_file(struct vfs_mount *mnt, uint64_t ino, uint32_t mask)
{
    (void)mnt;
    watch_links += ino == watch_on && mask == IN_ATTRIB;
}

/** The watch follows its file to another number. */
void inotify_renumber(struct vfs_mount *mnt, uint64_t was, uint64_t now, int swap)
{
    (void)mnt;
    (void)swap;
    if (watch_on && watch_on == was) {
        watch_on = now;
        watch_moves++;
    }
}

/** The watch ends with its file. */
void inotify_gone(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    watch_ends += ino == watch_on;
}

/** The file's errors and its watches follow it to another number. */
void vfs_ino_renumber(struct vfs_mount *mnt, uint64_t was, uint64_t now, int swap)
{
    if (lost_file == was) {
        lost_file = now;
    }
    inotify_renumber(mnt, was, now, swap);
}

/** They end with it. */
void vfs_ino_forget(struct vfs_mount *mnt, uint64_t ino)
{
    if (lost_file == ino) {
        lost_file = 0;
    }
    inotify_gone(mnt, ino);
}

/** A write of the file `ino` was lost. */
void vfs_ino_err_set(struct vfs_mount *mnt, uint64_t ino, int rc)
{
    check(mnt == &mount && rc == -EIO, "the error of a lost write");
    lost_file = ino;
    files_lost++;
}

/** A write of a file nobody holds was lost. */
void vfs_sb_err_set(struct vfs_mount *mnt, int rc)
{
    check(mnt == &mount && rc == -EIO, "the error of a lost write of nobody's");
    nobody_lost++;
}

/** No row's description has an event a watch wants. */
int inotify_desc_wanted(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
    return 0;
}

/** Return `m`: no row makes a bind mount, so a mount is its own base. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m;
}

/** vfs.c's: a bind's own flags, or a base's with its own read-only flag. */
uint32_t vfs_mount_flags(const struct vfs_mount *m)
{
    if (m->bind_of) {
        return m->flags;
    }
    return (m->flags & ~VFS_MS_RDONLY) | (m->mnt_rdonly ? VFS_MS_RDONLY : 0);
}

/** vfs.c's: the base's VFS_MS_RDONLY, the file system's state. */
int vfs_sb_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_base(m)->flags & VFS_MS_RDONLY) != 0;
}

/** vfs.c's: the mount's own flag or its file system's. */
int vfs_mount_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_flags(m) & VFS_MS_RDONLY) || vfs_sb_rdonly(m);
}

/**
 * Refuse one fetch of the header block for mtime or ctime. The overwrite
 * starts in the next block, so its payload never fetches the header.
 */
static void stamp_fetch_failure(int skip)
{
    struct vfs_stat st;
    void *handle;
    uint64_t at;
    int64_t before = clock_seconds;

    setup();
    handle = fd_slot(&table, open_new("file"))->ofd->fhandle;
    k_memset(payload, 'a', sizeof(payload));
    check(kv_write(&mount, handle, payload, sizeof(payload), 0) == (int)sizeof(payload),
          "stamp row: seed two blocks");
    at = place_of(handle);
    refuse_block = (int)block_of(at);
    refuse_skip = skip; /* the header read and, for ctime, the mtime store */
    clock_seconds++;
    k_memset(payload, 'b', BCACHE_BLOCK_BYTES);
    check(kv_write(&mount, handle, payload, BCACHE_BLOCK_BYTES, BCACHE_BLOCK_BYTES) == -EIO &&
              refuse_block == -1,
          "the overwrite reports the one failed timestamp fetch");
    check(kv_getattr(&mount, handle, &st) == 0 && st.size == sizeof(payload) &&
              st.mtime_sec == (skip == 1 ? before : clock_seconds) && st.ctime_sec == before,
          "only timestamps stored before the failure changed");
    k_memset(payload, 'a', sizeof(payload));
    check(kv_fsync(&mount, handle) == 0 && bcache_flush(&disk) == 0 &&
              __builtin_memcmp(medium + at + sizeof(krffs_node_t), payload, sizeof(payload)) == 0,
          "fsync after the transient error leaves all original bytes on disk");
    clock_seconds--;
    teardown();
}

/** An equal pathname truncate leaves both persisted times alone. */
static void equal_truncate_times(struct open_file *file)
{
    struct vfs_stat st;

    check(kv_truncate(&mount, file->fhandle, 6, 0) == 0 &&
              kv_getattr(&mount, file->vnode, &st) == 0 && st.mtime_sec == clock_seconds - 1 &&
              st.ctime_sec == clock_seconds - 1,
          "equal pathname truncate preserves both times");
}

/**
 * Place the seconds of `field` at 4088 and its nanoseconds at 4096.
 * Fail a fetch with only the seconds changing, then change both halves
 * in an overwrite or a same-length truncate and check the durable file.
 */
static void split_stamp(uint32_t field, int truncate)
{
    uint32_t at = BCACHE_BLOCK_BYTES - sizeof(int64_t) - field;
    const char *expected = truncate ? "abcdef" : "abXdef";
    struct open_file *file;
    const krffs_node_t *head;
    int fd, rc;

    setup();
    fd = open_new("spacer");
    check(kv_truncate(&mount, fd_slot(&table, fd)->ofd->fhandle, at - 2 * sizeof(*head), 1) == 0,
          "place the next node at the timestamp boundary");
    file = fd_slot(&table, open_new("edge"))->ofd;
    check(kv_write(&mount, file->fhandle, "abcdef", 6, 0) == 6 && place_of(file->vnode) == at,
          "seed a file with seconds and nanoseconds on opposite blocks");
    clock_seconds++;
    equal_truncate_times(file);
    refuse_block = 1;
    refuse_skip = 1; /* fetch the header, then fail the split field's fetch */
    rc = truncate ? kv_truncate(&mount, file->fhandle, 2, 1)
                  : kv_write(&mount, file->fhandle, "Y", 1, 2);
    check(rc == -EIO && refuse_block == -1 && place_of(file->vnode) == at,
          "a failed fetch stops the operation on the original node");
    head = (const krffs_node_t *)(medium + at);
    check(kv_fsync(&mount, file->fhandle) == 0 && bcache_flush(&disk) == 0 &&
              head->data_size == 6 && !__builtin_memcmp(head + 1, "abcdef", 6),
          "the failed fetch leaves the original length and bytes on disk");

    clock_nanoseconds = 1;
    rc = truncate ? kv_truncate(&mount, file->fhandle, 6, 1)
                  : kv_write(&mount, file->fhandle, "X", 1, 2);
    check(rc == (truncate ? 0 : 1) && place_of(file->vnode) != at &&
              krffs_walk(vol_of(&mount)->fs, "/edge") == place_of(file->vnode),
          "the open file and its name reach the relocated node");
    head = (const krffs_node_t *)(medium + place_of(file->vnode));
    check(kv_fsync(&mount, file->fhandle) == 0 && bcache_flush(&disk) == 0 &&
              head->type == KRFFS_RESERVED_NODE && head->data_size == 6 &&
              !__builtin_memcmp(head + 1, expected, 6),
          "the full file including its untouched tail reaches disk");
    check(head->modification_time.seconds == clock_seconds &&
              head->modification_time.nanoseconds == clock_nanoseconds &&
              head->attribute_change_time.seconds == clock_seconds &&
              head->attribute_change_time.nanoseconds == clock_nanoseconds,
          "both timestamps reach disk with the new seconds and nanoseconds");
    clock_nanoseconds = 0;
    clock_seconds--;
    teardown();
}

/** Exercise an overwrite and a same-length truncate at each split stamp. */
static void split_stamp_rows(void)
{
    split_stamp(KRFFS_FIELD_MTIME, 0);
    split_stamp(KRFFS_FIELD_MTIME, 1);
    split_stamp(KRFFS_FIELD_CTIME, 0);
    split_stamp(KRFFS_FIELD_CTIME, 1);
}

/** Fail the length store's second block after its comparison read. */
static void refuse_length_end(void)
{
    flush_hook = NULL;
    refuse_block = 1;
    refuse_skip = 1;
}

/** Check the byte count and EOF after an append at a split length field. */
static void split_length_failure(void)
{
    const uint32_t at = BCACHE_BLOCK_BYTES - KRFFS_FIELD_DATA_SIZE - 4;
    krffs_node_t *head;
    void *o;
    char back[512];
    int rc;

    k_memset(cached, 0, sizeof(cached));
    place(0, KRFFS_ROOT_NODE, at, IMAGE_BYTES - at, NULL);
    place(at, KRFFS_RESERVED_NODE, IMAGE_BYTES - at, at, "edge");
    head = (krffs_node_t *)(cached + at);
    head->data_size = 256;
    check(mount_cached(0) == 0, "mount for split length");
    o = open_handle("edge");
    k_memset(payload, 'x', 256);
    flush_hook = refuse_length_end;
    rc = kv_write(&mount, o, payload, 256, 256);
    check(refuse_block == -1 && rc == -EIO && kv_read(&mount, o, back, sizeof(back), 0) == 256,
          "a failed length store publishes no bytes of the append");
    check(kv_write(&mount, o, payload, 256, 256) == 256 &&
              kv_read(&mount, o, back, sizeof(back), 0) == 512 && back[511] == 'x',
          "the append succeeds after the block recovers");
    kv_release(&mount, o);
    kv_unmount(&mount);
}

/** Exercise each failure after the first half of a field was acquired. */
static void field_failure_rows(void)
{
    const uint32_t at = BCACHE_BLOCK_BYTES - 2;
    const uint32_t data = 0x11223344;
    struct krffs_volume *vol;
    int i;

    setup();
    vol = vol_of(&mount);
    for (i = 0; i < 2; i++) {
        k_memset(cached + at, 0, sizeof(data));
        buffers[0].dirty = buffers[1].dirty = 0;
        if (i == 0) {
            refuse_block = 1;
        } else {
            buffers[1].bytes = 1;
        }
        check(volume_write(vol, at, &data, sizeof(data)) != 0 && !cached[at] && !cached[at + 1] &&
                  !buffers[0].dirty && !buffers[1].dirty,
              "a missing or short second block leaves both field blocks alone");
    }
    buffers[1].bytes = BCACHE_BLOCK_BYTES;
    teardown();
}

/** Refuse a dirty mount during its orphan free and mount it again. */
static void refused_repair_row(void)
{
    uint32_t n = sizeof(krffs_node_t);
    int rc;

    setup();
    teardown();
    k_memset(cached, 0, sizeof(cached));
    place(0, KRFFS_ROOT_NODE, n, IMAGE_BYTES - 2 * n, NULL);
    place(n, KRFFS_RESERVED_NODE, n, n, NULL);
    place(2 * n, KRFFS_FREE_NODE, IMAGE_BYTES - 2 * n, n, NULL);
    k_memcpy(device, cached, sizeof(cached));
    k_memcpy(medium, cached, sizeof(cached));
    sync_error = 1;
    block_writes = 0;
    rc = krffs_volume_mount(&mount, &disk, 0, NULL);
    check(rc == -EIO && !mount.priv && !buffers[0].dirty && !writes_halted && !block_writes &&
              __builtin_memcmp(cached, medium, sizeof(cached)) == 0,
          "refusing an orphan repair drops its dirty blocks and its device halt");
    sync_error = 0;
    mount.flags = 0;
    rc = krffs_volume_mount(&mount, &disk, 0, NULL);
    check(rc == 0 && !(mount.flags & VFS_MS_RDONLY) && block_writes &&
              ((krffs_node_t *)(medium + n))->type == KRFFS_FREE_NODE,
          "a fresh writable mount repairs the recovered device");
    if (!rc) {
        kv_unmount(&mount);
    }
}

/** Fail validation before and after the dirty-volume repair. */
static void refused_chain_rows(void)
{
    static const int skips[] = {1, 2, 4, 5};
    unsigned i;
    int rc;

    setup();
    teardown();
    ((krffs_node_t *)cached)->mode &= ~KRFFS_MODE_DIRTY;
    k_memcpy(device, cached, sizeof(device));
    for (i = 0; i < sizeof(skips) / sizeof(skips[0]); i++) {
        refuse_skip = skips[i];
        refuse_block = 0;
        rc = krffs_volume_mount(&mount, &disk, 0, NULL);
        check(rc == -EIO && !mount.priv, "volume validation preserves a header read error");
    }
    sync_error = 1;
    rc = krffs_volume_mount(&mount, &disk, 0, NULL);
    check(rc == -EIO && !buffers[0].dirty && !(((krffs_node_t *)cached)->mode & KRFFS_MODE_DIRTY),
          "a refused dirty flag store leaves no dirty buffer for a later mount");
    sync_error = 0;
}

/** Fail the free at the last close of an unlinked file. */
static void last_close_failure(void)
{
    void *handle;
    struct krffs_volume *vol;

    setup();
    create("open");
    vol = vol_of(&mount);
    handle = open_handle("open");
    check(unlink_name("open") == 0, "unlink while open");
    refuse_block = 0;
    kv_release(&mount, handle);
    check(vol->fs->halted && vol->fs->check_owed && writes_halted && records_gone(),
          "a last close that cannot read the orphan halts its volume");
    teardown();
}

/** Fail the reap when the last close lands during unlink or replacement, which
 * then frees the node itself: the name is gone, and the volume stops. */
static void close_during_unlink_row(int replace)
{
    int rc;

    setup();
    if (replace) {
        create("new");
    }
    original = create("old");
    close_at_unlink = open_handle("old");
    fail_after_move = 1;
    rc = replace ? rename_name("new", "old") : unlink_name("old");
    check(!close_at_unlink && rc == 0 && vol_of(&mount)->fs->halted && writes_halted &&
              records_gone(),
          "a failed reap after a concurrent last close stops the volume");
    teardown();
}

/** Fail a buffered repair write on a disk whose normal sync always flushes. */
static void repair_flush_row(void)
{
    setup();
    disk.flags |= BLOCK_WRITE_THROUGH;
    sync_error = 1;
    check(volume_sync(vol_of(&mount)) != 0 && flush_calls == 0,
          "a failed ordered write issues no trailing drive flush");
    teardown();
}

/** Fail reclaim while fetching the victim header at the last close. */
static void reclaim_during_reap(void)
{
    void *handle;
    krffs_node_t *h;

    setup();
    h = (krffs_node_t *)(cached + create("held"));
    handle = open_handle("held");
    check(unlink_name("held") == 0, "hold an unlinked node");
    reclaim_error = 1;
    kv_release(&mount, handle);
    check(!reclaim_error && !recovery_active && vol_of(&mount)->fs->halted &&
              h->type == KRFFS_RESERVED_NODE,
          "a failed cache victim halts the reap even when the requested block is supplied");
    teardown();
}

/** Halt while acquiring the second block of a field that spans two. */
static void reclaim_during_store(void)
{
    uint32_t data = 0x11223344;
    uint32_t at = BCACHE_BLOCK_BYTES - 2;
    struct krffs_volume *vol;

    setup();
    vol = vol_of(&mount);
    bcache_recovering(&disk, 1);
    reclaim_error = 2;
    check(volume_write(vol, at, &data, sizeof(data)) < 0 && !reclaim_error && !cached[at] &&
              !cached[at + 2] && !buffers[0].dirty && !buffers[1].dirty,
          "a halt while fetching the second block leaves the entire field alone");
    bcache_recovering(&disk, 0);
    teardown();
}

/** Whether the medium has the file `name` with `size` bytes that are each `c`
 * or, where `other` is not 0, `other`, after a halt and a new mount. */
static int refused_medium(const char *name, uint32_t size, char c, char other)
{
    static char got[sizeof(payload)];
    struct vfs_stat st;
    void *node;
    uint32_t i;
    int ok;

    k_memcpy(cached, medium, sizeof(cached));
    k_memset(buffers, 0, sizeof(buffers));
    for (i = 0; i < IMAGE_BLOCKS; i++) {
        buffers[i].blk = i;
        buffers[i].data = cached + i * BCACHE_BLOCK_BYTES;
        buffers[i].bytes = BCACHE_BLOCK_BYTES;
    }
    if (krffs_volume_mount(&mount, &disk, 0, NULL) != 0) {
        return 0;
    }
    node = look_up(name);
    ok = node && kv_getattr(&mount, node, &st) == 0 && st.size == size &&
         kv_read(&mount, node, got, size, 0) == (int32_t)size;
    for (i = 0; ok && i < size; i++) {
        ok = got[i] == c || (other && got[i] == other);
    }
    if (node) {
        kv_put(&mount, node);
    }
    kv_unmount(&mount);
    return ok;
}

/* The changes of a file of 3000 bytes that the disk refuses a sector of: a
 * write over old bytes; one that grows it where it is; one that moves it; and a
 * truncation that grows it, whose zeros a range refuses. */
enum refused_change { LOSE_OVER, LOSE_GROW, LOSE_MOVE, LOSE_ZEROS, LOSE_CHANGES };

static const char *const refused_names[LOSE_CHANGES] = {
    "a refused write over old bytes", "a refused write that grows its file",
    "a refused write that moves its file", "a refused truncation that grows its file"};

/** Say `claim` of the change `kind`. */
static void refused_check(int ok, int kind, const char *claim)
{
    if (!ok) {
        printf("krffsmount-hosttest: fail: %s: %s\n", refused_names[kind], claim);
        failures++;
    }
}

/** The room of the volume with another file's bytes in it, then the files
 * "other", empty, and "lost", of 3000 bytes, on the medium, with a file behind
 * the second for `LOSE_MOVE`: their handles. */
static void refused_files(int kind, struct krffs_inode **file, struct krffs_inode **other)
{
    int fd, i;

    setup();
    fd = open_new("old");
    k_memset(payload, 'X', sizeof(payload));
    for (i = 0; i < 6; i++) {
        check(kv_write(&mount, fd_slot(&table, fd)->ofd->fhandle, payload, 8000,
                       (uint64_t)i * 8000) == 8000,
              "another file's bytes");
    }
    check(unlink_name("old") == 0, "remove the other file");
    fd_free(&table, fd);
    *other = fd_slot(&table, open_new("other"))->ofd->fhandle;
    *file = fd_slot(&table, open_new("lost"))->ofd->fhandle;
    k_memset(payload, 'a', sizeof(payload));
    check(kv_write(&mount, *file, payload, 3000, 0) == 3000, "the file of a refused change");
    if (kind == LOSE_MOVE) {
        create("behind");
    }
    check(kv_sync(&mount) == 0, "the volume before a refused change");
    original = (*file)->offset;
}

/** Make the change `kind` of `file`: 0 or its error. */
static int refused_make(int kind, struct krffs_inode *file)
{
    uint32_t size = kind == LOSE_OVER ? 2048 : 5000;
    int32_t rc;

    if (kind == LOSE_ZEROS) {
        return kv_truncate(&mount, file, 8000, 1);
    }
    k_memset(payload, 'n', sizeof(payload));
    rc = kv_write(&mount, file, payload, size, kind == LOSE_OVER ? 0 : 3000);
    return rc == (int32_t)size ? 0 : rc < 0 ? rc : -1;
}

/**
 * The change `kind` with a sector refused: it fails, the file is as long as it
 * was with old bytes of its own or new ones, the error is the file's, whose
 * place it follows, and the volume goes on: another file is written, a sync is
 * well, and the change is made again. With `stop` nothing comes after it but a
 * sync, and the medium has the old file with no byte of another.
 */
static void refused_change_row(int kind, int stop)
{
    struct krffs_inode *file, *other;
    struct vfs_stat st;
    uint32_t zeros;

    /* Once with nothing refused, for the place of the zeros. */
    refused_files(kind, &file, &other);
    refused_check(refused_make(kind, file) == 0 &&
                      (file->offset != original) == (kind == LOSE_MOVE),
                  kind, "with nothing refused it is made, in its place or in another");
    zeros = (uint32_t)(file->offset + sizeof(krffs_node_t) + 6000) / BLOCK_SECTOR_SIZE;
    teardown();

    refused_files(kind, &file, &other);
    if (kind == LOSE_ZEROS) {
        refuse_from = zeros;
        refuse_to = zeros + 1;
    } else {
        refuse_byte = 'n';
    }
    refused_check(refused_make(kind, file) == -EIO && refused_sectors > 0, kind, "it fails");
    refused_check(!(disk.flags & BLOCK_WRITE_FAILED) && !vol_of(&mount)->fs->halted &&
                      !(mount.flags & VFS_MS_RDONLY),
                  kind, "the volume goes on");
    refused_check(files_lost == 1 && lost_file == file->offset + 1 && nobody_lost == 0, kind,
                  "the file has one error, under its number");
    refused_check(kv_getattr(&mount, file, &st) == 0 && st.size == 3000, kind,
                  "the file has its length");
    if (!stop) {
        refused_check(kv_write(&mount, other, "O", 1, 0) == 1 && kv_fsync(&mount, other) == 0 &&
                          kv_sync(&mount) == 0 && nobody_lost == 0 && lost_file == file->offset + 1,
                      kind, "another file is written, with no error of its own");
    }
    refuse_byte = 0;
    refuse_from = refuse_to = 0;
    if (!stop) {
        refused_check(refused_make(kind, file) == 0 && kv_sync(&mount) == 0, kind,
                      "it is made again");
        refused_check(lost_file == file->offset + 1, kind, "the error is the file's still");
    }
    check(kv_sync(&mount) == 0, "a sync after a refused change");
    teardown();
    check(!refusals_on, "an unmount ends the refusals");
    if (stop) {
        refused_check(refused_medium("lost", 3000, 'a', kind == LOSE_OVER ? 'n' : 0), kind,
                      "the medium has the old file");
    }
}

/** Data of a file that another's sync sends: that sync is well, and the file
 * whose data was refused has the error, or the file system when nobody holds
 * it. A sector with a byte of a header in it is the volume's, so a refused
 * write of one stops it, though the change was a file's. */
static void refused_owner_rows(void)
{
    struct krffs_inode *file, *other;
    struct krffs_volume *vol;
    uint32_t block, mine;
    int fd, second;

    setup();
    vol = vol_of(&mount);
    fd = open_new("lost");
    file = fd_slot(&table, fd)->ofd->fhandle;
    second = open_new("other");
    other = fd_slot(&table, second)->ofd->fhandle;
    k_memset(payload, 'a', sizeof(payload));
    check(kv_write(&mount, file, payload, 8000, 0) == 8000 && kv_sync(&mount) == 0,
          "a file of whole blocks");
    block = (uint32_t)(file->offset + 5000) / BCACHE_BLOCK_BYTES;
    check(marked[block][1] != 0 && marked[block][1] == file->file,
          "a block inside the file is marked its data");
    k_memset(buffers[block].data + BLOCK_SECTOR_SIZE, 'n', BLOCK_SECTOR_SIZE);
    buffers[block].dirty = 1;
    refuse_byte = 'n';
    check(kv_write(&mount, other, payload, 100, 0) == 100 && files_lost == 1 &&
              lost_file == file->offset + 1,
          "a write that sends another file's refused data is well, and that file is told");
    buffers[block].dirty = 1;
    check(kv_sync(&mount) == 0 && files_lost == 2, "so is a sync of the volume");
    buffers[block].dirty = 1;
    buffers[block].owner = owner_of(file);
    check(kv_fsync(&mount, file) == -EIO && files_lost == 3, "an fsync of the file tells it");
    refuse_byte = 0;
    mine = file->file;
    fd_free(&table, fd);
    refused[block][1] = mine;
    check(kv_sync(&mount) == 0 && nobody_lost == 1,
          "the loss of a file nobody holds is the file system's");
    check(!vol->fs->halted && !(disk.flags & BLOCK_WRITE_FAILED), "none of it stops the volume");

    /* The first sector of the file has the end of its header. */
    refuse_from = other->offset / BLOCK_SECTOR_SIZE;
    refuse_to = (other->offset + sizeof(krffs_node_t) + BLOCK_SECTOR_SIZE - 1) / BLOCK_SECTOR_SIZE;
    check(kv_write(&mount, other, payload, 100, 0) != 100 || vol->fs->halted ||
              (disk.flags & BLOCK_WRITE_FAILED),
          "a refused header stops the volume");
    check(disk.flags & BLOCK_WRITE_FAILED, "and is the volume's failure in the cache");
    refuse_from = refuse_to = 0;
    writes_halted = 1;
    teardown();
}

/** A truncation that cuts a file puts the header of the free room in a sector
 * that was the file's data, which is the volume's from then on: a refused write
 * of it stops the volume. */
static void refused_header_row(void)
{
    struct krffs_inode *file = NULL;
    uint64_t tail = 0;
    int round;

    for (round = 0; round < 2; round++) {
        setup();
        file = fd_slot(&table, open_new("cut"))->ofd->fhandle;
        k_memset(payload, 'a', sizeof(payload));
        check(kv_write(&mount, file, payload, 8000, 0) == 8000 && kv_sync(&mount) == 0,
              "a file to cut");
        if (round) {
            refuse_from = (uint32_t)tail / BLOCK_SECTOR_SIZE;
            refuse_to = refuse_from + 1;
        }
        (void)kv_truncate(&mount, file, 5000, 1);
        if (!round) {
            tail = file->offset + ((krffs_node_t *)(cached + file->offset))->size;
            check(tail < file->offset + 8000 && !(disk.flags & BLOCK_WRITE_FAILED),
                  "a header goes where the file's data was");
        } else {
            check(refused_sectors > 0 && (disk.flags & BLOCK_WRITE_FAILED) && files_lost == 0,
                  "a refused header in a sector that was data stops the volume");
            refuse_from = refuse_to = 0;
            writes_halted = 1;
        }
        teardown();
    }
}

/** The rows of a file's data that the disk refuses. */
static void refused_rows(void)
{
    int kind;

    for (kind = 0; kind < LOSE_CHANGES; kind++) {
        refused_change_row(kind, 0);
        refused_change_row(kind, 1);
    }
    refused_owner_rows();
    refused_header_row();
}

/** Run the independent volume failure rows. */
static void volume_failure_rows(void)
{
    stamp_fetch_failure(1);
    stamp_fetch_failure(2);
    split_stamp_rows();
    split_length_failure();
    field_failure_rows();
    refused_repair_row();
    refused_chain_rows();
    last_close_failure();
    close_during_unlink_row(0);
    close_during_unlink_row(1);
    repair_flush_row();
    reclaim_during_reap();
    reclaim_during_store();
}

/**
 * Run every row: relocation by a write and by a truncate, a directory read, a
 * listing beside removals, a directory removed under a walk, an O_PATH pin, the
 * end of a removed file's watches, a failed relocation of each kind, the
 * unmount's order of writes, a failed clean flush, the errors of a creation, an
 * owner across a block, a taken identifier, a working directory, the refusals
 * of unlink, rename and rmdir, the group of a node made in a set-group-ID
 * directory, and an fsync that writes one file, across a move, with the link a
 * shrink leaves after its tag is lost, and after a failed write, the dirty flag
 * an owed check of names keeps, and the data of a file that the disk refuses.
 * Returns 1 when a row failed, else 0.
 */
int main(int argc, char **argv)
{
    if (argc == 2 && __builtin_strcmp(argv[1], "split-timestamps") == 0) {
        split_stamp_rows();
        printf("krffsmount-hosttest: split timestamp rows: %d failures\n", failures);
        return failures != 0;
    }
    if (argc == 2 && __builtin_strcmp(argv[1], "timestamps") == 0) {
        stamp_fetch_failure(1);
        stamp_fetch_failure(2);
        split_stamp_rows();
        failed_relocation(0);
        failed_relocation(1);
        owned_fsync();
        printf("krffsmount-hosttest: timestamp rows: %d failures\n", failures);
        return failures != 0;
    }
    volume_failure_rows();
    if (argc == 2 && __builtin_strcmp(argv[1], "failures") == 0) {
        printf("krffsmount-hosttest: failure rows: %d failures\n", failures);
        return failures != 0;
    }
    refused_rows();
    if (argc == 2 && __builtin_strcmp(argv[1], "refused") == 0) {
        printf("krffsmount-hosttest: refused rows: %d failures\n", failures);
        return failures != 0;
    }
    relocation(0);
    relocation(1);
    directory();
    listing_after_removal();
    removed_while_held();
    removed_row();
    unopened();
    watches_end();
    failed_relocation(0);
    failed_relocation(1);
    durability();
    failed_clean_flush();
    creation_errors();
    owner_across();
    taken_identifier();
    refusals();
    halted_refusals();
    phase_reported();
    refused_rename_keeps_destination();
    setgid_group();
    owned_fsync();
    owned_across_move();
    shrink_link(0);
    shrink_link(1);
    failed_link();
    failed_shrink_flush();
    owed_check();
    full_group();
    sector_merge();
    loop_sector_phase();
    owned_after_failure();
    if (!failures) {
        printf("krffsmount-hosttest: result: pass: relocation and durability\n");
    }
    return failures != 0;
}
