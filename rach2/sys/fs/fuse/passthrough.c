/* FUSE passthrough: files whose reads and writes go straight to a backing
 * file the daemon registered, as Linux's fs/fuse/passthrough.c. */

#include "device.h"
#include "fusefs.h"

#include "../ext2.h"
#include "../fd.h"
#include "../name.h"
#include "../overlay/overlay.h"
#include "../../block/loop.h"
#include "../../io/inotify.h"
#include "../../lib/kerrno.h"
#include "../../lib/refcount.h"
#include "../../mm/filemap.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../syscall_internal.h"

/* The largest identity before the next wraps to 1, as Linux's
 * `idr_alloc_cyclic` gives them. */
#define FUSE_BACKING_ID_MOST 0x7fffffff

/* A file the daemon registered with FUSE_DEV_IOC_BACKING_OPEN. */
struct fuse_backing {
    struct fuse_backing *next; /* the table's, while registered */
    int32_t id;
    /* One for the table while registered, and one for each file and node
     * that passes through to it. */
    volatile unsigned int refs;
    struct open_file *ofd; /* the daemon's description, held */
};

/* A connection's backing files (`fuse_conn_backing`), by identity, under the
 * connection's lock, as the uses of one that a node counts are. No call of
 * the backing file's own file system runs under that lock. */
struct fuse_backing_table {
    struct fuse_backing *first;
    int32_t last; /* the identity given last */
};

/** Give up one reference to `b`; the last gives back its description,
 * which may sleep, with the lock of `fc`, NULL for none, let go. */
static void backing_put(struct fuse_conn *fc, struct fuse_backing *b)
{
    int depth;

    if (ref_put(&b->refs)) {
        depth = fc ? fuse_conn_pause(fc) : 0;
        fd_ofd_unref(b->ofd);
        kfree(b);
        if (fc) {
            fuse_conn_resume(fc, depth);
        }
    }
}

/** The backing file `id` of `fc` with a reference taken, or NULL. */
static struct fuse_backing *backing_get(struct fuse_conn *fc, int32_t id)
{
    struct fuse_backing_table *t = *fuse_conn_backing(fc);
    struct fuse_backing *b;

    for (b = t ? t->first : NULL; b && b->id != id; b = b->next) {
    }
    if (b) {
        ref_get(&b->refs);
    }
    return b;
}

/** Whether `fc` takes backing files from this caller: a connection with
 * passthrough, and CAP_SYS_ADMIN in the first user namespace, as Linux asks
 * until the files show in lsof. 0 or -EPERM. */
static int backing_allowed(struct fuse_conn *fc)
{
    return fuse_conn_stack_depth(fc) && current_proc && proc_privileged(current_proc) ? 0 : -EPERM;
}

uint32_t fuse_stack_depth(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    uint32_t depth = 0, d;
    unsigned i;

    if (fuse_mount_is(base)) {
        return fuse_conn_stack_depth(((const struct fuse_fs *)base->priv)->conn);
    }
    if (base->type == &vfs_overlay_type) {
        const struct ovl_fs *fs = base->priv;

        for (i = 0; i < fs->layers; i++) {
            if (fs->layer[i].mnt && (d = fuse_stack_depth(fs->layer[i].mnt)) > depth) {
                depth = d;
            }
        }
        return depth + 1;
    }
    return 0;
}

/** Give `b` the next free identity of `t` after the last, wrapping to 1, as
 * Linux's `idr_alloc_cyclic` does, and put it in the table. 0, or -ENOSPC
 * when every identity is taken. */
static int backing_insert(struct fuse_backing_table *t, struct fuse_backing *b)
{
    int32_t id = t->last;
    uint32_t tries;

    for (tries = 0; tries < (uint32_t)FUSE_BACKING_ID_MOST; tries++) {
        struct fuse_backing *o;

        id = id >= FUSE_BACKING_ID_MOST ? 1 : id + 1;
        for (o = t->first; o && o->id != id; o = o->next) {
        }
        if (!o) {
            b->id = id;
            b->next = t->first;
            t->first = b;
            t->last = id;
            return 0;
        }
    }
    return -ENOSPC;
}

