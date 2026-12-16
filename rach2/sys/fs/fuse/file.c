/* File handles, write-through I/O, sync and directory cookies for FUSE. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/vm.h"
#include "../../mm/usercopy.h"
#include "../../rtc.h"

#define FUSE_OPEN_PATH_FLAGS (00100u | 00200u | 00400u | 01000u)
#define FUSE_DIRENT_ROOM     288u

struct fuse_dir {
    uint64_t *offsets;
    uint32_t count, cap;
};

/**
 * Open a daemon handle with OPEN or OPENDIR, or take the one CREATE opened
 * on the node. A daemon that answers ENOSYS needs no handle for any file,
 * or any directory, of the mount: the open succeeds with handle 0 and no
 * release, and the request is not sent again, as Linux's `fuse_file_open`
 * treats it and libfuse's FUSE_CAP_NO_OPEN daemons expect.
 */
int fuse_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct fuse_node *n = node ? node : mnt->root;
    struct fuse_fs *fs = n->fs;
    struct fuse_file *f;
    struct fuse_args args = {0};
    struct fuse_open_out out;
    uint32_t in[2] = {0, 0};
    int dir = n->type == FUSE_MODE_DIR;
    int *none = dir ? &fs->no_opendir : &fs->no_open;
    int rc = fuse_permission(fs);

    if (rc != 0) {
        return rc;
    }
    if (!dir && n->made) {
        *handle = n->made;
        n->made = NULL;
        fuse_hold(mnt, n);
        return 0;
    }
    f = kzalloc(sizeof(*f));
    if (!f) {
        return -ENOMEM;
    }
    in[0] = (uint32_t)flags & ~FUSE_OPEN_PATH_FLAGS;
    k_memset(&out, 0, sizeof(out));
    rc = -ENOSYS;
    if (!*none) {
        args.in = in;
        args.len = sizeof(in);
        args.out = &out;
        args.min = sizeof(out);
        args.max = sizeof(out);
        rc = fuse_call(fs->conn, dir ? FUSE_OPENDIR : FUSE_OPEN, n->id, &args);
    }
    if (rc == -ENOSYS) {
        *none = 1;
        f->no_release = 1;
        rc = 0;
    }
    if (rc < 0) {
        kfree(f);
        return rc;
    }
    f->node = n;
    f->fh = out.fh;
    f->flags = in[0];
    f->daemon_flags = out.flags;
    fuse_hold(mnt, n);
    *handle = f;
    return 0;
}

void fuse_release(struct vfs_mount *mnt, void *handle)
{
    struct fuse_file *f = handle;
    struct fuse_args args = {0};
    struct fuse_release_in in;
    uint32_t op = f->node->type == FUSE_MODE_DIR ? FUSE_RELEASEDIR : FUSE_RELEASE;

    k_memset(&in, 0, sizeof(in));
    in.fh = f->fh;
    in.flags = f->flags;
    args.in = &in;
    args.len = sizeof(in);
    if (!f->no_release) {
        fuse_call(f->node->fs->conn, op, f->node->id, &args);
    }
    fuse_dir_free(f);
    fuse_put(mnt, f->node);
    kfree(f);
}

int fuse_made_keep(struct fuse_node *n, uint64_t fh, uint32_t daemon_flags)
{
    struct fuse_file *f = kzalloc(sizeof(*f));

    if (!f) {
        fuse_release_unheld(n->fs, n->id, fh);
        return -ENOMEM;
    }
    fuse_made_drop(n);
    f->node = n;
    f->fh = fh;
    f->flags = FUSE_CREATE_ACCESS;
    f->daemon_flags = daemon_flags;
    n->made = f;
    return 0;
}

void fuse_made_drop(struct fuse_node *n)
{
    if (n->made) {
        fuse_release_unheld(n->fs, n->id, n->made->fh);
        kfree(n->made);
        n->made = NULL;
    }
}

