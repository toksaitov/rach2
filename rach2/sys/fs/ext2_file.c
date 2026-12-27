/*
 * ext2_file.c: an ext2 file's data: open and release, reads, writes, truncation
 * and cachestat.
 */

#include "ext2_internal.h"
#include "../mm/kmap.h"
#include "jbd2.h"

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
    ext2_node_opened(n);
    return 0;
}

/** The `release` of `vfs_ops`, at a description's last close: drain a
 * batch holding its node, record an error if the device went away, tell the
 * volume the blocks that wait for their data (`ext2_fresh_close`), list the
 * file for the next removal of a name (`ext2_closed_note`), and drop the hold
 * `ext2_open` took. */
void ext2_release(struct vfs_mount *mnt, void *handle)
{
    struct ext2_handle *h = handle;
    struct ext2_node *node = h->node;

    ext2_writeback_close(ext2_em_of(mnt), node);
    ext2_fresh_close(ext2_em_of(mnt), node);
    ext2_closed_note(ext2_em_of(mnt), node);
    if (h != &node->file_handle) {
        ext4_list_free(((struct ext2_dir_handle *)(void *)h)->list);
        kfree(h);
    }
    ext2_put(mnt, node);
}

/* The most times a read or a write brings the pages of a user buffer in
 * again with no byte moved between, before it answers -EFAULT, and the most
 * blocks a read fetches for one piece with the locks let go: the blocks of the
 * map, of which a tree of extents has five levels at most, and the data
 * block. */
#define EXT2_REFAULTS 8
#define EXT2_FETCHES  6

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
    rc = vm_prefault_part((uintptr_t)addr, len, write) ? 1 : -EFAULT;
    ext2_node_lock(n);
    return rc;
}

/** Where the data of `n` ends for a reader: at its size, or at the largest size
 * a file may have (`ext2_size_limit`), which a file of ext2 from another system
 * may pass. Nothing has a place in the map behind it, where Linux ends a read
 * too (`filemap_read`). The caller holds `n`'s lock. */
static uint64_t data_end(const struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t limit = ext2_size_limit(em, n);

    return n->size < limit ? n->size : limit;
}

/**
 * Where the volume has block `index` of `n`'s data, into `*out`: 0 for one that
 * reads as zeros, a hole or a block that nobody wrote yet. 0, or the errors of
 * `ext2_map`. The caller holds `n`'s lock.
 */
static int data_block(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                      ext2_blk_t *out)
{
    struct ext2_run run;
    int rc = ext2_map_find(em, n, index, 1, &run);

    *out = rc != 0 || (run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN)) ? 0 : run.phys;
    return rc;
}

/**
 * The first block on the way to byte `at` of `n` that neither the cache
 * nor the batch has, one of the map or the data block, into `*blk` as a
 * block of the cache: 1; 0 when the way is had whole or ends in a hole; or
 * the errors of `ext2_map`. The look is a plan's (`ext2_plan_begin`), so that
 * it reads nothing from the disk.
 */
static int read_missing(struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                        uint64_t *blk)
{
    ext2_blk_t b = 0;
    uint64_t missed;
    int rc;

    ext2_plan_begin(em, 0);
    rc = data_block(em, n, (uint32_t)(at >> em->block_shift), &b);
    missed = ext2_plan_end(em);
    if (rc == -EAGAIN) {
        *blk = missed;
        return 1;
    }
    if (rc != 0 || b == 0) {
        return rc;
    }
    *blk = (b << em->block_shift) >> em->cache_shift;
    return !ext2_writeback_has(em, (uint32_t)b) && !bcache_cached(em->dev, *blk);
}

/**
 * Bring the first block on the way to byte `at` of `n` that the cache
 * lacks into it, with `n`'s lock let go, so that a disk that takes seconds
 * holds up no other call on the file. The block is only a hint here: the
 * caller, under the lock again, looks the file up anew, and a block freed
 * or evicted meanwhile costs it a read under it. 1 when the lock was let
 * go, after which `n` may have changed; a caller that took it more than
 * once keeps it across the fetch. 0 with nothing to fetch, or the errors of
 * `ext2_map`.
 */