/** Put `b` in the table of `fc`, made here for its first: its identity, or
 * a negative errno with `b` in no table. */
static int backing_register(struct fuse_conn *fc, struct fuse_backing *b)
{
    void **slot = fuse_conn_backing(fc);
    int rc;

    fuse_conn_enter(fc);
    if (!*slot) {
        *slot = kzalloc(sizeof(struct fuse_backing_table));
    }
    rc = *slot ? backing_insert(*slot, b) : -ENOMEM;
    if (rc == 0) {
        rc = b->id;
    }
    fuse_conn_leave(fc);
    return rc;
}

/** The attributes of the file open as `e` into `*st`: 0 or an errno. */
static int backing_stat(const fd_entry_t *e, struct vfs_stat *st)
{
    return vfs_getattr(e->ofd->vmnt, e->ofd->vnode, st);
}

int fuse_backing_open(struct fuse_conn *fc, const struct fuse_backing_map *map)
{
    struct fuse_backing *b;
    struct vfs_stat st;
    fd_entry_t *e;
    int rc = backing_allowed(fc);

    if (rc != 0) {
        return rc;
    }
    if (map->flags || map->padding) {
        return -EINVAL;
    }
    e = map->fd >= 0 ? fd_get(current_proc->fds, map->fd) : NULL;
    if (!e) {
        return -EBADF;
    }
    if (!e->ofd || !e->ofd->vmnt || !e->ofd->vnode || backing_stat(e, &st) != 0) {
        return -EINVAL;
    }
    if ((st.mode & FUSE_MODE_TYPE) != FUSE_MODE_REG) {
        return (st.mode & FUSE_MODE_TYPE) == FUSE_MODE_DIR ? -EISDIR : -EINVAL;
    }
    if (fuse_stack_depth(e->ofd->vmnt) >= fuse_conn_stack_depth(fc)) {
        return -ELOOP;
    }
    b = kzalloc(sizeof(*b));
    if (!b) {
        return -ENOMEM;
    }
    b->refs = 1;
    b->ofd = e->ofd;
    fd_ofd_ref(b->ofd);
    rc = backing_register(fc, b);
    if (rc < 0) {
        backing_put(NULL, b);
    }
    return rc;
}

int fuse_backing_close(struct fuse_conn *fc, int32_t id)
{
    struct fuse_backing_table *t;
    struct fuse_backing **at, *b = NULL;
    int rc = backing_allowed(fc);

    if (rc != 0) {
        return rc;
    }
    if (id <= 0) {
        return -EINVAL;
    }
    fuse_conn_enter(fc);
    t = *fuse_conn_backing(fc);
    for (at = t ? &t->first : NULL; at && *at && (*at)->id != id; at = &(*at)->next) {
    }
    if (at && (b = *at) != NULL) {
        *at = b->next;
        b->next = NULL;
    }
    fuse_conn_leave(fc);
    if (!b) {
        return -ENOENT;
    }
    backing_put(NULL, b);
    return 0;
}

void fuse_backing_table_free(void *table)
{
    struct fuse_backing_table *t = table;

    while (t && t->first) {
        struct fuse_backing *b = t->first;

        t->first = b->next;
        backing_put(NULL, b);
    }
    kfree(t);
}

/** Count one open of `n` through `b` less, the last of which takes the node
 * out of passthrough, and give that open's reference back. */
static void backing_leave(struct fuse_node *n, struct fuse_backing *b)
{
    if (--n->backing_opens == 0) {
        n->backing = NULL;
        backing_put(n->fs->conn, b);
    }
    backing_put(n->fs->conn, b);
}

/** Whether the file open as `ofd` has the attribute `flag` of chattr(1),
 * VFS_FL_IMMUTABLE or VFS_FL_APPEND, on a type that knows such flags. */
