/* The writeback cache of FUSE: writes kept in dirty pages and sent to the
 * daemon later, in WRITEs flagged FUSE_WRITE_CACHE, as Linux's
 * FUSE_WRITEBACK_CACHE asks. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../rtc.h"

/* The flag of a WRITE a write-back sends, in `write_flags` of Linux's
 * fuse_write_in, which the daemon may take to mean the bytes came from the
 * cache and not from a writer's own call. */
#define FUSE_WRITE_CACHE 1u

/* The access bits of the open flags; a handle with either may write. */
#define FUSE_O_ACCMODE 3u

/* The most nodes one bucket's write-back in `fuse_writeback_all` takes up
 * again, while writers keep dirtying them. */
#define FUSE_WB_TRIES 64u

int fuse_wb_on(const struct fuse_node *n)
{
    return n->type == FUSE_MODE_REG &&
           (fuse_conn_flags(n->fs->conn, 0) & FUSE_WRITEBACK_CACHE) != 0;
}

/** Whether the node `argument` has no write-back or truncation under way. */
static int wb_idle(void *argument)
{
    const struct fuse_node *n = argument;

    return !n->wb_busy;
}

int fuse_wb_lock(struct fuse_node *n)
{
    while (n->wb_busy) {
        if (wq_wait_event_killable(&n->fs->wb_wait, wb_idle, n, "fuse_writeback") != 0) {
            return -EINTR;
        }
    }
    n->wb_busy = 1;
    return 0;
}

void fuse_wb_unlock(struct fuse_node *n)
{
    n->wb_busy = 0;
    wq_wake_all(&n->fs->wb_wait);
}

/** Record the failure `rc` of a write-back of `n`: for close, ENOSPC over
 * EIO, which stands for any other, as Linux's `mapping_set_error` sets its
 * two bits; for fsync, the error itself in the file's error sequence. */
static void wb_failed(struct fuse_node *n, int rc)
{
    if (rc == -ENOSPC || !n->wb_error) {
        n->wb_error = rc == -ENOSPC ? -ENOSPC : -EIO;
    }
    if (n->fs->mnt) {
        vfs_ino_err_set(n->fs->mnt, n->attr.ino, rc);
    }
}

int fuse_wb_report(struct fuse_node *n)
{
    int rc = n->wb_error;

    n->wb_error = 0;
    return rc;
}

/** The handle a write-back of `n` goes through: `f` when it may write, or
 * else the first of the node's writers, or NULL when none is open. */
static struct fuse_file *wb_writer(struct fuse_node *n, struct fuse_file *f)
{
    return f && (f->flags & FUSE_O_ACCMODE) ? f : n->writers;
}

/** Send the `len` bytes of `buf` at `pos` of `n` in one WRITE flagged
 * FUSE_WRITE_CACHE through the writable handle `w`: 0, the daemon's error,
 * or -EIO for a write it took short. */
static int wb_send(struct fuse_node *n, const struct fuse_file *w, const char *buf, uint32_t len,
                   uint64_t pos)
{
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_args args = {0};
    struct fuse_io_in in;
    uint32_t out[2];
    int rc;

    k_memset(&in, 0, sizeof(in));
    in.fh = w->fh;
    in.offset = pos;
    in.size = len;
    in.io_flags = FUSE_WRITE_CACHE;
    in.flags = w->flags;
    args.in = &in;
    args.len = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_IO_SIZE : sizeof(in);
    args.data = buf;
    args.data_len = len;
    args.out = out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    rc = fuse_call(fc, FUSE_WRITE, n->id, &args);
    return rc < 0 ? rc : out[0] == len ? 0 : -EIO;
}

/** The most pages one write-back WRITE carries: as many as both the
 * daemon's max_write and its max_pages allow, and one at the least. */
static uint32_t wb_pages_most(const struct fuse_conn *fc)
{
    uint32_t bytes = fuse_conn_max_write(fc);

    if (fuse_conn_max_io(fc) < bytes) {
        bytes = fuse_conn_max_io(fc);
    }
    return bytes >= FUSE_PAGE ? bytes / FUSE_PAGE : 1u;
}

/** The body of `fuse_writeback`, with the node's lock held: each run of
 * dirty pages goes in one WRITE, cut at the size the kernel keeps. */
static int wb_pass(struct fuse_node *n, struct fuse_file *f)
{
    uint32_t most = wb_pages_most(n->fs->conn), budget = n->dirty_count, pages, first;
    int rc, error = 0;
    char *buf;

    if (!budget) {
        return 0;
    }
    buf = kmalloc(most * FUSE_PAGE);
    if (!buf) {
        most = 1;
        buf = kmalloc(FUSE_PAGE);
        if (!buf) {
            return -ENOMEM;
        }
    }
    while (budget && (pages = fuse_cache_take(n, most < budget ? most : budget, buf, &first))) {
        uint64_t pos = (uint64_t)first * FUSE_PAGE, size = n->attr.size;
        uint32_t len = pages * FUSE_PAGE;
        struct fuse_file *w = wb_writer(n, f);

        budget -= pages;
        if (pos >= size) {
            continue;
        }
        if (size - pos < len) {
            len = (uint32_t)(size - pos);
        }
        rc = w ? wb_send(n, w, buf, len, pos) : -EIO;
        if (rc != 0) {
            wb_failed(n, rc);
            error = error ? error : rc;
        }
    }
    kfree(buf);
    return error;
}

int fuse_writeback(struct fuse_node *n, struct fuse_file *f)
{
    int rc;

    if (!n->dirty_count && !n->wb_busy) {
        return 0;
    }
    rc = fuse_wb_lock(n);
    if (rc != 0) {
        return rc;
    }
    rc = wb_pass(n, f);
    fuse_wb_unlock(n);
    return rc;
}

