/* Node and open-file state shared by the operations on a FUSE mount. */

#ifndef _FUSE_FS_H_
#define _FUSE_FS_H_

/*
 * Everything here is under the lock of the mount's connection
 * (`fuse_conn_enter`), but for the counts of holds, and the callers of the
 * functions below hold it, unless one says otherwise: the operations the VFS
 * calls take it (ops.c). A function that may sleep lets it go while it waits
 * for the daemon, copies to or from user memory or works on a backing file,
 * and what it has read of a node may have changed after that.
 */

#include "connection.h"
#include "../vfs.h"
#include "../../lib/rcu.h"
#include "../../proc/wait_queue.h"

#define FUSE_MODE_TYPE 0170000u
#define FUSE_MODE_DIR  0040000u
#define FUSE_MODE_REG  0100000u
#define FUSE_MODE_LINK 0120000u

/* The size of the pages a regular file is kept in. */
#define FUSE_PAGE      4096u
#define FUSE_PAGE_MASK (FUSE_PAGE - 1u)
/* The last page an index names (`FUSE_PAGES_NAMED`). */
#define FUSE_LAST_PAGE 0xffffffffu

/* The buckets of a mount's table of nodes by identity and of its cache of
 * names, and the most names the cache keeps, the least recently used going
 * first. Powers of two. */
#define FUSE_NODE_BUCKETS 256u
#define FUSE_NAME_BUCKETS 512u
#define FUSE_NAMES_KEPT   4096u

struct fuse_entry;

struct fuse_fs {
    struct rcu_head rcu;    /* first, for the free after a grace period */
    struct fuse_conn *conn; /* its record lasts as long (`fuse_conn_put`) */
    struct fuse_ctl *ctl;
    struct fuse_node *nodes[FUSE_NODE_BUCKETS]; /* by identity */
    uint32_t max_read;
    uint32_t uid, gid; /* mount owner, in the first user namespace */
    int allow_other;
    int default_permissions;
    int sync_fs;                     /* the transport asks for SYNCFS, as virtiofs does */
    int destroy;                     /* DESTROY ends the mount, as Linux sends it for fuseblk */
    struct fuse_request *destroying; /* that DESTROY, had at the mount, or NULL */
    /* Set once the daemon has answered ENOSYS to the request, which Linux
     * then never sends again: an open or a directory's open needs no
     * handle, and its release is not sent; a flush or a sync succeeds; a
     * creation makes the file with MKNOD and opens it with OPEN; an access
     * check that the daemon judges succeeds; the extended attribute calls,
     * fallocate(2) and O_TMPFILE are EOPNOTSUPP. */
    int no_open, no_opendir, no_flush, no_fsync, no_fsyncdir, no_create, no_access;
    int no_getxattr, no_setxattr, no_listxattr, no_removexattr, no_fallocate, no_tmpfile;
    /* Counts the changes of attributes, as Linux's `fc->attr_version`: a
     * node changed here takes the next count, and a reply to a request
     * sent before that change does not replace its attributes. */
    uint64_t attr_version;
    /* The count when the attributes of a node changed here last went, with the
     * node or with its last holder. */
    uint64_t ended_version;
    /* The cache of names: LOOKUP's answers, a node or none, each until its
     * expiry, in buckets by directory and name and in order of use. */
    struct fuse_entry *names[FUSE_NAME_BUCKETS];
    struct fuse_entry *oldest, *newest;
    uint32_t name_count;
    /* Counts the changes of names, so that a LOOKUP's answer that a change
     * may have overtaken while it slept is not kept. */
    uint32_t names_epoch;
    /* Where a lookup or a directory read waits for another in the same
     * directory, which a daemon without FUSE_PARALLEL_DIROPS asks. */
    wait_queue_t dirs;
    /* Where a write-back or a truncation waits for another of the same
     * file (writeback.c). */
    wait_queue_t wb_wait;
    struct vfs_mount *mnt; /* the base mount, which syncfs has write-back errors from */
    /* The nodes that nothing holds but this list, each for a failed write-back
     * that no fsync has told (`fuse_put`), the longest here first. */
    struct fuse_node *kept;
    uint32_t kept_count;
};

/* The open flags that make a file, in x86's numbering: O_CREAT and O_EXCL,
 * which CREATE always sends, since the VFS has found the name absent and
 * opens again a file another has made meanwhile, and O_TMPFILE. */
#define FUSE_O_EXCL     0200u
#define FUSE_CREATE_NEW (0100u | FUSE_O_EXCL)
#define FUSE_O_TMPFILE  020200000u

struct fuse_page;
struct fuse_backing;

/* A page read from the daemon for a write into part of it, for as long as the
 * READ is out, on the writer's stack. */
