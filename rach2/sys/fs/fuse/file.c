/* File handles, cached and direct I/O, sync and directory reads for FUSE. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/vm.h"
#include "../../mm/usercopy.h"
#include "../../proc/refusal.h"
#include "../../rtc.h"
#include "../../syscall_internal.h"

/* The open flags OPEN does not carry, O_CREAT, O_EXCL and O_NOCTTY in x86's
 * numbering, and O_TRUNC, which it carries with FUSE_ATOMIC_O_TRUNC. */
#define FUSE_OPEN_PATH_FLAGS (FUSE_CREATE_NEW | 00400u)
#define FUSE_O_TRUNC         01000u

/* The bytes of records one READDIR or READDIRPLUS asks for, a page, as
 * Linux asks. */
#define FUSE_DIR_BUFFER 4096u

/* The positions a directory's open handle has given the VFS, and the
 * records of its last read that the VFS has yet to take. */
struct fuse_dir {
    uint64_t *offsets; /* the daemon's offset of each cursor less one */
    uint32_t count, cap;
    char *buf;            /* the records of the last read */
    uint32_t len;         /* the bytes of whole, valid records in `buf` */
    uint32_t next;        /* where the next record to give begins */
    uint64_t next_offset; /* the daemon's offset of that record */
    int bad;              /* a malformed record follows the `len` bytes */
    /* What gives back the lookups of READDIRPLUS's entries that get no node,
     * one for each entry a read may bring (`forgets_make`). The lock of the
     * open description keeps a second read out meanwhile. */
    struct fuse_forget *forgets;
    uint32_t forget_count;
    int plus; /* the records are READDIRPLUS's */
};

uint32_t fuse_handle_flags(int flags)
{
    uint32_t bits = (uint32_t)flags & ~(FUSE_OPEN_PATH_FLAGS | FUSE_O_TRUNC);

    return (bits & FUSE_O_TMPFILE) == FUSE_O_TMPFILE ? bits & ~FUSE_O_TMPFILE : bits;
}

struct fuse_file *fuse_file_new(int release)
{
    struct fuse_file *f = kzalloc(sizeof(*f));

    if (f && release && !(f->release = fuse_request_ahead(sizeof(struct fuse_release_in)))) {
        kfree(f);
        return NULL;
    }
    return f;
}

void fuse_file_free(struct fuse_file *f)
{
    if (f) {
        fuse_request_drop(f->release);
        kfree(f);
    }
}

/** The handle CREATE opened on `n` for this open with `flags`, which is the
 * caller's from here, or NULL. Only the thread whose open made the file
 * takes it, so that no other open gets a handle with that one's flags; a
 * handle the thread's own failed open left behind is released. */
static struct fuse_file *made_take(struct fuse_node *n, int flags)
{
    struct fuse_file *f = n->made;

    if (!f || !fuse_making(n)) {
        return NULL;
    }
    if (f->flags != fuse_handle_flags(flags)) {
        fuse_made_drop(n);
        return NULL;
    }
    n->made = NULL;
    n->made_by = 0;
    return f;
}

/**
 * Send OPEN or OPENDIR of `n` for an open with `flags`, and put the handle
 * the daemon gave in `f`. A daemon that answers ENOSYS needs no handle for
 * any file, or any directory, of the mount: the open succeeds with handle 0
 * and no release, and the request is not sent again, as Linux's
 * `fuse_file_open` treats it and libfuse's FUSE_CAP_NO_OPEN daemons expect.
 *
 * A daemon that took FUSE_ATOMIC_O_TRUNC cuts the file itself at an OPEN
 * with O_TRUNC, so the file is empty here from then on, and the open's
 * truncation that follows sends no SETATTR (`fuse_truncate`). With the
 * writeback cache the cut drops the node's dirty pages and keeps write-backs
 * out until it has, as `fuse_set_attrs` does for a truncation. No signal but
 * SIGKILL ends the OPEN of a file that this open has just made with MKNOD
 * (`fuse_making`). 0 or a negative errno. May sleep.
 */
