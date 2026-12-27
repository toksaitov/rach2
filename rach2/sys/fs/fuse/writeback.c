/* The writeback cache of FUSE: writes kept in dirty pages and sent to the
 * daemon later, in WRITEs flagged FUSE_WRITE_CACHE, as Linux's
 * FUSE_WRITEBACK_CACHE asks. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/usercopy.h"
#include "../../proc/refusal.h"
#include "../../rtc.h"

/* The flag of a WRITE a write-back sends, in `write_flags` of Linux's
 * fuse_write_in, which the daemon may take to mean the bytes came from the
 * cache and not from a writer's own call. */
#define FUSE_WRITE_CACHE 1u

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

void fuse_wb_lock(struct fuse_node *n)
{
    while (n->wb_busy) {
        fuse_conn_wait(n->fs->conn, &n->fs->wb_wait, wb_idle, n, FUSE_WAIT_WRITEBACK, NULL);
    }
    n->wb_busy = 1;
}

void fuse_wb_unlock(struct fuse_node *n)
{
    n->wb_busy = 0;
    wq_wake_all(&n->fs->wb_wait);
}

/** Record the failure `rc` of a write-back of `n`: for close, ENOSPC over
 * EIO, which stands for any other, as Linux's `mapping_set_error` sets its
 * two bits; for the fsync of each handle, the error itself, in the node, since
 * the inode number the daemon gives may change or be another file's too; and
 * for syncfs. */
static void wb_failed(struct fuse_node *n, int rc)
{
    if (rc == -ENOSPC || !n->wb_error) {
        n->wb_error = rc == -ENOSPC ? -ENOSPC : -EIO;
    }
    n->wb_fails++;
    n->wb_last = rc;
    n->wb_told = 0;
    if (n->fs->mnt) {
        vfs_sb_err_set(n->fs->mnt, rc);
    }
}

int fuse_wb_report(struct fuse_node *n)
{
    int rc = n->wb_error;

    n->wb_error = 0;
    return rc;
}

int fuse_wb_settle(struct fuse_file *f)
{
    int rc = fuse_writeback(f->node, f, 0), told = fuse_wb_report(f->node);

    return rc != 0 ? rc : told;
}

int fuse_wb_untold(const struct fuse_node *n)
{
    return n->wb_fails != 0 && !n->wb_told;
}

int fuse_wb_tell(struct fuse_file *f)
{
    struct fuse_node *n = f->node;

    n->wb_error = 0;
    if (f->wb_seen == n->wb_fails) {
        return 0;
    }
    f->wb_seen = n->wb_fails;
    n->wb_told = 1;
    return n->wb_last;
}

int fuse_wb_sync(struct fuse_file *f)
{
    int rc = fuse_writeback(f->node, f, 1), told = fuse_wb_tell(f);

    return rc ? rc : told;
}

/** The handle a write-back of `n` goes through: `f` when it may write, or
 * else the first of the node's writers, or NULL when none is open or a WRITE
 * would reach another file (`stale`). */
static struct fuse_file *wb_writer(struct fuse_node *n, struct fuse_file *f)
{
    return n->stale ? NULL : f && (f->flags & FUSE_O_ACCMODE) ? f : n->writers;
}

/* A run of dirty pages on its way to the daemon. */
struct wb_run {
    struct fuse_node *node;
    uint32_t first, pages;
    uint32_t len; /* bytes, up to the end of the file */
    int taken;    /* the pages' bytes are in the request */
};

/** Copy the bytes of the run `argument` into its WRITE at `to`, whose pages
 * are dirty until then (`fuse_args`' `fill`). */
static void wb_fill(void *argument, char *to)
{
    struct wb_run *run = argument;

    fuse_cache_take(run->node, run->first, run->pages, to, run->len);
    run->taken = 1;
}

/** Send `run` in one WRITE flagged FUSE_WRITE_CACHE through the writable
 * handle `w`: 0, the daemon's error, -EIO for a write it took short, or the
 * error of a WRITE that was not sent, which leaves `run->taken` 0 and the
 * pages dirty. */