struct fuse_base {
    struct fuse_base *next; /* the node's `bases` */
    uint32_t index;
    int stale; /* the page has changed since the READ was sent */
};

/* A name that a removal or a rename made here takes, or took, from a file of
 * the writeback cache: the daemon may tell of the same change by a DELETE,
 * which then counts for nothing (`fuse_gone_told`). The name follows. */
struct fuse_gone {
    struct fuse_gone *next; /* the node's `gone`, the last first */
    uint64_t dir;           /* the identity of its directory */
    int out;                /* the request that takes it is out */
    int told;               /* and the DELETE has come meanwhile */
};

struct fuse_node {
    struct rcu_head rcu; /* first, for the free after a grace period */
    struct fuse_fs *fs;
    struct fuse_node *next; /* the bucket of `fs->nodes` */
    struct fuse_node **link;
    uint64_t id, generation;
    uint64_t lookups;           /* reference count held at the daemon */
    struct fuse_forget *forget; /* what gives them back at the node's end */
    /* Holds in this kernel, which change without the lock, but for the last
     * one's end, under it, so that a node of the table is always held. */
    volatile unsigned int refs;
    uint32_t type;
    struct fuse_node *parent; /* held, and set only for a named directory */
    /* The directory a removed one was in, held for its `..`, while `parent` is
     * NULL: the two together lead up to the root or end, in no loop. */
    struct fuse_node *up;
    /* The thread whose open made the file and has yet to open it, by its
     * record's `serial`, or 0 (`fuse_making`), and the handle CREATE or TMPFILE
     * opened for it, NULL after MKNOD. */
    uint64_t made_by;
    struct fuse_file *made;
    /* The attributes the daemon last gave, kept until `attr_until`, a
     * monotonic time in nanoseconds; `attr_known` is 0 before the first.
     * `attr.size` is the size reads go up to, which a write extends. */
    struct vfs_stat attr;
    volatile uint32_t attr_seq; /* odd while the mode and the owner change */
    int attr_known;
    int64_t attr_until;
    uint64_t attr_version; /* the count of `fs->attr_version` at its last change */
    /* `fs->ended_version` when the node began, or gave its attributes up to be
     * kept: an entry asked for before that may be of a node of this file that
     * has ended (`fuse_take_entry`). */
    uint64_t ended_before;
    /* The pages of a regular file kept in memory (cache.c), and the count
     * of changes that drop them, which a read that slept across one sees,
     * so that it keeps nothing it read before the change. */
    struct fuse_page *pages;
    uint32_t page_count;
    uint32_t pages_epoch;
    struct fuse_base *bases; /* the pages writers are reading (writeback.c) */
    char *link_target;       /* a symbolic link's target, with FUSE_CACHE_SYMLINKS */
    /* The I/O mode of a regular file, as Linux's `fuse_inode` keeps it: the
     * backing file every open of it passes through to, held, and the count
     * of those opens; or the count of opens through the cache. One of the
     * counts is 0 at all times (`fuse_file_io_open`). */
    struct fuse_backing *backing;
    uint32_t backing_opens, cached_opens;
    /* With the writeback cache (writeback.c): the open handles that may
     * write, through which a write-back goes; the pages kept dirty; a
     * write-back or truncation under way; the first error of a write-back
     * since close or fsync last reported one; the write-backs that failed,
     * with the last one's error and whether an fsync has told it, which each
     * handle hears once (`wb_seen`), as Linux's errseq_t of the mapping; and
     * the times a write set here, which the daemon has yet to take. */
    struct fuse_file *writers;
    uint32_t dirty_count;
    int wb_busy;
    int wb_error;
    uint32_t wb_fails;
    int wb_last, wb_told;
    int times_dirty;
    struct fuse_node *kept_next; /* on `fs->kept`, while `kept` */
    int kept;
    int removed; /* it has no name left here, or had none yet (`fuse_name_gone`) */
    /* A request that takes a name of it is out: the count of links stays, since
     * an answer that comes meanwhile may or may not count that name. */
    int removing;
    struct fuse_gone *gone;
    int stale;       /* its identity is another file's by now (`fuse_take_entry`) */
    int dir_busy;    /* a lookup or a read of this directory is under way */
    int advise_plus; /* a lookup has missed here since the last READDIRPLUS */
    char name[VFS_NAME_MAX + 1];
};

/* The memory of a node the daemon may name, had before it is asked: the blank
 * node, and its FORGET, which an entry that gets no node needs as well. */
struct fuse_room {
    struct fuse_node *node;
    struct fuse_forget *forget;
};