static int open_send(struct fuse_file *f, struct fuse_node *n, int flags)
{
    struct fuse_fs *fs = n->fs;
    struct fuse_args args = {0};
    struct fuse_open_out out;
    uint32_t in[2] = {0, 0};
    int dir = n->type == FUSE_MODE_DIR;
    int cut = !dir && ((uint32_t)flags & FUSE_O_TRUNC) &&
              (fuse_conn_flags(fs->conn, 0) & FUSE_ATOMIC_O_TRUNC);
    int hold_off = cut && fuse_wb_on(n);
    int *none = dir ? &fs->no_opendir : &fs->no_open;
    int rc = -ENOSYS;

    in[0] = (uint32_t)flags & ~(FUSE_OPEN_PATH_FLAGS | (cut ? 0u : FUSE_O_TRUNC));
    k_memset(&out, 0, sizeof(out));
    if (hold_off) {
        fuse_wb_lock(n);
    }
    if (!*none) {
        args.in = in;
        args.len = sizeof(in);
        args.out = &out;
        args.min = sizeof(out);
        args.max = sizeof(out);
        args.wait = fuse_making(n) ? FUSE_WAIT_KILL : FUSE_WAIT_SIGNAL;
        rc = fuse_call(fs->conn, dir ? FUSE_OPENDIR : FUSE_OPEN, n->id, &args);
    }
    if (fuse_making(n)) {
        n->made_by = 0;
    }
    if (rc == -ENOSYS) {
        *none = 1;
        f->no_release = 1;
        fuse_request_drop(f->release);
        f->release = NULL;
        rc = 0;
    }
    f->node = n;
    f->fh = out.fh;
    f->flags = in[0] & ~FUSE_O_TRUNC;
    f->daemon_flags = f->no_release ? FUSE_OPEN_KEEP_CACHE : out.flags;
    f->backing_id = out.backing_id;
    f->cut = rc >= 0 && cut && !f->no_release;
    if (f->cut) {
        n->attr.size = 0;
        fuse_attr_changed(n);
        fuse_cache_cut(n, 0);
    }
    if (hold_off) {
        fuse_wb_unlock(n);
    }
    return rc < 0 ? rc : 0;
}

/**
 * Open a daemon handle (`open_send`), or take the one CREATE opened on the
 * node for this open (`made_take`).
 *
 * A regular file takes its I/O mode (`fuse_file_io_open`), as Linux's
 * `fuse_finish_open` does; an open that the mode refuses is -EIO, or -ENOMEM
 * for want of memory, by which it is made again, and its handle is released
 * without a wait. The memory of the handle's RELEASE comes before the OPEN
 * (`fuse_file_new`). With the writeback cache, the handle starts at the errors
 * an fsync has told, and one that may write joins the node's writers
 * (`fuse_wb_open`). Such a node has its attributes before that, since the size
 * is the kernel's from the first write on.
 */
int fuse_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct fuse_node *n = node ? node : mnt->root;
    struct fuse_file *f;
    int dir = n->type == FUSE_MODE_DIR, made;
    int rc = fuse_node_permission(n);

    if (rc == 0 && !n->attr_known && fuse_wb_on(n)) {
        rc = fuse_attr_update(n);
    }
    if (rc != 0) {
        return rc;
    }
    f = dir ? NULL : made_take(n, flags);
    made = f != NULL;
    if (!made) {
        f = fuse_file_new(dir ? !n->fs->no_opendir : !n->fs->no_open);
        if (!f) {
            return -ENOMEM;
        }
        rc = open_send(f, n, flags);
        if (rc != 0) {
            fuse_file_free(f);
            return rc;
        }
    }
    rc = dir ? 0 : fuse_file_io_open(f);
    if (rc != 0) {
        fuse_release_unheld(n->fs, n->id, f);
        return rc;
    }
    if (!dir) {
        fuse_wb_open(f);
    }
    if (!dir && !made && (f->cut || !(f->daemon_flags & FUSE_OPEN_KEEP_CACHE))) {
        fuse_cache_drop(n, 0, 0);
    }
    fuse_hold(mnt, n);
    *handle = f;
    return 0;
}

/** The end of a RELEASE or RELEASEDIR: put the hold on `node` that the
 * request kept, as Linux keeps the inode until the answer, so that no
 * FORGET of the node reaches the daemon before the RELEASE has ended. */
static void release_done(void *node)
{
    fuse_put(NULL, node);
}

/** Send the RELEASE or RELEASEDIR `op` of `f`, a handle of the node `id`, in
 * the request it has for that: 0, or a negative errno with none sent, for a
 * handle that needs none and after the connection's end. The end of the request
 * calls `done` with `argument`; for `done` NULL the daemon's answer is
 * refused. */
static int release_send(struct fuse_conn *fc, struct fuse_file *f, uint32_t op, uint64_t id,
                        void (*done)(void *argument), void *argument)
{
    struct fuse_args args = {0};
    struct fuse_release_in in;
    int rc;

    if (!f->release) {
        return -ENOENT;
    }
    k_memset(&in, 0, sizeof(in));
    in.fh = f->fh;
    in.flags = f->flags;
    args.in = &in;
    args.len = sizeof(in);
    args.ahead = f->release;
    rc = done ? fuse_send_background(fc, op, id, &args, done, argument)
              : fuse_send_as(fc, op, id, &args, 0);
    if (rc == 0) {
        f->release = NULL;
    }
    return rc;
}

