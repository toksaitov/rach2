/* Overlay nodes and the underlying directories they hold. */

#ifndef RACH2_OVERLAY_H
#define RACH2_OVERLAY_H

#include "../../lib/rcu.h"
#include "../../lib/spinlock.h"
#include "../../proc/mutex.h"
#include "../fd.h"
#include "../vfs.h"

#define OVL_LAYERS   33
#define OVL_CHAINS   2048u /* a power of two */
#define OVL_TEMP_LEN 15
#define OVL_TYPE     0170000u
#define OVL_DIR      0040000u
#define OVL_REG      0100000u
#define OVL_LINK     0120000u
#define OVL_CHR      0020000u

/*
 * A name of the merged tree and the backing nodes that supply it, from the
 * first use of the name until nothing holds it, the name cache among the
 * holders. A path walk reads `fs`, `first` and `real` with no lock, in an RCU
 * read section or with a hold: a backing node once set stays until the node
 * goes, and `first` changes once, to 0, after `real[0]` is set.
 */
struct ovl_node {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    struct ovl_fs *fs;
    struct ovl_node *next;   /* its chain of `fs->names` */
    struct ovl_node **prev;  /* the link to it; NULL for the root and once its name is removed */
    struct ovl_node *parent; /* held; NULL for the root alone */
    char *name;              /* behind `real`, or a block of its own after a rename */
    uint32_t hash;           /* of `parent` and `name` */
    /* The holds that keep the node in memory: its users', the name cache's and
     * its children's. */
    volatile unsigned int refs;
    volatile unsigned int first; /* first visible backing node, 0 for the upper */
    unsigned int end;            /* the layers from here on do not merge */
    int ended;                   /* OVL_UNNAMED or OVL_ENDED once its name is removed, else 0 */
    /* Held by the one that copies the file up (`ovl_copy_up`), as Linux's
     * `ovl_inode` has a lock for it. While it is held with no upper inode set,
     * the node has the parent and the name it was made with. Taken under the
     * mount's namespace lock or none, and before `fs->tree`. */
    struct mutex copying;
    void *real[1]; /* a held backing node or NULL for each of `fs->layers`
                    * (`ovl_real_set`) */
};

struct ovl_fs {
    struct rcu_head rcu;              /* first, for the free after the unmount */
    struct vfs_ref layer[OVL_LAYERS]; /* upper, then lowers in lookup order */
    struct vfs_ref work;
    unsigned layers;
    volatile unsigned int serial; /* of the last name made in `work` */
    int userxattr;
    /* Read by whoever asks the layers what a name stands for, written by a
     * change of it: inside the mount's namespace lock and a node's `copying`,
     * and outside the layers' locks. */
    struct rwsem tree;
    /* Keeps `names`, with each node's `next`, `prev`, `parent`, `name` and
     * `hash`. Taken under the name cache's lock; the walk sequence's alone is
     * taken under it (`vfs_seq_dir_moved`). */
    struct spinlock lock;
    struct ovl_node *names[OVL_CHAINS]; /* the names in use, without the root */
};

/*
 * An open file or directory. `real` is the description of the backing inode,
 * by which the page cache and the mappings know a regular file
 * (`overlay_behind`), as Linux's `ovl_file` has a second struct file
 * (fs/overlayfs/file.c). It is this record's: no list has it and no reference
 * counts, since `node` holds the inode and the mount its layer's. A handle that
 * may write has a hold of its own on the inode, as a description on ext2 has,
 * so that its release is a close there, which stores what it changed.
 */
struct ovl_file {
    struct ovl_node *node;
    unsigned layer;
    int writes; /* open for writing, or to cut the file */
    /* For an open to write, a description that no program has, by which the
     * open counts among the writers of the upper inode and of its mount
     * (`fd_ofd_access`); NULL for another. */
    struct open_file *writer;
    struct open_file real;
    fd_entry_t behind; /* a descriptor on `real`, for reading, in no table */
    /* The listing of a directory (listing.c). */
    void *dir_handle;    /* the open directory of the layer it stands in, or NULL */
    unsigned dir_level;  /* that layer */
    int dir_merges;      /* a layer below that one has the directory too */
    uint32_t dir_cursor; /* the place in that layer's directory */
    uint32_t dir_pos;    /* the names given, "." and ".." among them */
    struct ovl_met *met; /* the names of the layers above; NULL for none */
};

extern const struct vfs_type vfs_overlay_type;

/** Whether `name` is `.` or `..`. */
int ovl_dots(const char *name);