static int wb_send(const struct fuse_file *w, struct wb_run *run)
{
    struct fuse_node *n = run->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_args args = {0};
    struct fuse_io_in in;
    uint32_t out[2];
    int rc;

    k_memset(&in, 0, sizeof(in));
    in.fh = w->fh;
    in.offset = (uint64_t)run->first * FUSE_PAGE;
    in.size = run->len;
    in.io_flags = FUSE_WRITE_CACHE;
    in.flags = w->flags;
    args.in = &in;
    args.len = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_IO_SIZE : sizeof(in);
    args.data_len = run->len;
    args.fill = wb_fill;
    args.fill_argument = run;
    args.out = out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    args.wait = FUSE_WAIT_WRITEBACK;
    rc = fuse_call(fc, FUSE_WRITE, n->id, &args);
    if (run->taken) {
        fuse_cache_sent(n, run->first, run->pages);
    }
    return rc < 0 ? rc : out[0] == run->len ? 0 : -EIO;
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

/** Write back the pages `first` to `last` of `n` dirty when the call begins,
 * with the node's lock held: each run of dirty pages goes in one WRITE, cut at
 * the size the kernel keeps. A run the heap has no room for goes a page at a
 * time, which needs none (`FUSE_SPARE_DATA`), so a page stays dirty only until
 * its WRITE is queued or the connection has ended. A page writers dirty
 * meanwhile goes only in the run of one marked, so that writers who keep
 * on cannot hold the call. 0, or the first failure. */
static int wb_pages(struct fuse_node *n, struct fuse_file *f, uint32_t first, uint32_t last)
{
    uint32_t most = wb_pages_most(n->fs->conn);
    struct wb_run run;
    int rc, error = 0;

    run.node = n;
    (void)fuse_cache_mark(n, first, last);
    while ((run.pages = fuse_cache_run(n, most, last, &run.first)) != 0) {
        uint64_t pos = (uint64_t)run.first * FUSE_PAGE, size = n->attr.size;
        struct fuse_file *w = wb_writer(n, f);

        run.taken = 0;
        run.len = run.pages * FUSE_PAGE;
        if (pos < size && size - pos < run.len) {
            run.len = (uint32_t)(size - pos);
        }
        rc = pos >= size ? 0 : w ? wb_send(w, &run) : -EIO;
        if (rc == -ENOMEM && !run.taken && run.pages > 1) {
            most = 1;
            continue;
        }
        if (!run.taken) {
            fuse_cache_take(n, run.first, run.pages, NULL, 0);
        }
        if (rc != 0) {
            wb_failed(n, rc);
            error = error ? error : rc;
        }
    }
    return error;
}

/** Give the daemon the times writes set on `n`, with the node's lock held,
 * by SETATTR through a writable handle, as Linux's `fuse_flush_times`: 0,
 * or SETATTR's error, with the times kept to be sent again. */
static int wb_times(struct fuse_node *n, struct fuse_file *f)
{
    int rc;

    if (!n->times_dirty || n->stale) {
        n->times_dirty = 0;
        return 0;
    }
    n->times_dirty = 0;
    rc = fuse_times_send(n, wb_writer(n, f));
    if (rc != 0) {
        n->times_dirty = 1;
    }
    return rc;
}

int fuse_writeback(struct fuse_node *n, struct fuse_file *f, int times)
{
    int rc, late = 0;

    if (!n->dirty_count && !n->wb_busy && !(times && n->times_dirty)) {
        return 0;
    }
    fuse_wb_lock(n);
    rc = wb_pages(n, f, 0, FUSE_LAST_PAGE);
    if (times) {
        late = wb_times(n, f);
        if (late != 0) {
            wb_failed(n, late);
        }
    }
    fuse_wb_unlock(n);
    return rc ? rc : late;
}

int fuse_writeback_range(struct fuse_node *n, struct fuse_file *f, uint32_t first, uint32_t last)
{
    int rc;

    if (!n->dirty_count && !n->wb_busy) {
        return 0;
    }
    fuse_wb_lock(n);
    rc = wb_pages(n, f, first, last);
    fuse_wb_unlock(n);
    return rc;
}

int fuse_writeback_all(struct fuse_fs *fs)
{
    struct fuse_node *n, *next;
    uint32_t i;
    int rc = 0, one;

    for (i = 0; i < FUSE_NODE_BUCKETS; i++) {
        /* A new node goes at the head of its bucket, and a held one stays
         * in it, so the walk meets each node there when it began once. */
        if ((n = fs->nodes[i]) != NULL) {
            fuse_hold(NULL, n);
        }
        while (n) {
            if (n->dirty_count || n->wb_busy || n->times_dirty) {
                one = fuse_writeback(n, NULL, 1);
                rc = rc ? rc : one;
            }
            if ((next = n->next) != NULL) {
                fuse_hold(NULL, next);
            }
            fuse_put(NULL, n);
            n = next;
        }
    }
    return rc;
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
 *
 * Nothing holds the page while the READ is out, as Linux's folio lock does,
 * so a truncation, another writer or the daemon may change it: the answer may
 * then be of the page as it was, and the page is looked at and read again.
 * Only a change of this page asks for that, so that writers elsewhere in the
 * file cannot hold this one.
 */
static int page_base(struct fuse_file *f, uint32_t index, uint32_t in, uint32_t len, char **base)
{
    struct fuse_node *n = f->node;
    uint64_t pos = (uint64_t)index * FUSE_PAGE;
    struct fuse_base reading, **at;
    int32_t got;

    do {
        if (fuse_cache_has(n, index) || (in == 0 && len == FUSE_PAGE) || pos >= n->attr.size) {
            return 0;
        }
        if (!*base && !(*base = kmalloc(FUSE_PAGE))) {
            return -ENOMEM;
        }
        reading.index = index;
        reading.stale = 0;
        reading.next = n->bases;
        n->bases = &reading;
        got = fuse_direct_read(f, *base, FUSE_PAGE, pos, 0);
        for (at = &n->bases; *at != &reading; at = &(*at)->next) {
        }
        *at = reading.next;
        if (got < 0) {
            return got;
        }
    } while (reading.stale);
    k_memset(*base + got, 0, FUSE_PAGE - (uint32_t)got);
    return 1;
}

/** Take a write of `n` that changed bytes: its times are now's, which the
 * daemon takes later (`wb_times`), and the change is counted, so that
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
    struct call_marks was;
    int rc;

    call_marks_keep(&was);
    rc = page_base(f, index, in, part, base);
    if (rc >= 0) {
        rc = fuse_cache_dirty(f->node, index, in, chunk, part, rc > 0 ? *base : NULL);
    }
    if (rc == -ENOMEM) { /* the WRITE needs none */
        call_marks_put(&was);
        return fuse_write_through(f, chunk, part, (uint64_t)index * FUSE_PAGE + in);
    }
    return rc < 0 ? rc : (int32_t)part;
}