static int backing_flagged(const struct open_file *ofd, uint32_t flag)
{
    struct vfs_stat st;

    return vfs_getattr(ofd->vmnt, ofd->vnode, &st) == 0 && st.flags_known && (st.flags & flag) != 0;
}

/** Open the file of `ofd` with `flags` for a passthrough file, as Linux's
 * `backing_file_open`: 0 with the handle in `*handle`, or the open's error.
 * The caller's open was judged by the attributes the daemon gives, so an open
 * for writing of a file that is immutable, or of an append-only one without
 * O_APPEND, is -EPERM here. */
static int backing_file_open(const struct open_file *ofd, uint32_t flags, void **handle)
{
    if ((flags & FUSE_O_ACCMODE) &&
        (backing_flagged(ofd, VFS_FL_IMMUTABLE) ||
         (!(flags & OFD_APPEND) && backing_flagged(ofd, VFS_FL_APPEND)))) {
        return -EPERM;
    }
    return vfs_open_node(ofd->vmnt, ofd->vnode, (int)flags, handle);
}

/**
 * Open the file of `ofd` for `f`, with the handle in its `backing_handle`. One
 * to write gets a description of its own, `writer`, which has that handle and
 * counts among the writers of the file and of its mount, as Linux's backing
 * file does by `file_get_write_access`: until `fuse_file_io_release`, or as
 * long as a mapping holds it (`fuse_map_backing`). 0; -ETXTBSY for a file that
 * a program runs from; -EROFS through a mount that is read-only or becomes so;
 * -ENOMEM; or the error of `backing_file_open`.
 */
static int backing_open(struct fuse_file *f, const struct open_file *ofd)
{
    struct open_file *writer;
    struct vfs_ref ref;
    int rc;

    if (!(f->flags & FUSE_O_ACCMODE)) {
        return backing_file_open(ofd, f->flags, &f->backing_handle);
    }
    writer = fd_ofd_new();
    if (!writer) {
        return -ENOMEM;
    }
    ref.mnt = ofd->vmnt;
    ref.node = ofd->vnode;
    rc = fd_ofd_access(writer, &ref, 1);
    if (rc == 0) {
        rc = backing_file_open(ofd, f->flags, &writer->fhandle);
    }
    if (rc != 0) {
        fd_ofd_unref(writer);
        return rc;
    }
    vfs_ref_hold(&ref);
    vfs_desc_open(ref.mnt);
    writer->vmnt = ref.mnt;
    writer->vnode = ref.node;
    writer->ino = ofd->ino;
    writer->name = vfs_name_ref(ofd->name);
    vfs_wb_err_sample(ref.mnt, &writer->wb_seen, &writer->sb_seen);
    writer->ino_seen = vfs_ino_err_sample(ref.mnt, ofd->ino);
    f->writer = writer;
    f->backing_handle = writer->fhandle;
    return 0;
}

/** Pass the file `f` through to the backing file `f->backing_id` names, as
 * Linux's `fuse_file_passthrough_open`: one backing file for every open of
 * the node, and no open of it through the cache. The node is in passthrough
 * before the backing file is opened, with the connection's lock let go, so
 * that no other open settles another mode meanwhile. 0, or a negative errno
 * with nothing taken. */
static int passthrough_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_backing *b;
    uint32_t unused;
    int rc, depth;

    if (f->backing_id <= 0) {
        return -EINVAL;
    }
    b = backing_get(fc, f->backing_id);
    if (!b) {
        return -ENOENT;
    }
    if ((n->backing && n->backing != b) || n->cached_opens) {
        backing_put(fc, b);
        return -EBUSY;
    }
    if (!n->backing) {
        n->backing = b;
        ref_get(&b->refs);
    }
    n->backing_opens++;
    depth = fuse_conn_pause(fc);
    vfs_wb_err_sample(b->ofd->vmnt, &f->backing_seen, &unused);
    f->backing_own_seen = vfs_ino_err_sample(b->ofd->vmnt, b->ofd->ino);
    rc = backing_open(f, b->ofd);
    fuse_conn_resume(fc, depth);
    if (rc != 0) {
        backing_leave(n, b);
        return rc;
    }
    f->backing = b;
    return 0;
}

