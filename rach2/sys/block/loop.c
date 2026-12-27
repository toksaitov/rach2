/*
 * loop.c: block devices over regular files.
 *
 * A device's read is a read of the file through the file system it is on,
 * and its write is a write of that file. The device is write-through
 * (`BLOCK_WRITE_THROUGH`) and its flush is a sync of the file, so a write
 * the buffer cache sends without `BLOCK_REQ_NOFLUSH`, and every durable sync
 * of the cache, ends with the file synced, while the cache's other writes
 * leave the sync to the next flush. Each write to a file on a mount with
 * `sync` ends with the file's fdatasync, as any write there does. That is what
 * lets a file system be in a file: an image on a disk, on a stick, or on a
 * root that is only memory.
 *
 * The device sleeps its caller and answers in the same call
 * (`BLOCK_CALLER_SYNC`): it takes no request of the pool, because the device
 * under it takes one from the same pool while it waits. It gives that device
 * as its `backing`, and the buffer cache reads the chain to let a caller
 * holding one of its blocks take a block of the device below.
 *
 * While a file is attached it is reached through the device and nowhere
 * else: a write, a truncation and an attribute change that would change its
 * length are refused, so the image does not move under the file system
 * mounted on the device.
 *
 * A transfer reads the attachment and counts itself in flight under
 * `loop_lock`, and a detach or a release unpublishes the device under it only
 * when no transfer is in flight. Linux's loop checks `lo_state` in
 * `loop_queue_rq` (drivers/block/loop.c:1815-1825); its `loop_clr_fd` only
 * marks the device `LO_FLAGS_AUTOCLEAR`, and `Lo_rundown` as well for a sole
 * opener (loop.c:1187-1189); with other openers the device stays `Lo_bound`
 * until `lo_release`, at the last close, marks it `Lo_rundown` and lets the
 * file go (loop.c:1707-1715), when no I/O can be in flight. Here a detach too
 * is left to the last close while somebody else has the node open, and
 * otherwise lets the file go at once and answers `EBUSY` while a transfer is
 * in flight. The transfer then runs in the caller, which is this device's
 * worker, where Linux's runs on its work queue (loop.c:776-869), under the
 * locks of the file system the file is on.
 *
 * Each step of attaching and detaching that decides something is one hold of
 * `loop_lock`, where Linux holds `lo_mutex` (loop.c:77) across them, and what
 * sleeps, the sync of a detach's buffers and the close of the file among it,
 * runs with no lock held: the close may end the last mount of another loop
 * device, whose detach then runs inside this one's. A slot goes from free to
 * `used` and `attaching`, to `attached`, to `releasing`, which one thread sets
 * and which nothing but that thread's `loop_release` ends, and is free again,
 * unless a thread still holds a buffer of the device in the cache or a program
 * has its node open: the slot then stays taken with no file, and the release is
 * owed until that buffer is let go and the node closed (`release_due`), as
 * Linux's device is `Lo_rundown` until its last close.
 */

#include "loop.h"
#include "../fs/sysfs_dev.h"
#include "../mm/filemap.h"

#include "../fs/bcache.h"
#include "../fs/fd.h"
#include "../fs/krffsmount.h"
#include "../fs/vfs.h"
#include "../fs/walkseq.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/pressure.h"
#include "../mm/usercopy.h"
#include "../proc/process.h"
#include "../proc/refusal.h"
#include "../proc/sched.h"
#include "../proc/work.h"

/* How far a reader of a file's write-back errors has read them, as a
 * description's `wb_seen` and `ino_seen`: those of the file system it is on
 * (`vfs_fsync`) and its own (`vfs_ino_err_check`). */
struct loop_seen {
    uint32_t fs;
    uint32_t file;
};

struct loop_device {
    block_device_t dev; /* first: a device pointer is a loop pointer */
    int used;           /* the slot is taken, whether or not it is attached */
    int attaching;      /* claimed, with the steps that can sleep still to run */
    int attached;       /* the file is open and the device can be reached */
    int releasing;      /* unpublished, and a thread is letting go of the file */
    int index;
    uint32_t claim; /* counts the slot's claims, so a detach that slept knows its attachment */
    struct vfs_mount *mnt;
    /* The mount whose file system the file is on (`vfs_mount_base` of
     * `mnt`), which `loop_backs` compares and never dereferences. Written
     * with `node` under `loop_lock`; `mnt`'s description keeps it. */
    const struct vfs_mount *base;
    void *node;
    void *handle;
    struct loop_seen seen; /* the attachment's place in the write-back errors */
    int writable;
    /* A writable attachment's reservation of the file for writing through
     * `mnt` (`fd_ofd_access`), as Linux's loop holds its file open for
     * writing: it makes a remount of `mnt` read-only answer EBUSY until the
     * release, and the file's execution ETXTBSY. NULL for a read-only one. */
    struct open_file *wres;
    int in_flight; /* transfers inside the file system the file is on */
    /* The writes of the file and its syncs by the flush, which /proc/loop
     * reports so a test can see that a sync happened; the flush reads
     * `writes` to tell whether one was answered while it synced. */
    uint32_t writes;
    uint32_t syncs;
    /* A release is owed, which `loop_settle` or a detach makes: the medium
     * went, or the file is let go already and the slot is kept for a buffer
     * of the device that a thread held then, or for an open node. */
    int release_due;
    int leaving;              /* `loop_device_gone` works on it: the slot is not let go */
    char path[LOOP_PATH_MAX]; /* what it was called when it was attached */
    uint64_t ino;             /* the file's inode number, which LOOP_GET_STATUS64 reports */
    int autoclear;            /* detach when the last description and mount have gone */
    int opens;                /* descriptions open on the node, attached or not */
    int mounts;               /* the mounts of the device, from before the record of one has
                               * it until after (`loop_mount_hold`) */
};

static struct loop_device loops[LOOP_DEVICES];

/* Everything a slot says but what its attachment alone reads: `seen`, which
 * the flushes use, and `wres`. The file (`mnt`, `node`, `handle`) and the
 * device's size and flags change only while the slot is not attached and no
 * transfer is in flight, and so a transfer reads them once it is counted. Taken
 * with interrupts off; it is a leaf. */
static struct spinlock loop_lock = SPINLOCK_INIT_NAMED("loop_lock");

/* Makes the releases owed (`loop_settle`) once a transfer or a farewell that
 * the last mount or the last close of a node did not wait for has ended, with
 * no lock held, since a transfer ends under the locks of the file system above
 * the device. */
static void loop_work_run(struct work *work);
static struct work loop_work = WORK_INIT(loop_work_run);

/** What a transfer reads of the attachment when it begins. */
struct loop_file {
    struct vfs_mount *mnt;
    void *node;
    void *handle;
    uint64_t ino;
    int writable;
    uint32_t writes; /* `writes` as the transfer began, for the flush */
    int tries;       /* reclaim's transfer, which waits for nobody (`loop_tries`) */
};

/** The loop device whose `dev` is `device`. */
static struct loop_device *loop_of(block_device_t *device)
{
    return (struct loop_device *)device;
}

/**
 * Whether the calling thread's transfer is one of kswapd's (`device_try`), and
 * so neither sleeps for the lock of the file nor waits for memory: whoever
 * holds that lock may itself wait for a frame, which kswapd is to free. It
 * answers -EAGAIN (`loop_put_off`). Not a transfer inside another device's,
 * whose half-made write could not be left there. Linux's kswapd never comes
 * here, since its loop writes on a worker.
 */
static int loop_tries(void)
{
    return current_proc && current_proc->device_try != 0 && current_proc->device_io == 0;
}

/**
 * Begin a transfer of `count` sectors at `lba` of `loop`, or a flush when
 * `count` is 0: when it is attached and has those sectors, count the
 * transfer in flight and copy the attachment into `f`, under `loop_lock`.
 * Returns 0, or `-EIO` for a device not attached or a range past its end.
 *
 * The range is checked under the lock against the attachment the transfer
 * will use, since a detach and a new attach of a smaller file may come
 * between a check before it and the transfer; Linux sets the size before it
 * sets `Lo_bound` (loop_configure, loop.c:1052-1058) and checks the range
 * against it in `bio_check_eod` (block/blk-core.c:549-564). A detach or a
 * release waits for the count to fall to 0 before it lets the file go, so
 * `f` stays good until `loop_end`.
 */
