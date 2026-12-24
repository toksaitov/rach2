/*
 * ext2_file.c: an ext2 file's data: open and release, reads, writes, truncation
 * and cachestat.
 */

#include "ext2_internal.h"

/** The `open` of `vfs_ops`: hold the node once more and return its handle.
 * A directory gets a handle of its own with its cursor yet to be read.
 * Returns -ENOMEM when that handle cannot be allocated, -EACCES for a
 * device node, since devices are opened in `/dev`, or -EIO for a fenced node
 * (`n->fenced`), as Linux's bad inode refuses an open (fs/bad_inode.c:20);
 * the fence is only ever set, so it is read without the lock. */
int ext2_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct ext2_node *n = node;
    uint32_t type = n->mode & S_IFMT_;

    (void)mnt;
    (void)flags;
    if (type == S_IFCHR_ || type == S_IFBLK_) {
        return -EACCES;
    }
    if (n->fenced) {
        return -EIO;
    }
    if (type == S_IFDIR_) {
        struct ext2_dir_handle *h = kzalloc(sizeof(*h));

        if (!h) {
            return -ENOMEM;
        }
        h->file.node = n;
        h->cursor = ~0u;
        *handle = &h->file;
    } else {
        *handle = &n->file_handle;
    }
    ext2_node_ref(n, 1);
    return 0;
}

/** The `release` of `vfs_ops`, at a description's last close: drain a
 * batch holding its node, record an error if the device went away, list the
 * file for the next removal of a name (`ext2_closed_note`), and drop the hold
 * `ext2_open` took. */
void ext2_release(struct vfs_mount *mnt, void *handle)
{
    struct ext2_handle *h = handle;
    struct ext2_node *node = h->node;

    ext2_writeback_close(ext2_em_of(mnt), node);
    ext2_closed_note(ext2_em_of(mnt), node);
    if (h != &node->file_handle) {
        kfree(h);
    }
    ext2_put(mnt, node);
}

/* The most times a read or a write brings the pages of a user buffer in
 * again with no byte moved between, before it answers -EFAULT, and the most
 * blocks a read fetches for one piece with the locks let go: the three
 * pointer levels and the data block. */
#define EXT2_REFAULTS 8
#define EXT2_FETCHES  4

/**
 * Bring in the pages of the user buffer [addr, addr + len) that a copy
 * under node `n`'s lock found absent (BUFFER_NOFAULT), with `n`'s lock let
 * go around the faults, since a fault under a file lock could wait for
 * another file's; `write` is nonzero for a buffer the copy
 * fills. Returns 1 once the pages are in, after which `n` may have
 * changed; 0, with nothing let go, when the caller holds a file lock of
 * its own, `n`'s or another's, which this cannot give back, so that the
 * call ends short and its caller brings the pages in; or -EFAULT for
 * pages that cannot be had.
 */
static int user_refault(struct ext2_node *n, const void *addr, uint32_t len, int write)
{
    int mine = sleep_lock_held(&n->lock) ? 1 : 0;
    int rc;

    if (current_proc && (current_proc->file_locks != mine || n->lock.depth > 1)) {
        return 0;
    }
    ext2_node_unlock(n);
    rc = vm_prefault_range((uintptr_t)addr, len, write) ? 1 : -EFAULT;
    ext2_node_lock(n);
    return rc;
}

/**
 * The first block on the way to byte `at` of `n` that neither the cache
 * nor the batch has, a pointer block or the data block, into `*blk` as a
 * block of the cache: 1, or 0 when the way is had whole, ends in a hole, or
 * meets a fault, which the read under the lock then reports. Reads only
 * pointer blocks the cache has, so it waits on the disk only for one
 * evicted after the look.
 */
static int read_missing(struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                        uint64_t *blk)
{
    uint32_t per = em->block_size / 4;
    uint32_t index = (uint32_t)(at >> em->block_shift);
    uint32_t b, span = per, div = 1;
    int level, i;

    if (index < EXT2_NDIR) {
        b = n->block[index];
        level = 0;
    } else {
        index -= EXT2_NDIR;
        for (level = 1; level <= 3 && index >= span; level++) {
            index -= span;
            span *= per;
        }
        if (level > 3) {
            return 0;
        }
        b = n->block[EXT2_NDIR + level - 1];
        for (i = 1; i < level; i++) {
            div *= per;
        }
    }
    for (;;) {
        uint64_t off = (uint64_t)b * em->block_size;
        uint8_t ptr[4];

        if (b == 0 || !ext2_data_block_ok(em, b)) {
            return 0;
        }
        *blk = off >> BCACHE_BLOCK_SHIFT;
        if (!ext2_writeback_has(em, (uint32_t)*blk) && !bcache_cached(em->dev, *blk)) {
            return 1;
        }
        if (level == 0) {
            return 0;
        }
        if (ext2_read_bytes(em, READ_QUIET, 0, off + (uint64_t)(index / div) * 4, ptr, 4) != 0) {
            return 0;
        }
        b = ext2_le32(ptr);
        index %= div;
        div /= per;
        level--;
    }
}

/**
 * Bring the first block on the way to byte `at` of `n` that the cache
 * lacks into it, with `n`'s lock let go, so that a disk that takes seconds
 * holds up no other call on the file. The block is only a hint here: the
 * caller, under the lock again, looks the file up anew, and a block freed
 * or evicted meanwhile costs it a read under it. Whether the lock was let
 * go, after which `n` may have changed; a caller that took it more than
 * once keeps it across the fetch.
 */