int fuse_file_io_open(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    int pass = (f->daemon_flags & FUSE_OPEN_PASSTHROUGH) != 0, rc;

    if (f->no_release || n->type != FUSE_MODE_REG) {
        return 0;
    }
    if (n->backing && !pass) {
        return -EIO;
    }
    if ((f->daemon_flags & FUSE_OPEN_DIRECT) && !pass) {
        return 0;
    }
    if (pass) {
        rc = passthrough_open(f);
        return rc == 0 || rc == -ENOMEM ? rc : -EIO;
    }
    n->cached_opens++;
    f->cached = 1;
    return 0;
}

void fuse_file_io_release(struct fuse_file *f)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct fuse_backing *b = f->backing;
    int depth;

    if (f->cached) {
        n->cached_opens--;
        f->cached = 0;
    }
    if (!b) {
        return;
    }
    depth = fuse_conn_pause(fc);
    if (f->writer) {
        fd_ofd_unref(f->writer);
    } else {
        vfs_release(b->ofd->vmnt, f->backing_handle);
    }
    fuse_conn_resume(fc, depth);
    f->backing = NULL;
    f->backing_handle = NULL;
    f->writer = NULL;
    backing_leave(n, b);
}

int fuse_backing_behind(const struct vfs_mount **mnt, void **handle)
{
    const struct fuse_file *f = *handle;

    if (!f || !fuse_mount_is(vfs_mount_base(*mnt)) || f->node->type != FUSE_MODE_REG ||
        !f->backing) {
        return 0;
    }
    *mnt = f->backing->ofd->vmnt;
    *handle = f->backing_handle;
    return 1;
}

struct open_file *fuse_map_backing(const fd_entry_t *e)
{
    const struct fuse_file *f;

    if (!e->ofd || !e->ofd->vmnt || !e->ofd->fhandle ||
        !fuse_mount_is(vfs_mount_base(e->ofd->vmnt))) {
        return NULL;
    }
    f = e->ofd->fhandle;
    if (f->node->type != FUSE_MODE_REG || !f->backing) {
        return NULL;
    }
    return f->writer ? f->writer : f->backing->ofd;
}

/**
 * Read `count` bytes at `offset` of the backing file of `f` into `buf`, as
 * read(2) reads the file through a descriptor of its own (`file_read_plain`):
 * a page at a time from ext2, the one type a shared mapping keeps pages in
 * memory of, and once such a mapping may have stored into them
 * (`filemap_disk_stores`), which it may begin to do while the read sleeps, up
 * to the file's end and each page from the one in memory when there is one,
 * since the file has a store only after a write-back. The bytes read, which
 * stop at the first page that fails after some were read, 0 at the end, or the
 * backing file's error. The caller holds no lock of the connection's or of the
 * file's; this may sleep.
 */
static int32_t backing_read(const struct fuse_file *f, char *buf, uint32_t count, uint64_t offset)
{
    const struct open_file *ofd = f->backing->ofd;
    int paged = ext2_drives(vfs_mount_base(ofd->vmnt)->type);
    struct vfs_stat st;
    uint32_t done = 0, piece, page;
    int32_t rc = 0;

    do {
        piece = count - done;
        page = PAGE_SIZE - (uint32_t)((offset + done) % PAGE_SIZE);
        if (paged && piece > page) {
            piece = page;
        }
        if (filemap_disk_stores(ofd->vmnt, ofd->ino)) {
            rc = vfs_getattr(ofd->vmnt, ofd->vnode, &st);
            if (rc != 0 || offset + done >= st.size) {
                break;
            }
            piece = piece > page ? page : piece;
            if (piece > st.size - (offset + done)) {
                piece = (uint32_t)(st.size - (offset + done));
            }
            rc = filemap_read_resident(ofd, offset + done, buf + done, piece);
        }
        if (rc == 0) {
            rc = vfs_read(ofd->vmnt, f->backing_handle, buf + done, piece, offset + done);
        }
        if (rc <= 0) {
            break;
        }
        done += (uint32_t)rc;
        piece -= (uint32_t)rc;
        rc = 0;
    } while (piece == 0 && done < count);
    return done > 0 ? (int32_t)done : rc;
}