static int loop_begin(struct loop_device *loop, uint64_t lba, uint32_t count, struct loop_file *f)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);

    if (!loop->attached ||
        (count != 0 && (lba >= loop->dev.sector_count || count > loop->dev.sector_count - lba))) {
        spin_unlock_irqrestore(&loop_lock, flags);
        return -EIO;
    }
    loop->in_flight++;
    f->mnt = loop->mnt;
    f->node = loop->node;
    f->handle = loop->handle;
    f->ino = loop->ino;
    f->writable = loop->writable;
    f->writes = loop->writes;
    f->tries = loop_tries();
    spin_unlock_irqrestore(&loop_lock, flags);
    return 0;
}

/** Move `*mnt` and `*handle`, a file's mount and its handle there, to the file
 * that has its bytes, which for a file of an overlay or a passthrough file of
 * FUSE is one on another mount (`vfs_behind`). It stays the same while the file
 * is open. */
static void loop_file_under(const struct vfs_mount **mnt, void **handle)
{
    while (vfs_behind(mnt, handle)) {
    }
}

/**
 * The device's phase (block.h): where in a sector of the medium the first byte
 * of the file lies that is open as `handle` on `mnt` and has its bytes itself
 * (`loop_file_under`). The caller holds the file's lock through publication.
 * A file system that keeps files in whole blocks uses its device's phase.
 * The device under the file system is none for the boot root, whose pages
 * begin on sectors, or one whose phase is 0: a disk, a partition of one, or
 * a loop device whose sectors are sectors of the medium. Attachment refuses
 * a file on a device of any other phase, and a file of KRFFS on a loop
 * device, since a relocation moves the file and the phase it gave the device
 * below would no longer hold for the volume above. So the file system's own
 * cache blocks begin on sectors of the medium, and the file's phase places
 * every edge a stop can cut its image at.
 */
static uint32_t loop_phase(const struct vfs_mount *mnt, void *handle)
{
    const struct vfs_mount *base = mnt->bind_of ? mnt->bind_of : mnt;

    if (base->type->ops && base->type->ops->phase) {
        return base->type->ops->phase(handle);
    }
    return base->dev ? base->dev->sector_phase : 0;
}

/** Whether nothing keeps `loop` from being let go: no transfer inside the file
 * system the file is on, no mount, no thread that lets go of it already, and no
 * farewell of its medium under way (`loop_device_gone`). Under `loop_lock`. */
static int loop_idle(const struct loop_device *loop)
{
    return loop->in_flight == 0 && loop->mounts == 0 && !loop->releasing && !loop->leaving;
}

/** Whether `loop` owes a release that nothing holds up: an open node does not
 * hold up the file's, but that of a slot kept with none. Under `loop_lock`. */
static int loop_owes(const struct loop_device *loop)
{
    return loop->release_due && loop_idle(loop) && (loop->mnt || loop->opens == 0);
}

/**
 * End a transfer that `loop_begin` began, under `loop_lock`: a write
 * (`wrote`) counts and marks the device unflushed, a sync that succeeded
 * (`synced`) counts and clears the mark unless a write was answered while
 * it ran, since the sync may not have covered it. The last transfer of a device
 * whose medium went and whose mounts have ended leaves its release to
 * `loop_work`.
 */
static void loop_end(struct loop_device *loop, const struct loop_file *f, int wrote, int synced)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int owes;

    if (wrote) {
        loop->writes++;
        loop->dev.unflushed = 1;
    }
    if (synced) {
        loop->syncs++;
        if (loop->writes == f->writes) {
            loop->dev.unflushed = 0;
        }
    }
    loop->in_flight--;
    owes = loop_owes(loop);
    spin_unlock_irqrestore(&loop_lock, flags);
    if (owes) {
        (void)work_queue(work_shared, &loop_work);
    }
}

/**
 * End the transfer `f` of `loop` that reclaim is to make another time, a write
 * of which a part may have reached the file (`wrote`): -EAGAIN, which the
 * buffer cache takes neither for a write nor for a failure (`put_off`). The
 * reclaim may rest for it (`mem_reclaim_busy`).
 */
static int loop_put_off(struct loop_device *loop, const struct loop_file *f, int wrote)
{
    loop_end(loop, f, wrote, 0);
    mem_reclaim_busy();
    return -EAGAIN;
}

/**
 * Whether the file of `loop` is on a volume that is on a loop device itself.
 * Reclaim's transfer does not begin there even with the file's lock free, since
 * a writer of that volume may wait for memory with the volume's own locks held:
 * the flusher writes such a device's buffers.
 */
static int loop_on_loop(const struct loop_device *loop)
{
    return loop->dev.backing && (block_flags(loop->dev.backing) & BLOCK_CALLER_SYNC) != 0;
}

/**
 * Enter the file system a transfer's file is on: count it in the caller's
 * `device_io`, so that a SIGKILL pending for the caller does not end the
 * transfer's write there, a write into a hole of the file may take the blocks
 * that file system reserves, whoever the caller is (`ext2_may_use_reserved`),
 * and the name cache's deferred puts are not run by the write's unlock of the
 * file (`dcache_drain`). The marks the caller's own call has of a refusal of
 * memory are kept in `*was`, and the transfer begins with none, by which
 * `loop_memory_wait` knows a refusal of its own.
 *
 * The transfer runs in whatever thread reached the device: one that writes
 * back the cache of the file system on the device as it dies, from its exit
 * or with its process killed during a write, too. Linux's loop runs it on
 * a worker that no signal reaches (`loop_queue_work`,
 * drivers/block/loop.c:776-869) and that has the kernel's rights, and so must
 * this: a write refused for the caller's signal or the caller's rights is a
 * failed write of the device, which the file system above it records and
 * answers by going read-only.
 */
static void loop_fs_enter(struct call_marks *was)
{
    call_marks_keep(was);
    if (current_proc) {
        current_proc->device_io++;
        refusals_forget();
    }
}

/** End what `loop_fs_enter` began with `was`. */
static void loop_fs_exit(const struct call_marks *was)
{
    if (current_proc) {
        current_proc->device_io--;
        current_proc->limit_past = LIMIT_NONE;
    }
    call_marks_put(was);
}

/**
 * Whether a transfer of `loop` that ended with -ENOMEM asks the file system the
 * file is on again: 1 once it has waited for reclaim, however often it asks,
 * since the file system on the device takes a failed write for one of a medium
 * that is lost, and stops or gives up the data. Linux's worker runs with
 * PF_MEMALLOC_NOIO (`loop_process_work`, drivers/block/loop.c), under which the
 * allocator asks without end for the few pages such a write needs
 * (`out_of_memory`, mm/oom_kill.c).
 *
 * The wait is that of a call that was refused (`mem_call_wait`), which ends for
 * a caller that is dying; the transfer then asks at each tick. At the limit of
 * the caller's memory group it goes on past the limit once the group has
 * nothing to give back (`mem_limit_room`). The locks of the file system above
 * stay held, as those of a caller of `ext2_memory_wait` do, and the file's own
 * is free.
 *
 * 0 when the kernel refused nothing, so that the error is another's, as one
 * that a FUSE daemon answers; for a run of pages longer than anybody waits for
 * (`mem_heap_refused`), once the medium has gone, and where no thread can
 * sleep. A swapoff's requests leave no mark (`swapoff`), and it waits too.
 */
static int loop_memory_wait(const struct loop_device *loop)
{
    process_t *p = current_proc;
    uint64_t since = 0;

    if (!p || !(p->call_refused || p->swapoff) || !kirq_enabled() || !sched_is_enabled() ||
        (loop->dev.flags & BLOCK_GONE)) {
        return 0;
    }
    if (p->reclaiming || (!mem_limit_room() && !mem_call_wait(&since))) {
        mem_reclaim_turn();
    }
    refusals_forget();
    return 1;
}

/**
 * Whether a transfer of `count` sectors is one this device can move: at
 * least one, and few enough that the byte count does not wrap.
 *
 * The block layer bounds every request before it calls a device, and this
 * and `loop_begin` check the same of what arrives: a device that trusted its
 * caller would read or write past the end of the file it stands on, and a
 * count that wrapped the byte arithmetic would move nothing and report
 * success.
 */
static int loop_count_ok(uint32_t count)
{
    return count != 0 && count <= 0x7FFFFFu;
}

/**
 * Read whole sectors from the file through the file system it is on, which is
 * asked for the rest after a part, and again for what it found no memory for
 * (`loop_memory_wait`).
 *
 * Any other short answer is a device error, `-EIO`: the file's length fixed the
 * sector count at the attachment and nothing may change it while it is
 * attached, so a transfer that does not move every byte means the file is not
 * what it was. The same holds for `loop_write`.
 */