static int read_fetch(struct vfs_mount *mnt, struct ext2_node *n, uint64_t at)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint64_t blk;
    struct bbuf *b;
    int rc;

    if (!read_missing(em, n, at, &blk)) {
        return 0;
    }
    ext2_node_unlock(n);
    b = ext2_cache_get(em, blk, 0, &rc);
    if (b) {
        bcache_release(b);
    }
    ext2_node_lock(n);
    return 1;
}

/**
 * Copy up to `len` bytes of `n`'s data at `at`, inside one block, into
 * `dst`, a hole as zeros. The block, or the batch's image of it, is had
 * first, and the copy ends at a page of `dst` that is not there
 * (BUFFER_NOFAULT), since bringing it in under `n`'s lock could wait for
 * another file's; a cache with no buffer to give is waited for
 * (`ext2_cache_get`). The bytes copied; -EFAULT for none; or the errors
 * of `ext2_block_at` and `ext2_cache_get`.
 */
static int32_t read_piece(struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                          uint8_t *dst, uint32_t len)
{
    struct bbuf *buf;
    uint64_t off;
    uint32_t b, in, got = len;
    int rc = ext2_block_at(em, n, (uint32_t)(at >> em->block_shift), &b);

    if (rc != 0) {
        return rc;
    }
    if (b == 0) {
        got = len - (uint32_t)copy_to_buffer(dst, NULL, len, BUFFER_NOFAULT);
        return got > 0 ? (int32_t)got : -EFAULT;
    }
    off = (uint64_t)b * em->block_size + ((uint32_t)at & (em->block_size - 1));
    in = (uint32_t)off & (BCACHE_BLOCK_BYTES - 1);
    if (ext2_writeback_give(em, (uint32_t)(off >> BCACHE_BLOCK_SHIFT), in, dst, &got)) {
        return got > 0 ? (int32_t)got : -EFAULT;
    }
    buf = ext2_cache_get(em, off >> BCACHE_BLOCK_SHIFT, 0, &rc);
    if (!buf) {
        return rc;
    }
    if (in + len > buf->bytes) {
        bcache_release(buf);
        return -EIO;
    }
    got = len - (uint32_t)copy_to_buffer(dst, buf->data + in, len, BUFFER_NOFAULT);
    bcache_release(buf);
    return got > 0 ? (int32_t)got : -EFAULT;
}

/**
 * The `read` of `vfs_ops`: up to `count` bytes at `offset`, ending at the size,
 * the batch's pending writes included and a hole read as zeros, under the
 * node's lock, which a block the cache lacks on the way to the data lets go
 * (`read_fetch`); the access time does not change. A page of the buffer that is
 * not present at the copy is brought in with the lock let go (`user_refault`),
 * or ends the read short when the caller holds a file lock. The batch's images
 * are copied under the batch's lists' lock in the step that finds them
 * (`ext2_writeback_give`), and a drain puts an image in the cache before it
 * lets the image go. A fenced node (`n->fenced`), whose pointers cannot be
 * trusted, is -EIO under its lock, for a handle opened before the fence was
 * set. The bytes read, -EISDIR, -EFAULT, -EIO, or -ENOMEM for a cache with no
 * buffer to give a caller that may not sleep (`ext2_cache_get`).
 */
int32_t ext2_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    uint8_t *out = buf;
    uint32_t done = 0;
    int32_t rc;
    int fetches = 0, refaults = 0;

    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EISDIR;
    }
    ext2_node_lock(n);
    rc = n->fenced ? -EIO : 0;
    while (rc == 0 && done < count && offset + done < n->size) {
        uint64_t at = offset + done;
        uint32_t take = em->block_size - ((uint32_t)at & (em->block_size - 1));

        if (fetches < EXT2_FETCHES && read_fetch(mnt, n, at)) {
            fetches++;
            continue;
        }
        if (take > count - done) {
            take = count - done;
        }
        if (take > n->size - at) {
            take = (uint32_t)(n->size - at);
        }
        rc = read_piece(em, n, at, out + done, take);
        if (rc == -EFAULT) {
            rc = ++refaults <= EXT2_REFAULTS ? user_refault(n, out + done, take, 1) : -EFAULT;
            if (rc == 1) {
                rc = 0;
                fetches = 0;
                continue;
            }
            break;
        }
        if (rc > 0) {
            done += (uint32_t)rc;
            rc = 0;
            fetches = 0;
            refaults = 0;
        }
    }
    ext2_node_unlock(n);
    if (rc == -EFAULT && done > 0) {
        rc = 0;
    }
    return rc != 0 ? rc : (int32_t)done;
}

/* The pages one plan of `ext2_read_frames` covers on its stack, and with a
 * plan from the heap for a longer read the most it covers: what one request
 * to a device moves, so that a window read ahead goes to the disk in
 * requests as long as Linux's, whose bio for a window takes up to 256
 * pages (BIO_MAX_VECS). */
#define EXT2_FRAMES_PLAN 32u
#define EXT2_FRAMES_MOST (BLOCK_REQ_MAX_SECTORS / (PAGE_SIZE / BLOCK_SECTOR_SIZE))
/* What a plan found for a page: a hole, or a page another copy of which
 * may be newer than the disk's, which `ext2_read` reads; any other plan is
 * the page's first sector, which is past both, since block 0 holds no data
 * and a block of 1 KiB at 1 is the superblock. */