static int read_fetch(struct vfs_mount *mnt, struct ext2_node *n, uint64_t at)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint64_t blk = 0;
    struct bbuf *b;
    int rc = read_missing(em, n, at, &blk);

    if (rc <= 0) {
        return rc;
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
 * of `ext2_map` and `ext2_cache_get`.
 */
static int32_t read_piece(struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                          uint8_t *dst, uint32_t len)
{
    struct bbuf *buf;
    uint64_t off;
    ext2_blk_t b;
    uint32_t in, got = len;
    int rc = data_block(em, n, (uint32_t)(at >> em->block_shift), &b);

    if (rc != 0) {
        return rc;
    }
    if (b == 0) {
        got = len - (uint32_t)copy_to_buffer(dst, NULL, len, BUFFER_NOFAULT);
        return got > 0 ? (int32_t)got : -EFAULT;
    }
    off = (b << em->block_shift) + ((uint32_t)at & (em->block_size - 1));
    in = (uint32_t)off & (em->cache_bytes - 1);
    if (ext2_writeback_give(em, (uint32_t)b, (uint32_t)at & (em->block_size - 1), dst, &got)) {
        return got > 0 ? (int32_t)got : -EFAULT;
    }
    buf = ext2_cache_get(em, off >> em->cache_shift, 0, &rc);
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
 * The `read` of `vfs_ops`: up to `count` bytes at `offset`, ending at the size
 * or the largest size a file may have (`data_end`), the batch's pending writes
 * included and a hole, or a block nobody wrote yet, read as zeros, under the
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
    uint64_t end;
    uint32_t done = 0;
    int32_t rc;
    int fetches = 0, refaults = 0;

    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EISDIR;
    }
    ext2_node_lock(n);
    rc = n->fenced ? -EIO : 0;
    while (rc == 0 && done < count && offset + done < (end = data_end(em, n))) {
        uint64_t at = offset + done;
        uint32_t take = em->block_size - ((uint32_t)at & (em->block_size - 1));

        rc = fetches < EXT2_FETCHES ? read_fetch(mnt, n, at) : 0;
        if (rc != 0) {
            fetches++;
            rc = rc > 0 ? 0 : rc;
            continue;
        }
        if (take > count - done) {
            take = count - done;
        }
        if (take > end - at) {
            take = (uint32_t)(end - at);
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

/* The run of a file's blocks that a plan found last, from block `index` on and
 * no further than block `end`, where the plan ends, so that it asks the file's
 * map once for each run and not for each block; no blocks before its first
 * look. */
struct plan_run {
    uint32_t index, end;
    struct ext2_run run;
};

/** `data_block` for a plan, from the run `kept` or, past it, from the next,
 * which `kept` then has. */
static int plan_block(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                      struct plan_run *kept, ext2_blk_t *out)
{
    uint32_t in = index - kept->index;
    int rc;

    if (in >= kept->run.count) {
        kept->run.count = 0;
        rc = ext2_map_find(em, n, index, kept->end - index, &kept->run);
        if (rc != 0) {
            kept->run.count = 0;
            return rc;
        }
        kept->index = index;
        in = 0;
    }
    *out = (kept->run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN)) ? 0 : kept->run.phys + in;
    return 0;
}

/**
 * Find the blocks of page `pg` of `n`, for `frame_plan`: `*first` is the
 * first one's, 0 for a page of zeros, and EXT2_PAGE_COPY when they are neither
 * all without data (`plan_block`) nor one run on the device, which only blocks
 * smaller than a page can be. A block past the file's end has no data, and one
 * past the largest file no place in a map. 0, or the errors of `ext2_map`.
 */
static int frame_blocks(struct ext2_mount *em, const struct ext2_node *n, uint32_t pg,
                        struct plan_run *kept, uint64_t *first)
{
    uint64_t at = ((uint64_t)pg * PAGE_SIZE) >> em->block_shift;
    uint32_t per = em->block_size < PAGE_SIZE ? (uint32_t)PAGE_SIZE >> em->block_shift : 1u;
    uint64_t end = (data_end(em, n) + em->block_size - 1) >> em->block_shift;
    ext2_blk_t b0 = 0, b = 0;
    uint32_t i;
    int rc;

    *first = 0;
    for (i = 0; i < per; i++) {
        rc = at + i < end ? plan_block(em, n, (uint32_t)(at + i), kept, &b) : 0;
        if (rc != 0) {
            return rc;
        }
        b = at + i < end ? b : 0;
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

/** Find where page `pg` of `n` lies, for `ext2_read_frames`: the device sector
 * its bytes start at, when they are one run of sectors no other copy of which
 * may be newer, EXT2_PAGE_HOLE for a hole, or EXT2_PAGE_COPY for a page
 * `ext2_read` must read: a block the batch has an image of or the cache holds,
 * either of which may be newer than the device, or a page of smaller blocks
 * that are not one run, as Linux's `do_mpage_readpage` gives such a page to
 * `block_read_full_folio`. 0, or the errors of `ext2_map`. The caller holds
 * `n`'s lock or shares it, so that no write of the file changes a block after
 * the look; a drain of another file's write moves this file's images into the
 * cache before it lets them go, so a block is in one or the other at every
 * look.
 */
static int frame_plan(struct ext2_mount *em, const struct ext2_node *n, uint32_t pg,
                      struct plan_run *kept, uint64_t *plan)
{
    uint64_t off, b;
    uint32_t k;
    int rc;

    rc = frame_blocks(em, n, pg, kept, &b);
    if (rc != 0 || b == EXT2_PAGE_HOLE || b == EXT2_PAGE_COPY) {
        *plan = b;
        return rc;
    }
    off = b << em->block_shift;
    for (k = 0; k < (uint32_t)PAGE_SIZE >> em->block_shift; k++) {
        if (ext2_writeback_has(em, (uint32_t)(b + k)) ||
            bcache_cached(em->dev, ((b + k) << em->block_shift) >> em->cache_shift)) {
            *plan = EXT2_PAGE_COPY;
            return 0;
        }
    }
    *plan = off >> 9; /* sectors of 512 bytes */
    return 0;
}

/** Whether page `pg` of `n` begins with the first block that another block of
 * pointers maps: that block lies as a rule between this page and the one before
 * it, and is read with a wait when the cache does not hold it. */
static int frame_map_turns(const struct ext2_mount *em, const struct ext2_node *n, uint32_t pg)
{
    uint64_t off = (uint64_t)pg * PAGE_SIZE, at = off >> em->block_shift;

    return !ext4_has_tree(em, n) && at >= EXT2_NDIR && (at << em->block_shift) == off &&
           ((at - EXT2_NDIR) & (em->block_size / 4u - 1u)) == 0;
}

/** Plan the `left` pages of `n` from page `pg` (`frame_plan`), up to the first
 * with an error, which `*err` gets, and up to the first after `pg` that another
 * block of pointers maps, which the next plan begins with once these pages are
 * read or started. The pages planned. */
static uint32_t frames_plan(struct ext2_mount *em, const struct ext2_node *n, uint32_t pg,
                            uint32_t left, uint64_t *plan, int *err)
{
    struct plan_run kept;
    uint32_t i;

    *err = 0;
    kept.index = 0;
    kept.end =
        (uint32_t)(((uint64_t)(pg + left) * PAGE_SIZE + em->block_size - 1) >> em->block_shift);
    kept.run.count = 0;
    for (i = 0; i < left && !(i > 0 && frame_map_turns(em, n, pg + i)); i++) {
        *err = frame_plan(em, n, pg + i, &kept, &plan[i]);
        if (*err != 0) {
            break;
        }
    }
    return i;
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

/* A page of a node that `frame_copy` reads: the node of `fr` from byte `at`. */
struct page_copy {
    const struct frame_read *fr;
    uint64_t at;
};

/** The read of `frame_copy`, a `kmap_read_fn` for a `struct page_copy`. */
static int32_t page_copy_read(void *ctx, uint8_t *to, uint32_t n, uint32_t done)
{
    const struct page_copy *c = (const struct page_copy *)ctx;

    return ext2_read(c->fr->mnt, c->fr->n, to, n, c->at + done);
}

/** Read page `i` of `fr`, at byte `at` of its node, as `ext2_read` reads
 * it, with zeros past what it gives. 0 or the error. */
static int frame_copy(const struct frame_read *fr, uint32_t i, uint64_t at)
{
    struct page_copy c;
    int32_t rc;

    c.fr = fr;
    c.at = at;
    rc = kmap_read(fr->frames[i], PAGE_SIZE, page_copy_read, &c);
    if (rc >= 0 && rc < (int32_t)PAGE_SIZE) {
        kmap_zero(fr->frames[i] + (uint32_t)rc, PAGE_SIZE - (uint32_t)rc);
    }
    return rc < 0 ? rc : 0;
}

/**
 * Read `left` pages of `fr` from page `pg` of its node, under the node's
 * lock, held alone when one of them is copied: a run of pages whose sectors
 * follow each other in one transfer straight into the frames
 * (`block_read_frames`), a hole as zeros and a copied page through
 * `ext2_read`, which takes the lock; the bytes past the file's size are
 * cleared. The pages filled, from the first, with `*err` the error that
 * stopped the fill, or 0.
 *
 * With `fr->done` a run goes to the device without a wait (`frame_start`),
 * and the completion is called for each page once: by the device's answer
 * for a run so started, and here for a hole, a copied page and a run the
 * device takes no such read of. A run so started takes the file's last
 * page as the device has it, and the completion clears what is past the size
 * (`fc_clear_end`): zeros as a rule, since a truncation clears a block there
 * and a new block's image starts as zeros, but after a stop there may be bytes
 * of the file's own (`ext2_tail_clear`). The pages counted then are those the
 * completion was or will be called for, a failed one among them.
 */
static uint32_t frame_fill(const struct frame_read *fr, uint32_t pg, uint32_t left, int *err)
{
    struct ext2_mount *em = ext2_em_of(fr->mnt);
    const uint64_t *plan = fr->plan;
    uint64_t size = fr->n->size;
    uint32_t i = 0, run;
    int32_t rc = 0;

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
            kmap_zero(fr->frames[i - 1] + (uint32_t)(size & (PAGE_SIZE - 1)),
                      PAGE_SIZE - (uint32_t)(size & (PAGE_SIZE - 1)));
        }
        if (fr->done) {
            frame_done(fr, i - run, run, 0);
        }
    }
    *err = rc;
    return i;
}

/* A call of `ext2_read_frames`: what it was asked for, the pages done so far,
 * and the room of its plans. */
struct frames_ask {
    struct vfs_mount *mnt;
    struct ext2_node *n;
    uint32_t first, count;
    const uintptr_t *frames;
    const struct block_frames_done *done_with;
    uint32_t done;
    uint64_t *plan;
    uint32_t room; /* the pages `plan` has room for */
};

/* What `frames_read` answers when it has come to a page to be copied. */
#define FRAMES_COPY 1

/** Whether a page of the `count` planned in `plan` is to be copied. */
static int plan_copies(const uint64_t *plan, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count && plan[i] != EXT2_PAGE_COPY; i++) {
    }
    return i < count;
}

/** Read the pages of `*a` from `a->done` on, a plan at a time, and count them
 * there. The caller holds the node's lock, `alone` or shared; one that shares
 * it gets FRAMES_COPY at a plan with a page that `ext2_read` reads
 * (`frame_copy`), which takes the lock. Else 0, or the error that ended the
 * read. */
static int frames_read(struct frames_ask *a, int alone)
{
    struct ext2_mount *em = ext2_em_of(a->mnt);
    uint32_t pages = (uint32_t)((data_end(em, a->n) + PAGE_SIZE - 1) >> 12), count, left, i, got;
    struct block_frames_done at;
    struct frame_read fr;
    int rc = 0, err = 0;

    if (a->n->fenced) {
        return -EIO;
    }
    count = a->first >= pages ? 0 : pages - a->first;
    count = count < a->count ? count : a->count;
    while (rc == 0 && err == 0 && a->done < count) {
        left = count - a->done < a->room ? count - a->done : a->room;
        i = frames_plan(em, a->n, a->first + a->done, left, a->plan, &rc);
        if (i == 0) {
            break;
        }
        if (!alone && plan_copies(a->plan, i)) {
            return FRAMES_COPY;
        }
        fr.mnt = a->mnt;
        fr.n = a->n;
        fr.plan = a->plan;
        fr.frames = a->frames + a->done;
        fr.done = NULL;
        if (a->done_with) {
            at = *a->done_with;
            at.index += a->done;
            fr.done = &at;
        }
        got = frame_fill(&fr, a->first + a->done, i, &err);
        a->done += got;
        if (got < i) {
            break;
        }
    }
    return err != 0 ? err : rc;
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
 * The node's lock is shared with other such reads across each plan and its
 * transfers, so that no write, truncation or free of the file changes a planned
 * block before it is read, as Linux's locked folio holds off a truncation of
 * its page until its read ends (`truncate_inode_pages_range`, mm/truncate.c).
 * From the first plan with a page that `ext2_read` reads, which takes the lock,
 * it is held alone (`frames_read`). The pages filled, 0 at or past the end,
 * -EISDIR, -EIO for a fenced node (`n->fenced`), found under the lock, or the
 * first page's error.
 *
 * With `done_with` not NULL the runs go to the device without a wait and the
 * answer is the pages started, its completion being called for each as
 * `frame_fill` says, from page `first` on as `vfs_ops` says; a read still in
 * flight then holds no lock, and a free of its blocks waits for it instead
 * (`ext2_punch`). The pages in front of one that another block of pointers maps
 * (`frame_map_turns`) are started before that block is read, as the pages
 * Linux's `mpage_readahead` has gathered go to the disk when its reader sleeps
 * for the block (`sched_submit_work`, kernel/sched/core.c), so that a disk that
 * turns reads the three in their order on it.
 */
int32_t ext2_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                         const uintptr_t *frames, const struct block_frames_done *done_with)
{
    uint64_t small[EXT2_FRAMES_PLAN];
    struct ext2_node *n = handle;
    struct frames_ask a;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFREG_) {
        return (n->mode & S_IFMT_) == S_IFDIR_ ? -EISDIR : -EINVAL;
    }
    a.mnt = mnt;
    a.n = n;
    a.first = first;
    a.count = count;
    a.frames = frames;
    a.done_with = done_with;
    a.done = 0;
    a.plan = small;
    a.room = EXT2_FRAMES_PLAN;
    if (count > a.room) {
        a.room = count < EXT2_FRAMES_MOST ? count : EXT2_FRAMES_MOST;
        a.plan = kmalloc(a.room * sizeof(*a.plan));
        if (!a.plan) {
            a.plan = small;
            a.room = EXT2_FRAMES_PLAN;
        }
    }
    ext2_node_lock_shared(n);
    rc = frames_read(&a, 0);
    ext2_node_unlock_shared(n);
    if (rc == FRAMES_COPY) {
        ext2_node_lock(n);
        rc = frames_read(&a, 1);
        ext2_node_unlock(n);
    }
    if (a.plan != small) {
        kfree(a.plan);
    }
    return a.done > 0 ? (int32_t)a.done : rc;
}

/* ---- the operations ---- */

/* The room of a change of attributes in its handle: the inode's block, the
 * superblock for `large_file`, and for the ACL an attribute block given up and
 * another taken, each with its bitmap and descriptor. */
#define SETATTR_ROOM 8

/**
 * Give the access ACL of `n` the bits of its mode once more, in a handle of its
 * own, when the change of the mode got `rc` for it: a block that other files
 * share needs a new one in its place, which the next commit may give back
 * (`ext2_space_again`), as Linux's `ext4_set_acl` tries again. The caller holds
 * `n`'s lock and no handle. 0 or -errno.
 */
static int setattr_acl_again(struct vfs_mount *mnt, struct ext2_node *n, int rc)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_tx tx;
    int tries = 0;

    if (!ext2_space_again(em, rc, &tries)) {
        return rc;
    }
    rc = ext2_tx_begin(em, &tx, SETATTR_ROOM, 1);
    if (rc == 0) {
        rc = ext2_acl_chmod(mnt, n);
        ext2_tx_note(em, n, 0);
        ext2_tx_end(&tx);
    }
    return rc;
}