/**
 * Write `count` bytes of `buf` at `offset` into the backing file of `f`, in one
 * hold of its node lock, for `backing_write`. When mappings hold pages of the
 * file, it is written from a kernel copy, at most a page at a time, and the
 * pages take the same bytes under the same hold of the lock, so that every
 * mapping shows them and no write-back of a page puts older ones over them.
 * The bytes written, which end at the first page of `buf` that is not there or
 * at the first write that falls short; the backing file's error when there are
 * none; or -EBUSY for a file that a loop device stands on.
 */
static int32_t backing_write_held(const struct fuse_file *f, const char *buf, uint32_t count,
                                  uint64_t offset)
{
    const struct open_file *ofd = f->backing->ofd;
    char small[256];
    char *page, *copy;
    uint32_t done = 0, take, room;
    int32_t rc;

    if (loop_backs(ofd->vmnt, ofd->vnode)) {
        return -EBUSY;
    }
    if (!filemap_disk_mapped(ofd->vmnt, ofd->ino)) {
        return vfs_write(ofd->vmnt, f->backing_handle, buf, count, offset);
    }
    page = kmalloc(PAGE_SIZE);
    copy = page ? page : small;
    room = page ? PAGE_SIZE : (uint32_t)sizeof(small);
    filemap_file_grows(ofd->vmnt, ofd->vnode, offset);
    do {
        take = count - done < room ? count - done : room;
        take -= (uint32_t)copy_from_buffer(copy, buf + done, take, BUFFER_NOFAULT);
        rc = take ? vfs_write(ofd->vmnt, f->backing_handle, copy, take, offset + done) : 0;
        if (rc > 0) {
            filemap_disk_written(ofd->vmnt, ofd->ino, offset + done, copy, (uint32_t)rc);
            done += (uint32_t)rc;
        }
    } while (rc > 0 && (uint32_t)rc == take && done < count);
    kfree(page);
    return done > 0 ? (int32_t)done : rc;
}

/**
 * Write `count` bytes of `buf` at `offset` into the backing file `file` of `f`,
 * whose write lock and node lock the caller holds, as write(2) writes the file
 * through a descriptor of its own (`file_write_pieces`). A type whose writes
 * run under those locks ends short at the first page of the caller's memory
 * that is not there, with 0 bytes when that is the first. The node lock is then
 * let go while the rest is brought in, and the write goes on under its write
 * lock, which keeps every other write and truncation of the file out. The bytes
 * written, or when there are none the backing file's error, -EFAULT for memory
 * that cannot be had, or -EINTR for a caller that SIGKILL ends.
 */
static int32_t backing_write(const struct fuse_file *f, const struct vfs_ref *file, const char *buf,
                             uint32_t count, uint64_t offset)
{
    int goes_on = buffer_is_user((uintptr_t)buf) &&
                  (vfs_file_locked(file->mnt) || vfs_mount_base(file->mnt)->type->ops->lock_write);
    uint32_t done = 0;
    int32_t rc;

    for (;;) {
        rc = backing_write_held(f, buf + done, count - done, offset + done);
        if (rc > 0) {
            done += (uint32_t)rc;
        }
        if (rc < 0 || done == count || !goes_on) {
            break;
        }
        if (current_proc->sig_pending & KSIG_BIT(SIGKILL)) {
            rc = -EINTR;
            break;
        }
        vfs_node_unlock(file);
        rc = vm_prefault_part((uintptr_t)buf + done, count - done, 0) ? 0 : -EFAULT;
        vfs_node_lock(file);
        if (rc != 0) {
            break;
        }
    }
    return done > 0 ? (int32_t)done : rc;
}