#define EXT2_PAGE_HOLE   ((uint64_t)0)
#define EXT2_PAGE_COPY   ((uint64_t)1)

/**
 * Find the blocks of page `pg` of `n`, for `frame_plan`: `*first` is the
 * first one's, 0 for a hole, and EXT2_PAGE_COPY when they are neither all
 * holes nor one run on the device, which only blocks smaller than a page
 * can be. 0, or the errors of `ext2_block_at`.
 */
static int frame_blocks(struct ext2_mount *em, const struct ext2_node *n, uint32_t pg,
                        uint64_t *first)
{
    uint32_t at = (uint32_t)(((uint64_t)pg * PAGE_SIZE) >> em->block_shift);
    uint32_t per = em->block_size < PAGE_SIZE ? (uint32_t)PAGE_SIZE >> em->block_shift : 1u;
    uint32_t b0 = 0, b, i;
    int rc;

    for (i = 0; i < per; i++) {
        rc = ext2_block_at(em, n, at + i, &b);
        if (rc != 0) {
            return rc;
        }
        if (i == 0) {
            b0 = b;
        } else if (b != (b0 == 0 ? 0 : b0 + i)) {
            *first = EXT2_PAGE_COPY;
            return 0;
        }
    }
    *first = b0;
    return 0;
}

/**
 * Find where page `pg` of `n` lies, for `ext2_read_frames`: the device
 * sector its bytes start at, when they are one run of sectors no other copy
 * of which may be newer, EXT2_PAGE_HOLE for a hole, or EXT2_PAGE_COPY for a
 * page `ext2_read` must read: a block the batch has an image of or the
 * cache holds, either of which may be newer than the device, or a page of
 * smaller blocks that are not one run, as Linux's `do_mpage_readpage` gives
 * such a page to `block_read_full_folio`. 0, or the errors of `ext2_block_at`.
 * The caller holds `n`'s lock, so that no write of the file changes a
 * block after the look; a drain of another file's write moves this file's
 * images into the cache before it lets them go, so a block is in one or the
 * other at every look.
 */
static int frame_plan(struct ext2_mount *em, const struct ext2_node *n, uint32_t pg, uint64_t *plan)
{
    uint64_t at = (uint64_t)pg * PAGE_SIZE, off, b, u;
    int rc;

    rc = frame_blocks(em, n, pg, &b);
    if (rc != 0 || b == EXT2_PAGE_HOLE || b == EXT2_PAGE_COPY) {
        *plan = b;
        return rc;
    }
    off = (b << em->block_shift) + ((uint32_t)at & (em->block_size - 1));
    for (u = off >> BCACHE_BLOCK_SHIFT; u <= (off + PAGE_SIZE - 1) >> BCACHE_BLOCK_SHIFT; u++) {
        if (ext2_writeback_has(em, (uint32_t)u) || bcache_cached(em->dev, u)) {
            *plan = EXT2_PAGE_COPY;
            return 0;
        }
    }
    *plan = off >> 9; /* sectors of 512 bytes */
    return 0;
}

/* The pages one call of `frame_fill` reads and how. */
struct frame_read {
    struct vfs_mount *mnt;
    struct ext2_node *n;
    const uint64_t *plan;    /* `frame_plan`'s answer for each page */
    const uintptr_t *frames; /* a frame for each page */
    /* The completion of a read that does not wait, its `index` that of
     * `frames[0]`; NULL for a read that waits. */
    const struct block_frames_done *done;
};

/** Report pages `i` to `i + run - 1` of `fr` ended, with `status`, to its
 * completion. */
static void frame_done(const struct frame_read *fr, uint32_t i, uint32_t run, int status)
{
    fr->done->fn(fr->done->arg, fr->done->index + i, fr->frames + i, run, status);
}

/**
 * Start the `run` pages from page `i` of `fr`, whose sectors follow each
 * other from `fr->plan[i]`, without a wait (`block_read_frames_async`),
 * and read in the call and report what the device took no request for.
 * -EAGAIN when the device or the caller takes no read so, nothing read;
 * otherwise 0, or the error the pages not started were reported with.
 */
static int frame_start(const struct frame_read *fr, uint32_t i, uint32_t run)
{
    block_device_t *dev = ext2_em_of(fr->mnt)->dev;
    struct block_frames_done at = *fr->done;
    uint32_t sectors = run * (PAGE_SIZE / BLOCK_SECTOR_SIZE), started;
    int got, rc;

    at.index += i;
    got = block_read_frames_async(dev, fr->plan[i], sectors, fr->frames + i, &at);
    if (got == -EAGAIN) {
        return got;
    }
    started = got > 0 ? (uint32_t)got / (PAGE_SIZE / BLOCK_SECTOR_SIZE) : 0;
    rc = got < 0 ? got : 0;
    if (rc == 0 && started < run) {
        rc = block_read_frames(dev, fr->plan[i] + (uint32_t)got, sectors - (uint32_t)got,
                               fr->frames + i + started);
    }
    if (started < run) {
        frame_done(fr, i + started, run - started, rc);
    }
    return rc;
}

/** Read page `i` of `fr`, at byte `at` of its node, as `ext2_read` reads
 * it, with zeros past what it gives. 0 or the error. */