/**
 * Release the handle `handle` with RELEASE, or RELEASEDIR for a directory,
 * sent in the background (`fuse_send_background`), as Linux's
 * `fuse_file_release` sends it, since the last reference to a file may go
 * in the daemon's own thread: its munmap reaps the mappings other processes
 * left (`vm_file_reap`), and a wait there for its own answer would never
 * end. The node's hold goes when the request ends (`release_done`), or at
 * once when none is sent. With the writeback cache the node is written
 * back first, as Linux's `fuse_release` writes the inode, for writes that
 * raced with the close's flush. The file's I/O mode goes next, and with it
 * the handle on a backing file.
 */
void fuse_release(struct vfs_mount *mnt, void *handle)
{
    struct fuse_file *f = handle;
    struct fuse_node *n = f->node;
    uint32_t op = n->type == FUSE_MODE_DIR ? FUSE_RELEASEDIR : FUSE_RELEASE;

    fuse_wb_release(f);
    fuse_file_io_release(f);
    if (release_send(n->fs->conn, f, op, n->id, release_done, n) != 0) {
        fuse_put(mnt, n);
    }
    fuse_dir_free(f);
    fuse_file_free(f);
}

void fuse_made_keep(struct fuse_node *n, struct fuse_file *f, int flags,
                    const struct fuse_open_out *out)
{
    fuse_made_drop(n);
    f->node = n;
    f->fh = out->fh;
    f->flags = fuse_handle_flags(flags);
    f->daemon_flags = out->flags;
    f->backing_id = out->backing_id;
    n->made = f;
    n->made_by = current_proc ? current_proc->serial : 0;
}

void fuse_made_drop(struct fuse_node *n)
{
    if (n->made) {
        fuse_release_unheld(n->fs, n->id, n->made);
        n->made = NULL;
    }
}

void fuse_release_unheld(struct fuse_fs *fs, uint64_t id, struct fuse_file *f)
{
    (void)release_send(fs->conn, f, FUSE_RELEASE, id, NULL, NULL);
    fuse_file_free(f);
}

/** Fill the part of a read or write request that names its open handle. */
static void io_input(struct fuse_io_in *in, const struct fuse_file *f, uint64_t offset,
                     uint32_t size)
{
    k_memset(in, 0, sizeof(*in));
    in->fh = f->fh;
    in->offset = offset;
    in->size = size;
    in->flags = f->flags;
}

/** Return the I/O record length for the negotiated wire version. */
static uint32_t io_input_size(struct fuse_conn *fc)
{
    return fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_IO_SIZE : sizeof(struct fuse_io_in);
}

/** Whether the file open as `f` moves its bytes past the cache: opened
 * with O_DIRECT, or answered FOPEN_DIRECT_IO by the daemon. */
static int direct(const struct fuse_file *f)
{
    return (f->flags & FUSE_O_DIRECT) || (f->daemon_flags & FUSE_OPEN_DIRECT);
}

/** Write back the dirty pages of the node of `f`, and wait for those on
 * their way, before a direct read or write moves its bytes past them: 0, or
 * the write-back's error (`fuse_wb_settle`), which ends the direct read or
 * write, as Linux's `kiocb_write_and_wait` does, since the daemon then has
 * older bytes. */
static int direct_settle(struct fuse_file *f)
{
    return fuse_wb_on(f->node) ? fuse_wb_settle(f) : 0;
}

/** Whether the file open as `f` reads and writes its backing file. */
static int passes(const struct fuse_file *f)
{
    return f->backing && !(f->daemon_flags & FUSE_OPEN_DIRECT);
}

/** Read through the cache of pages, straight from the daemon for a file
 * that moves its bytes past it, or from the backing file of a passthrough
 * file, as Linux's `fuse_file_read_iter`: FOPEN_DIRECT_IO before
 * passthrough, and passthrough before O_DIRECT. A node that is `stale` has no
 * bytes to give, those kept among them. */
int32_t fuse_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_file *f = handle;
    int user = user_span_ok((uintptr_t)buf, count);
    int rc;

    (void)mnt;
    if (f->node->stale) {
        return -EIO;
    }
    if (!count) {
        return 0;
    }
    if (passes(f)) {
        return fuse_backing_read(f, buf, count, offset);
    }
    if (direct(f) || f->node->type != FUSE_MODE_REG) {
        rc = direct_settle(f);
        return rc ? rc : fuse_direct_read(f, buf, count, offset, user);
    }
    return fuse_cache_read(f, buf, count, offset, user);
}

/* The bytes of a user's that a WRITE takes with no heap at all. */
#define WRITE_SMALL 256u