static int loop_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer)
{
    struct loop_device *loop = loop_of(device);
    uint32_t bytes = count * BLOCK_SECTOR_SIZE;
    uint32_t done = 0;
    struct call_marks was;
    struct loop_file f;
    int32_t got;

    if (!loop_count_ok(count) || loop_begin(loop, lba, count, &f) != 0) {
        return -EIO;
    }
    loop_fs_enter(&was);
    do {
        got = vfs_read(f.mnt, f.handle, (uint8_t *)buffer + done, bytes - done,
                       lba * BLOCK_SECTOR_SIZE + done);
        done += got > 0 ? (uint32_t)got : 0;
    } while (done < bytes && (got > 0 || (got == -ENOMEM && loop_memory_wait(loop))));
    loop_fs_exit(&was);
    loop_end(loop, &f, 0, 0);
    if (done != bytes) {
        klog(KLOG_WARN, "loop", "read: loop%d: sector %u: short by %u: %d", loop->index,
             (uint32_t)lba, bytes - done, (int)got);
        return -EIO;
    }
    return 0;
}

/**
 * Sync the file `node` of `mnt`, whose number was `ino` when it was attached,
 * open as `handle`, by `sync`, `vfs_fsync` or
 * `vfs_fdatasync`: 0, the sync's error, or a write-back error recorded since
 * `*seen` looked, which moves past it, as Linux's loop syncs through its own
 * open of the file (`lo_req_flush`, drivers/block/loop.c). The file's own
 * errors are asked for beside the file system's, since a failed write-back of
 * a mapping's pages is recorded there alone, and a sync after it may find
 * nothing that fails.
 */
static int loop_sync_file(struct vfs_mount *mnt, void *node, void *handle, uint64_t ino,
                          struct loop_seen *seen,
                          int (*sync)(struct vfs_mount *mnt, void *handle, uint32_t *seen))
{
    int rc = sync(mnt, handle, &seen->fs);
    int kept = vfs_node_err_check(mnt, node, ino, &seen->file);

    return vfs_sync_told(rc, kept);
}

/** `loop_sync_file` of the file `f` of a transfer of `loop`, asked again while
 * it finds no memory (`loop_memory_wait`), unless it is reclaim's, with no lock
 * of the file held. */
static int loop_sync(struct loop_device *loop, const struct loop_file *f,
                     int (*sync)(struct vfs_mount *mnt, void *handle, uint32_t *seen))
{
    int rc;

    do {
        rc = loop_sync_file(f->mnt, f->node, f->handle, f->ino, &loop->seen, sync);
    } while (rc == -ENOMEM && !f->tries && loop_memory_wait(loop));
    return rc;
}

/**
 * Write the `bytes` at `buffer` into the file `f` of a transfer of `loop` from
 * `at` on, and into the pages that mappings have of it: how many are written,
 * with the last answer of the file system in `*err`, which is asked for the
 * rest after a part, and again for what it found no memory for
 * (`loop_memory_wait`), with the file's lock let go meanwhile. Reclaim's
 * transfer ends there, and with -EAGAIN where another holds the lock.
 */
static uint32_t loop_write_bytes(const struct loop_device *loop, const struct loop_file *f,
                                 const uint8_t *buffer, uint32_t bytes, uint64_t at, int32_t *err)
{
    struct vfs_ref file;
    uint32_t done = 0;
    int32_t rc;

    file.mnt = f->mnt;
    file.node = f->node;
    do {
        if (!f->tries) {
            vfs_node_lock(&file);
        } else if (!vfs_node_trylock(&file)) {
            rc = -EAGAIN;
            break;
        }
        rc = vfs_write(f->mnt, f->handle, buffer + done, bytes - done, at + done);
        if (rc > 0) {
            filemap_disk_written(f->mnt, f->ino, at + done, buffer + done, (uint32_t)rc);
            done += (uint32_t)rc;
        }
        if (f->tries) {
            vfs_node_untry(&file);
        } else {
            vfs_node_unlock(&file);
        }
    } while (done < bytes && (rc > 0 || (rc == -ENOMEM && !f->tries && loop_memory_wait(loop))));
    *err = rc;
    return done;
}

/**
 * Write whole sectors into the file: 0; `-EROFS` on a read-only attachment, or
 * `-EIO` for a short write or a failed sync, neither of which is one for want
 * of memory (`loop_write_bytes`, `loop_sync`). On a mount with `sync`
 * (`vfs_write_syncs`) the write ends with the file's fdatasync, as Linux's
 * worker's does in `generic_write_sync` (include/linux/fs.h), and otherwise the
 * bytes are on the medium after the next flush. The device stays marked
 * unflushed in either case, so that flush syncs the file whole. Where a write
 * waits for the disk (`vfs_write_waits`), the answer of one that failed is all
 * there is to say of it: the flush does not say so again, which the file system
 * above would take for a failed flush. Reclaim's write that would wait is put
 * off (`loop_put_off`).
 */
static int loop_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer)
{
    struct loop_device *loop = loop_of(device);
    uint32_t bytes = count * BLOCK_SECTOR_SIZE, wrote;
    struct call_marks was;
    struct loop_file f;
    int32_t err;
    int synced = 0, later;

    if (!loop_count_ok(count) || loop_begin(loop, lba, count, &f) != 0) {
        return -EIO;
    }
    if (!f.writable) {
        loop_end(loop, &f, 0, 0);
        return -EROFS;
    }
    if (f.tries && loop_on_loop(loop)) {
        return loop_put_off(loop, &f, 0);
    }
    loop_fs_enter(&was);
    wrote = loop_write_bytes(loop, &f, buffer, bytes, lba * BLOCK_SECTOR_SIZE, &err);
    if (wrote > 0 && vfs_write_syncs(f.mnt, f.handle)) {
        synced = loop_sync(loop, &f, vfs_fdatasync);
    }
    later =
        f.tries && ((wrote != bytes && (err == -EAGAIN || err == -ENOMEM)) || synced == -ENOMEM);
    if (wrote != bytes && !later && vfs_write_waits(f.mnt)) {
        (void)vfs_node_err_check(f.mnt, f.node, f.ino, &loop->seen.file);
    }
    loop_fs_exit(&was);
    if (later) {
        return loop_put_off(loop, &f, wrote > 0);
    }
    loop_end(loop, &f, 1, 0);
    if (wrote != bytes) {
        klog(KLOG_WARN, "loop", "write: loop%d: sector %u: short by %u: %d", loop->index,
             (uint32_t)lba, bytes - wrote, (int)err);
        return -EIO;
    }
    if (synced != 0) {
        klog(KLOG_WARN, "loop", "write: loop%d: sector %u: the sync failed: %d", loop->index,
             (uint32_t)lba, synced);
        return -EIO;
    }
    return 0;
}

/**
 * Sync the file, in the call; `request` is always NULL for this device. The
 * device is marked flushed only when no write was answered while the sync
 * slept, since the sync may not have covered it. A sync that finds no memory is
 * asked again (`loop_sync`), and reclaim's is put off (`loop_put_off`).
 */
static int loop_flush(block_device_t *device, struct block_request *request)
{
    struct loop_device *loop = loop_of(device);
    struct call_marks was;
    struct loop_file f;
    int rc;

    (void)request;
    if (loop_begin(loop, 0, 0, &f) != 0) {
        return -EIO;
    }
    if (f.tries && loop_on_loop(loop)) {
        return loop_put_off(loop, &f, 0);
    }
    loop_fs_enter(&was);
    rc = loop_sync(loop, &f, vfs_fsync);
    loop_fs_exit(&was);
    if (rc == -ENOMEM && f.tries) {
        return loop_put_off(loop, &f, 0);
    }
    loop_end(loop, &f, 0, rc == 0);
    return rc == 0 ? 0 : -EIO;
}

int loop_file_busy(block_device_t *device)
{
    struct loop_device *loop = loop_of(device);
    struct loop_file f;
    struct vfs_ref file;
    int busy;

    if (device->write != loop_write || loop_begin(loop, 0, 0, &f) != 0) {
        return 0;
    }
    file.mnt = f.mnt;
    file.node = f.node;
    busy = !vfs_node_trylock(&file);
    if (!busy) {
        vfs_node_untry(&file);
    }
    loop_end(loop, &f, 0, 0);
    return busy;
}