/**
 * The `setattr` of `vfs_ops`: the permission bits, the owner, the group, the
 * access and modification times and the flags chattr may change, as `what`
 * selects, with the change time set to the present and the inode stored.
 * A change of the mode gives the access ACL its new bits (`ext2_acl_chmod`),
 * and a failure there is the call's, with the mode changed, as Linux's
 * `ext2_setattr` answers. A strict mount drains the batch first
 * (`ext2_assert_writable`). On a volume with a journal the inode and the ACL
 * change in one handle, but for an ACL that has to wait for a block
 * (`setattr_acl_again`), and a strict mount commits them. Takes the node's
 * lock, which the caller may hold already, and is admitted. 0, -EROFS, or
 * -errno.
 */
int ext2_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    struct ext2_tx tx;
    int rc, own, acl = 0;

    ext2_node_lock(n);
    rc = ext2_assert_writable(mnt, em);
    if (rc == 0) {
        rc = ext2_tx_begin(em, &tx, SETATTR_ROOM, 1);
    }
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
    ext2_tx_note(em, n, 0);
    own = tx.em != 0;
    ext2_tx_end(&tx);
    if (rc == 0 && own) {
        acl = setattr_acl_again(mnt, n, acl);
        rc = ext2_em_strict(em) ? ext2_node_commit(em, n, 0) : 0;
    }
    ext2_node_unlock(n);
    return rc != 0 ? rc : acl;
}

/** The largest size a file with the map of `n` may have, by its pointers
 * (`ext2_file_limit`) or by its tree (`ext4_extent_limit`). */
uint64_t ext2_size_limit(const struct ext2_mount *em, const struct ext2_node *n)
{
    return ext4_has_tree(em, n) ? ext4_extent_limit(em) : em->file_limit;
}

/**
 * Refuse `offset` for the operation `op` on file `n`, past the largest size it
 * may have, with a record of the offset and the limit (`ext2_size_limit`). The
 * seek that put the descriptor there was legal; the write or truncate is not.
 * Returns -EFBIG.
 */
int ext2_past_limit(const struct ext2_mount *em, const struct ext2_node *n, const char *op,
                    uint64_t offset)
{
    klog(KLOG_WARN, "ext2",
         "%s: offset %d MiB is past the file limit of %d MiB "
         "for %d-byte blocks",
         op, (int)(offset >> 20), (int)(ext2_size_limit(em, n) >> 20), (int)em->block_size);
    return -EFBIG;
}

/**
 * End a cut of `n` that has failed on the way (`truncate_logged`), before the
 * file grows: it left blocks and old bytes past the end, which would be the
 * file's again. The note tells, also once the file was closed and loaded anew.
 * A file without a link has one as long as it is open, so there the note says
 * nothing, and only a caller that can afford a cut for each call asks for it
 * with `nameless`. The caller has `n`'s lock and no handle. 0, also with
 * nothing to end, or the errors of `ext2_orphan_cut`.
 */