/** Copy the `*size` bytes at the user address `buf` into a buffer of the
 * heap, or the first WRITE_SMALL of them into `small` when the heap has no
 * room, with the lock of `fc` let go: the buffer, with `*size` the bytes in it,
 * or NULL for a fault at the first. */
static char *write_copy(struct fuse_conn *fc, const void *buf, uint32_t *size, char *small)
{
    int depth = fuse_conn_pause(fc);
    struct call_marks was;
    char *copy;

    call_marks_keep(&was);
    copy = kmalloc(*size);
    if (!copy) { /* the call goes on, refused nothing */
        call_marks_put(&was);
        copy = small;
        *size = *size < WRITE_SMALL ? *size : WRITE_SMALL;
    }
    *size -= (uint32_t)copy_from_user_left(copy, (const void __user *)buf, *size);
    if (!*size) {
        kfree(copy != small ? copy : NULL);
        copy = NULL;
    }
    fuse_conn_resume(fc, depth);
    return copy;
}

/** One WRITE of `*sent` bytes, no more than the daemon's max_write, for
 * `fuse_write_through`: the bytes the daemon took or a negative errno, with the
 * bytes that it was sent in `*sent`, fewer when the heap had no room for a
 * user's or a later one was not there. One of a page or less needs no memory
 * (`spare`). */
static int write_one(struct fuse_file *f, const void *buf, uint32_t *sent, uint64_t offset)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_io_in in;
    struct fuse_args args = {0};
    char *copy = NULL, small[WRITE_SMALL];
    uint32_t out[2], size;
    int rc;

    if (user_span_ok((uintptr_t)buf, *sent)) {
        copy = write_copy(fc, buf, sent, small);
        if (!copy) {
            return -EFAULT;
        }
        buf = copy;
    }
    size = *sent;
    io_input(&in, f, offset, size);
    args.in = &in;
    args.len = io_input_size(fc);
    args.data = buf;
    args.data_len = size;
    args.out = out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    args.spare = 1;
    rc = fuse_call(fc, FUSE_WRITE, n->id, &args);
    if (rc >= 0) {
        rc = out[0] && out[0] <= size ? (int)out[0] : -EIO;
    }
    if (rc > 0 && n->type == FUSE_MODE_REG) {
        if (direct(f)) {
            fuse_cache_drop(n, offset, offset + (uint32_t)rc);
        } else {
            fuse_cache_written(n, buf, (uint32_t)rc, offset);
        }
        if (offset + (uint32_t)rc > n->attr.size) {
            n->attr.size = offset + (uint32_t)rc;
        }
        fuse_attr_changed(n);
    }
    kfree(copy != small ? copy : NULL);
    return rc;
}

int32_t fuse_write_through(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_conn *fc = f->node->fs->conn;
    uint32_t done = 0, limit = fuse_conn_max_write(fc), most = limit, size;
    struct call_marks was;
    int rc;

    while (done < count) {
        size = count - done;
        if (size > most) {
            size = most;
        }
        call_marks_keep(&was);
        rc = write_one(f, (const char *)buf + done, &size, offset + done);
        if (rc == -ENOMEM && size > FUSE_SPARE_DATA) {
            call_marks_put(&was);
            most = FUSE_SPARE_DATA;
            continue;
        }
        most = limit;
        if (rc < 0) {
            return done ? (int32_t)done : rc;
        }
        done += (uint32_t)rc;
        if ((uint32_t)rc < size) {
            break;
        }
    }
    return (int32_t)done;
}

/** Write through the backing file of a passthrough file, into the pages of
 * the writeback cache, or to the daemon, as Linux's `fuse_file_write_iter`
 * chooses. */
int32_t fuse_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset)
{
    struct fuse_file *f = handle;
    struct kernel_iovec one;
    int rc;

    (void)mnt;
    if (f->node->stale) {
        return -EIO;
    }
    if (passes(f)) {
        one.iov_base = (uintptr_t)buf;
        one.iov_len = count;
        return count ? fuse_backing_write(f, &one, 1, &offset, 0) : 0;
    }
    if (fuse_wb_on(f->node)) {
        if (!direct(f)) {
            return fuse_wb_write(f, buf, count, offset);
        }
        rc = direct_settle(f);
        if (rc != 0) {
            return rc;
        }
    }
    return fuse_write_through(f, buf, count, offset);
}

int32_t fuse_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov, int count,
                    uint64_t *end)
{
    struct fuse_file *f = handle;

    (void)mnt;
    if (f->node->stale) {
        return -EIO;
    }
    if (!passes(f)) {
        return -EOPNOTSUPP;
    }
    return count ? fuse_backing_write(f, iov, count, end, 1) : 0;
}