/** Write the first `left` bytes of the `count` elements at `iov` into the
 * backing file `file` of `f` from `offset` on, each after the one before it, in
 * one hold of the locks `backing_write` needs, which the caller has: the bytes
 * written, which end where an element's write falls short, or when there are
 * none its error. */
static int32_t backing_write_vector(const struct fuse_file *f, const struct vfs_ref *file,
                                    const struct kernel_iovec *iov, int count, uint32_t left,
                                    uint64_t offset)
{
    uint32_t done = 0, len = 0;
    int32_t rc = 0;
    int i;

    for (i = 0; i < count && rc == (int32_t)len; i++) {
        len = iov[i].iov_len < left - done ? (uint32_t)iov[i].iov_len : left - done;
        rc = len ? backing_write(f, file, (const char *)iov[i].iov_base, len, offset + done) : 0;
        done += rc > 0 ? (uint32_t)rc : 0u;
    }
    return done > 0 ? (int32_t)done : rc;
}

/** Report a transfer of `moved` bytes, or its error, to the watches that ask
 * for `mask` on the backing file `ofd` or its directory, as read(2) and
 * write(2) of the file do, and as Linux's `vfs_iocb_iter_read` and
 * `vfs_iocb_iter_write` do for a backing file. The caller holds no lock of the
 * file's. */
static void backing_told(struct open_file *ofd, int32_t moved, uint32_t mask)
{
    if (moved > 0 && inotify_desc_wanted(ofd, mask)) {
        inotify_desc(ofd, mask);
    }
}

int32_t fuse_backing_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_conn *fc = f->node->fs->conn;
    int depth = fuse_conn_pause(fc);
    int32_t rc = backing_read(f, buf, count, offset);

    backing_told(f->backing->ofd, rc, IN_ACCESS);
    fuse_conn_resume(fc, depth);
    return rc;
}

/** Where an append of `*count` bytes to the backing file `file` goes: its end,
 * in `*offset`, under the locks of the file, which the caller holds, with
 * `*count` cut at the caller's RLIMIT_FSIZE. 0; -EFBIG, with SIGXFSZ sent, for
 * an end at the limit or past it; or the error of the size's read. */
static int backing_end(const struct vfs_ref *file, uint32_t *count, uint64_t *offset)
{
    struct vfs_stat st;
    int rc = vfs_getattr(file->mnt, file->node, &st);

    if (rc == 0) {
        *offset = st.size;
        rc = vfs_fsize_refused(st.size + 1u);
        *count = vfs_fsize_fit(st.size, *count);
    }
    return rc;
}

/** Append the `count` elements at `iov`, of `bytes` together, to the backing
 * file `file` of `f`, whose write lock and node lock the caller holds: the
 * bytes written, with the place of the first in `*offset`, or an error. A file
 * that passes through to another in its turn finds the end there itself
 * (`vfs_append`), as Linux gives its write IOCB_APPEND, since the size its
 * mount keeps may be older than that end. */
static int32_t backing_append(const struct fuse_file *f, const struct vfs_ref *file,
                              const struct kernel_iovec *iov, int count, uint32_t bytes,
                              uint64_t *offset)
{
    uint64_t end;
    int32_t rc;

    if (loop_backs(file->mnt, file->node)) {
        return -EBUSY;
    }
    rc = vfs_append(file->mnt, f->backing_handle, iov, count, &end);
    if (rc == -EOPNOTSUPP) {
        rc = backing_end(file, &bytes, offset);
        return rc == 0 ? backing_write_vector(f, file, iov, count, bytes, *offset) : rc;
    }
    if (rc > 0) {
        *offset = end - (uint32_t)rc;
    }
    return rc;
}