block_device_t *loop_attached_at(int index)
{
    if (index < 0 || index >= LOOP_DEVICES || !*(const volatile int *)&loops[index].attached) {
        return 0;
    }
    return &loops[index].dev;
}

block_device_t *loop_node_device(int index, int write, int32_t *err)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    block_device_t *dev = loop_attached_at(index);

    *err = !dev                              ? -ENXIO
           : write && !loops[index].writable ? -EROFS
           : write && loops[index].mounts    ? -EBUSY
                                             : 0;
    spin_unlock_irqrestore(&loop_lock, flags);
    return *err == 0 ? dev : 0;
}

block_device_t *loop_mount_hold(int index)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    block_device_t *dev = loop_attached_at(index);

    if (dev) {
        loops[index].mounts++;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return dev;
}

/**
 * Whether the file `node` of `mnt` backs a loop device. A caller with an
 * open handle asks with its node (`handle_node` in vfs.c), since another
 * open of the same file has a handle of its own.
 *
 * The mounts are compared by the file system they show (`vfs_mount_base`):
 * a bind keeps the nodes of the mount it was made from under a record of its
 * own, so a file attached through one mount and reached through another is
 * the same file. The slot's side is the base the attach cached, read with
 * the node under `loop_lock`, since a detach clears them without the lock a
 * caller of this may hold, and the slot's own mount, a bind that the detach
 * may let the reaper free, is never read.
 */
int loop_backs(struct vfs_mount *mnt, void *node)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int i, backs = 0;

    for (i = 0; i < LOOP_DEVICES && !backs; i++) {
        backs = loops[i].base == base && loops[i].node == node;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return backs;
}

/** Close the file `node` of `mnt`, open as `handle` with the reservation `wres`
 * or NULL, that an attachment had. The mount may be the last of a volume that
 * is detached already, which then ends here. May sleep; no lock is held. */
static void loop_file_close(struct vfs_mount *mnt, void *node, void *handle, struct open_file *wres)
{
    fd_ofd_unref(wres);
    vfs_desc_close(mnt, node, handle);
}

/**
 * Drop the buffers the cache has of `loop`'s device, which is unpublished and
 * has no mount: whether one stays, held by a thread or in a journal's record.
 *
 * A dirty buffer has nowhere left to be written and is given up, with a
 * warning. A held one is marked to be dropped when its holder lets it go
 * (`bcache_drop`); until then the holder may be on its way to a request of
 * this device, a writer of the cache with the cache's write lock given up
 * and not yet counted in flight, or between two requests of one write.
 */
static int loop_buffers_stay(struct loop_device *loop)
{
    int dropped;

    if (bcache_invalidate(&loop->dev) == 0) {
        return 0;
    }
    dropped = bcache_drop(&loop->dev);
    if (dropped != 0) {
        klog(KLOG_WARN, "loop", "loop%d: gave up %d blocks that were not written", loop->index,
             dropped);
    }
    return bcache_invalidate(&loop->dev) != 0;
}

/**
 * Let go of everything the attachment holds and free the slot, whose
 * `releasing` the caller set in the hold of `loop_lock` that unpublished the
 * device with no transfer in flight: 1, or 0 when the slot stays taken.
 *
 * The buffers go before the slot is free: once it is free the next
 * attachment's blocks are under the same device, and a thread that held a
 * buffer of this one across the release would read or write the next
 * attachment's file with it. So while the cache has such a buffer
 * (`loop_buffers_stay`) the slot stays taken, with no file and the release
 * owed (`release_due`), and the next settle or detach looks again. It stays so
 * while a program has the node open, too, whose next write would go into the
 * next attachment's file, until the last close. The file is let go in any case,
 * since no transfer begins on a device that is not attached, and is closed
 * last.
 */
static int loop_release(struct loop_device *loop)
{
    struct vfs_mount *mnt;
    void *node, *handle;
    struct open_file *wres;
    uint32_t flags;
    int stay = loop_buffers_stay(loop);

    flags = spin_lock_irqsave(&loop_lock);
    stay = stay || loop->opens != 0;
    mnt = loop->mnt;
    node = loop->node;
    handle = loop->handle;
    wres = loop->wres;
    loop->release_due = stay;
    loop->mnt = 0;
    loop->base = 0;
    loop->node = 0;
    loop->handle = 0;
    loop->wres = 0;
    loop->autoclear = 0;
    loop->path[0] = '\0';
    loop->releasing = 0;
    loop->used = stay;
    spin_unlock_irqrestore(&loop_lock, flags);
    if (mnt) {
        loop_file_close(mnt, node, handle, wres);
    }
    sysfs_dev_kick();
    return !stay;
}

/**
 * Give back a claim whose attachment never finished. The slot is free again
 * and nothing was published into it, so there is nothing to let go of.
 */
static void loop_unclaim(struct loop_device *loop)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);

    loop->attaching = 0;
    loop->autoclear = 0;
    loop->used = 0;
    spin_unlock_irqrestore(&loop_lock, flags);
}

/** Take for this thread the release that `loop` owes, since its medium went,
 * or a buffer of it was held or its node open when its file was let go, when
 * nothing holds the device: whether it is the caller's. */
static int loop_release_take(struct loop_device *loop)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int ours = loop_owes(loop);

    if (ours) {
        loop->releasing = 1;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return ours;
}

/**
 * The release a medium's going left owing, done where it can be done.
 *
 * A device that goes is reported from wherever the driver noticed, and
 * letting go of what the attachment holds takes a mount's lock and can sleep.
 * So the going only marks the device, and this releases each marked device
 * with no transfer in flight that nothing holds, once the farewell is done
 * with it (`loop_device_gone`). A slot that a release kept for a held buffer
 * is looked at again here, and is free once the buffer is let go; one kept for
 * an open node is freed by the last close (`loop_autoclear`). It runs from
 * system calls: the control node's commands and ioctls, a device's ioctls, and
 * the reads of /proc/loop and /sys/block/loopN/loop; and from `loop_work` at
 * the end of a farewell or of the last transfer. The end of the last mount on a
 * device releases that one itself (`loop_autoclear`).
 */
static void loop_settle(void)
{
    int i;

    for (i = 0; i < LOOP_DEVICES; i++) {
        if (loop_release_take(&loops[i])) {
            (void)loop_release(&loops[i]);
        }
    }
}

/** `loop_work`'s function. The thread is marked as in a call meanwhile, since
 * the last put of a removed file, or the end of its volume, may ask the disk
 * for a block, and a disk that sleeps its caller takes no other thread. */
static void loop_work_run(struct work *work)
{
    (void)work;
    current_proc->in_syscall = 1;
    sched_mb();
    loop_settle();
    current_proc->in_syscall = 0;
    sched_mb();
}

/**
 * The cache's farewell to a loop device may sleep (`bcache_device_gone`). The
 * slot stays taken until it is done (`leaving`), or a detach and a new attach
 * would put another file under the device meanwhile, whose buffers the farewell
 * would then drop. A device that a thread is letting go of is unpublished with
 * its buffers written, and is left to it, and a slot kept with no file has had
 * its farewell. `device` is marked in the first hold, so that an attachment
 * that publishes after it finds its medium gone (`loop_publish`), and one that
 * published before it is found here. A device that nothing holds once its
 * farewell is done, its last mount ended meanwhile or it never had one, is
 * released by `loop_work`, since the caller may hold a lock of its driver.
 */
void loop_device_gone(block_device_t *device)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int i, ours, owes;

    device->flags |= BLOCK_GONE;
    spin_unlock_irqrestore(&loop_lock, flags);
    for (i = 0; i < LOOP_DEVICES; i++) {
        flags = spin_lock_irqsave(&loop_lock);
        ours =
            loops[i].used && !loops[i].releasing && loops[i].mnt && loops[i].dev.backing == device;
        if (ours) {
            loops[i].dev.flags |= BLOCK_GONE;
            loops[i].attached = 0;
            loops[i].release_due = 1;
            loops[i].leaving = 1;
        }
        spin_unlock_irqrestore(&loop_lock, flags);
        if (!ours) {
            continue;
        }
        klog(KLOG_WARN, "loop", "loop%d: the device under its file has gone", i);
        sysfs_dev_kick();
        bcache_device_gone(&loops[i].dev);
        flags = spin_lock_irqsave(&loop_lock);
        loops[i].leaving = 0;
        owes = loop_owes(&loops[i]);
        spin_unlock_irqrestore(&loop_lock, flags);
        if (owes) {
            (void)work_queue(work_shared, &loop_work);
        }
    }
}