int fuse_open_cut(void *handle)
{
    return ((struct fuse_file *)handle)->cut;
}

int fuse_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct fuse_file *f = handle;
    struct vfs_stat st;
    int64_t sec, nsec;
    int what = VFS_SET_SIZE;

    (void)mnt;
    if (f->cut) {
        f->cut = 0;
        return 0;
    }
    st.size = size;
    if (stamp_times) {
        rtc_realtime(&sec, &nsec);
        st.mtime_sec = st.ctime_sec = sec;
        st.mtime_nsec = st.ctime_nsec = nsec;
        what |= VFS_SET_MTIME | VFS_SET_CTIME;
    }
    return fuse_set_attrs(f->node, f, what, &st);
}

/** The close-time flush: with the writeback cache, the node's dirty pages
 * and times written back and an error of any write-back since the last
 * report answered, before FLUSH, which FOPEN_NOFLUSH then does not stop,
 * as Linux's `fuse_flush`. The times' failure is a write-back's. The close of a
 * file that is `stale` is -EIO and sends nothing, its dirty pages lost. FLUSH
 * asks for no memory (`spare`), since the descriptor has gone by now and the
 * close cannot run again, where Linux's `__fuse_simple_request` has its
 * allocation never fail. */
int fuse_flush(struct vfs_mount *mnt, void *handle, const void *owner)
{
    struct fuse_file *f = handle;
    struct fuse_node *n = f->node;
    struct fuse_args args = {0};
    uint64_t in[3] = {0, 0, 0};
    int rc;

    (void)mnt;
    (void)owner;
    if (n->type == FUSE_MODE_DIR) {
        return 0;
    }
    if (n->stale) {
        (void)fuse_wb_settle(f);
        return -EIO;
    }
    if (fuse_wb_on(n)) {
        (void)fuse_writeback(n, f, 1); /* a failure is recorded for the report */
        rc = fuse_wb_report(n);
        if (rc != 0) {
            return rc;
        }
    } else if (f->daemon_flags & FUSE_OPEN_NOFLUSH) {
        return 0;
    }
    if (n->fs->no_flush) {
        return 0;
    }
    in[0] = f->fh;
    args.in = in;
    args.len = sizeof(in);
    args.spare = 1;
    rc = fuse_call(f->node->fs->conn, FUSE_FLUSH, f->node->id, &args);
    if (rc == -ENOSYS) {
        f->node->fs->no_flush = 1;
        rc = 0;
    }
    return rc;
}

/** Send FSYNC or FSYNCDIR, with the data-only bit for fdatasync, after what
 * the kernel wrote of the file itself: with the writeback cache its dirty pages
 * and times, whose failure since this handle last asked is the answer
 * (`fuse_wb_sync`), as in Linux's `fuse_fsync`, and through passthrough the
 * bytes in the backing file, since a daemon may leave FSYNC out, or answer it
 * with nothing done, for writes it never saw. Linux syncs that file for a write
 * with O_SYNC, O_DSYNC or their flags of pwritev2(2), which come here too, and
 * leaves fsync(2) to the daemon. That of a node that is `stale` is -EIO. */
static int sync_handle(struct fuse_file *f, uint32_t datasync)
{
    struct fuse_args args = {0};
    struct {
        uint64_t fh;
        uint32_t flags, padding;
    } in;
    int dir = f->node->type == FUSE_MODE_DIR;
    int *none = dir ? &f->node->fs->no_fsyncdir : &f->node->fs->no_fsync;
    int rc = 0;

    if (!dir && fuse_wb_on(f->node)) {
        rc = fuse_wb_sync(f);
    }
    if (f->node->stale) {
        return -EIO;
    }
    if (rc == 0 && f->backing) {
        rc = fuse_backing_sync(f, (int)datasync);
    }
    if (rc != 0 || *none) {
        return rc;
    }
    in.fh = f->fh;
    in.flags = datasync;
    in.padding = 0;
    args.in = &in;
    args.len = sizeof(in);
    rc = fuse_call(f->node->fs->conn, dir ? FUSE_FSYNCDIR : FUSE_FSYNC, f->node->id, &args);
    if (rc == -ENOSYS) {
        *none = 1;
        rc = 0;
    }
    return rc;
}

int fuse_fsync(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    return sync_handle(handle, 0);
}

int fuse_fdatasync(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    return sync_handle(handle, 1);
}

/** Send the daemon the dirty pages that have bytes of [from, end), in WRITEs
 * with no FSYNC after them, as Linux's sync_file_range has `fuse_writepages`
 * do, and wait for the answers. No page is dirty without the writeback cache,
 * and the bytes of a passthrough file are its backing file's to write. */