int ext2_cut_finish(struct ext2_mount *em, struct ext2_node *n, int nameless)
{
    if ((n->nlink == 0 && !nameless) || !ext2_orphan_noted(em, n->ino)) {
        return 0;
    }
    return ext2_orphan_cut(em, n);
}

/** Whether `n` has blocks past the one its end is in, which `fallocate` gives a
 * file with a tree whose size it leaves (FALLOC_FL_KEEP_SIZE): 1 or 0. */
static int cut_spare(struct ext2_mount *em, const struct ext2_node *n)
{
    uint64_t keep = (n->size + em->block_size - 1) >> em->block_shift;
    struct ext2_run run;

    return ext4_has_tree(em, n) && keep < 0xFFFFFFFFu &&
           ext2_map_find(em, n, (uint32_t)keep, 0xFFFFFFFFu, &run) == 0 &&
           (!(run.state & EXT2_RUN_HOLE) || run.count != 0xFFFFFFFFu - (uint32_t)keep);
}

/**
 * `ext2_truncate` on a volume with a journal: file `n` cut or grown to `size`,
 * or its times alone set. A cut to the size it has gives back what it has past
 * its end, as on Linux.
 *
 * The first handle has the new size, and for a cut the file's note as an orphan
 * with it, so that a stop at any later point leaves the rest of the cut to the
 * next mount. Then the tail of the last block is zeroed and the blocks past the
 * size are given back in handles of their own (`ext2_orphan_cut`). What the
 * cache has dirty of them is left unwritten there (`ext2_tx_data_cut`), but for
 * what the commit under way waits for, whose inode may still name them under
 * the old size; nobody gets the blocks before a later commit. A cut that fails
 * there keeps its new size and its note, and whatever makes the file longer
 * ends it first (`ext2_cut_finish`) and clears what stands behind the end in
 * the last block (`ext2_tail_clear`). The fresh blocks that stay are then told
 * to the volume with the size (`ext2_fresh_end`), so that the change is whole
 * after a stop.
 *
 * On a strict mount all of it is on the medium at the return. The caller holds
 * `n`'s lock and no handle. 0 or -errno.
 */