/** Append what fits of `text` to `buffer` at `at`, leaving room for a NUL,
 * and return where the next byte goes. */
static uint32_t put_text(char *buffer, uint32_t at, uint32_t cap, const char *text)
{
    while (*text && at + 1 < cap) {
        buffer[at++] = *text++;
    }
    return at;
}

/** Append a number in decimal the same way, by subtracting powers of ten,
 * since the i686 kernel has no 64-bit division. */
static uint32_t put_number(char *buffer, uint32_t at, uint32_t cap, uint64_t value)
{
    uint64_t ten = 1;
    uint32_t n = 1, i;
    char digit;

    while (n < 20u && ten * 10u <= value) {
        ten *= 10u;
        n++;
    }
    while (n > 0) {
        for (digit = '0'; value >= ten; digit++) {
            value -= ten;
        }
        if (at + 1 < cap) {
            buffer[at++] = digit;
        }
        n--;
        ten = 1;
        for (i = 1; i < n; i++) {
            ten *= 10u;
        }
    }
    return at;
}

/** What /proc and /sys show of a device, copied under `loop_lock`. */
struct loop_shown {
    int attached; /* 0 for one whose file is gone */
    int writable, autoclear;
    uint32_t writes, syncs;
    uint64_t sectors;
    char path[LOOP_PATH_MAX];
};

/** Copy what is shown of device `index` into `out`: 1, or 0 when its slot is
 * free or its attachment is still being made. */