int fuse_write_range(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end)
{
    struct fuse_file *f = handle;
    uint64_t first = from / FUSE_PAGE, last = (end - 1u) / FUSE_PAGE;

    (void)mnt;
    if (f->backing) {
        return fuse_backing_write_data(f, from, end);
    }
    if (from >= end || first > FUSE_LAST_PAGE || !fuse_wb_on(f->node)) {
        return 0;
    }
    return fuse_writeback_range(f->node, f, (uint32_t)first,
                                last < FUSE_LAST_PAGE ? (uint32_t)last : FUSE_LAST_PAGE);
}

/** Whether the file open as `handle` may be mapped, as Linux's
 * `fuse_file_mmap` judges: a passthrough file maps its backing file
 * (`fuse_map_backing`), any other file of a node in passthrough is
 * -ENODEV, and a shared mapping of a file opened for direct I/O, or one
 * that may be written, is -ENODEV too. */
int fuse_map(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot)
{
    const struct fuse_file *f = handle;

    (void)mnt;
    if (f->backing) {
        return 0;
    }
    if (f->node->backing ||
        (shared && ((f->daemon_flags & FUSE_OPEN_DIRECT) || (prot & VM_PROT_WRITE)))) {
        return -ENODEV;
    }
    return 0;
}

void *fuse_handle_node(void *handle)
{
    struct fuse_file *f = handle;

    return f->node;
}

/* fallocate(2)'s modes FALLOCATE carries, as Linux's FUSE takes them. */
#define FUSE_FALLOC_KEEP_SIZE  0x01u
#define FUSE_FALLOC_PUNCH_HOLE 0x02u
#define FUSE_FALLOC_ZERO_RANGE 0x10u

int fuse_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                   uint64_t len)
{
    struct fuse_file *f = handle;
    struct fuse_node *n = f->node;
    struct fuse_fallocate_in in;
    struct fuse_args args = {0};
    int rc = fuse_node_permission(n);

    (void)mnt;
    if (rc != 0) {
        return rc;
    }
    if (n->fs->no_fallocate ||
        (mode & ~(FUSE_FALLOC_KEEP_SIZE | FUSE_FALLOC_PUNCH_HOLE | FUSE_FALLOC_ZERO_RANGE))) {
        return -EOPNOTSUPP;
    }
    rc = direct_settle(f);
    if (rc != 0) {
        return rc;
    }
    k_memset(&in, 0, sizeof(in));
    in.fh = f->fh;
    in.offset = offset;
    in.length = len;
    in.mode = mode;
    args.in = &in;
    args.len = sizeof(in);
    rc = fuse_call(n->fs->conn, FUSE_FALLOCATE, n->id, &args);
    fuse_attr_changed(n); /* after it, for a GETATTR the daemon took before */
    if (rc == -ENOSYS) {
        n->fs->no_fallocate = 1;
        return -EOPNOTSUPP;
    }
    if (rc < 0) {
        return rc;
    }
    if (mode & (FUSE_FALLOC_PUNCH_HOLE | FUSE_FALLOC_ZERO_RANGE)) {
        fuse_cache_drop(n, offset, offset + len);
    }
    if (!(mode & FUSE_FALLOC_KEEP_SIZE) && offset + len > n->attr.size) {
        n->attr.size = offset + len;
    }
    return 0;
}

void fuse_dir_free(struct fuse_file *f)
{
    struct fuse_forget *forget;

    if (f->dir) {
        while ((forget = f->dir->forgets) != NULL) {
            f->dir->forgets = forget->next;
            kfree(forget);
        }
        kfree(f->dir->offsets);
        kfree(f->dir->buf);
        kfree(f->dir);
    }
}

/**
 * Save the daemon's opaque cursor `offset`, met after the VFS index `*cursor`,
 * and return its own 32-bit VFS index there. A cookie given before at the
 * same place, as a second read from the start meets them, or among the last
 * few given keeps its index; any other is appended, so that a long directory
 * costs no search of every position before.
 */
static int dir_position(struct fuse_file *f, uint64_t offset, uint32_t *cursor)
{
    struct fuse_dir *dir = f->dir;
    uint64_t *offsets;
    uint32_t i, cap;

    if (*cursor < dir->count && dir->offsets[*cursor] == offset) {
        ++*cursor;
        return 0;
    }
    for (i = dir->count; i > 0 && i + 16u > dir->count; i--) {
        if (dir->offsets[i - 1] == offset) {
            *cursor = i;
            return 0;
        }
    }
    if (dir->count == dir->cap) {
        if (dir->cap >= 0x10000000u) {
            return -EOVERFLOW;
        }
        cap = dir->cap ? 2 * dir->cap : 32u;
        offsets = kmalloc(cap * sizeof(*offsets));
        if (!offsets) {
            return -ENOMEM;
        }
        if (dir->count) {
            k_memcpy(offsets, dir->offsets, dir->count * sizeof(*offsets));
        }
        kfree(dir->offsets);
        dir->offsets = offsets;
        dir->cap = cap;
    }
    dir->offsets[dir->count++] = offset;
    *cursor = dir->count;
    return 0;
}