static int frame_copy(const struct frame_read *fr, uint32_t i, uint64_t at)
{
    uint8_t *page = kmap_temp(fr->frames[i]);
    int32_t rc = page ? ext2_read(fr->mnt, fr->n, page, PAGE_SIZE, at) : -EIO;

    if (rc >= 0 && rc < (int32_t)PAGE_SIZE) {
        k_memset(page + rc, 0, PAGE_SIZE - (uint32_t)rc);
    }
    if (page) {
        kunmap_temp(page);
    }
    return rc < 0 ? rc : 0;
}

/**
 * Read `left` pages of `fr` from page `pg` of its node, under the node's
 * lock: a run of pages whose sectors follow each other in one transfer
 * straight into the frames (`block_read_frames`), a hole as zeros and a
 * copied page through `ext2_read`; the bytes past the file's size are
 * cleared. The pages filled, from the first, with `*err` the error that
 * stopped the fill, or 0.
 *
 * With `fr->done` a run goes to the device without a wait (`frame_start`),
 * and the completion is called for each page once: by the device's answer
 * for a run so started, and here for a hole, a copied page and a run the
 * device takes no such read of. A run so started takes the file's last
 * page as the device has it, with no clearing after: the bytes of a block
 * past the size are zeros on the device, since a truncation clears them
 * and a new block's image starts as zeros, as Linux's `do_mpage_readpage`
 * reads the last block whole and clears only the blocks past it
 * (fs/mpage.c). The pages counted then are those the completion was or
 * will be called for, a failed one among them.
 */
static uint32_t frame_fill(const struct frame_read *fr, uint32_t pg, uint32_t left, int *err)
{
    struct ext2_mount *em = ext2_em_of(fr->mnt);
    const uint64_t *plan = fr->plan;
    uint64_t size = fr->n->size;
    uint32_t i = 0, run;
    int32_t rc = 0;
    uint8_t *page;

    while (i < left) {
        uint64_t at = (uint64_t)(pg + i) * PAGE_SIZE;

        if (plan[i] == EXT2_PAGE_HOLE) {
            rc = paging_zero_frame(fr->frames[i]) == 0 ? 0 : -EIO;
            run = 1;
        } else if (plan[i] == EXT2_PAGE_COPY) {
            rc = frame_copy(fr, i, at);
            run = 1;
        } else {
            for (run = 1; i + run < left && plan[i + run] > EXT2_PAGE_COPY &&
                          plan[i + run] == plan[i] + run * (PAGE_SIZE / BLOCK_SECTOR_SIZE);
                 run++) {
            }
            rc = fr->done ? frame_start(fr, i, run) : -EAGAIN;
            if (rc != -EAGAIN) {
                i += run;
                if (rc != 0) {
                    break;
                }
                continue;
            }
            rc = block_read_frames(em->dev, plan[i], run * (PAGE_SIZE / BLOCK_SECTOR_SIZE),
                                   fr->frames + i);
        }
        if (rc != 0) {
            if (fr->done) {
                frame_done(fr, i, run, rc);
                i += run;
            }
            break;
        }
        i += run;
        if (at + (uint64_t)run * PAGE_SIZE > size && plan[i - 1] > EXT2_PAGE_COPY) {
            page = kmap_temp(fr->frames[i - 1]);
            if (!page) {
                rc = -EIO;
                if (fr->done) {
                    frame_done(fr, i - run, run, rc);
                } else {
                    i--;
                }
                break;
            }
            k_memset(page + (uint32_t)(size & (PAGE_SIZE - 1)), 0,
                     PAGE_SIZE - (uint32_t)(size & (PAGE_SIZE - 1)));
            kunmap_temp(page);
        }
        if (fr->done) {
            frame_done(fr, i - run, run, 0);
        }
    }
    *err = rc;
    return i;
}

/**
 * The `read_frames` of `vfs_ops`: pages `first` to `first + count - 1` of a
 * regular file into `frames`, ending at the size, as Linux's
 * `mpage_readahead` reads a file's pages into the page cache's folios
 * (fs/mpage.c): a page whose blocks follow on the device goes into one
 * transfer with its neighbours, made on the frames themselves, so that no
 * buffer of the cache holds the bytes and no copy moves them; a hole is
 * zeroed; and a page the cache may hold newer bytes of, or whose smaller
 * blocks are not one run, is read as `ext2_read` reads it, as
 * `do_mpage_readpage` falls back to `block_read_full_folio` for a page with
 * buffers or with blocks out of line. Data written to a file goes through
 * the batch and the cache, so the device's bytes of a block that neither
 * holds are the file's.
 *
 * The node's lock is held across each plan and its transfers, so that no
 * write, truncation or free of the file changes a planned block before it
 * is read, as Linux's locked folio holds off a truncation of its page until
 * its read ends (`truncate_inode_pages_range`, mm/truncate.c). The pages
 * filled, 0 at or past the end, -EISDIR, -EIO for a fenced node
 * (`n->fenced`), found under the lock, or the first page's error.
 *
 * With `done_with` not NULL the runs go to the device without a wait and the
 * answer is the pages started, its completion being called for each as
 * `frame_fill` says, from page `first` on as `vfs_ops` says; a read still in
 * flight then holds no lock, and a free of its blocks waits for it instead
 * (`ext2_punch`).
 */