/** Compare two terminated path components. */
int ovl_equal(const char *a, const char *b);

/** A node of `fs` for `name` in `parent`, or the root for a NULL `parent`,
 * held, with no backing node and no place in the table yet; NULL when the heap
 * has no room. */
struct ovl_node *ovl_node_new(struct ovl_fs *fs, struct ovl_node *parent, const char *name);

/**
 * Give the node the backing node `real` of layer `i`, which the caller holds,
 * with a hold of its own for as long as the node is in memory. The last close
 * of an inode of ext2 passes over such a hold (`ext2_kept`), so whoever changes
 * one through the overlay has another meanwhile (`ovl_copy_up`,
 * `ovl_upper_hold`).
 */
void ovl_real_set(struct ovl_node *node, unsigned i, void *real);

/**
 * Hold the upper inode of `node` for a change of it, in `*upper`, which
 * `ovl_put_real` gives back once no lock of a file is held: on ext2 that is a
 * close of the inode, which stores what no store has written. The node in
 * `*upper` is NULL, with no hold, for a `node` that has no upper inode or is
 * NULL.
 */
void ovl_upper_hold(const struct ovl_fs *fs, const struct ovl_node *node, struct vfs_ref *upper);

/** The node of `name` in `parent` that is in the table, held, or NULL. */
struct ovl_node *ovl_node_find(struct ovl_node *parent, const char *name);

/** The node `..` of `node` names, held: its parent, or the root itself. */
struct ovl_node *ovl_node_up(struct ovl_node *node);

/** Put a new node in the table, once its backing nodes are set, unless
 * another lookup has put one of its name there meanwhile. The node in the
 * table, which is `node` itself or the other, held for the caller. The caller
 * has `fs->tree`, under which it asked the layers. */
struct ovl_node *ovl_node_add(struct ovl_node *node);

/* A node's `ended`: the file had other links when this name was removed, or
 * this was its last, with which its watches end whatever count of links a lower
 * layer keeps. */
#define OVL_UNNAMED 1
#define OVL_ENDED   2

/** Forget a name while retaining the node for its existing holders; with
 * `last` the file has no other, and its watches end with the node. */
void ovl_forget(struct ovl_node *node, int last);

/** Give the node in the table the name `name` in `dir`, both held by the
 * caller, and tell the walks when `dir` is another directory than before
 * (`vfs_seq_dir_moved`). `name`, from the heap, is the node's from now on. */
void ovl_node_move(struct ovl_node *node, struct ovl_node *dir, char *name);

/** The `hold` of the overlay: one more hold on a node that the caller holds. */
void ovl_hold(struct vfs_mount *mnt, void *node);

/** The `put` of the overlay: give back a hold, none for NULL. */
void ovl_put(struct vfs_mount *mnt, void *node);

/** Add the operations that hold, put and name a node to the overlay type. */
void ovl_node_ops(struct vfs_ops *ops);

/** Whether a `put` of the held `node`, were it the last, would write nothing
 * to a disk (`ext2_put_writes_nothing`), nor the puts of the directories
 * above it that go with it. */
int overlay_put_writes_nothing(const void *node);

/** Look up one visible child, returning a held node on success. */
int ovl_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **result);

/** `ovl_lookup` of the name and the directory that `fresh` was made with
 * (`ovl_node_new`), which becomes the child's node or is put. */
int ovl_lookup_into(struct vfs_mount *mnt, struct ovl_node *fresh, void **result);

/** Look up one backing child, returning its held node and stat if requested. */
int ovl_child(struct vfs_mount *layer, void *dir, const char *name, void **node,
              struct vfs_stat *st);

/** Release a hold on a backing node, none for NULL. */
void ovl_put_real(struct vfs_mount *layer, void *node);

/** Return whether this stat describes a native whiteout. */
int ovl_whiteout(const struct vfs_stat *st);

/** Return the opacity attribute selected for this mount. */
const char *ovl_opaque_name(const struct ovl_fs *fs);

/** Read a backing directory's opaque marker or return a negative errno. */
int ovl_opaque(const struct ovl_fs *fs, unsigned level, void *dir);

/** Read the name of a directory's pending whiteout into a VFS_NAME_MAX + 1 byte
 * buffer, "" for none: 0 or a negative errno. */
int ovl_pending_name(const struct ovl_fs *fs, unsigned level, void *dir, char *name);

/** Return whether a pending whiteout hides an absent backing name. */
int ovl_pending_at(const struct ovl_fs *fs, unsigned level, void *dir, const char *name);

