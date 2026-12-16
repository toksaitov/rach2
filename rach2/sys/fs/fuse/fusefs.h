/* Node and open-file state shared by the operations on a FUSE mount. */

#ifndef _FUSE_FS_H_
#define _FUSE_FS_H_

#include "connection.h"
#include "../vfs.h"

#define FUSE_MODE_TYPE 0170000u
#define FUSE_MODE_DIR  0040000u
#define FUSE_MODE_REG  0100000u
#define FUSE_MODE_LINK 0120000u

struct fuse_fs {
    struct fuse_conn *conn;
    struct fuse_ctl *ctl;
    struct fuse_node *nodes;
    uint32_t max_read;
    uint32_t uid, gid; /* mount owner, in the first user namespace */
    int allow_other;
    int default_permissions;
    int sync_fs; /* the transport asks for SYNCFS, as virtiofs does */
    int destroy; /* DESTROY ends the mount, as Linux sends it for fuseblk */
    /* Set once the daemon has answered ENOSYS to the request, which Linux
     * then never sends again: an open or a directory's open needs no
     * handle, and its release is not sent; a flush or a sync succeeds; a
     * creation makes the file with MKNOD and opens it with OPEN. */
    int no_open, no_opendir, no_flush, no_fsync, no_fsyncdir, no_create;
};

/* The open flags CREATE sends, O_RDWR, O_CREAT and O_EXCL in Linux's
 * numbering, since the VFS's create carries none of the open's. */
#define FUSE_CREATE_ACCESS 02u
#define FUSE_CREATE_NEW    0300u

struct fuse_node {
    struct fuse_fs *fs;
    struct fuse_node *next;
    struct fuse_node **link;
    uint64_t id, generation;
    uint64_t lookups; /* reference count held at the daemon */
    uint32_t refs;    /* holds in this kernel */
    uint32_t type;
    struct fuse_node *parent; /* held, and set only for a named directory */
    struct fuse_file *made;   /* the handle CREATE opened, for the next open */
    char name[VFS_NAME_MAX + 1];
};

struct fuse_file {
    struct fuse_node *node;
    uint64_t fh;
    uint32_t flags, daemon_flags;
    int no_release; /* opened without a request, so released without one */
    struct fuse_dir *dir;
};

/** Whether this user may access this mount, 0 or a negative errno. */
int fuse_permission(struct fuse_fs *fs);

/** Allocate a root, with one hold returned to the mount. */
struct fuse_node *fuse_root(struct fuse_fs *fs);

/** Take and drop VFS node holds. A final put returns the daemon's holds. */
void fuse_hold(struct vfs_mount *mnt, void *node);
void fuse_put(struct vfs_mount *mnt, void *node);

/** Look up a component, holding the returned node for the caller. */
int fuse_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node);

/** Read a node's current attributes from the daemon. */
int fuse_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st);

/** Write explicitly selected attributes. */
int fuse_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st);

/** Set a subset of attributes, optionally through an open handle. */
int fuse_set_attrs(struct fuse_node *node, struct fuse_file *file, int what,
                   const struct vfs_stat *st);

/** Build the current path of a held directory. */
int fuse_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);

/** Create a node or directory, returning one hold when requested. */
int fuse_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node);
int fuse_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode);
int fuse_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node);

/** Remove a directory entry with the corresponding daemon operation. */
int fuse_unlink(struct vfs_mount *mnt, void *dir, const char *name);
int fuse_rmdir(struct vfs_mount *mnt, void *dir, const char *name);

/** Move entries, with an optional Linux renameat2 flag. */
int fuse_rename(struct vfs_mount *mnt, void *old, const char *from, void *newdir, const char *to);
int fuse_rename_flags(struct vfs_mount *mnt, void *old, const char *from, void *newdir,
                      const char *to, uint32_t flags);

/** Add a hard link or a symbolic link to a directory. */
int fuse_link(struct vfs_mount *mnt, void *dir, const char *name, void *node);
int fuse_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target);

/** Read a link's target with a terminating NUL. Return its length. */
int fuse_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);

/** Open and release daemon file handles, each with a node hold. */
int fuse_open(struct vfs_mount *mnt, void *node, int flags, void **handle);
void fuse_release(struct vfs_mount *mnt, void *handle);

/** Transfer bytes through a daemon file handle. */
int32_t fuse_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset);
int32_t fuse_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset);

/** Set the length through the open handle. */
int fuse_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times);

/** Send the close-time flush and the two sync operations. */
int fuse_flush(struct vfs_mount *mnt, void *handle, const void *owner);
int fuse_fsync(struct vfs_mount *mnt, void *handle);
int fuse_fdatasync(struct vfs_mount *mnt, void *handle);

/** Check whether the daemon's handle can be mapped in the requested mode. */
int fuse_map(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot);

/** Keep the handle `fh` that CREATE opened on the new node `n` for the open
 * that follows, as Linux's `fuse_create_open` gives it to the file it
 * opens. 0, or -ENOMEM with the handle released. */
int fuse_made_keep(struct fuse_node *n, uint64_t fh, uint32_t daemon_flags);

/** Release the handle CREATE opened on `n` that no open took, when the
 * node's last hold goes. */
void fuse_made_drop(struct fuse_node *n);

/** Send RELEASE of the handle `fh` of the node `id`, which no file holds,
 * without waiting: a daemon's reply to it is refused with ENOENT, which
 * libfuse takes for an interrupted request. */
void fuse_release_unheld(struct fuse_fs *fs, uint64_t id, uint64_t fh);

/** The node held by an open handle. */
void *fuse_handle_node(void *handle);

/** Read a directory entry and move the VFS cursor on success. */
int fuse_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent);

/** Destroy any directory positions kept by this open handle. */
void fuse_dir_free(struct fuse_file *file);

/** Register the file system types at boot. */
int fuse_mount_register(void);

#endif /* _FUSE_FS_H_ */