int fuse_writeback_all(struct fuse_fs *fs)
{
    struct fuse_node *n;
    uint32_t i, tries;
    int rc = 0, one;

    for (i = 0; i < FUSE_NODE_BUCKETS; i++) {
        for (tries = 0; tries < FUSE_WB_TRIES; tries++) {
            for (n = fs->nodes[i]; n && !n->dirty_count; n = n->next) {
            }
            if (!n) {
                break;
            }
            n->refs++;
            one = fuse_writeback(n, NULL);
            fuse_put(NULL, n);
            rc = rc ? rc : one;
        }
    }
    return rc;
}

int fuse_wb_times(struct fuse_node *n, struct fuse_file *f)
{
    if (!n->times_dirty) {
        return 0;
    }
    n->times_dirty = 0;
    return fuse_times_send(n, wb_writer(n, f));
}

/**
 * Read page `index` of the file open as `f` into `*base`, allocated here
 * when it is NULL, for a write of `len` bytes at `in` of the page that
 * needs its other bytes: 1 when the page was read, its bytes past the
 * daemon's end zero, as the hole they are; 0 when nothing need be read,
 * since the page is kept, the write covers it whole, or it begins at or
 * past the end of the file, whose bytes read as zeros, as Linux's
 * `fuse_write_begin` judges; or a negative errno. A daemon reads through a
 * handle opened for writing alone, as Linux asks of it.
 */
static int page_base(struct fuse_file *f, uint32_t index, uint32_t in, uint32_t len, char **base)
{
    struct fuse_node *n = f->node;
    uint64_t pos = (uint64_t)index * FUSE_PAGE;
    int32_t got;

    if (fuse_cache_has(n, index) || (in == 0 && len == FUSE_PAGE) || pos >= n->attr.size) {
        return 0;
    }
    if (!*base && !(*base = kmalloc(FUSE_PAGE))) {
        return -ENOMEM;
    }
    got = fuse_direct_read(f, *base, FUSE_PAGE, pos, 0);
    if (got < 0) {
        return got;
    }
    k_memset(*base + got, 0, FUSE_PAGE - (uint32_t)got);
    return 1;
}

/** Take a write of `n` that changed bytes: its times are now's, which the
 * daemon takes later (`fuse_wb_times`), and the change is counted, so that
 * attributes asked before it do not replace what it set. */
static void wb_stamp(struct fuse_node *n)
{
    int64_t sec, nsec;

    rtc_realtime(&sec, &nsec);
    n->attr.mtime_sec = n->attr.ctime_sec = sec;
    n->attr.mtime_nsec = n->attr.ctime_nsec = nsec;
    n->times_dirty = 1;
    n->attr_version = ++n->fs->attr_version;
}

/**
 * Put the `part` bytes of `chunk` at byte `in` of page `index` of the file
 * open as `f`, reading what the page held first when it must: `part`, or
 * the bytes a WRITE took when no page could be kept, or a negative errno.
 */
static int32_t wb_page(struct fuse_file *f, uint32_t index, uint32_t in, const char *chunk,
                       uint32_t part, char **base)
{
    int rc = page_base(f, index, in, part, base);

    if (rc >= 0) {
        rc = fuse_cache_dirty(f->node, index, in, chunk, part, rc > 0 ? *base : NULL);
    }
    if (rc == -ENOMEM) {
        return fuse_write_through(f, chunk, part, (uint64_t)index * FUSE_PAGE + in);
    }
    return rc < 0 ? rc : (int32_t)part;
}

int32_t fuse_wb_write(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_node *n = f->node;
    int user = user_span_ok((uintptr_t)buf, count);
    char *chunk = kmalloc(FUSE_PAGE), *base = NULL;
    uint32_t done = 0;
    int32_t rc = 0;

    if (!chunk) {
        return -ENOMEM;
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t in = (uint32_t)at & FUSE_PAGE_MASK, part = FUSE_PAGE - in, left = 0;

        if (count - done < part) {
            part = count - done;
        }
        if (at / FUSE_PAGE > 0xffffffffull) {
            rc = fuse_write_through(f, (const char *)buf + done, count - done, at);
            done += rc > 0 ? (uint32_t)rc : 0u;
            break;
        }
        if (user) {
            left = (uint32_t)copy_from_user_left(chunk, (const char __user *)buf + done, part);
            part -= left;
            if (!part) {
                rc = -EFAULT;
                break;
            }
        } else {
            k_memcpy(chunk, (const char *)buf + done, part);
        }
        rc = wb_page(f, (uint32_t)(at / FUSE_PAGE), in, chunk, part, &base);
        if (rc <= 0) {
            break;
        }
        done += (uint32_t)rc;
        if (at + (uint32_t)rc > n->attr.size) {
            n->attr.size = at + (uint32_t)rc;
        }
        if ((uint32_t)rc < part || left) {
            break;
        }
    }
    kfree(chunk);
    kfree(base);
    if (!done) {
        return rc;
    }
    wb_stamp(n);
    if (fuse_cache_over()) {
        (void)fuse_writeback(n, f);
    }
    return (int32_t)done;
}

void fuse_wb_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;

    if (fuse_wb_on(n) && (f->flags & FUSE_O_ACCMODE)) {
        f->next_writer = n->writers;
        n->writers = f;
    }
}

void fuse_wb_release(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_file **at;

    if (!fuse_wb_on(n)) {
        return;
    }
    (void)fuse_writeback(n, f);
    (void)fuse_wb_times(n, f);
    for (at = &n->writers; *at; at = &(*at)->next_writer) {
        if (*at == f) {
            *at = f->next_writer;
            break;
        }
    }
}