struct fuse_file {
    struct fuse_node *node;
    uint64_t fh;
    uint32_t flags, daemon_flags;
    int no_release; /* opened without a request, so released without one */
    int cut;        /* OPEN cut the file, and the open has yet to take it */
    /* The RELEASE or RELEASEDIR of the handle, had before OPEN is sent, so that
     * a close never wants for memory; NULL without one to send. */
    struct fuse_request *release;
    struct fuse_dir *dir;
    uint64_t next_read; /* where a sequential read goes on, for readahead */
    int32_t backing_id; /* OPEN's or CREATE's, with FUSE_OPEN_PASSTHROUGH */
    /* The I/O mode the open took (`fuse_file_io_open`): the backing file it
     * passes through to, held, with a handle of its own opened on it and
     * cursors into the write-back errors of its file system
     * (`vfs_wb_err_sample`) and of the file alone (`vfs_ino_err_sample`), or
     * `cached` for an open counted among its node's `cached_opens`. */
    struct fuse_backing *backing;
    void *backing_handle;
    uint32_t backing_seen, backing_own_seen;
    /* For an open to write, the description that has `backing_handle` and
     * counts the open among the writers of the backing file and of its mount
     * (`fd_ofd_access`), which a mapping holds too; NULL for another open. */
    struct open_file *writer;
    int cached;
    uint32_t wb_seen;              /* the node's `wb_fails` when an fsync here last asked */
    struct fuse_file *next_writer; /* the node's `writers`, while on it */
};

/* The access bits of the open flags; a handle with either may write. */
#define FUSE_O_ACCMODE 3u

/* The open flag that asks for direct I/O, O_DIRECT in x86's numbering. */
#define FUSE_O_DIRECT 040000u

/** Whether this user may access this mount, 0 or a negative errno. */
int fuse_permission(struct fuse_fs *fs);

/** Whether this user may use `n`: 0, `fuse_permission`'s error, or -EIO for a
 * node whose identity the daemon has given to another file, which a request
 * would reach in its place. */
int fuse_node_permission(const struct fuse_node *n);

/** Allocate a root, with one hold returned to the mount. Until the daemon gives
 * its attributes it has the permission bits of `mode`, root for its owner and
 * the number 1, as Linux's `fuse_get_root_inode` makes it. */
struct fuse_node *fuse_root(struct fuse_fs *fs, uint32_t mode);

/** Take and drop VFS node holds. A final put returns the daemon's holds. The
 * last put takes the lock itself, and `mnt` is not used. */
void fuse_hold(struct vfs_mount *mnt, void *node);
/** Give a hold of `node` back. The last one ends the node, with a FORGET, but
 * for a file with a name that has a failed write-back no fsync has told: the
 * mount keeps the last 256 of those, as Linux's inodes stay in memory, so that
 * an open after the next LOOKUP has the failure to tell. Its attributes and its
 * pages go meanwhile, as with a node that ends. */
void fuse_put(struct vfs_mount *mnt, void *node);
/** End the nodes kept so, at the unmount. The caller holds the lock. */
void fuse_kept_drop(struct fuse_fs *fs);
/** Note that a name of `n`, which the caller holds under the lock, has gone.
 * With the last one the daemon waits for the FORGET to free the file, so the
 * node is not kept, and the list gives its hold back. The count of links is
 * the one the daemon last gave, less the names that went since. */
void fuse_name_gone(struct fuse_node *n);
/** Whether the change that takes `name`, in the directory whose identity is
 * `dir`, from `n` was made here, so that the daemon's DELETE of the name tells
 * nothing new. It is asked for each DELETE of a name of `n`, once: a second one
 * is of a name that the daemon has made since. */
int fuse_gone_told(struct fuse_node *n, uint64_t dir, const char *name);
/** Note that `n` has `name` in the directory whose identity is `dir`: a DELETE
 * of it from now on counts. */
void fuse_gone_back(struct fuse_node *n, uint64_t dir, const char *name);

/** Take a hold on a node found in a read section of RCU, 0 when it is going;
 * and drop one that is not the last, 0 when it is. Without the lock. */
int fuse_hold_unless_gone(struct vfs_mount *mnt, void *node);
int fuse_put_unless_last(struct vfs_mount *mnt, void *node);

/** The type, the mode and the owner the daemon last gave for `node`, without
 * the lock and without asking whether they are still valid (`walk_attrs` of
 * vfs_ops). The type never changes, and is right before the first answer. */
void fuse_walk_attrs(void *node, struct vfs_stat *st);

/** The inode number the daemon last gave for `node`, into `*ino`, without the
 * lock and without a request (`known_ino` of vfs_ops): 0, or -1 before the
 * first answer for any node but the root (`fuse_root`). */
int fuse_known_ino(const void *node, uint64_t *ino);

/** Whether the held directory `dir` has lost its name, by a removal made here
 * or told by the daemon (`dir_removed` of vfs_ops): nothing is looked up, made
 * or listed in it any more, and the daemon, which may no longer know it, is not
 * asked to, as in Linux, where S_DEAD marks it. */