static int loop_shown(int index, struct loop_shown *out)
{
    const struct loop_device *loop;
    uint32_t flags;
    int there;

    if (index < 0 || index >= LOOP_DEVICES) {
        return 0;
    }
    loop = &loops[index];
    flags = spin_lock_irqsave(&loop_lock);
    there = loop->used && !loop->attaching;
    if (there) {
        out->attached = loop->attached;
        out->writable = loop->writable;
        out->autoclear = loop->autoclear;
        out->writes = loop->writes;
        out->syncs = loop->syncs;
        out->sectors = loop->dev.sector_count;
        k_memcpy(out->path, loop->path, sizeof(out->path));
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return there;
}

int loop_line(int index, char *buffer, uint32_t cap)
{
    struct loop_shown loop;
    uint32_t at = 0;

    loop_settle();
    if (cap == 0 || !loop_shown(index, &loop)) {
        return 0;
    }
    at = put_text(buffer, at, cap, "loop");
    at = put_number(buffer, at, cap, (uint32_t)index);
    at = put_text(buffer, at, cap, " ");
    at = put_number(buffer, at, cap, loop.sectors * BLOCK_SECTOR_SIZE);
    at = put_text(buffer, at, cap, loop.writable ? " rw " : " ro ");
    at = put_text(buffer, at, cap, "writes ");
    at = put_number(buffer, at, cap, loop.writes);
    at = put_text(buffer, at, cap, " syncs ");
    at = put_number(buffer, at, cap, loop.syncs);
    at = put_text(buffer, at, cap, " ");
    at = put_text(buffer, at, cap, loop.attached ? loop.path : "(gone)");
    at = put_text(buffer, at, cap, "\n");
    buffer[at] = '\0';
    return (int)at;
}

int loop_backing(int index, char path[LOOP_PATH_MAX], int *autoclear)
{
    struct loop_shown loop;

    loop_settle();
    if (!loop_shown(index, &loop) || !loop.attached) {
        return 0;
    }
    *autoclear = loop.autoclear;
    if (path) {
        k_memcpy(path, loop.path, LOOP_PATH_MAX);
    }
    return 1;
}

int loop_counts(int index, uint64_t *sectors, struct block_stats *stats)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int there = index >= 0 && index < LOOP_DEVICES && loops[index].attached;

    if (there) {
        *sectors = loops[index].dev.sector_count;
        *stats = loops[index].dev.stats;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return there;
}

/**
 * Resolve the backing path and take the lock of its node (`vfs_node_lock`):
 * the mount's namespace lock, or on a type that sets `file_locked` the file's
 * own. The walk's stamp is checked once the lock is held (`vfs_stamp_still`):
 * a rename or a mount while the lock was waited for, which may have given the
 * path to another file, sends the walk again, so that the node opened is the
 * one the path names under the lock. Success keeps the lock through
 * open and publication; the caller gives it back with `vfs_node_unlock`.
 */
static int loop_resolve(const char *path, struct vfs_ref *ref)
{
    struct vfs_stamp st;
    int rc;

    for (;;) {
        rc = vfs_resolve(0, path, 0, ref, 0, 0);
        if (rc != 0) {
            return rc;
        }
        vfs_stamp_get(&st);
        vfs_node_lock(ref);
        if (vfs_stamp_still(&st)) {
            return 0;
        }
        vfs_node_unlock(ref);
        vfs_ref_release(ref);
    }
}

/**
 * Take the file the description `ofd` is open on, for an attach by
 * descriptor, as `loop_resolve` takes a path's: its mount entered, its node
 * held and locked (`vfs_node_lock`), whatever its path names now or whether
 * any does. 0, -EBADF for a description of no file of a mounted type, or
 * `vfs_enter_held`'s error.
 */
static int loop_take_desc(const struct open_file *ofd, struct vfs_ref *ref)
{
    int rc;

    if (!ofd->vmnt || !ofd->vnode) {
        return -EBADF;
    }
    ref->mnt = ofd->vmnt;
    rc = vfs_enter_held(ref->mnt);
    if (rc != 0) {
        return rc;
    }
    ref->node = ofd->vnode;
    vfs_node_lock(ref);
    vfs_ref_hold(ref);
    return 0;
}

/**
 * Sync the file just opened as `handle`, through the attachment's place
 * `seen` in its write-back errors, then check again, under
 * the mount's namespace lock, that its length is whole sectors and that it
 * is not open elsewhere, attached, or mapped shared: on disk at all, and in
 * memory (tmpfs) through a descriptor open for writing, whose stores reach
 * the file's own pages. 0, or `-EINVAL` or `-EBUSY`, or what the sync or
 * the attribute read answered.
 *
 * Resolution and open run under the same lock, which the caller keeps through
 * publication on success. A shared mapping made while the sync slept is found
 * here too: a disk file's looks for a device under the lock the caller keeps,
 * and `loop_publish` looks for one of a file in memory again.
 */
static int loop_prepare(struct vfs_ref *ref, void *handle, struct vfs_stat *st,
                        struct loop_seen *seen)
{
    int rc = loop_sync_file(ref->mnt, ref->node, handle, st->ino, seen, vfs_fsync);

    if (rc == 0) {
        rc = vfs_getattr(ref->mnt, ref->node, st);
    }
    if (rc == 0 && (st->size == 0 || st->size % BLOCK_SECTOR_SIZE != 0)) {
        rc = -EINVAL;
    }
    if (rc == 0 && (fd_node_busy(ref->mnt, ref->node) || loop_backs(ref->mnt, ref->node) ||
                    filemap_disk_shared_mapped(ref->mnt, st->ino) ||
                    filemap_memory_shared_writable(ref->mnt, ref->node))) {
        rc = -EBUSY;
    }
    return rc;
}

/* What an attachment gives its slot once every step that sleeps is done. */
struct loop_new {
    struct vfs_mount *mnt;
    const struct vfs_mount *under; /* the mount of the file that has the bytes */
    void *node;
    void *handle;
    struct open_file *wres; /* NULL for a read-only device */
    struct loop_seen seen;  /* the place in the write-back errors */
    uint64_t ino;
    uint64_t size;  /* in bytes, whole sectors */
    uint32_t phase; /* where the first byte lies in a sector of the medium */
    const char *path;
};

/**
 * Fill in `loop`'s device over the file `f` and publish it, in one hold of
 * `loop_lock`, with the end of the attaching: 0; or, with nothing in the slot
 * and the claim still the caller's, -EIO when the medium of the file has gone
 * (`loop_device_gone`), or -EBUSY when a file in memory has a mapping whose
 * stores reach it by now. mmap takes no lock that keeps it out, but counts such
 * a mapping before it asks `loop_backs`, so the look at the count in the hold
 * that publishes finds it, or mmap finds the device.
 */
static int loop_publish(struct loop_device *loop, const struct loop_new *f)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int rc = vfs_mount_gone(f->mnt) || vfs_mount_gone(f->under) ? -EIO
             : filemap_memory_shared_writable(f->mnt, f->node)  ? -EBUSY
                                                                : 0;

    if (rc == 0) {
        loop->dev.sector_size = BLOCK_SECTOR_SIZE;
        block_set_sectors(&loop->dev, f->size / BLOCK_SECTOR_SIZE);
        loop->dev.flags =
            BLOCK_CALLER_SYNC | BLOCK_WRITE_THROUGH | (f->wres ? 0u : BLOCK_READ_ONLY);
        loop->dev.unflushed = 0;
        loop->dev.deadline_ticks = 0;
        loop->dev.read = loop_read;
        loop->dev.write = loop_write;
        loop->dev.submit = 0;
        loop->dev.flush = loop_flush;
        loop->dev.sector_phase = f->phase;
        loop->dev.backing = f->under->dev;
        loop->dev.drvdata = loop;
        loop->mnt = f->mnt;
        loop->base = vfs_mount_base(f->mnt);
        loop->node = f->node;
        loop->handle = f->handle;
        loop->wres = f->wres;
        loop->seen = f->seen;
        loop->writable = f->wres != NULL;
        loop->ino = f->ino;
        k_strncpy(loop->path, f->path, sizeof(loop->path));
        loop->path[sizeof(loop->path) - 1] = '\0';
        loop->attached = 1;
        loop->attaching = 0;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    if (rc == 0) {
        sysfs_dev_kick();
    }
    return rc;
}

/**
 * Whether a file whose bytes are on `mnt` is one a loop device's phase cannot
 * place: on a device whose sectors are not the medium's, or on KRFFS, a mounted
 * volume or the root's type, through `mnt` or the mount it binds, on a loop
 * device, where a relocation moves the file off the phase the device below it
 * was given while the volume above keeps the phase and copy it had.
 */
static int loop_unplaceable(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = mnt->bind_of ? mnt->bind_of : mnt;

    return mnt->dev && (mnt->dev->sector_phase != 0 ||
                        (mnt->dev->read == loop_read &&
                         (base->type == &vfs_krffs_volume_type || base->type == &vfs_krffs_type)));
}

/**
 * Whether the file `ref` names, resolved and locked by `loop_resolve`, may
 * back a loop device, with its attributes in `*st`: 0, or `-EINVAL` for a
 * file that is not regular or not whole sectors, `-EBUSY` for one attached
 * or mapped shared already, or what the attribute read answered.
 */
static int loop_takeable(struct vfs_ref *ref, struct vfs_stat *st)
{
    int rc = vfs_getattr(ref->mnt, ref->node, st);

    if (rc != 0) {
        return rc;
    }
    if ((st->mode & 0170000u) != 0100000u || st->size == 0 || st->size % BLOCK_SECTOR_SIZE != 0) {
        return -EINVAL;
    }
    if (loop_backs(ref->mnt, ref->node) || filemap_disk_shared_mapped(ref->mnt, st->ino) ||
        filemap_memory_shared_writable(ref->mnt, ref->node)) {
        return -EBUSY;
    }
    return 0;
}

/**
 * Put into `f` the mount that has the bytes of its file (`loop_file_under`),
 * open as `f->handle` on `mnt`, whose device is the one under the loop device,
 * and the file's phase there: 0, or `-ELOOP` for a file off the medium's
 * sectors, movable, or deeper than the cache serves (`loop_unplaceable`,
 * `BLOCK_MAX_DEPTH`). The caller holds the file's lock.
 */
static int loop_place(struct loop_new *f, const struct vfs_mount *mnt)
{
    void *handle = f->handle;

    f->under = mnt;
    loop_file_under(&f->under, &handle);
    if (loop_unplaceable(f->under) || block_depth(f->under->dev) + 1 > BLOCK_MAX_DEPTH) {
        return -ELOOP;
    }
    f->phase = loop_phase(f->under, handle);
    return 0;
}

/**
 * Claim the slot `index`, or the first free one for -1, for an attachment that
 * is to clear itself when `autoclear`: its index, or -EINVAL or -EBUSY.
 *
 * The slot is claimed before the steps that can sleep, in the hold of
 * `loop_lock` that finds it free: a second attach that found it free too would
 * publish over this one, and what the first had opened would have nobody left
 * to release it. The claim forgets the device the slot last stood on, so a
 * medium going while those steps sleep does not match a claim that has
 * published nothing.
 */
static int loop_claim(int index, int autoclear)
{
    struct loop_device *loop;
    uint32_t flags;
    int i;

    if (index >= LOOP_DEVICES) {
        return -EINVAL;
    }
    loop_settle();
    flags = spin_lock_irqsave(&loop_lock);
    for (i = 0; index < 0 && i < LOOP_DEVICES; i++) {
        index = loops[i].used ? -1 : i;
    }
    if (index < 0 || loops[index].used) {
        spin_unlock_irqrestore(&loop_lock, flags);
        return -EBUSY;
    }
    loop = &loops[index];
    loop->used = 1;
    loop->attaching = 1;
    loop->attached = 0;
    loop->index = index;
    loop->in_flight = 0;
    loop->writes = 0;
    loop->syncs = 0;
    loop->release_due = 0;
    loop->claim++;
    loop->autoclear = autoclear;
    loop->dev.backing = 0;
    spin_unlock_irqrestore(&loop_lock, flags);
    return index;
}

/**
 * A writable attachment reserves the file for writing through the mount it
 * was reached by, as an open for writing does (`fd_ofd_access`): `EROFS`
 * through a read-only mount, or one a remount is making so, and `ETXTBSY`
 * for a file being executed; the reservation holds a read-only remount of
 * that mount off until the release.
 *
 * The description keeps the mount, so unmounting the volume the file is on
 * answers `EBUSY` while the device is attached. The resolution's count of an
 * operation in progress is given back, as an open gives it back: what the
 * attachment keeps is the hold and the description, released at the detach.
 */

/** `loop_attach`, of the file the description `ofd` is open on when it is
 * not NULL (`loop_take_desc`), `path` then only the name the attachment
 * reports, and of the file `path` names otherwise (`loop_resolve`); set to
 * clear itself when `autoclear`. */
static int loop_attach_from(int index, const char *path, const struct open_file *ofd, int writable,
                            int autoclear)
{
    struct vfs_ref ref;
    struct vfs_stat st;
    struct loop_device *loop = 0;
    struct loop_new f;
    uint32_t seen_fs = 0; /* syncfs's cursor, unused */
    int rc;

    index = loop_claim(index, autoclear);
    if (index < 0) {
        return index;
    }
    loop = &loops[index];
    k_memset(&f, 0, sizeof(f));
    if (writable) {
        f.wres = fd_ofd_new();
        if (!f.wres) {
            loop_unclaim(loop);
            return -ENOMEM;
        }
    }

    rc = ofd ? loop_take_desc(ofd, &ref) : loop_resolve(path, &ref);
    if (rc != 0) {
        loop_unclaim(loop);
        fd_ofd_unref(f.wres);
        return rc;
    }
    rc = loop_takeable(&ref, &st);
    if (rc == 0 && f.wres) {
        rc = fd_ofd_access(f.wres, &ref, 1);
    }
    if (rc == 0) {
        rc = vfs_open_node(ref.mnt, ref.node, writable ? 2 : 0, &f.handle);
    }
    if (rc == 0) {
        vfs_wb_err_sample(ref.mnt, &f.seen.fs, &seen_fs);
        f.seen.file = vfs_ino_err_sample(ref.mnt, st.ino);
        rc = loop_prepare(&ref, f.handle, &st, &f.seen);
        if (rc == 0) {
            rc = loop_place(&f, ref.mnt);
        }
        if (rc != 0) {
            vfs_release(ref.mnt, f.handle);
        }
    }
    if (rc != 0) {
        fd_ofd_unref(f.wres);
        vfs_node_unlock(&ref);
        vfs_ref_release(&ref);
        loop_unclaim(loop);
        return rc;
    }

    vfs_desc_open(ref.mnt);
    vfs_leave(ref.mnt);
    f.mnt = ref.mnt;
    f.node = ref.node;
    f.ino = st.ino;
    f.size = st.size;
    f.path = path;
    rc = loop_publish(loop, &f);
    vfs_node_unlock(&ref);
    if (rc != 0) {
        loop_unclaim(loop);
        loop_file_close(f.mnt, f.node, f.handle, f.wres);
        return rc;
    }

    klog(KLOG_INFO, "loop", "loop%d: %s, %u sectors, %s", index, path,
         (uint32_t)(st.size / BLOCK_SECTOR_SIZE), f.wres ? "read-write" : "read-only");
    return index;
}

int loop_attach(int index, const char *path, int writable)
{
    return loop_attach_from(index, path, NULL, writable, 0);
}

void loop_rename(int index, const char *path)
{
    struct loop_device *loop;
    uint32_t flags;

    if (index < 0 || index >= LOOP_DEVICES) {
        return;
    }
    loop = &loops[index];
    flags = spin_lock_irqsave(&loop_lock);
    if (loop->attached) {
        k_strncpy(loop->path, path, sizeof(loop->path));
        loop->path[sizeof(loop->path) - 1] = '\0';
    }
    spin_unlock_irqrestore(&loop_lock, flags);
}

/**
 * Whether device `loop` may be let go of now: 0; -ENOENT for a free slot;
 * -ENXIO while another thread is letting go of it; or -EBUSY while an
 * attachment is being made, the farewell of its medium works on it, it is
 * mounted or a transfer is inside the file system the file is on, or, for a
 * detach of a device that is to clear itself (`clearing`), when a node of it is
 * open or it is not to clear itself any more. Under `loop_lock`.
 */
static int loop_detachable(const struct loop_device *loop, int clearing)
{
    if (!loop->used) {
        return -ENOENT;
    }
    if (loop->releasing) {
        return -ENXIO;
    }
    if (loop->attaching || !loop_idle(loop) ||
        (clearing && (loop->opens != 0 || !loop->autoclear))) {
        return -EBUSY;
    }
    return 0;
}

/**
 * Begin to let go of `loop` for the detach `loop_detach_from` describes, with
 * its `clearing` and `own`: what `loop_detachable` answers, or 1 when the
 * detach is left to the last close of the node, which somebody has open beside
 * the caller. The device is then set to clear itself, so that what they write
 * until they close goes to the file they opened the device for, and to no file
 * attached there after it. On 0 the caller has the release of a device that is
 * not attached, or, with `last`, of any, which is unpublished here. Under
 * `loop_lock`.
 */
static int loop_detach_begin(struct loop_device *loop, int clearing, int own, int last)
{
    int rc;

    if (!clearing && loop->attached && loop->mounts == 0 && loop->opens > own) {
        loop->autoclear = 1;
        return 1;
    }
    rc = loop_detachable(loop, clearing);
    if (rc == 0 && (last || !loop->attached)) {
        loop->attached = 0;
        loop->releasing = 1;
    }
    return rc;
}

/**
 * Write out the buffers of `loop`'s device for a detach and drop them: 0;
 * -EBUSY while one is held; or -ENXIO when the slot does not hold the claim
 * `claim` any more, since another detach let it go while the sync slept. May
 * sleep; no lock is held.
 */
static int loop_detach_sync(struct loop_device *loop, uint32_t claim)
{
    uint32_t flags;
    int gone;

    if (bcache_device_holds(&loop->dev)) {
        return -EBUSY;
    }
    if (bcache_sync(&loop->dev) != 0) {
        klog(KLOG_WARN, "loop", "loop%d: the last flush of its file failed", loop->index);
    }
    flags = spin_lock_irqsave(&loop_lock);
    gone = !loop->used || loop->attaching || loop->releasing || loop->claim != claim;
    spin_unlock_irqrestore(&loop_lock, flags);
    if (gone) {
        return -ENXIO;
    }
    return bcache_invalidate(&loop->dev) != 0 ? -EBUSY : 0;
}

/**
 * Detach `loop`, for a caller that has its node open `own` times and, with
 * `clearing`, for a device set to clear itself that its last holder left
 * (`loop_autoclear`). While others have the node open the detach is left to
 * the last close (`loop_detach_begin`), and the answer is 0, as Linux's
 * `loop_clr_fd` answers; it is asked again in the hold that unpublishes the
 * device, for an open made while the sync slept.
 *
 * A slot claimed by an attachment still inside the steps that sleep is
 * refused: releasing it would free a claim about to publish itself, and the
 * next attach would then stand a second file under it.
 *
 * The sync of the device's buffers sleeps. A second detach may finish
 * meanwhile and a new attach claim the slot, so after the sync the detach goes
 * on only while the slot holds the claim it began with, and answers `ENXIO`
 * otherwise, as Linux's `loop_clr_fd` answers a device no longer `Lo_bound`
 * (drivers/block/loop.c:1177-1180). The device is unpublished in the hold of
 * `loop_lock` that finds nothing on it, so a mount made while the sync slept,
 * or a transfer begun, answers `EBUSY`, and one that comes after finds no
 * device. When the medium went meanwhile, the release it owes is this caller's.
 * A detach of a device with no file, whose medium went or whose slot a release
 * kept for a held buffer or an open node, answers `EBUSY` while the slot is
 * kept; one that lets the file go answers 0 though the slot is kept, since the
 * device is detached.
 *
 * A sync that fails is logged and does not keep the device: no buffer of a
 * device without a mount is dirty, so what failed is the flush of writes whose
 * callers had their answer, and once the file system under the file has stopped
 * at an error every flush fails, which would keep its volume mounted for good.
 */
static int loop_detach_from(struct loop_device *loop, int clearing, int own)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock), claim = loop->claim;
    int attached = loop->attached;
    int rc = loop_detach_begin(loop, clearing, own, 0);

    spin_unlock_irqrestore(&loop_lock, flags);
    if (rc == 0 && attached) {
        rc = loop_detach_sync(loop, claim);
        if (rc != 0) {
            return rc;
        }
        flags = spin_lock_irqsave(&loop_lock);
        rc = loop->claim != claim ? -ENXIO : loop_detach_begin(loop, clearing, own, 1);
        spin_unlock_irqrestore(&loop_lock, flags);
    }
    if (rc > 0) {
        klog(KLOG_INFO, "loop", "loop%d: open elsewhere: detached at the last close", loop->index);
        return 0;
    }
    if (rc == 0) {
        if (loop_release(loop) || attached) {
            klog(KLOG_INFO, "loop", "loop%d: detached", loop->index);
        } else {
            rc = -EBUSY; /* a buffer of it is held, or its node open */
        }
    }
    return rc == -ENOENT && attached ? -ENXIO : rc;
}