int32_t ext2_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                         const uintptr_t *frames, const struct block_frames_done *done_with)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    struct block_frames_done at;
    struct frame_read fr;
    uint64_t small[EXT2_FRAMES_PLAN], *plan = small, size;
    uint32_t done = 0, pages, left, i, room = EXT2_FRAMES_PLAN, got;
    int rc = 0, err;

    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return (n->mode & S_IFMT_) == S_IFDIR_ ? -EISDIR : -EINVAL;
    }
    if (count > room) {
        room = count < EXT2_FRAMES_MOST ? count : EXT2_FRAMES_MOST;
        plan = kmalloc(room * sizeof(*plan));
        if (!plan) {
            plan = small;
            room = EXT2_FRAMES_PLAN;
        }
    }
    ext2_node_lock(n);
    size = n->size;
    pages = (uint32_t)((size + PAGE_SIZE - 1) >> 12);
    rc = n->fenced ? -EIO : 0;
    if (rc != 0 || first >= pages) {
        ext2_node_unlock(n);
        if (plan != small) {
            kfree(plan);
        }
        return rc;
    }
    if (count > pages - first) {
        count = pages - first;
    }
    while (done < count) {
        left = count - done < room ? count - done : room;
        for (i = 0; i < left; i++) {
            rc = frame_plan(em, n, first + done + i, &plan[i]);
            if (rc != 0) {
                break;
            }
        }
        if (i == 0) {
            break;
        }
        fr.mnt = mnt;
        fr.n = n;
        fr.plan = plan;
        fr.frames = frames + done;
        fr.done = NULL;
        if (done_with) {
            at = *done_with;
            at.index += done;
            fr.done = &at;
        }
        got = frame_fill(&fr, first + done, i, &err);
        if (got == 0) {
            rc = err;
            break;
        }
        done += got;
        if (got < i || err != 0 || rc != 0) {
            break;
        }
    }
    ext2_node_unlock(n);
    if (plan != small) {
        kfree(plan);
    }
    return done > 0 ? (int32_t)done : rc;
}

/* ---- the operations ---- */

/**
 * The `setattr` of `vfs_ops`: the permission bits, the owner, the group, the
 * access and modification times and the flags chattr may change, as `what`
 * selects, with the change time set to the present and the inode stored.
 * A change of the mode gives the access ACL its new bits (`ext2_acl_chmod`),
 * and a failure there is the call's, with the mode changed, as Linux's
 * `ext2_setattr` answers. A strict mount drains the batch first
 * (`ext2_assert_writable`). Takes the node's lock, which the caller may hold
 * already, and is admitted. 0, -EROFS, or -errno.
 */
int ext2_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    int rc, acl = 0;

    ext2_node_lock(n);
    rc = ext2_assert_writable(mnt, em);
    if (rc != 0) {
        ext2_node_unlock(n);
        return rc;
    }
    ext2_node_rights_set(n, what, st);
    if (what & VFS_SET_ATIME) {
        EXT2_NODE_SET(n, atime,
                      ext2_time_fit(n, EXT2_ATIME_EXTRA + 4, st->atime_sec, st->atime_nsec));
    }
    if (what & VFS_SET_MTIME) {
        EXT2_NODE_SET(n, mtime,
                      ext2_time_fit(n, EXT2_MTIME_EXTRA + 4, st->mtime_sec, st->mtime_nsec));
    }
    if (what & VFS_SET_FLAGS) {
        EXT2_NODE_SET(n, flags,
                      (n->flags & ~EXT2_FL_USER_MODIFIABLE) |
                          (st->flags & EXT2_FL_USER_MODIFIABLE));
    }
    if (what & VFS_SET_MODE) {
        acl = ext2_acl_chmod(mnt, n);
    }
    ext2_stamp(n, T_CTIME);
    rc = ext2_inode_store(em, n);
    ext2_node_unlock(n);
    return rc != 0 ? rc : acl;
}

/**
 * Refuse `offset` for the operation `op`, past the largest file this volume
 * can address, with a record of the offset and the limit: the limit is the
 * block pointers' reach or the 32-bit `i_blocks`, whichever is smaller. The
 * seek that put the descriptor there was legal; the write or truncate is
 * not. Returns -EFBIG.
 */
int ext2_past_limit(const struct ext2_mount *em, const char *op, uint64_t offset)
{
    klog(KLOG_WARN, "ext2",
         "%s: offset %d MiB is past the file limit of %d MiB "
         "for %d-byte blocks",
         op, (int)(offset >> 20), (int)(em->file_limit >> 20), (int)em->block_size);
    return -EFBIG;
}

/**
 * The `truncate` of `vfs_ops`: the size of regular file `handle` made
 * `size`, under the node's lock, which the caller may hold already; both
 * directions set the modification and change times.
 *
 * A shrink writes the smaller size first, then zeroes the tail of the last
 * block kept, so that a later growth over it reads zeros and not what was
 * there, then frees the blocks from the end (`ext2_punch`) and stores the inode
 * again; a stop between leaves blocks past the end. The zeroed block is listed
 * for the file (`ext2_node_share`), so that on a mount that writes back no
 * larger size, set here or by a write past the cut, reaches the disk before the
 * zeros: an unlisted file's blocks count as old, and its inode's table block
 * would not wait for them (`table_names`). A shrink that fails before its
 * blocks are freed puts the old size back in memory, which the node's mark has
 * the next store write, so that a retry of the same size shrinks again instead
 * of finding the size already there, and zeroes the tail and frees the blocks a
 * growth would otherwise read back. A growth leaves the gap a hole, and on a
 * strict mount puts the zeroed tail a shrink may have left unsynced on the disk
 * before the size covers it. A growth past the volume's file limit is -EFBIG; a
 * shrink is not checked against it, so a file larger than the limit, which a
 * volume may hold from another system, can still be cut, as Linux's
 * `inode_newsize_ok` checks `s_maxbytes` only for growth. 0, -EINVAL for a file
 * that is not regular, -EFBIG, -EROFS, or -errno.
 */