int fuse_dir_removed(const void *dir);

/** Fill what `room` lacks from the heap: 0, or -ENOMEM with what there was
 * left in it. Then free what is left of it. */
int fuse_room_make(struct fuse_room *room);
void fuse_room_free(struct fuse_room *room);

/**
 * Turn an entry the daemon gave, of LOOKUP, a creation or READDIRPLUS, for
 * `name` in `dir`, into one live node held in `*node`, with one lookup
 * reference more, and take its attributes, of a request sent at attribute
 * count `version`. A node of that identity with another type or generation is
 * another file's: it is `stale` from then on, and the entry has a new node, as
 * in Linux's `fuse_iget`. `room` has the memory for the node and the FORGET,
 * had before the request (`fuse_room_make`); what the entry took of it is NULL
 * afterwards, and the rest is still the caller's. 0; -ENOENT for node 0; -EIO
 * for attributes out of range or a root that is no directory, and -ENOMEM for a
 * new node that `room` has none for, either with the reference returned by
 * FORGET.
 */
int fuse_take_entry(struct fuse_node *dir, const char *name, const struct fuse_entry_out *out,
                    uint64_t version, struct fuse_room *room, void **node);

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

/** Make the regular file `name`, or one with no name for a NULL `name`, for
 * an open with `flags`, whose `fuse_open` by the same thread then takes the
 * handle the daemon gave (vfs_ops' `create_open`). */
int fuse_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                     void **node);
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

/** Whether the daemon cut the file at the OPEN of `handle`, for O_TRUNC
 * with FUSE_ATOMIC_O_TRUNC, and `fuse_truncate` has yet to take it so. */
int fuse_open_cut(void *handle);

/** Transfer bytes through a daemon file handle. */
int32_t fuse_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset);
int32_t fuse_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset);

/** Write a vector at the end of the backing file of a passthrough file
 * (vfs_ops' `append`): -EOPNOTSUPP for any other file, whose end is the size
 * kept. */
int32_t fuse_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov, int count,
                    uint64_t *end);

/** Set the length through the open handle, but for the cut of an O_TRUNC
 * that OPEN made (`fuse_open_cut`), which the first call takes as done. */
int fuse_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times);

/** fallocate(2) with FALLOCATE, as Linux's `fuse_file_fallocate`. */
int fuse_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                   uint64_t len);

/** The extended attribute call `arg` of `node`, through the daemon
 * (vfs_ops' `xattr`); the POSIX ACLs only once it took FUSE_POSIX_ACL. */
int fuse_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg);

/** The answer of the access ACL of `node`, read from the daemon, for the
 * `want` bits (vfs_ops' `check_acl`): -EAGAIN unless the daemon took
 * FUSE_POSIX_ACL and the node has one. May sleep; -ECHILD in its place with
 * VFS_MAY_NOT_BLOCK, which the caller may ask without the lock. */
int fuse_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real);

/** Ask the daemon with ACCESS whether the caller may have the `want` bits of
 * `n`, 0 for whether it is there at all, as Linux's `fuse_access` asks for
 * access(2), chdir(2), fchdir(2) and chroot(2): 0 or its error, and 0 with
 * nothing sent once it has answered ENOSYS. The request carries the caller's
 * real IDs with `use_real`. */
int fuse_ask_access(struct fuse_node *n, int want, int use_real);

/** Judge access to `node` by its attributes and access ACL, as the VFS
 * judges it for any file system, for a mount without default_permissions
 * whose daemon took FUSE_POSIX_ACL, which Linux takes to ask for it: a
 * regular file with no execute bit is run by nobody, root among them. */
int fuse_may_access(struct vfs_mount *mnt, void *node, int want, int use_real);

/** Send the close-time flush and the two sync operations. */
int fuse_flush(struct vfs_mount *mnt, void *handle, const void *owner);
int fuse_fsync(struct vfs_mount *mnt, void *handle);
int fuse_fdatasync(struct vfs_mount *mnt, void *handle);

/** Send the daemon the dirty pages that have bytes of [from, end) of the file
 * open as `handle`, with no FSYNC, or have a passthrough file's backing file
 * write its data: 0, or the first failure. May sleep. */
int fuse_write_range(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end);

/** Check whether the daemon's handle can be mapped in the requested mode. */
int fuse_map(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot);

/** The open flags a handle opened with `flags` keeps and its requests
 * carry: without those of the open alone, the ones that make or cut the
 * file among them. */
uint32_t fuse_handle_flags(int flags);

/** Keep the handle `out` gives that CREATE opened with `flags` on the new
 * node `n`, with the daemon's open flags and backing file, in `f`, a blank
 * record from the heap that is the node's from now on, for the open of the
 * calling thread that made the file, as Linux's `fuse_create_open` gives it to
 * the file it opens. */