/** Return the base mount, with the type's private state. */
struct vfs_mount *ovl_base(struct vfs_mount *mnt);

/** Bring a directory's listing back to its start, with nothing open. */
void ovl_dir_reset(const struct ovl_fs *fs, struct ovl_file *f);

/** Whether the merged directory `dir` shows no name but "." and "..": 0,
 * -ENOTEMPTY, or another negative errno. The caller holds the mount's
 * namespace lock, under which every name of an overlay changes, and not
 * `fs->tree`, which this takes. */
int ovl_dir_empty(struct ovl_fs *fs, struct ovl_node *dir);

/** Add the listing of a directory to the overlay type. */
void ovl_listing_ops(struct vfs_ops *ops);

/** Whether an overlay handle is backed by its writable upper layer. */
int overlay_upper(const struct vfs_mount *mnt, const void *handle);

/** Whether it is backed by an upper layer on a disk. The pages in memory of a
 * mapping of such a file are found by the overlay's mount and the file's
 * number, as the overlay's writes and syncs look for them, where a mapping of
 * any other file is one of the file behind it. */
int overlay_map_upper(const struct vfs_mount *mnt, const void *handle);

/** The mount of the upper layer of the overlay `mnt`, which takes every change
 * made through it and which it holds until its unmount; NULL for one with no
 * upper layer and for a mount of another type. */
struct vfs_mount *overlay_upper_mount(const struct vfs_mount *mnt);

/** A descriptor on the file of the layer behind the file that `handle` of
 * `mnt` is open on, as the open found it, since a copy-up after it changes
 * neither the handle nor the lower file. NULL on a mount of another type. It
 * lives as long as the handle, so whoever keeps it holds the description of
 * the handle, never the one it names. */
struct fd_entry *overlay_behind(const struct vfs_mount *mnt, void *handle);

/** The file of a layer that shows the node `node` of `mnt` now, in `*real`,
 * which the holds on the node and the mount keep: 1, or 0 on a mount of another
 * type. */
int overlay_shown(const struct vfs_mount *mnt, const void *node, struct vfs_ref *real);

/** Add overlay namespace operations to the registered table. */
void ovl_names_ops(struct vfs_ops *ops);

/** Link a backing node under the destination's normal name locks. */
int ovl_link_real(const struct vfs_ref *dir, const char *name, void *node);

/** Remove the file, or the directory, `name` from the directory `dir` of the
 * upper file system, whose lock it takes: 0 or a negative errno. The type locks
 * the inode, and no hold here keeps one with no other name past the call, since
 * its blocks and its number would then be given back after other writes. */
int ovl_remove_real(const struct vfs_ref *dir, const char *name, int directory);

/** Link a backing node to a free temporary name in the work directory. */
int ovl_stage_link(struct ovl_fs *fs, char *name, void *node);

/** Return whether a name is reserved for overlay metadata. */
int ovl_private_attr(const char *name);

/** Create a temporary backing inode, with none of the ACLs the work
 * directory would give it, and return its name and reference. */
int ovl_stage(struct ovl_fs *fs, char *name, uint32_t mode, uint32_t rdev, const char *target,
              void **node);

/** Remove a staged inode and give back its reference. */
void ovl_unstage(struct ovl_fs *fs, const char *name, uint32_t mode, void *node);

/** Rename an entry in the upper file system under its directory locks. */
int ovl_move(struct ovl_fs *fs, void *from, const char *oldname, void *to, const char *newname,
             uint32_t flags);

/** Copy the node up, if it has no upper inode, and hold that inode for a change
 * as `ovl_upper_hold` does: 0, or a negative errno with no hold, -EINTR when
 * SIGKILL ended the wait for another's copy of it among them. Of two callers
 * one copies and the other waits, and a copy of another file waits for neither.
 * The caller holds the node and no lock but the mount's namespace lock. The
 * change is a writer of the upper mount from before the copy until
 * `ovl_change_end`, as Linux's `ovl_want_write` makes it: the copy and the
 * steps by which a name changes are whole before that mount can be made
 * read-only, or are not begun, with -EROFS. */
int ovl_copy_up(struct vfs_mount *mnt, struct ovl_node *node, struct vfs_ref *upper);

/** End the change that `ovl_copy_up` began: its hold of `*upper` goes, and then
 * its count. The caller holds no lock of a file of the upper layer. */
void ovl_change_end(struct vfs_ref *upper);

#endif