/** The bytes before a record's dirent: READDIRPLUS's entry, or none. */
static uint32_t record_head(int plus)
{
    return plus ? (uint32_t)sizeof(struct fuse_entry_out) : 0u;
}

/**
 * Check the record at `at` of the `bytes` read from the directory offset
 * `offset`, as Linux's `parse_dirfile` does, and with the dirent `*de` it
 * holds return its length; 0 for a record cut off at the end of the
 * buffer, which a later read gives whole; -EIO for a malformed one.
 */
static int dir_record(const char *buf, uint32_t at, uint32_t bytes, uint64_t offset, int plus,
                      struct fuse_dirent *de)
{
    uint32_t head = record_head(plus) + (uint32_t)sizeof(*de), i, len;
    const char *name;

    if (bytes - at < head) {
        return 0;
    }
    k_memcpy(de, buf + at + record_head(plus), sizeof(*de));
    if (!de->namelen || de->namelen > VFS_NAME_MAX || !de->offset || de->offset == offset ||
        de->type > 15u) {
        return -EIO;
    }
    len = (head + de->namelen + 7u) & ~7u;
    if (len > bytes - at) {
        return 0;
    }
    name = buf + at + head;
    for (i = 0; i < de->namelen; i++) {
        if (!name[i] || name[i] == '/') {
            return -EIO;
        }
    }
    return (int)len;
}

/** Whether a record's name is "." or "..". */
static int dot_record(const char *name, uint32_t len)
{
    return name[0] == '.' && (len == 1 || (len == 2 && name[1] == '.'));
}

/* The most entries one READDIRPLUS brings: each is an entry, a dirent and a
 * name of one byte at least, and ends on eight bytes. */
#define FUSE_DIR_ENTRIES \
    (FUSE_DIR_BUFFER /   \
     ((sizeof(struct fuse_entry_out) + sizeof(struct fuse_dirent) + 1u + 7u) & ~(size_t)7u))

/** Have a FORGET ready for each entry the next READDIRPLUS may bring, so that
 * one which gets no node for want of memory gives its lookup back, as Linux
 * forces that request's memory (`fuse_force_forget`): 0 or -ENOMEM. */
static int forgets_make(struct fuse_dir *dir)
{
    struct fuse_forget *f;

    while (dir->forget_count < FUSE_DIR_ENTRIES) {
        f = kzalloc(sizeof(*f));
        if (!f) {
            return -ENOMEM;
        }
        f->next = dir->forgets;
        dir->forgets = f;
        dir->forget_count++;
    }
    return 0;
}

/** `fuse_take_entry` of an entry of READDIRPLUS in the directory open as `f`,
 * with what `room` lacks from the heap, and its FORGET, when the heap has none,
 * from those kept for that (`forgets_make`). */
static int plus_take(struct fuse_file *f, const char *name, const struct fuse_entry_out *entry,
                     uint64_t version, struct fuse_room *room, void **child)
{
    struct fuse_dir *dir = f->dir;

    if (fuse_room_make(room) != 0 && !room->forget) {
        room->forget = dir->forgets;
        dir->forgets = room->forget->next;
        dir->forget_count--;
    }
    return fuse_take_entry(f->node, name, entry, version, room, child);
}

/**
 * Take each entry of READDIRPLUS's records into the node's cache of names,
 * with a lookup reference each, as Linux's `fuse_direntplus_link` does: a
 * node of 0, "." and ".." take none. An entry with no memory for its node is
 * left out of the cache, and its lookup goes back. A request sent at attribute
 * count `version` and name count `epoch` gave them.
 */
static void plus_entries(struct vfs_mount *mnt, struct fuse_file *f, uint64_t version,
                         uint32_t epoch)
{
    struct fuse_dir *dir = f->dir;
    struct fuse_room room = {NULL, NULL};
    struct fuse_entry_out entry;
    struct fuse_dirent de;
    char name[VFS_NAME_MAX + 1];
    uint32_t at = 0;
    uint64_t offset = dir->next_offset;
    void *child;
    int len;

    while (at < dir->len) {
        len = dir_record(dir->buf, at, dir->len, offset, 1, &de);
        if (len <= 0) {
            break;
        }
        k_memcpy(&entry, dir->buf + at, sizeof(entry));
        k_memcpy(name, dir->buf + at + record_head(1) + sizeof(de), de.namelen);
        name[de.namelen] = '\0';
        if (entry.nodeid && !dot_record(name, de.namelen) &&
            plus_take(f, name, &entry, version, &room, &child) == 0) {
            fuse_name_keep(f->node, name, child,
                           fuse_expiry(entry.entry_valid, entry.entry_valid_nsec), epoch);
            fuse_put(mnt, child);
        }
        offset = de.offset;
        at += (uint32_t)len;
    }
    fuse_room_free(&room);
}