void fuse_made_keep(struct fuse_node *n, struct fuse_file *f, int flags,
                    const struct fuse_open_out *out);

/** Release the handle CREATE opened on `n` that no open took, when the
 * node's last hold goes. */
void fuse_made_drop(struct fuse_node *n);

/** Whether the calling thread's open has made `n`, with CREATE, TMPFILE or
 * MKNOD, and has yet to open it. No signal but SIGKILL then ends its requests
 * for the attributes and for a handle: the open would fail with the file there,
 * and the caller's next try with O_EXCL would find it. */
int fuse_making(const struct fuse_node *n);

/** A blank record of an open handle, with the memory of its RELEASE when one
 * will be sent (`release`), or NULL; and its end, for NULL nothing. */
struct fuse_file *fuse_file_new(int release);
void fuse_file_free(struct fuse_file *f);

/** Send RELEASE of the handle `f` of the node `id`, which no file holds,
 * without waiting, and free its record: a daemon's reply to it is refused with
 * ENOENT, which libfuse takes for an interrupted request. */
void fuse_release_unheld(struct fuse_fs *fs, uint64_t id, struct fuse_file *f);

/** The node held by an open handle. */
void *fuse_handle_node(void *handle);

/** Read a directory entry and move the VFS cursor on success. */
int fuse_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent);

/** Destroy any directory positions kept by this open handle. */
void fuse_dir_free(struct fuse_file *file);

/** Register the file system types at boot. */
int fuse_mount_register(void);

/** Put the operations of ops.c, which take the connection's lock, in `ops`,
 * whose others stay. */
void fuse_ops_fill(struct vfs_ops *ops);

/** File-system statistics by STATFS, and the two halves of a sync, the pages
 * of the writeback cache and SYNCFS (mount.c). */
int fuse_statfs(struct vfs_mount *mnt, struct vfs_statfs *st);
int fuse_sync(struct vfs_mount *mnt);

/** Find the node the daemon names `id` on `fs`, or NULL. Not held. One that is
 * `stale` stays in the table and is not found. */
struct fuse_node *fuse_node_find(struct fuse_fs *fs, uint64_t id);

/**
 * Take the attributes `attr` of a reply to a request sent when
 * `fs->attr_version` was `version`, valid `sec` seconds and `nsec`
 * nanoseconds, as Linux's `fuse_change_attributes`: into `*st` when it is
 * not NULL, and into the node's cache unless the node has changed since,
 * which drops a regular file's pages that a change of its size or, with
 * FUSE_AUTO_INVAL_DATA, of its modification time leaves stale. A node that
 * has none takes older ones too, which its next use asks for again. 0, or
 * -EIO for attributes of another type or out of range.
 */
int fuse_attr_take(struct fuse_node *n, const struct fuse_attr *attr, uint64_t sec, uint32_t nsec,
                   uint64_t version, struct vfs_stat *st);

/** Mark the node changed here: its cached attributes expire, and a reply
 * sent before the change does not replace them. */
void fuse_attr_changed(struct fuse_node *n);

/** Shorten the size kept of `n` to `size`, where a short READ sent at
 * attribute count `version` found the end, unless the node has changed
 * since, as Linux's `fuse_read_update_size`; the change is counted. */
void fuse_read_update_size(struct fuse_node *n, uint64_t size, uint64_t version);

/** Refresh the node's attributes from the daemon when they have expired:
 * 0, or the error of GETATTR. */
int fuse_attr_update(struct fuse_node *n);

/** The monotonic time `sec` seconds and `nsec` nanoseconds from now, a
 * daemon's validity, 0 for none, and the greatest time for one too long to
 * count. */
int64_t fuse_expiry(uint64_t sec, uint32_t nsec);

/** Whether a time `fuse_expiry` gave is still to come. */
int fuse_fresh(int64_t until);

/**
 * The cache of names, cache.c. `fuse_name_find` answers for `name` in the
 * directory `dir`: 1 with the node held in `*node`, 0 for a name known to
 * be absent, or -EAGAIN when the cache has no answer still valid, as that of a
 * node that is `stale` never is.
 * `fuse_name_keep` keeps `node`, which it holds, or NULL for an absence,
 * until `until`, unless a change of names since `epoch` was counted.
 * `fuse_name_drop` forgets the name, and `fuse_names_drop` every name of
 * the mount; each counts a change of names.
 */
int fuse_name_find(struct fuse_node *dir, const char *name, struct fuse_node **node);
void fuse_name_keep(struct fuse_node *dir, const char *name, struct fuse_node *node, int64_t until,
                    uint32_t epoch);