int ext2_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return -EINVAL;
    }
    ext2_node_lock(n);
    rc = ext2_assert_writable(mnt, em);
    if (rc == 0 && size > n->size && size > em->file_limit) {
        rc = ext2_past_limit(em, "truncate", size);
    }
    if (rc != 0) {
        ext2_node_unlock(n);
        return rc;
    }
    ext2_assert_node_locked(n);
    if (size < n->size) {
        uint32_t keep = (uint32_t)((size + em->block_size - 1) >> em->block_shift);
        uint64_t old = n->size;

        ext2_node_size_set(n, size);
        ext2_stamp(n, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, n);
        if (rc == 0 && ((uint32_t)size & (em->block_size - 1)) != 0) {
            uint32_t b;

            rc = ext2_block_at(em, n, (uint32_t)(size >> em->block_shift), &b);
            if (rc == 0 && b != 0) {
                uint32_t in = (uint32_t)size & (em->block_size - 1);
                uint64_t at = (uint64_t)b * em->block_size;

                rc = ext2_write_owned(em, n->ino, at + in, 0, em->block_size - in,
                                      WRITE_KIND(READ_DATA));
                /* After the zeros: who takes the list writes them. */
                ext2_node_share(em, n, (uint32_t)(at >> BCACHE_BLOCK_SHIFT));
            }
        }
        if (rc == 0) {
            rc = ext2_punch(em, n, keep);
        }
        if (rc != 0) {
            ext2_node_size_set(n, old);
        } else {
            rc = ext2_inode_store(em, n);
        }
    } else if (size > n->size) {
        rc = ext2_em_sync(em);
        if (rc == 0) {
            ext2_node_size_set(n, size);
            ext2_stamp(n, T_MTIME | T_CTIME);
            rc = ext2_inode_store(em, n);
        }
    } else if (stamp_times) {
        ext2_stamp(n, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, n);
    }
    n->data_changes++;
    ext2_node_unlock(n);
    return rc;
}

/**
 * The `write` of `vfs_ops`: `count` bytes from `buf` at `offset`, through
 * the file-write batch, under the node's lock, which the caller may hold
 * already.
 *
 * ENOSPC is decided first, for the whole write (`ext2_writeback_space`). An
 * overwrite inside the file's blocks or a contiguous append joins the batch
 * a block at a time; any other write drains the batch before it and after
 * each block. The batch drains too when its bytes, images or inodes run out,
 * and a piece that finds it full waits for one drain (`ext2_writeback_fit`).
 * A piece refused for a pending SIGKILL ends the write with the bytes
 * accepted, or -EINTR for none, as Linux's `generic_perform_write` checks
 * `fatal_signal_pending`, so that a killed writer does not wait out the
 * drains of a long write with the node's lock held.
 * Every EXT2_SERVICE_BLOCKS pieces the write offers the processor: the node's
 * lock stays held, `em->batch` is not, no plan is held, and the next piece
 * reads the user's page as it is then, as it does after a drain that slept. A
 * write that fails after some of its bytes were accepted returns their count; a
 * failure of the batch's I/O stays recorded for `fsync`, after a close and a
 * retry too. Only a write failure is recorded so: the drain's own
 * (`ext2_writeback_drain`), a device's (`vfs_device_failed`), and here a device
 * removed while the batch holds writes no drain can now put on it. Damage the
 * write meets, which `ext2_mark_error` reports to the mount's policy, and the
 * policy's refusal, EROFS, are no write failure: they leave the batch's earlier
 * writes to the flusher and a remount writable to its check, as Linux's flusher
 * goes on past an inode's `ext2_error`.
 *
 * A page of `buf` that is not there when a piece copies it is brought in with
 * the locks let go, and the rest of the write is decided again from there; when
 * the caller holds the file's lock, or another, which this cannot give back,
 * the write ends short at that page, 0 bytes for the first, and the caller
 * brings the page in (`user_refault`). A write that starts below the volume's
 * file limit and crosses it is clipped at the limit, and one that starts at or
 * past it is -EFBIG, as Linux's `generic_write_check_limits` does with
 * `s_maxbytes`. A fenced node (`n->fenced`) is -EIO, since the batch's drain
 * would store it. Returns the bytes accepted, -EISDIR, -EFBIG, -EIO, -EROFS,
 * -ENOSPC, -EFAULT, -EINTR, or -errno. The caller holds the node's lock.
 */
int32_t ext2_file_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    const uint8_t *in = buf;
    uint32_t done = 0, pieces = 0;
    int rc = 0, synchronous, refaults = 0;

    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EISDIR;
    }
    if (count == 0) {
        return 0;
    }
    if (n->fenced) {
        return -EIO;
    }
    if (offset >= em->file_limit) {
        return ext2_past_limit(em, "write", offset);
    }
    if (count > em->file_limit - offset) {
        count = (uint32_t)(em->file_limit - offset);
    }
    ext2_assert_node_locked(n);