/* The answer is chosen as fsync(2) chooses it (`sync_entry`, syscall_fs.c). */
int fuse_backing_sync(struct fuse_file *f, int data_only)
{
    struct fuse_conn *fc = f->node->fs->conn;
    const struct open_file *ofd = f->backing->ofd;
    int depth = fuse_conn_pause(fc);
    int pages = filemap_write_file(ofd->vmnt, ofd->ino);
    int rc = data_only ? vfs_fdatasync(ofd->vmnt, f->backing_handle, &f->backing_seen)
                       : vfs_fsync(ofd->vmnt, f->backing_handle, &f->backing_seen);
    int kept = vfs_node_err_check(ofd->vmnt, ofd->vnode, ofd->ino, &f->backing_own_seen);

    fuse_conn_resume(fc, depth);
    if (pages == -EROFS && rc == -EIO) {
        return rc;
    }
    return vfs_sync_told(vfs_sync_told(pages, rc), kept);
}

int fuse_backing_write_data(struct fuse_file *f, uint64_t from, uint64_t end)
{
    struct fuse_conn *fc = f->node->fs->conn;
    const struct open_file *ofd = f->backing->ofd;
    int depth = fuse_conn_pause(fc);
    int pages = filemap_write_file(ofd->vmnt, ofd->ino);
    int rc = vfs_write_data(ofd->vmnt, f->backing_handle, from, end);

    fuse_conn_resume(fc, depth);
    return pages != 0 ? pages : rc;
}

/** Take the node lock of the backing file `file` for a write through a mount
 * whose own the caller holds: 0, or -EINTR without it when SIGKILL ends the
 * wait, `vfs_node_unlock` to follow either way. A FUSE mount has one such lock
 * for all its files, so for the lock checker one that passes through in its
 * turn is of a subclass by its depth, which is below that of the mount above
 * it: 1 for a depth of 1, then 2 for none, and 0 for the lock a system call
 * takes. */
static int backing_lock(const struct vfs_ref *file)
{
    int rc;

    if (fuse_mount_is(vfs_mount_base(file->mnt))) {
        sleep_lock_subclass(FUSE_STACK_MOST - fuse_stack_depth(file->mnt));
    }
    rc = vfs_node_lock_killable(file);
    sleep_lock_subclass(0);
    return rc;
}

int32_t fuse_backing_write(struct fuse_file *f, const struct kernel_iovec *iov, int count,
                           uint64_t *offset, int append)
{
    struct fuse_node *n = f->node;
    struct fuse_conn *fc = n->fs->conn;
    struct vfs_ref file;
    uint32_t bytes = 0;
    int32_t rc;
    int depth, i;

    for (i = 0; i < count; i++) {
        bytes += (uint32_t)iov[i].iov_len;
    }
    file.mnt = f->backing->ofd->vmnt;
    file.node = f->backing->ofd->vnode;
    depth = fuse_conn_pause(fc);
    if (!append && (f->flags & OFD_APPEND) && backing_flagged(f->backing->ofd, VFS_FL_APPEND)) {
        fuse_conn_resume(fc, depth);
        return -EPERM; /* F_SETFL, which took O_APPEND away, asked the daemon's file alone */
    }
    vfs_write_lock(&file);
    rc = backing_lock(&file);
    if (rc == 0) {
        rc = append ? backing_append(f, &file, iov, count, bytes, offset)
                    : backing_write_vector(f, &file, iov, count, bytes, *offset);
    }
    vfs_node_unlock(&file);
    vfs_write_unlock(&file);
    backing_told(f->backing->ofd, rc, IN_MODIFY);
    fuse_conn_resume(fc, depth);
    if (rc <= 0) {
        return rc;
    }
    fuse_cache_drop(n, *offset, *offset + (uint32_t)rc);
    *offset += (uint32_t)rc;
    if (*offset > n->attr.size) {
        n->attr.size = *offset;
    }
    fuse_attr_changed(n);
    return rc;
}