/**
 * Read the records at the daemon's `offset` of the directory open as `f`,
 * a page of them, with READDIRPLUS when the daemon took it and, under
 * FUSE_READDIRPLUS_AUTO, at the start or after a lookup missed in the
 * directory, as Linux's `fuse_use_readdirplus` chooses: 1 with records to
 * give, 0 at the end, or a negative errno.
 */
static int dir_fill(struct vfs_mount *mnt, struct fuse_file *f, uint64_t offset)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_dir *dir = f->dir;
    uint32_t flags = fuse_conn_flags(fc, 0), at = 0, epoch;
    uint64_t version, from = offset;
    struct fuse_args args = {0};
    struct fuse_io_in in;
    struct fuse_dirent de;
    int plus = (flags & FUSE_DO_READDIRPLUS) &&
               (!(flags & FUSE_READDIRPLUS_AUTO) || offset == 0 || n->advise_plus);
    int rc, locked, len;

    if (!dir->buf && !(dir->buf = kmalloc(FUSE_DIR_BUFFER))) {
        return -ENOMEM;
    }
    if (plus && forgets_make(dir) != 0) {
        return -ENOMEM;
    }
    if (plus) {
        n->advise_plus = 0;
    }
    dir->len = 0;
    dir->bad = 0;
    locked = fuse_dir_lock(n);
    if (locked < 0) {
        return locked;
    }
    epoch = n->fs->names_epoch;
    version = n->fs->attr_version;
    io_input(&in, f, offset, FUSE_DIR_BUFFER);
    args.in = &in;
    args.len = io_input_size(fc);
    args.out = dir->buf;
    args.max = FUSE_DIR_BUFFER;
    rc = fuse_call(fc, plus ? FUSE_READDIRPLUS : FUSE_READDIR, n->id, &args);
    fuse_dir_unlock(n, locked);
    if (rc <= 0) {
        return rc;
    }
    while (at < (uint32_t)rc) {
        len = dir_record(dir->buf, at, (uint32_t)rc, from, plus, &de);
        if (len <= 0) {
            dir->bad = len < 0;
            break;
        }
        from = de.offset;
        at += (uint32_t)len;
    }
    dir->len = at;
    dir->next = 0;
    dir->next_offset = offset;
    dir->plus = plus;
    if (plus) {
        plus_entries(mnt, f, version, epoch);
    }
    return at ? 1 : dir->bad ? -EIO : 0;
}

/** Give the VFS the entry at `*cursor`: from the records of the last read
 * while the VFS reads on from where they left it, or from a new read. */
int fuse_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct fuse_file *f = handle;
    struct fuse_dir *dir = f->dir;
    struct fuse_dirent de;
    uint64_t offset = 0;
    int rc, len;

    if (f->node->stale || f->node->removed) {
        return f->node->stale ? -EIO : -ENOENT;
    }
    if (!dir) {
        dir = kzalloc(sizeof(*dir));
        if (!dir) {
            return -ENOMEM;
        }
        f->dir = dir;
    }
    if (*cursor) {
        if (*cursor > dir->count) {
            return -EINVAL;
        }
        offset = dir->offsets[*cursor - 1];
    }
    if (!dir->buf || dir->next_offset != offset || dir->next >= dir->len) {
        if (dir->buf && dir->next_offset == offset && dir->next >= dir->len && dir->bad) {
            return -EIO;
        }
        rc = dir_fill(mnt, f, offset);
        if (rc <= 0) {
            return rc;
        }
    }
    len = dir_record(dir->buf, dir->next, dir->len, offset, dir->plus, &de);
    if (len <= 0) {
        return -EIO;
    }
    rc = dir_position(f, de.offset, cursor);
    if (rc != 0) {
        return rc;
    }
    k_memcpy(ent->name, dir->buf + dir->next + record_head(dir->plus) + sizeof(de), de.namelen);
    ent->name[de.namelen] = '\0';
    ent->type = (int)de.type;
    ent->ino = de.ino;
    ent->is_dir = ent->type == VFS_DT_DIR;
    dir->next += (uint32_t)len;
    dir->next_offset = de.offset;
    return 1;
}