int loop_detach(int index)
{
    return index < 0 || index >= LOOP_DEVICES ? -EINVAL : loop_detach_from(&loops[index], 0, 0);
}

/**
 * The device number at `*at`, and `*at` moved past it.
 *
 * A number and nothing else: no digits, a number beyond the devices there
 * are, or anything but a space or the end after it, and the answer is -1.
 */
static int read_index(char **at)
{
    char *p = *at;
    int index = 0;
    int digits = 0;

    while (*p >= '0' && *p <= '9') {
        if (index > LOOP_DEVICES) {
            return -1;
        }
        index = index * 10 + (*p - '0');
        digits++;
        p++;
    }
    if (digits == 0 || index >= LOOP_DEVICES || (*p != ' ' && *p != '\0')) {
        return -1;
    }
    *at = p;
    return index;
}

/** Whether `line` begins with `word`. */
static int word_is(const char *line, const char *word)
{
    uint32_t i;

    for (i = 0; word[i] != '\0'; i++) {
        if (line[i] != word[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * A line and not a structure, because a line is what a shell can send.
 */
int loop_control_write(const char *buffer, uint32_t count)
{
    char line[LOOP_PATH_MAX + 16];
    char *word;
    int index = -1;
    uint32_t i;

    loop_settle();
    if (count == 0 || count >= sizeof(line)) {
        return -EINVAL;
    }
    for (i = 0; i < count; i++) {
        line[i] = buffer[i];
    }
    line[count] = '\0';
    while (count > 0 && (line[count - 1] == '\n' || line[count - 1] == ' ')) {
        line[--count] = '\0';
    }

    word = line;
    while (*word == ' ') {
        word++;
    }
    if (word_is(word, "attach ")) {
        char *arg = word + 7;
        char *path;
        int writable = 1;

        while (*arg == ' ') {
            arg++;
        }
        if (word_is(arg, "ro ")) {
            writable = 0;
            arg += 3;
            while (*arg == ' ') {
                arg++;
            }
        }
        if (*arg == '-' && arg[1] == ' ') {
            arg++;
        } else {
            index = read_index(&arg);
            if (index < 0) {
                return -EINVAL;
            }
        }
        while (*arg == ' ') {
            arg++;
        }
        path = arg;
        if (*path != '/') {
            return -EINVAL; /* an absolute path, since the device has no cwd */
        }
        return loop_attach(index, path, writable);
    }
    if (word_is(word, "detach ")) {
        char *arg = word + 7;

        while (*arg == ' ') {
            arg++;
        }
        index = read_index(&arg);
        if (index < 0 || *arg != '\0') {
            return -EINVAL; /* `detach N` and nothing after it */
        }
        return loop_detach(index);
    }
    return -EINVAL;
}

/* struct loop_info64: its size and the offsets of the fields this driver
 * reads or fills. */
#define INFO_SIZE      232u
#define INFO_INODE     8u
#define INFO_OFFSET    24u
#define INFO_SIZELIMIT 32u
#define INFO_NUMBER    40u
#define INFO_ENCRYPT   44u
#define INFO_FLAGS     52u
#define INFO_NAME      56u
#define INFO_NAME_SIZE 64u

int loop_info_flags(const uint8_t *info, uint32_t *flags)
{
    uint32_t encrypt, i;

    k_memcpy(&encrypt, info + INFO_ENCRYPT, 4);
    k_memcpy(flags, info + INFO_FLAGS, 4);
    for (i = INFO_OFFSET; i < INFO_SIZELIMIT + 8; i++) {
        if (info[i] != 0) {
            return -EINVAL; /* an offset or a size limit */
        }
    }
    return encrypt != 0 ? -EINVAL : 0;
}

int loop_attach_file(int index, const struct open_file *ofd, const char *path, int writable,
                     uint32_t flags)
{
    int rc = loop_attach_from(index, path, ofd, writable && !(flags & LO_FLAGS_READ_ONLY),
                              (flags & LO_FLAGS_AUTOCLEAR) != 0);

    return rc < 0 ? rc : 0;
}

/** What the end of a mount on `loop`, or of a description of its node, leaves
 * to do. A device set to clear itself that nothing holds is detached: no
 * description of its node and no mount. One whose medium went is released once
 * no mount holds it, set so or not: its file keeps the mount it is on from
 * ending. A slot kept with no file for its open node is freed with the last
 * description. */
static void loop_autoclear(struct loop_device *loop)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);
    int clear = loop->attached && loop_detachable(loop, 1) == 0;

    spin_unlock_irqrestore(&loop_lock, flags);
    if (clear) {
        (void)loop_detach_from(loop, 1, 0);
    } else if (loop_release_take(loop)) {
        (void)loop_release(loop);
    }
}

/** Fill the struct loop_info64 `info` with device `loop`'s attachment. Under
 * `loop_lock`. */
static void loop_info_fill(const struct loop_device *loop, uint8_t *info)
{
    uint32_t number = (uint32_t)loop->index;
    uint32_t flags =
        (loop->writable ? 0u : LO_FLAGS_READ_ONLY) | (loop->autoclear ? LO_FLAGS_AUTOCLEAR : 0u);

    k_memset(info, 0, INFO_SIZE);
    k_memcpy(info + INFO_INODE, &loop->ino, 8);
    k_memcpy(info + INFO_NUMBER, &number, 4);
    k_memcpy(info + INFO_FLAGS, &flags, 4);
    k_strncpy((char *)info + INFO_NAME, loop->path, INFO_NAME_SIZE - 1);
}

/** LOOP_GET_STATUS64 of `loop` into the caller's `out`: 0, -ENXIO when nothing
 * is attached, or -EFAULT. */
static int32_t loop_status_get(const struct loop_device *loop, void __user *out)
{
    uint8_t info[INFO_SIZE];
    uint32_t irq = spin_lock_irqsave(&loop_lock);
    int attached = loop->attached;

    if (attached) {
        loop_info_fill(loop, info);
    }
    spin_unlock_irqrestore(&loop_lock, irq);
    if (!attached) {
        return -ENXIO;
    }
    return copy_to_user(out, info, INFO_SIZE) != 0 ? -EFAULT : 0;
}

/** LOOP_SET_STATUS64 of `loop` from the caller's `in`, of which only the flag
 * that has the device clear itself changes anything: 0, -EFAULT, -EINVAL for
 * another flag, or -ENXIO when nothing is attached. */
static int32_t loop_status_set(struct loop_device *loop, const void __user *in)
{
    uint8_t info[INFO_SIZE];
    uint32_t flags, irq;
    int attached;

    if (copy_from_user(info, in, INFO_SIZE) != 0) {
        return -EFAULT;
    }
    if (loop_info_flags(info, &flags) != 0) {
        return -EINVAL;
    }
    irq = spin_lock_irqsave(&loop_lock);
    attached = loop->attached;
    if (attached) {
        loop->autoclear = (flags & LO_FLAGS_AUTOCLEAR) != 0;
    }
    spin_unlock_irqrestore(&loop_lock, irq);
    return attached ? 0 : -ENXIO;
}

/** LOOP_CLR_FD of device `index`, on a description of its node: detached now
 * (`loop_detach_from`), its slot free once that description is closed, or,
 * while a mount or another open node holds it, by the last of them. */
static int32_t loop_clear(int index)
{
    struct loop_device *loop = &loops[index];
    uint32_t irq = spin_lock_irqsave(&loop_lock);
    int attached = loop->attached;
    int mounted = attached && loop->mounts != 0;

    if (mounted) {
        loop->autoclear = 1;
    }
    spin_unlock_irqrestore(&loop_lock, irq);
    if (!attached) {
        return -ENXIO;
    }
    return mounted ? 0 : loop_detach_from(loop, 0, 1);
}

/**
 * The file's length fixed the capacity at the attachment, and the device
 * reads through the file system's cache in 512-byte blocks, so
 * LOOP_SET_CAPACITY succeeds and changes nothing, and LOOP_SET_DIRECT_IO and
 * LOOP_SET_BLOCK_SIZE accept only what the device already does.
 */
int32_t loop_ioctl(int index, int privileged, uint32_t request, uintptr_t arg)
{
    struct loop_device *loop = &loops[index];

    loop_settle();
    switch (request) {
    case LOOP_GET_STATUS64:
        return loop_status_get(loop, (void __user *)arg);
    case LOOP_SET_CAPACITY:
    case LOOP_SET_DIRECT_IO:
    case LOOP_SET_BLOCK_SIZE:
    case LOOP_CLR_FD:
    case LOOP_SET_STATUS64:
        break;
    default:
        return -ENOTTY;
    }
    if (!loop_attached_at(index)) {
        return -ENXIO;
    }
    switch (request) {
    case LOOP_SET_CAPACITY:
        return 0;
    case LOOP_SET_DIRECT_IO:
        return arg != 0 ? -EINVAL : 0;
    case LOOP_SET_BLOCK_SIZE:
        return arg != BLOCK_SECTOR_SIZE ? -EINVAL : 0;
    default:
        break;
    }
    if (!privileged) {
        return -EPERM;
    }
    return request == LOOP_CLR_FD ? loop_clear(index)
                                  : loop_status_set(loop, (const void __user *)arg);
}

int32_t loop_control_ioctl(uint32_t request, uintptr_t arg)
{
    uint32_t flags;
    int i;

    loop_settle();
    if (request == LOOP_CTL_GET_FREE) {
        flags = spin_lock_irqsave(&loop_lock);
        for (i = 0; i < LOOP_DEVICES && loops[i].used; i++) {
        }
        spin_unlock_irqrestore(&loop_lock, flags);
        return i < LOOP_DEVICES ? i : -ENOSPC;
    }
    if (request == LOOP_CTL_ADD) {
        return arg < LOOP_DEVICES ? -EEXIST : -ENOSPC; /* the four are made at boot */
    }
    if (request == LOOP_CTL_REMOVE) {
        return arg < LOOP_DEVICES ? -EBUSY : -ENODEV;
    }
    return -ENOTTY;
}

void loop_node_opened(int index)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);

    loops[index].opens++;
    spin_unlock_irqrestore(&loop_lock, flags);
}

void loop_node_closed(int index)
{
    uint32_t flags = spin_lock_irqsave(&loop_lock);

    loops[index].opens--;
    spin_unlock_irqrestore(&loop_lock, flags);
    loop_autoclear(&loops[index]);
}

void loop_mount_drop(block_device_t *device)
{
    uint32_t flags;
    int i;

    for (i = 0; i < LOOP_DEVICES; i++) {
        if (device == &loops[i].dev) {
            flags = spin_lock_irqsave(&loop_lock);
            loops[i].mounts--;
            spin_unlock_irqrestore(&loop_lock, flags);
            loop_autoclear(&loops[i]);
        }
    }
}