void fuse_name_drop(struct fuse_node *dir, const char *name);
void fuse_names_drop(struct fuse_fs *fs);

/** Forget every name kept in the directory `dir`, which rmdir removed. */
void fuse_names_drop_dir(struct fuse_node *dir);

/**
 * The cache of pages, cache.c. `fuse_cache_read` reads `count` bytes at
 * `offset` of the regular file open as `f` into `buf`, a user address when
 * `user`, from the pages kept, reading the missing ones and a readahead
 * window from the daemon into the cache, up to the file's size: the bytes
 * read, or a negative errno when none was. `fuse_cache_written` puts the
 * `len` bytes at `off` that a WRITE carried from the kernel buffer `buf`
 * into the pages kept. `fuse_cache_drop` drops the pages that hold any byte
 * of [from, to), every one for `to` 0, and counts a change of the pages.
 */
int32_t fuse_cache_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset, int user);

/** Read `count` bytes at `offset` of the file open as `f` straight from the
 * daemon into `buf`, a user address when `user`, past the cache: the bytes
 * the daemon gave up to its first short answer, or a negative errno. */
int32_t fuse_direct_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset, int user);
void fuse_cache_written(struct fuse_node *n, const void *buf, uint32_t len, uint64_t off);

/** Drop the clean pages of `n` that hold any byte of [from, to), every one
 * for `to` 0, with a link's target for both 0, and count a change of the
 * pages. A dirty page stays, to be written back, and so does one whose
 * WRITE the daemon has yet to answer. */
void fuse_cache_drop(struct fuse_node *n, uint64_t from, uint64_t to);

/** Cut the pages of `n` at `size`, a truncation's: those past it go, dirty
 * or not, and the rest of the page it falls in reads as zeros. */
void fuse_cache_cut(struct fuse_node *n, uint64_t size);

/** Drop every page of `n`, dirty or not, when the node goes. */
void fuse_cache_free(struct fuse_node *n);

/** Whether page `index` of `n` is kept. */
int fuse_cache_has(const struct fuse_node *n, uint32_t index);

/**
 * Put the `len` bytes of the kernel buffer `src` at `at` of page `index` of
 * `n`, kept already or made from `base`, a whole page, or zeros for `base`
 * NULL, and mark the page dirty. 0, or -ENOMEM with nothing changed when no
 * page could be made. Does not sleep.
 */
int fuse_cache_dirty(struct fuse_node *n, uint32_t index, uint32_t at, const void *src,
                     uint32_t len, const void *base);

/**
 * A write-back of the pages `first` to `last` of `n` under its lock:
 * `fuse_cache_mark` marks those dirty now, which the write-back sends before it
 * ends, and returns their count. `fuse_cache_run` gives the run of dirty pages
 * that follow each other from the lowest marked one up, at most `most` of them
 * and none past `last`: the count, with the first one's index in `*first`, or 0
 * when none is marked.
 * `fuse_cache_take` then copies the first `len` bytes of the `pages` pages
 * from `first` into `buf` and marks the pages clean and unmarked, or does
 * that alone for `buf` NULL; a page that holds bytes of the file past those
 * it copied, which a writer put there after `len` was fixed, stays dirty.
 * A page it copied stays in the cache until `fuse_cache_sent` says that the
 * daemon has answered. None of them sleeps.
 */
uint32_t fuse_cache_mark(struct fuse_node *n, uint32_t first, uint32_t last);
uint32_t fuse_cache_run(const struct fuse_node *n, uint32_t most, uint32_t last, uint32_t *first);
void fuse_cache_take(struct fuse_node *n, uint32_t first, uint32_t pages, char *buf, uint32_t len);
void fuse_cache_sent(struct fuse_node *n, uint32_t first, uint32_t pages);

/** Whether the writers should write their pages back: the dirty pages have
 * reached their limit, or reclaim found nothing else to take. */
int fuse_cache_over(void);

/** Register the cache's shrinker, which gives pages back to reclaim. */
void fuse_cache_register(void);

/** The notifications a mount acts on (`fuse_notify_fn`), with its `fs`. */
int fuse_notify(void *fs, int code, const void *body, uint32_t len);

/**
 * Passthrough, passthrough.c, as Linux's fs/fuse/passthrough.c and
 * backing.c. `fuse_backing_open` registers the file the daemon's
 * descriptor `map->fd` is open on for FUSE_DEV_IOC_BACKING_OPEN: its
 * identity, above 0, or -EPERM for a connection without passthrough or a
 * caller without CAP_SYS_ADMIN, -EINVAL for flags or padding, -EBADF,
 * -EISDIR or -EINVAL for a descriptor that is not of a regular file,
 * -ELOOP for a file on a mount stacked as deep as the connection's, or
 * -ENOMEM. `fuse_backing_close` takes identity `id` out of the table for
 * FUSE_DEV_IOC_BACKING_CLOSE: 0, -EPERM as above, -EINVAL for an id not
 * above 0, or -ENOENT; the files open through it keep it. Both without the
 * connection's lock. May sleep.
 */