again:
    if (!ext2_admits(em)) {
        rc = -EROFS;
        goto out;
    }
    rc = ext2_writeback_space(em, n, offset + done, count - done);
    if (rc != 0) {
        goto out;
    }
    rc = ext2_writeback_contiguous(em, n, offset + done, count - done);
    if (rc < 0) {
        goto out;
    }
    synchronous = !rc;
    if (synchronous) {
        rc = ext2_writeback_drain(em);
        if (rc != 0) {
            goto out;
        }
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t take = 4096u - ((uint32_t)at & 4095u);

        if (take > count - done) {
            take = count - done;
        }
        rc = ext2_writeback_fit(em, n, at, in + done, take);
        if (rc == -EFAULT) {
            rc = ++refaults <= EXT2_REFAULTS ? user_refault(n, in + done, take, 0) : -EFAULT;
            if (rc == 1) {
                goto again;
            }
            goto out;
        }
        if (rc < 0) {
            goto out;
        }
        done += (uint32_t)rc;
        refaults = 0;
        rc = ext2_writeback_room(em, synchronous);
        if (rc != 0) {
            goto out;
        }
        if (++pieces % EXT2_SERVICE_BLOCKS == 0 && done < count) {
            sched_service_point();
        }
    }
    rc = 0;
out:
    if (rc == -EIO && em->wb && em->wb->count && (em->dev->flags & BLOCK_GONE)) {
        (void)ext2_writeback_error(em, rc);
    }
    return done ? (int32_t)done : rc;
}

/** `ext2_file_write` under the lock of node `handle`, which the caller may hold
 * already. */
int32_t ext2_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset)
{
    int32_t n;

    ext2_node_lock(handle);
    n = ext2_file_write(mnt, handle, buf, count, offset);
    ext2_node_unlock(handle);
    return n;
}

/**
 * The `uncache` of `vfs_ops` for the node: drop from the buffer cache the
 * clean blocks of bytes [`offset`, `offset` + `len`) of regular file `n`,
 * after an O_DIRECT read or write, so that the file's data stays in memory
 * no longer than the call, as Linux's direct I/O goes around the page
 * cache. A block that is dirty, held or in the write batch stays, and so
 * does a block of the map: only a data block is dropped. Holds the node's
 * lock, under which the map does not change (`ext2_block_at`), which may
 * read a pointer block; a failed read leaves the rest of the range cached.
 */
void ext2_uncache(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t len)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint64_t at, end;
    uint32_t b;

    if ((n->mode & S_IFMT_) != S_IFREG_ || len == 0) {
        return;
    }
    ext2_node_lock(n);
    end = len > n->size || offset > n->size - len ? n->size : offset + len;
    for (at = offset & ~(uint64_t)(em->block_size - 1u); at < end; at += em->block_size) {
        if (ext2_block_at(em, n, (uint32_t)(at >> em->block_shift), &b) != 0) {
            break;
        }
        if (b != 0 && ext2_data_block_ok(em, b)) {
            bcache_forget(em->dev, ((uint64_t)b << em->block_shift) >> BCACHE_BLOCK_SHIFT);
        }
    }
    ext2_node_unlock(n);
}

/**
 * The `data_at` of `vfs_ops` for the node: the first byte in [`offset`,
 * `end`) of regular file `n` that an allocated block holds, or `end` when
 * every block there is a hole, as Linux's ext2 maps a direct read
 * (`ext2_iomap_begin`). Holds the node's lock, under which the map does not
 * change (`ext2_block_at`), which may read a pointer block; a failed read
 * counts its block as held, so that the caller's alignment rule applies.
 */
uint64_t ext2_data_at(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t end)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint64_t at;
    uint32_t b;

    if ((n->mode & S_IFMT_) != S_IFREG_ || offset >= end) {
        return offset;
    }
    ext2_node_lock(n);
    for (at = offset & ~(uint64_t)(em->block_size - 1u); at < end; at += em->block_size) {
        if (ext2_block_at(em, n, (uint32_t)(at >> em->block_shift), &b) != 0 || b != 0) {
            break;
        }
    }
    ext2_node_unlock(n);
    return at < offset ? offset : at < end ? at : end;
}

/* The cached-only map walk, in logical block order. A page counts once,
 * after its last allocated block; holes alone count no page. */
struct ext2_cache_walk {
    struct ext2_mount *em;
    struct vfs_cachestat *cs;
    uint32_t first, last; /* inclusive logical block indexes */
    uint32_t perpage;
    uint32_t page;
    uint32_t visits; /* steps since the last scheduling point */
    int any, missing, dirty;
};

/** Account for the page just visited, then clear its block state. */
static void cache_page_end(struct ext2_cache_walk *walk)
{
    if (walk->any && !walk->missing) {
        walk->cs->cache++;
        walk->cs->dirty += walk->dirty != 0;
    }
    walk->any = walk->missing = walk->dirty = 0;
}

/** Count one allocated data block at logical `index`, present in the
 * pending write batch or the buffer cache. No lock is taken and no read
 * or wait is performed: the file's node lock keeps its map stable. */
static void cache_data(struct ext2_cache_walk *walk, uint32_t block, uint32_t index)
{
    struct ext2_mount *em = walk->em;
    uint64_t key = ((uint64_t)block << em->block_shift) >> BCACHE_BLOCK_SHIFT;
    int pending = ext2_writeback_has(em, (uint32_t)key);
    uint32_t page = index / walk->perpage;
    int state = pending ? pending : bcache_state(em->dev, key);

    if (page != walk->page) {
        cache_page_end(walk);
        walk->page = page;
    }
    walk->any = 1;
    walk->missing |= state == 0;
    walk->dirty |= state == 2;
}