void fuse_release_unheld(struct fuse_fs *fs, uint64_t id, uint64_t fh)
{
    struct fuse_release_in in;

    k_memset(&in, 0, sizeof(in));
    in.fh = fh;
    in.flags = FUSE_CREATE_ACCESS;
    fuse_send(fs->conn, FUSE_RELEASE, id, &in, sizeof(in));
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

int32_t fuse_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    struct fuse_file *f = handle;
    struct fuse_conn *fc = f->node->fs->conn;
    uint32_t done = 0, limit = f->node->fs->max_read;

    (void)mnt;
    while (done < count) {
        struct fuse_io_in in;
        struct fuse_args args = {0};
        uint32_t size = count - done;
        int rc;

        if (size > limit) {
            size = limit;
        }
        io_input(&in, f, offset + done, size);
        args.in = &in;
        args.len = io_input_size(fc);
        args.out = (char *)buf + done;
        args.max = size;
        args.out_user = user_span_ok((uintptr_t)args.out, size);
        rc = fuse_call(fc, FUSE_READ, f->node->id, &args);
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

/** Send one write with all payload bytes resident before queueing. */
static int write_part(struct fuse_file *f, const void *buf, uint32_t size, uint64_t offset)
{
    struct fuse_conn *fc = f->node->fs->conn;
    struct fuse_io_in in;
    struct fuse_args args = {0};
    uint32_t out[2];
    char *copy = NULL;
    int rc;

    if (user_span_ok((uintptr_t)buf, size)) {
        copy = kmalloc(size);
        if (!copy) {
            return -ENOMEM;
        }
        size -= (uint32_t)copy_from_user_left(copy, (const void __user *)buf, size);
        if (!size) {
            kfree(copy);
            return -EFAULT;
        }
        buf = copy;
    }
    io_input(&in, f, offset, size);
    args.in = &in;
    args.len = io_input_size(fc);
    args.data = buf;
    args.data_len = size;
    args.out = out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    rc = fuse_call(fc, FUSE_WRITE, f->node->id, &args);
    kfree(copy);
    if (rc < 0) {
        return rc;
    }
    return out[0] && out[0] <= size ? (int)out[0] : -EIO;
}

int32_t fuse_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset)
{
    struct fuse_file *f = handle;
    uint32_t done = 0, limit = fuse_conn_max_write(f->node->fs->conn);

    (void)mnt;
    while (done < count) {
        uint32_t size = count - done;
        int rc;

        if (size > limit) {
            size = limit;
        }
        rc = write_part(f, (const char *)buf + done, size, offset + done);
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

int fuse_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct fuse_file *f = handle;
    struct vfs_stat st;
    int64_t sec, nsec;
    int what = VFS_SET_SIZE;

    (void)mnt;
    st.size = size;
    if (stamp_times) {
        rtc_realtime(&sec, &nsec);
        st.mtime_sec = st.ctime_sec = sec;
        st.mtime_nsec = st.ctime_nsec = nsec;
        what |= VFS_SET_MTIME | VFS_SET_CTIME;
    }
    return fuse_set_attrs(f->node, f, what, &st);
}

int fuse_flush(struct vfs_mount *mnt, void *handle, const void *owner)
{
    struct fuse_file *f = handle;
    struct fuse_args args = {0};
    uint64_t in[3] = {0, 0, 0};
    int rc;

    (void)mnt;
    (void)owner;
    if (f->node->type == FUSE_MODE_DIR || (f->daemon_flags & FUSE_OPEN_NOFLUSH) ||
        f->node->fs->no_flush) {
        return 0;
    }
    in[0] = f->fh;
    args.in = in;
    args.len = sizeof(in);
    rc = fuse_call(f->node->fs->conn, FUSE_FLUSH, f->node->id, &args);
    if (rc == -ENOSYS) {
        f->node->fs->no_flush = 1;
        rc = 0;
    }
    return rc;
}

/** Send FSYNC or FSYNCDIR, with the data-only bit for fdatasync. */
static int sync_handle(struct fuse_file *f, uint32_t datasync)
{
    struct fuse_args args = {0};
    struct {
        uint64_t fh;
        uint32_t flags, padding;
    } in;
    int dir = f->node->type == FUSE_MODE_DIR;
    int *none = dir ? &f->node->fs->no_fsyncdir : &f->node->fs->no_fsync;
    int rc;

    if (*none) {
        return 0;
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

int fuse_map(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot)
{
    const struct fuse_file *f = handle;

    (void)mnt;
    if (shared && ((f->daemon_flags & FUSE_OPEN_DIRECT) || (prot & VM_PROT_WRITE))) {
        return -ENODEV;
    }
    return 0;
}

void *fuse_handle_node(void *handle)
{
    struct fuse_file *f = handle;

    return f->node;
}

void fuse_dir_free(struct fuse_file *f)
{
    if (f->dir) {
        kfree(f->dir->offsets);
        kfree(f->dir);
    }
}

/** Save the daemon's opaque cursor and return its 32-bit VFS index. Reuse
 * a previously returned position when the daemon gives the same cookie. */
static int dir_position(struct fuse_file *f, uint64_t offset, uint32_t *cursor)
{
    struct fuse_dir *dir = f->dir;
    uint64_t *offsets;
    uint32_t i, cap;

    if (!dir) {
        dir = kzalloc(sizeof(*dir));
        if (!dir) {
            return -ENOMEM;
        }
        f->dir = dir;
    }
    for (i = 0; i < dir->count; i++) {
        if (dir->offsets[i] == offset) {
            *cursor = i + 1;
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

/** Validate the first directory record and return its name length. */
static int dir_record(const struct fuse_dirent *de, uint32_t bytes, uint64_t offset)
{
    uint32_t i;
    const char *name = (const char *)(de + 1);

    if (bytes < sizeof(*de) || !de->namelen || de->namelen > VFS_NAME_MAX ||
        ((sizeof(*de) + de->namelen + 7u) & ~7u) > bytes || !de->offset || de->offset == offset ||
        de->type > 15u) {
        return -EIO;
    }
    for (i = 0; i < de->namelen; i++) {
        if (!name[i] || name[i] == '/') {
            return -EIO;
        }
    }
    return (int)de->namelen;
}

int fuse_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    struct fuse_file *f = handle;
    struct fuse_conn *fc = f->node->fs->conn;
    struct fuse_io_in in;
    struct fuse_args args = {0};
    union {
        struct fuse_dirent de;
        char bytes[FUSE_DIRENT_ROOM];
    } out;
    uint64_t offset = 0;
    int rc, len;

    (void)mnt;
    if (*cursor) {
        if (!f->dir || *cursor > f->dir->count) {
            return -EINVAL;
        }
        offset = f->dir->offsets[*cursor - 1];
    }
    io_input(&in, f, offset, sizeof(out));
    args.in = &in;
    args.len = io_input_size(fc);
    args.out = &out;
    args.max = sizeof(out);
    rc = fuse_call(fc, FUSE_READDIR, f->node->id, &args);
    if (rc <= 0) {
        return rc;
    }
    len = dir_record(&out.de, (uint32_t)rc, offset);
    if (len < 0) {
        return len;
    }
    rc = dir_position(f, out.de.offset, cursor);
    if (rc != 0) {
        return rc;
    }
    k_memcpy(ent->name, out.bytes + sizeof(out.de), (uint32_t)len);
    ent->name[len] = '\0';
    ent->type = (int)out.de.type;
    ent->ino = out.de.ino;
    ent->is_dir = ent->type == VFS_DT_DIR;
    return 1;
}