int fuse_backing_open(struct fuse_conn *fc, const struct fuse_backing_map *map);
int fuse_backing_close(struct fuse_conn *fc, int32_t id);

/**
 * Settle the I/O mode of the regular file `f`, just opened on its node, as
 * Linux's `fuse_file_io_open`: with FUSE_OPEN_PASSTHROUGH it passes
 * through to the backing file `f->backing_id` names, on a handle of its
 * own opened with the open's flags; without it, it goes through the cache,
 * unless FUSE_OPEN_DIRECT puts it past both. An open the daemon answered
 * without a handle has no mode. A node is in one mode while it is open, and
 * every passthrough open of it names one backing file: an open that breaks
 * this, or names no backing file, or one that its own attributes keep from
 * such an open, immutable or append-only, is -EIO, which open(2) returns, as
 * Linux calls it the daemon's mistake. 0; -ENOMEM when the backing file's open
 * found no memory; or -EIO, each with nothing taken. May sleep.
 */
int fuse_file_io_open(struct fuse_file *f);

/** Give up what `fuse_file_io_open` took for `f`. May sleep. */
void fuse_file_io_release(struct fuse_file *f);

/** Read `count` bytes at `offset` of the backing file of the passthrough file
 * `f` into `buf`, as Linux's `fuse_passthrough_read_iter`, with what mappings
 * of that file have stored: the bytes read or the file's error. May sleep. */
int32_t fuse_backing_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset);

/**
 * Write the `count` elements at `iov`, of one byte at the least and less than
 * 2 GiB together, into the backing file of the passthrough file `f`, as Linux's
 * `fuse_passthrough_write_iter`: at `*offset`, or with `append` at the end the
 * file has under its own locks, which another may have written past the size
 * kept of the node, cut there at the caller's RLIMIT_FSIZE. The locks are held
 * from before that end is read to after the last element. The bytes go into the
 * pages mappings hold too. `*offset` moves past the bytes written, the size
 * kept grows to it, the attributes expire and the pages the write covers go. A
 * backing mount with `sync` has the call that writes end with the file's sync
 * (`vfs_write_syncs`), once it holds no lock. The bytes written, or the backing
 * file's error, -EBUSY for one that a loop device stands on, -EFBIG for an
 * append at the limit, -EPERM for a write in place of a file that is
 * append-only, and -EINTR for a SIGKILL that ended the wait for a lock of a
 * file served by another daemon. May sleep.
 */
int32_t fuse_backing_write(struct fuse_file *f, const struct kernel_iovec *iov, int count,
                           uint64_t *offset, int append);

/** Sync the backing file of the passthrough file `f`, with the pages its
 * mappings hold, or its data alone for `data_only`: 0, the sync's error, or one
 * of a write-back of the file or its file system since `f` last asked, which it
 * hears once. May sleep. */
int fuse_backing_sync(struct fuse_file *f, int data_only);

/** Give the disk the bytes [from, end) of the backing file of the passthrough
 * file `f`, or more of it, with the pages its mappings hold and no flush, as
 * `vfs_write_data`: 0, or an error. May sleep. */
int fuse_backing_write_data(struct fuse_file *f, uint64_t from, uint64_t end);

/** The depth of file systems stacked under the mount `mnt`, as Linux keeps
 * a superblock's `s_stack_depth`: a FUSE mount with passthrough counts its
 * connection's, an overlay one more than its deepest layer, any other 0. */
uint32_t fuse_stack_depth(const struct vfs_mount *mnt);

/** Whether the base mount `base` is of the type fuse or fuseblk. */
int fuse_mount_is(const struct vfs_mount *base);

/**
 * The writeback cache, writeback.c, as Linux's FUSE_WRITEBACK_CACHE asks:
 * `fuse_wb_on` says whether `n` is a regular file of a connection whose
 * daemon took it. A write through the cache goes into dirty pages
 * (`fuse_wb_write`), and `fuse_writeback` sends them to the daemon in WRITEs
 * flagged FUSE_WRITE_CACHE. The kernel keeps such a file's size and times,
 * which it gives the daemon by its WRITEs, its truncations and a SETATTR of
 * the times.
 */
int fuse_wb_on(const struct fuse_node *n);

/** Write `count` bytes of `buf`, a user or a kernel address, at `offset` of
 * the regular file open as `f` into its pages, reading a page the write
 * covers in part from the daemon first unless it begins at or past the end
 * of the file; write back the node when the dirty pages are over their
 * limit. The bytes written, or a negative errno when none was. May sleep. */