/** Copy `part` bytes of `src`, a user address when `user`, which is read
 * with the lock of `fc` let go, into `chunk`: the bytes copied. */
static uint32_t chunk_in(struct fuse_conn *fc, char *chunk, const char *src, uint32_t part,
                         int user)
{
    int depth;

    if (!user) {
        k_memcpy(chunk, src, part);
        return part;
    }
    depth = fuse_conn_pause(fc);
    part -= (uint32_t)copy_from_user_left(chunk, (const char __user *)src, part);
    fuse_conn_resume(fc, depth);
    return part;
}

int32_t fuse_wb_write(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_node *n = f->node;
    int user = user_span_ok((uintptr_t)buf, count);
    char *chunk, *base = NULL;
    struct call_marks was;
    uint32_t done = 0;
    int32_t rc = 0;

    call_marks_keep(&was);
    chunk = kmalloc(FUSE_PAGE);
    if (!chunk) {
        call_marks_put(&was);
        return fuse_write_through(f, buf, count, offset);
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t in = (uint32_t)at & FUSE_PAGE_MASK, part = FUSE_PAGE - in, want;

        if (count - done < part) {
            part = count - done;
        }
        want = part;
        if (at / FUSE_PAGE > FUSE_LAST_PAGE) {
            rc = fuse_write_through(f, (const char *)buf + done, count - done, at);
            done += rc > 0 ? (uint32_t)rc : 0u;
            break;
        }
        part = chunk_in(n->fs->conn, chunk, (const char *)buf + done, want, user);
        if (!part) {
            rc = -EFAULT;
            break;
        }
        rc = wb_page(f, (uint32_t)(at / FUSE_PAGE), in, chunk, part, &base);
        if (rc <= 0) {
            break;
        }
        done += (uint32_t)rc;
        if (at + (uint32_t)rc > n->attr.size) {
            n->attr.size = at + (uint32_t)rc;
        }
        if ((uint32_t)rc < want) {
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
        (void)fuse_writeback(n, f, 0);
    }
    return (int32_t)done;
}

void fuse_wb_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;

    f->wb_seen = n->wb_told ? n->wb_fails : 0u;
    if (fuse_wb_on(n) && (f->flags & FUSE_O_ACCMODE)) {
        f->next_writer = n->writers;
        n->writers = f;
    }
}

void fuse_wb_release(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_file **at;

    if (!fuse_wb_on(n) || !(f->flags & FUSE_O_ACCMODE)) {
        return;
    }
    fuse_wb_lock(n);
    (void)wb_pages(n, f, 0, FUSE_LAST_PAGE);
    (void)wb_times(n, f); /* a failure here is one the close's flush reported */
    for (at = &n->writers; *at && *at != f; at = &(*at)->next_writer) {
    }
    if (*at) {
        *at = f->next_writer;
    }
    if (!n->writers) {
        n->times_dirty = 0;
    }
    fuse_wb_unlock(n);
}