/** Read entry `index` of a pointer `block` from the batch or a resident,
 * idle buffer. Return 1 with the pointer in `out`, or 0 for an uncached
 * map block. Never fetch metadata merely to count cached data pages. */
static int cache_pointer(struct ext2_mount *em, uint32_t block, uint32_t index, uint32_t *out)
{
    uint64_t at = ((uint64_t)block << em->block_shift) + index * 4u;
    uint32_t offset = (uint32_t)at & (BCACHE_BLOCK_BYTES - 1u);
    uint8_t raw[4];

    if (!ext2_writeback_copy(em, (uint32_t)(at >> BCACHE_BLOCK_SHIFT), offset, raw, sizeof(raw),
                             0) &&
        !bcache_copy_cached(em->dev, at >> BCACHE_BLOCK_SHIFT, offset, raw, sizeof(raw))) {
        return 0;
    }
    *out = ext2_le32(raw);
    return 1;
}

/** Visit the allocated, resident part of a subtree rooted at `block`.
 * Its logical indexes are [base, base + span), and `level` is 0 for data,
 * up to 3 for a pointer block. The node lock remains held, but no buffer
 * pointer survives the scheduling point every EXT2_SERVICE_BLOCKS steps. */
static void cache_branch(struct ext2_cache_walk *walk, uint32_t block, uint32_t base, uint32_t span,
                         int level)
{
    uint32_t first, last, sub, i;

    if (++walk->visits == EXT2_SERVICE_BLOCKS) {
        sched_service_point();
        walk->visits = 0;
    }
    if (!block || !ext2_data_block_ok(walk->em, block) || base > walk->last ||
        base + span - 1u < walk->first) {
        return;
    }
    if (level == 0) {
        cache_data(walk, block, base);
        return;
    }
    sub = span / (walk->em->block_size / 4u);
    first = walk->first > base ? (walk->first - base) / sub : 0;
    last = walk->last < base + span - 1u ? (walk->last - base) / sub : span / sub - 1u;
    for (i = first; i <= last; i++) {
        uint32_t child;

        if (!cache_pointer(walk->em, block, i, &child)) {
            /* The rest of the page under way, if any, is under this entry. */
            if ((base + i * sub) / walk->perpage == walk->page) {
                walk->missing = 1;
            }
            return;
        }
        cache_branch(walk, child, base + i * sub, sub, level - 1);
    }
}

/** Count file pages whose allocated blocks are in the batch or cache.
 * Walk only allocated branches with resident metadata, under the node's
 * lock. A sparse hole costs one step per absent branch, and the call
 * performs no disk I/O; long walks let other kernel work run. */
void ext2_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                    struct vfs_cachestat *cs)
{
    struct ext2_node *n = node;
    struct ext2_cache_walk walk;
    uint32_t base, span, i;

    ext2_node_lock(n);
    if (n->size == 0 || first > (n->size - 1u) >> 12) {
        ext2_node_unlock(n);
        return;
    }
    if (last > (n->size - 1u) >> 12) {
        last = (n->size - 1u) >> 12;
    }
    k_memset(&walk, 0, sizeof(walk));
    walk.em = ext2_em_of(mnt);
    walk.cs = cs;
    walk.perpage = 4096u / walk.em->block_size;
    walk.first = (uint32_t)(first * walk.perpage);
    walk.last = (uint32_t)((last + 1u) * walk.perpage - 1u);
    if (walk.last > (n->size - 1u) >> walk.em->block_shift) {
        walk.last = (uint32_t)((n->size - 1u) >> walk.em->block_shift);
    }
    for (i = 0; i < EXT2_NDIR; i++) {
        cache_branch(&walk, n->block[i], i, 1, 0);
    }
    base = EXT2_NDIR;
    span = 1;
    for (i = 1; i <= 3; i++) {
        span *= walk.em->block_size / 4u;
        cache_branch(&walk, n->block[EXT2_NDIR + i - 1u], base, span, (int)i);
        base += span;
    }
    cache_page_end(&walk);
    ext2_node_unlock(n);
}

/** Copy `len` bytes of `n`'s data at `off` into `dst`, a hole read as zeros;
 * 0, the errors of `ext2_block_at`, or a failed read's -errno, which sets
 * `*unread` when that is not NULL: the caller that reports a failed read of
 * a directory's block tells it from damage `ext2_block_at` has reported. */
int ext2_read_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t off, void *dst,
                   uint32_t len, int *unread)
{
    uint8_t *out = dst;

    while (len > 0) {
        uint32_t index = (uint32_t)(off >> em->block_shift);
        uint32_t in = (uint32_t)off & (em->block_size - 1);
        uint32_t take = em->block_size - in;
        uint32_t b;
        int rc;

        if (take > len) {
            take = len;
        }
        rc = ext2_block_at(em, n, index, &b);
        if (rc != 0) {
            return rc;
        }
        if (b == 0) {
            k_memset(out, 0, take);
        } else {
            rc = ext2_read_bytes(em, READ_DATA, n->ino, (uint64_t)b * em->block_size + in, out,
                                 take);
            if (rc != 0) {
                if (unread) {
                    *unread = 1;
                }
                return rc;
            }
        }
        out += take;
        off += take;
        len -= take;
    }
    return 0;
}