int32_t fuse_wb_write(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset);

/**
 * Write back every page of `n` dirty when the call begins, through `f` when
 * it may write and otherwise the first of the node's writers, after any
 * other write-back or truncation of the node has ended, and with `times`
 * then the times writes set, by SETATTR. No signal ends the call, and it
 * needs no heap. A failure is kept for close (`fuse_wb_report`), for the
 * fsync of each handle (`fuse_wb_sync`) and for syncfs; the pages it covered
 * stay clean, as Linux leaves them, and times that failed are sent again by
 * the next call that asks. 0, or the first failure. May sleep.
 */
int fuse_writeback(struct fuse_node *n, struct fuse_file *f, int times);

/** `fuse_writeback` of the pages `first` to `last` of `n` alone, without the
 * times. */
int fuse_writeback_range(struct fuse_node *n, struct fuse_file *f, uint32_t first, uint32_t last);

/** `fuse_writeback` with its times of every node of `fs`, each visited once
 * from those held when the call begins, that has dirty pages, times not
 * yet sent, or a write-back or truncation under way, which it waits for, so
 * that every WRITE queued before the call has been answered when it
 * returns. 0, or the first failure. May sleep. */
int fuse_writeback_all(struct fuse_fs *fs);

/** The error of the write-backs of `n` since the last report, as close(2)
 * reports it: ENOSPC, or EIO for any other, as Linux's
 * `filemap_check_errors`; it is reported once. */
int fuse_wb_report(struct fuse_node *n);

/** `fuse_writeback` through `f` for a transfer past the pages: 0, its failure,
 * or that of an earlier write-back that nobody was told of but by an fsync. The
 * transfer tells it, and close then does not, as after Linux's
 * `filemap_write_and_wait_range` (mm/filemap.c); an fsync still does. May
 * sleep. */
int fuse_wb_settle(struct fuse_file *f);

/** Write back the file open as `f` with its times, for fsync: 0, this
 * write-back's failure, or the last of an earlier one that no fsync through `f`
 * has told, which an open finds told once another handle's fsync has, as
 * Linux's `file_check_and_advance_wb_err`. Close then has none to tell. May
 * sleep. */
int fuse_wb_sync(struct fuse_file *f);

/** The last failure of a write-back of the file open as `f` that no fsync
 * through `f` has told, told now as `fuse_wb_sync` tells it, or 0. */
int fuse_wb_tell(struct fuse_file *f);

/** Whether a write-back of `n` has failed since an fsync last told of one. */
int fuse_wb_untold(const struct fuse_node *n);

/** Take the truncation lock of `n`, which keeps write-backs out, as Linux's
 * `fuse_set_nowrite`; `fuse_wb_unlock` gives it back. May sleep. */
void fuse_wb_lock(struct fuse_node *n);
void fuse_wb_unlock(struct fuse_node *n);

/** Start the file `f`, just opened, at the write-back errors its node's fsyncs
 * have told, and put it among the node's writers when it may write a file of
 * the writeback cache; `fuse_wb_release` writes the node back when it goes, and
 * takes it off before another write-back may choose it. */
void fuse_wb_open(struct fuse_file *f);
void fuse_wb_release(struct fuse_file *f);

/** Send `count` bytes of `buf`, a user or kernel address, for `offset` of the
 * file open as `f`, past the writeback cache, in WRITEs of at most the daemon's
 * max_write: the bytes the daemon took, up to its first short answer, or a
 * negative errno when it took none. The pages kept take the bytes, or a direct
 * write drops theirs, and the size grows to the write's end. A WRITE that finds
 * no memory is made again for a page or less, which needs none: a wait for
 * reclaim could be with the mount's lock, which an append holds and reclaim
 * takes to write to a loop device whose file is on the mount. */
int32_t fuse_write_through(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset);

/** Send SETATTR of the times kept of `n`, the modification time and, from
 * minor 23, the change time, through the open handle `f`, and take the
 * reply's attributes. No signal ends the wait. 0 or a negative errno. May
 * sleep. */
int fuse_times_send(struct fuse_node *n, struct fuse_file *f);

/** Wait until no other lookup or read of the directory `n` is under way,
 * for a daemon without FUSE_PARALLEL_DIROPS, as Linux's `fuse_lock_inode`
 * takes the directory's mutex, and mark one so: 1, or -EINTR for a fatal
 * signal; 0, with nothing marked, for a daemon that took the flag.
 * `fuse_dir_unlock` ends what `fuse_dir_lock` answered `locked`. */
int fuse_dir_lock(struct fuse_node *n);
void fuse_dir_unlock(struct fuse_node *n, int locked);

#endif /* _FUSE_FS_H_ */