static int truncate_logged(struct ext2_mount *em, struct ext2_node *n, uint64_t size,
                           int stamp_times)
{
    uint64_t old = n->size;
    struct ext2_tx tx;
    int rc = ext2_cut_finish(em, n, size > old), err;
    int cut = size < old || (size == old && cut_spare(em, n));

    rc = rc == 0 && size > old ? ext2_tail_clear(em, n) : rc;
    if (rc != 0 || (size == old && !stamp_times && !cut)) {
        return rc;
    }
    rc = ext2_tx_begin(em, &tx, 2 + EXT2_ORPHAN_ROOM, 0);
    if (rc != 0) {
        return rc;
    }
    if (cut) {
        rc = ext2_orphan_add(em, n);
    }
    if (rc == 0) {
        ext2_node_size_set(n, size);
        ext2_stamp(n, T_MTIME | T_CTIME);
    }
    err = ext2_inode_store(em, n);
    ext2_tx_note(em, n, 1);
    ext2_tx_end(&tx);
    rc = rc != 0 ? rc : err;
    if (rc == 0 && cut) {
        rc = ext2_orphan_cut(em, n);
        ext2_em_balance(em);
    }
    if (rc == 0 && size != old) {
        rc = ext2_fresh_end(em, n);
    }
    if (rc == 0 && ext2_em_strict(em)) {
        rc = ext2_node_commit_strict(em, n);
    }
    return rc;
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
 * growth would otherwise read back. A growth zeroes what a stop left behind the
 * end (`ext2_tail_clear`), leaves the gap a hole, and on a strict mount puts
 * the zeroed tail a shrink may have left unsynced on the disk before the size
 * covers it. A growth past the volume's file limit is -EFBIG; a shrink is not
 * checked against it, so a file larger than the limit, which a volume mounted
 * as ext2 may hold from another system (`inode_load`), can still be cut, as
 * Linux's `inode_newsize_ok` checks `s_maxbytes` only for growth. On a volume
 * with a journal `truncate_logged` does all but the checks. 0, -EINVAL for a
 * file that is not regular, -EFBIG, -EROFS, or -errno.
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
    if (rc == 0 && size > n->size && size > ext2_size_limit(em, n)) {
        rc = ext2_past_limit(em, n, "truncate", size);
    }
    if (rc != 0) {
        ext2_node_unlock(n);
        return rc;
    }
    ext2_assert_node_locked(n);
    if (em->journal) {
        rc = n->fenced ? -EIO : truncate_logged(em, n, size, stamp_times);
    } else if (size < n->size) {
        uint32_t in = (uint32_t)size & (em->block_size - 1);
        uint64_t last = size >> em->block_shift, keep = last + (in != 0);
        uint64_t old = n->size;

        ext2_node_size_set(n, size);
        ext2_stamp(n, T_MTIME | T_CTIME);
        rc = ext2_inode_store(em, n);
        if (rc == 0 && in != 0 && last < 0xFFFFFFFFu) {
            ext2_blk_t b = 0;

            rc = ext2_block_at(em, n, (uint32_t)last, &b);
            rc = rc == -EFBIG ? 0 : rc; /* no pointer leads there */
            if (rc == 0 && b != 0) {
                uint64_t at = (uint64_t)b * em->block_size;

                rc = ext2_write_owned(em, n->ino, at + in, 0, em->block_size - in,
                                      WRITE_KIND(READ_DATA));
                /* After the zeros: who takes the list writes them. */
                ext2_node_share(em, n, (uint32_t)(at >> em->cache_shift));
            }
        }
        if (rc == 0 && keep < 0xFFFFFFFFu) {
            rc = ext2_punch(em, n, (uint32_t)keep);
        }
        if (rc != 0) {
            ext2_node_size_set(n, old);
        } else {
            rc = ext2_inode_store(em, n);
        }
    } else if (size > n->size) {
        rc = ext2_tail_clear(em, n);
        rc = rc == 0 ? ext2_em_sync(em) : rc;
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

/* ---- writes on a volume with a journal ---- */

/* The most bytes of a file one handle writes, on a boundary of as many. */
#define EXT2_PIECE ((uint32_t)1 << 20)

/* The bytes [`at`, `at` + `len`) of file `n`, written in one handle from the
 * buffer at `src`. */
struct ext2_piece {
    struct ext2_mount *em;
    struct ext2_node *n;
    const uint8_t *src;
    uint64_t at;
    uint32_t len;
    uint32_t done;  /* the bytes in the cache so far */
    int late;       /* its new blocks and size wait for its data (ext2_fresh.c) */
    int named;      /* the commit waits for the piece's data (`piece_name`) */
    int mapped;     /* the handle's room for one change of the map is used */
    uint64_t end;   /* the file's block after the last one taken, or 0 */
    uint8_t *spare; /* a block of memory (`piece_buffer`), or NULL */
};

/** The bytes at `src`, `len` at most, whose pages are there, so that a copy of
 * them takes no page fault: a look that a page may leave again after. */
static uint32_t user_present(const uint8_t *src, uint32_t len)
{
    uint32_t have = 0;
    uint8_t byte;

    while (have < len && copy_from_buffer(&byte, src + have, 1, BUFFER_NOFAULT) == 0) {
        have += PAGE_SIZE - ((uint32_t)(uintptr_t)(src + have) & (PAGE_SIZE - 1));
    }
    return have < len ? have : len;
}

/**
 * Put the next `len` bytes of piece `p` into one block of the cache, at byte
 * `off` of the volume after `head` zeros and with `tail` zeros behind them.
 * With `fresh` nothing but zeros may stand where a byte does not arrive, and no
 * block is read whose every byte is written here. Bytes over a file's older
 * ones that the cache lacks are first copied to `p->spare`: a page of the
 * buffer may be gone at the copy, and a block neither read nor written whole
 * has neither the old bytes nor the new. The bytes copied, fewer than `len` at
 * a page that is not there; or -errno with none.
 */
static int32_t piece_buffer(struct ext2_piece *p, uint64_t off, uint32_t head, uint32_t len,
                            uint32_t tail, int fresh)
{
    uint32_t whole = p->em->cache_bytes, in = (uint32_t)off & (whole - 1), from = in, got;
    uint64_t blk = off >> p->em->cache_shift;
    int blank = fresh && head + len + tail == whole, rc;
    const uint8_t *src = p->src + p->done;
    struct bbuf *b;

    if (!fresh && len == whole && !bcache_cached(p->em->dev, blk)) {
        p->spare = p->spare ? p->spare : kmalloc(whole);
        if (p->spare) {
            len -= (uint32_t)copy_from_buffer(p->spare, src, len, BUFFER_NOFAULT);
            src = p->spare;
            blank = len == whole;
        }
    }
    b = ext2_cache_get(p->em, blk, blank, &rc);
    if (!b) {
        return rc;
    }
    if (in + head + len + tail > b->bytes) {
        bcache_release(b);
        return -EIO;
    }
    k_memset(b->data + in, 0, head);
    in += head;
    got = len - (uint32_t)copy_from_buffer(b->data + in, src, len, BUFFER_NOFAULT);
    if (fresh) {
        k_memset(b->data + in + got, 0, len - got + tail);
    }
    if (fresh || got > 0) {
        ext2_data_mark(p->em, b, from, in + (fresh ? len + tail : got) - from, p->n->ino, fresh);
    }
    bcache_release(b);
    if (current_proc) {
        current_proc->fs_written += got;
    }
    return (int32_t)got;
}

/**
 * Zero the new blocks of the run `run` from byte `off` of the volume to its
 * end, which the copy that stopped there did not reach: they are in
 * the file's map already and have what another file left there. When that fails
 * too, nobody may see them, so the journal is aborted before its commit names
 * them and the node is fenced. 0 or -errno.
 */
static int piece_zero(struct ext2_piece *p, const struct ext2_run *run, uint64_t off)
{
    uint64_t end = (run->phys + run->count) << p->em->block_shift;
    int rc = off < end ? ext2_write_owned(p->em, p->n->ino, off, 0, (uint32_t)(end - off),
                                          WRITE_KIND(READ_DATA) | WRITE_FRESH)
                       : 0;

    if (rc != 0) {
        klog(KLOG_CRIT, "ext2", "inode %d: a new block cannot be filled", (int)p->n->ino);
        p->n->fenced = 1;
        jbd2_abort(p->em->journal, rc);
    }
    return rc;
}

/**
 * Copy the next bytes of piece `p` into the run `run` of the file's blocks,
 * which begins with the block they start in. Of new blocks and of those nobody
 * wrote yet each byte the piece does not have is zeroed, and of the new ones
 * all are filled, however the copy ends. 0 with the run or the piece filled; 1
 * when it stopped at a page of the buffer that is not there; or -errno.
 */
static int piece_run(struct ext2_piece *p, const struct ext2_run *run)
{
    uint32_t bs = p->em->block_size, in = (uint32_t)(p->at + p->done) & (bs - 1);
    uint32_t left = run->count * bs - in;
    int fresh = (run->state & (EXT2_RUN_NEW | EXT2_RUN_UNWRITTEN)) != 0, rc = 0, err;
    uint32_t head = fresh ? in : 0, tail;
    uint64_t off = (run->phys << p->em->block_shift) + in - head;

    left = left < p->len - p->done ? left : p->len - p->done;
    tail = fresh ? (0u - (in + left)) & (bs - 1) : 0;
    while (rc == 0 && left > 0) {
        uint32_t whole = p->em->cache_bytes, take = whole - ((uint32_t)off & (whole - 1)) - head;
        int32_t got;

        take = take < left ? take : left;
        got = piece_buffer(p, off, head, take, take == left ? tail : 0, fresh);
        if (got < 0) {
            rc = got;
            break;
        }
        rc = (uint32_t)got < take;
        p->done += (uint32_t)got;
        off += head + take + (take == left ? tail : 0);
        left -= take;
        head = 0;
    }
    err = run->state & EXT2_RUN_NEW ? piece_zero(p, run, off) : 0;
    return err != 0 ? err : rc;
}

/** Have the commit of the caller's handle wait until the data of piece `p` is
 * on the disk, all its blocks. It may fail, so it comes before the change of
 * the map or of the size that must not stand without the data. 0 or -errno. */
static int piece_name(struct ext2_piece *p)
{
    uint64_t mask = p->em->block_size - 1u, first = p->at & ~mask;
    int rc =
        p->named ? 0 : ext2_tx_data(p->em, p->n, first, ((p->at + p->len + mask) & ~mask) - first);

    p->named = rc == 0;
    return rc;
}

/**
 * The run of the file's blocks for the next bytes of piece `p`, at most `most`
 * from block `index` on, into `run`, taken where the file has none. A block
 * that is new to the file is taken unwritten for a late piece. For any other it
 * has the commit wait for the piece's data, and so has a block to be written
 * for the first time. With its last blocks a late piece that makes the file
 * longer may take some for the writes behind it (`ext2_ahead_most`). 0; 1 when
 * the handle has no room for one more change of the map, or the tree's leaf has
 * none for one more extent of a late piece (`fresh_fits`); or -errno.
 */
static int piece_map(struct ext2_piece *p, uint32_t index, uint32_t most, struct ext2_run *run)
{
    int rc = ext2_map_find(p->em, p->n, index, most, run), last;
    uint32_t need;

    if (rc != 0 || !(run->state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
        return rc;
    }
    rc = p->late ? ext4_extent_full(p->em, p->n, index, 1) : piece_name(p);
    if (rc == 0 && p->mapped) {
        rc = ext2_tx_more(p->em, EXT2_MAP_ROOM, 0);
    }
    p->mapped = 1;
    if (rc == 0 && (run->state & EXT2_RUN_HOLE)) {
        need = run->count;
        last = p->late && need == most && p->at + p->len > p->n->size;
        rc = ext2_map(p->em, p->n, index,
                      need + (last ? ext2_ahead_most(p->em, p->n, index, need) : 0),
                      p->late ? EXT2_MAP_RESERVE : EXT2_MAP_TAKE, run);
        if (rc == 0 && last && run->count >= need) {
            ext2_ahead_keep(p->n, index + need, run->phys + need, run->count - need);
            run->count = need;
        }
        p->end = rc == 0 ? (uint64_t)index + run->count : p->end;
    }
    return rc;
}

/**
 * Make written the blocks from `index` on that nobody wrote before piece `p`
 * put bytes into them, up to the last it reached, in the caller's handle, whose
 * commit puts the bytes on the disk first. 0; 1 when the handle has no room for
 * all; or -errno. What is not made written still reads as zeros, so `p->done`
 * goes back to the end of what is, or to `before`.
 */
static int piece_written(struct ext2_piece *p, uint32_t index, uint32_t before)
{
    uint32_t shift = p->em->block_shift;
    uint64_t end = p->done > before ? ((p->at + p->done - 1) >> shift) + 1 : index;
    int rc = 0;

    while (rc == 0 && index < end) {
        struct ext2_run run;

        rc = ext2_map(p->em, p->n, index, (uint32_t)(end - index), EXT2_MAP_WRITTEN, &run);
        if (rc == 0 && (run.count == 0 || run.count > end - index)) {
            rc = -EIO;
        }
        if (rc == 0) {
            index += run.count;
            rc = index < end ? ext2_tx_more(p->em, EXT2_MAP_ROOM, 0) : 0;
        }
    }
    if (index < end) {
        uint64_t kept = (uint64_t)index << shift;

        p->done = kept > p->at + before ? (uint32_t)(kept - p->at) : before;
    }
    return rc;
}

/**
 * Bring piece `p` into the cache, in the caller's handle, run by run of the
 * file's blocks. A piece that ends past the file's size has the commit wait for
 * its data, also in a block the file has: the new size may not be on the disk
 * before the bytes it adds. A late piece need not, since its size goes there
 * after them. 0; 1 when the piece ends early, at a page of the buffer that is
 * not there or for want of room in the handle; or -errno. `p->done` has the
 * bytes that arrived.
 */
static int piece_fill(struct ext2_piece *p)
{
    uint32_t shift = p->em->block_shift, bs = p->em->block_size;
    int rc = !p->late && p->at + p->len > p->n->size ? piece_name(p) : 0;

    while (rc == 0 && p->done < p->len) {
        uint64_t at = p->at + p->done;
        uint32_t index = (uint32_t)(at >> shift), before = p->done;
        uint32_t most = (((uint32_t)at & (bs - 1)) + p->len - p->done + bs - 1) >> shift;
        struct ext2_run run;

        rc = piece_map(p, index, most, &run);
        if (rc == 0) {
            rc = piece_run(p, &run);
            if ((run.state & EXT2_RUN_UNWRITTEN) && (run.state & EXT2_RUN_NEW)) {
                ext2_fresh_add(p->n, index, run.count);
            } else if (run.state & EXT2_RUN_UNWRITTEN) {
                int err = piece_written(p, index, before);

                rc = err != 0 ? err : rc;
            }
        }
    }
    return rc;
}

/** Give the file of piece `p` the size that the piece reached, when that is
 * larger, and the times of a write, both in memory. */
static void piece_grow(struct ext2_piece *p)
{
    struct ext2_node *n = p->n;

    if (p->at + p->done > n->size) {
        ext2_node_size_set(n, p->at + p->done);
    }
    ext2_stamp(n, T_MTIME | T_CTIME);
    n->data_changes++;
}

/**
 * Store what piece `p` changed of its inode, in the caller's handle: the size
 * it reached, the times and the map. `*cut` is set when blocks were taken past
 * that size, for a copy that stopped short; the file is then an orphan, so that
 * a stop before they are given back leaves them to the next mount. 0 or -errno.
 */
static int piece_store(struct ext2_piece *p, int *cut)
{
    struct ext2_mount *em = p->em;
    struct ext2_node *n = p->n;
    int rc = 0, err;

    if (p->done > 0) {
        piece_grow(p);
    } else if (!ext2_node_owes(n)) {
        return 0;
    }
    *cut = p->end > (n->size + em->block_size - 1) >> em->block_shift;
    if (*cut) {
        rc = ext2_orphan_add(em, n);
    }
    err = ext2_inode_store(em, n);
    ext2_tx_note(em, n, 1);
    return rc != 0 ? rc : err;
}

/** Bring the blocks that bytes [`at`, `at` + `len`) of `n` begin and end in
 * into the cache, those the write leaves a part of as it is, so that no handle
 * waits for that read. A failure is left for the write to meet. */
static void piece_fetch(struct ext2_mount *em, struct ext2_node *n, uint64_t at, uint32_t len)
{
    uint64_t end = at + len;
    ext2_blk_t b;

    if (((uint32_t)at & (em->cache_bytes - 1)) != 0 &&
        data_block(em, n, (uint32_t)(at >> em->block_shift), &b) == 0 && b != 0) {
        ext2_volume_fetch(em, (b << em->block_shift) >> em->cache_shift);
    }
    if (((uint32_t)end & (em->cache_bytes - 1)) != 0 && end < n->size &&
        data_block(em, n, (uint32_t)((end - 1) >> em->block_shift), &b) == 0 && b != 0) {
        ext2_volume_fetch(em, (b << em->block_shift) >> em->cache_shift);
    }
}

/**
 * Write piece `p`, which lies behind the end of its file, into the file's last
 * block and those taken ahead, as `ext2_ahead_reach` found it can: into the
 * cache alone, with no handle. The volume has these blocks as unwritten ones
 * and the file with an older size, and learns the rest, with the inode, once
 * the data is on the disk, as it does of any late piece. The bytes written,
 * fewer than the piece has at a page of the buffer that is not there, -EFAULT
 * for none, or -errno.
 */
static int32_t piece_append(struct ext2_piece *p)
{
    const struct ext2_ahead *a = &p->n->fresh->ahead;
    uint32_t bs = p->em->block_size, before;
    struct ext2_run run;
    int rc = 0;

    if (((uint32_t)p->at & (bs - 1)) != 0) {
        run.phys = a->phys - 1;
        run.count = 1;
        run.state = 0;
        rc = piece_run(p, &run);
    }
    if (rc == 0 && p->done < p->len) {
        before = p->done;
        run.phys = a->phys;
        run.count = a->count;
        run.state = EXT2_RUN_UNWRITTEN;
        rc = piece_run(p, &run);
        if (p->done > before) {
            ext2_ahead_use(p->n, (p->done - before + bs - 1) >> p->em->block_shift);
        }
    }
    if (p->done == 0) {
        return rc == 1 ? -EFAULT : rc;
    }
    piece_grow(p);
    return (int32_t)p->done;
}

/**
 * Write piece `p` in one handle: its bytes into the cache, the blocks it takes,
 * and the inode with them, so that a stop leaves the file with all of it or as
 * it was. The room is that of one change of the map, and each more asks for its
 * own (`piece_map`). Of a late piece the volume learns the blocks as unwritten
 * ones, and the rest once its data is on the disk (`ext2_fresh_ready`). The
 * bytes written, fewer than the piece has when it ended early; -EFAULT for none
 * at a page of the buffer that is not there; or -errno. Of a piece over the
 * file's end only the part before it is written when blocks are taken ahead
 * there, and those are given back before one that leaves a hole.
 */
static int32_t piece_write(struct ext2_piece *p)
{
    uint32_t reach = ext2_ahead_reach(p->em, p->n, p->at, p->len);
    struct ext2_tx tx;
    int rc = 0, err, cut = 0;

    if (reach > 0) {
        p->len = reach;
        return piece_append(p);
    }
    if (p->n->fresh && p->n->fresh->ahead.count > 0 && p->at + p->len > p->n->size) {
        if (p->at < p->n->size) {
            p->len = (uint32_t)(p->n->size - p->at);
        } else {
            rc = ext2_ahead_back(p->em, p->n);
        }
    }
    rc = rc == 0 ? ext2_fresh_ready(p->em, p->n, p->at, p->len) : rc;
    if (rc < 0) {
        return rc;
    }
    p->late = rc;
    piece_fetch(p->em, p->n, p->at, p->len);
    rc = ext2_tx_begin(p->em, &tx, EXT2_MAP_ROOM + 2 + EXT2_ORPHAN_ROOM, 0);
    if (rc != 0) {
        return rc;
    }
    rc = ext2_large_ready(p->em, p->n, p->at + p->len);
    rc = rc == 0 ? piece_fill(p) : rc;
    err = piece_store(p, &cut);
    ext2_tx_end(&tx);
    if (cut) {
        int left = ext2_orphan_cut(p->em, p->n);

        err = err != 0 ? err : left;
    }
    if (err != 0 || p->done > 0) {
        return err != 0 ? err : (int32_t)p->done;
    }
    return rc == 1 ? -EFAULT : rc;
}

/** Bring in the pages of the buffer at `src` that a piece of `len` bytes found
 * missing, with no handle open and `n`'s lock let go (`user_refault`): all of
 * them, or when one cannot be had the first alone, so that a write ends at the
 * page that is not the caller's. */
static int piece_refault(struct ext2_node *n, const uint8_t *src, uint32_t len)
{
    uint32_t first = PAGE_SIZE - ((uint32_t)(uintptr_t)src & (PAGE_SIZE - 1));
    int rc = user_refault(n, src, len, 0);

    return rc == -EFAULT && first < len ? user_refault(n, src, first, 0) : rc;
}

/** Look for room for piece `p`, whose first block the volume has none for, with
 * no handle open. The `first` time of a write that is what other files have
 * ahead and what was freed since the last commit; after it, for a block that
 * `fallocate` reserved, a tree that needs none (`ext4_extent_fill`). 0 to try
 * the piece again, or -errno. */
static int piece_room(const struct ext2_piece *p, int first)
{
    int rc;

    if (first) {
        (void)ext2_ahead_call(p->em);
        return ext2_commit_all(p->em);
    }
    rc = ext4_extent_fill(p->em, p->n, (uint32_t)(p->at >> p->em->block_shift));
    return rc == 1 ? 0 : rc == 0 ? -ENOSPC : rc;
}

/**
 * `ext2_file_write` on a volume with a journal, whose changes the batch must
 * not hold back: `count` bytes at `offset`, in pieces of EXT2_PIECE, each in a
 * handle of its own but for one that has its blocks (`piece_append`). Between
 * two of them no handle is open, and there the pages of `buf` come in, dirty
 * data is written back when there is much of it, and SIGKILL ends the write.
 * ENOSPC is met at the block that is not to be had, and the write ends short
 * there, as Linux's ext4 does; other files may have blocks ahead, and blocks
 * freed since the last commit are not given out before it, so the first time
 * those are called back, a commit is waited for and the piece tried again. A
 * write into blocks that `fallocate` reserved may lack one for the tree alone:
 * then the extent they are in is filled first (`ext4_extent_fill`). The
 * blocks a file with an extent tree gets are told to the volume once their data
 * is on the disk (ext2_fresh.c). On a strict mount the bytes and the inode are
 * on the medium at the return. The bytes written, or -errno for none.
 */
static int32_t write_logged(struct ext2_mount *em, struct ext2_node *n, const uint8_t *buf,
                            uint32_t count, uint64_t offset)
{
    uint32_t done = 0;
    int rc = 0, refaults = 0, commits = 0;
    struct ext2_piece p;

    k_memset(&p, 0, sizeof(p));
    p.em = em;
    p.n = n;
    if (offset + count > n->size) {
        rc = ext2_cut_finish(em, n, 0);
    }
    if (rc == 0 && offset > n->size) {
        rc = ext2_tail_clear(em, n);
    }
    while (rc == 0 && done < count) {
        uint32_t want = EXT2_PIECE - ((uint32_t)(offset + done) & (EXT2_PIECE - 1));
        int32_t got;

        want = want < count - done ? want : count - done;
        if (n->fenced || !ext2_admits(em) || ext2_write_killed()) {
            rc = n->fenced ? -EIO : !ext2_admits(em) ? -EROFS : -EINTR;
            break;
        }
        p.src = buf + done;
        p.at = offset + done;
        p.len = user_present(p.src, want);
        p.done = 0;
        p.named = 0;
        p.mapped = 0;
        p.end = 0;
        got = p.len > 0 ? piece_write(&p) : -EFAULT;
        if (got > 0) {
            done += (uint32_t)got;
            refaults = 0;
            ext2_em_balance(em);
            sched_service_point();
        } else if (got == -EFAULT && ++refaults <= EXT2_REFAULTS) {
            rc = piece_refault(n, p.src, want);
            if (rc == 0) {
                break;
            }
            rc = rc == 1 ? 0 : rc;
        } else {
            rc = got == -ENOSPC ? piece_room(&p, commits++ == 0) : got;
        }
    }
    kfree(p.spare);
    if (done > 0 && ext2_em_strict(em)) {
        rc = ext2_node_commit_strict(em, n);
        done = rc == 0 ? done : 0;
    }
    return done > 0 ? (int32_t)done : rc;
}

/** Whether `*count` bytes may be written to `n` at `offset`, with `*count`
 * clipped at the largest size the file may have (`ext2_size_limit`): 0, also
 * for no bytes; -EISDIR; -EIO for a fenced node; or -EFBIG. */
static int write_limits(struct ext2_mount *em, const struct ext2_node *n, uint32_t *count,
                        uint64_t offset)
{
    uint64_t limit = ext2_size_limit(em, n);

    if ((n->mode & S_IFMT_) == S_IFDIR_) {
        return -EISDIR;
    }
    if (*count == 0) {
        return 0;
    }
    if (n->fenced) {
        return -EIO;
    }
    if (offset >= limit) {
        return ext2_past_limit(em, n, "write", offset);
    }
    if (*count > limit - offset) {
        *count = (uint32_t)(limit - offset);
    }
    return 0;
}

/** Whether a write of `count` bytes to `n` at `offset`, on a volume without a
 * journal, finds room to begin: 0 when the volume has the blocks for all of it,
 * or else those for its first block; -ENOSPC; or the errors of
 * `ext2_writeback_space`. The look at the whole makes the kept frees when the
 * volume is that short (`ext2_blocks_fit`), before a block is refused. */
static int write_begins(struct ext2_mount *em, struct ext2_node *n, uint64_t offset, uint32_t count)
{
    uint32_t first = em->block_size - ((uint32_t)offset & (em->block_size - 1));
    int rc = ext2_writeback_space(em, n, offset, count);

    return rc == -ENOSPC && first < count ? ext2_writeback_space(em, n, offset, first) : rc;
}

/**
 * `ext2_file_write` of the `count` bytes at `in`, which its limits allow, on a
 * volume without a journal: through the file-write batch.
 *
 * A write whose first block finds no room is ENOSPC with nothing changed
 * (`write_begins`), and one that finds none for a later block ends short there,
 * as Linux's `generic_perform_write` does (mm/filemap.c). An overwrite inside
 * the file's blocks or a contiguous append joins the batch a block at a time;
 * any other write drains the batch before it and after each block. The batch
 * drains too when its bytes, images or inodes run out, and a piece that finds
 * it full waits for one drain (`ext2_writeback_fit`).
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
 * brings the page in (`user_refault`). Returns as `ext2_file_write`.
 */
static int32_t write_batched(struct ext2_mount *em, struct ext2_node *n, const uint8_t *in,
                             uint32_t count, uint64_t offset)
{
    uint32_t done = 0, pieces = 0;
    int rc, synchronous, refaults = 0;

again:
    if (!ext2_admits(em)) {
        rc = -EROFS;
        goto out;
    }
    rc = write_begins(em, n, offset + done, count - done);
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
        rc = rc == 0 && offset + done > n->size ? ext2_tail_clear(em, n) : rc;
        if (rc != 0) {
            goto out;
        }
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t take = em->block_size - ((uint32_t)at & (em->block_size - 1));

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

/**
 * The `write` of `vfs_ops`: `count` bytes from `buf` at `offset`, through the
 * file-write batch (`write_batched`) or, on a volume with a journal, which has
 * none, through the cache (`write_logged`). A write that starts below the
 * volume's file limit and crosses it is clipped at the limit, and one that
 * starts at or past it is -EFBIG, as Linux's `generic_write_check_limits` does
 * with `s_maxbytes`. A fenced node (`n->fenced`) is -EIO, since the batch's
 * drain would store it, and so is a write on a strict mount to a file with
 * data that the disk refused. Returns the bytes accepted, -EISDIR, -EFBIG,
 * -EIO, -EROFS, -ENOSPC, -EFAULT, -EINTR, or -errno. The caller holds the
 * node's lock, and no handle.
 */
int32_t ext2_file_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = handle;
    int32_t done = write_limits(em, n, &count, offset);

    if (done != 0 || count == 0) {
        return done;
    }
    ext2_assert_node_locked(n);
    if (em->journal) {
        return write_logged(em, n, buf, count, offset);
    }
    done = write_batched(em, n, buf, count, offset);
    return done > 0 && ext2_em_strict(em) && ext2_refused_of(em, n->ino) ? -EIO : done;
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
 * lock, under which the map does not change (`ext2_map`), which may
 * read a block of the map; a failed read leaves the rest of the range cached.
 */
void ext2_uncache(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t len)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint64_t at, end;
    ext2_blk_t b;

    if ((n->mode & S_IFMT_) != S_IFREG_ || len == 0) {
        return;
    }
    ext2_node_lock(n);
    end = data_end(em, n);
    end = len > end || offset > end - len ? end : offset + len;
    for (at = offset & ~(uint64_t)(em->block_size - 1u); at < end; at += em->block_size) {
        if (data_block(em, n, (uint32_t)(at >> em->block_shift), &b) != 0) {
            break;
        }
        if (b != 0) {
            bcache_forget(em->dev, (b << em->block_shift) >> em->cache_shift);
        }
    }
    ext2_node_unlock(n);
}

/**
 * The `data_at` of `vfs_ops` for the node: the first byte in [`offset`,
 * `end`) of regular file `n` that a written block holds, or `end` when
 * none does, as Linux's ext2 maps a direct read
 * (`ext2_iomap_begin`). Holds the node's lock, under which the map does not
 * change (`ext2_map`), which may read a block of the map; a failed read
 * counts its block as held, so that the caller's alignment rule applies.
 */
uint64_t ext2_data_at(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t end)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    uint64_t at = offset & ~(uint64_t)(em->block_size - 1u), stop;
    struct ext2_run run;

    if ((n->mode & S_IFMT_) != S_IFREG_ || offset >= end) {
        return offset;
    }
    ext2_node_lock(n);
    stop = ext2_size_limit(em, n);
    stop = end < stop ? end : stop;
    while (at < stop) {
        uint64_t left = ((stop - 1) >> em->block_shift) - (at >> em->block_shift) + 1;

        if (ext2_map_find(em, n, (uint32_t)(at >> em->block_shift),
                          left < 0xFFFFFFFFu ? (uint32_t)left : 0xFFFFFFFFu, &run) != 0 ||
            !(run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
            break;
        }
        at += (uint64_t)run.count << em->block_shift;
    }
    ext2_node_unlock(n);
    return at < offset ? offset : at < stop ? at : end;
}

/* The walk of a file's map by `ext2_cachestat`, in the order of its blocks. A
 * page counts once, after its last block with data; one without counts not. */
struct ext2_cache_walk {
    struct ext2_mount *em;
    struct vfs_cachestat *cs;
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

/** Take a step of the walk, giving way every EXT2_SERVICE_BLOCKS steps. No
 * buffer is held across it. */
static void cache_step(struct ext2_cache_walk *walk)
{
    if (++walk->visits == EXT2_SERVICE_BLOCKS) {
        sched_service_point();
        walk->visits = 0;
    }
}

/** Go on to page `page` of the walk, counting the one before it. */
static void cache_page(struct ext2_cache_walk *walk, uint32_t page)
{
    if (page != walk->page) {
        cache_page_end(walk);
        walk->page = page;
    }
}

/** Note that the `count` blocks from logical `index` on are not in memory, as
 * far as anything else of their first and their last page is. */
static void cache_lost(struct ext2_cache_walk *walk, uint32_t index, uint32_t count)
{
    cache_page(walk, index / walk->perpage);
    walk->missing = 1;
    cache_page(walk, (index + count - 1u) / walk->perpage);
    walk->missing = 1;
}

/** Count one data block at logical `index`, present in the
 * pending write batch or the buffer cache. No lock is taken and no read
 * or wait is performed: the file's node lock keeps its map stable. */
static void cache_data(struct ext2_cache_walk *walk, ext2_blk_t block, uint32_t index)
{
    struct ext2_mount *em = walk->em;
    uint64_t key = (block << em->block_shift) >> em->cache_shift;
    int pending = ext2_writeback_has(em, (uint32_t)block);
    int state = pending ? pending : bcache_state(em->dev, key);

    cache_page(walk, index / walk->perpage);
    walk->any = 1;
    walk->missing |= state == 0;
    walk->dirty |= state == 2;
}

/** Count file pages whose blocks with data are in the batch or cache.
 * The map is looked at under the node's lock by plans (`ext2_plan_begin`), so
 * the call performs no disk I/O: what a block of the map that is not in memory
 * would map counts as not in memory either. A hole costs one step for each
 * absent branch, and long walks let other kernel work run. */
void ext2_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                    struct vfs_cachestat *cs)
{
    struct ext2_node *n = node;
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_cache_walk walk;
    uint64_t index, end, size;
    uint32_t i;
    int rc = 0;

    ext2_node_lock(n);
    size = data_end(em, n);
    if (size == 0 || first > (size - 1u) >> 12) {
        ext2_node_unlock(n);
        return;
    }
    if (last > (size - 1u) >> 12) {
        last = (size - 1u) >> 12;
    }
    k_memset(&walk, 0, sizeof(walk));
    walk.em = em;
    walk.cs = cs;
    walk.perpage = 4096u / em->block_size;
    index = first * walk.perpage;
    end = (last + 1u) * walk.perpage;
    if (end > ((size - 1u) >> em->block_shift) + 1u) {
        end = ((size - 1u) >> em->block_shift) + 1u;
    }
    while (index < end && (rc == 0 || rc == -EAGAIN)) {
        uint32_t most = end - index < 0xFFFFFFFFu ? (uint32_t)(end - index) : 0xFFFFFFFFu;
        struct ext2_run run;

        run.count = 0;
        cache_step(&walk);
        ext2_plan_begin(em, 0);
        rc = ext2_map_find(em, n, (uint32_t)index, most, &run);
        (void)ext2_plan_end(em);
        run.count = run.count == 0 ? 1u : run.count < most ? run.count : most;
        if (rc == -EAGAIN) {
            cache_lost(&walk, (uint32_t)index, run.count);
        } else if (rc == 0 && !(run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN))) {
            for (i = 0; i < run.count; i++) {
                cache_data(&walk, run.phys + i, (uint32_t)index + i);
                cache_step(&walk);
            }
        }
        index += run.count;
    }
    cache_page_end(&walk);
    ext2_node_unlock(n);
}

/** Copy `len` bytes of `n`'s data at `off` into `dst`, a hole read as zeros;
 * 0, the errors of `ext2_map`, or a failed read's -errno, which sets
 * `*unread` when that is not NULL: the caller that reports a failed read of
 * a directory's block tells it from damage `ext2_map` has reported. */
int ext2_read_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t off, void *dst,
                   uint32_t len, int *unread)
{
    uint8_t *out = dst;

    while (len > 0) {
        uint32_t index = (uint32_t)(off >> em->block_shift);
        uint32_t in = (uint32_t)off & (em->block_size - 1);
        uint32_t take = em->block_size - in;
        ext2_blk_t b;
        int rc;

        if (take > len) {
            take = len;
        }
        rc = data_block(em, n, index, &b);
        if (rc != 0) {
            return rc;
        }
        if (b == 0) {
            k_memset(out, 0, take);
        } else {
            rc = ext2_read_bytes(em, READ_DATA, n->ino, (b << em->block_shift) + in, out, take);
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
