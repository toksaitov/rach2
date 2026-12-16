/* Overlay nodes and the underlying directories they hold. */

#ifndef RACH2_OVERLAY_H
#define RACH2_OVERLAY_H

#include "../vfs.h"

#define OVL_LAYERS   33
#define OVL_TEMP_LEN 15
#define OVL_TYPE     0170000u
#define OVL_DIR      0040000u
#define OVL_REG      0100000u
#define OVL_LINK     0120000u
#define OVL_CHR      0020000u

struct ovl_node {
    struct ovl_node *next;
    struct ovl_node **prev; /* NULL after its name is removed */
    struct ovl_node *parent;
    uint32_t refs;
    unsigned first; /* first visible backing node, 0 for the upper */
    void *real[OVL_LAYERS];
    char name[VFS_NAME_MAX + 1];
};

struct ovl_fs {
    struct vfs_ref layer[OVL_LAYERS]; /* upper, then lowers in lookup order */
    struct vfs_ref work;
    struct ovl_node *nodes; /* held names only, excluding the root */
    unsigned layers;
    uint32_t serial;
    int userxattr;
};

struct ovl_file {
    struct ovl_node *node;
    struct vfs_mount *real_mount;
    void *real_handle;
    unsigned layer;
    void *dir_handle; /* open handle of the current directory layer */
    unsigned dir_level;
    uint32_t dir_cursor; /* backing directory position */
    uint32_t dir_pos;    /* merged directory position */
};

extern const struct vfs_type vfs_overlay_type;

/** Drop one reference to a held overlay node. */
void ovl_put(struct vfs_mount *mnt, void *node);

/** Forget a name while retaining the node for its existing holders. */
void ovl_forget(struct ovl_node *node);

/** Look up one visible child, returning a held node on success. */
int ovl_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **result);

/** Look up one backing child, returning its held node and stat if requested. */
int ovl_child(struct vfs_mount *layer, void *dir, const char *name, void **node,
              struct vfs_stat *st);

/** Release the reference returned by a backing lookup. */
void ovl_put_real(struct vfs_mount *layer, void *node);

/** Return whether this stat describes a native whiteout. */
int ovl_whiteout(const struct vfs_stat *st);

/** Return the opacity attribute selected for this mount. */
const char *ovl_opaque_name(const struct ovl_fs *fs);

/** Read a backing directory's opaque marker or return a negative errno. */
int ovl_opaque(const struct ovl_fs *fs, unsigned level, void *dir);

/** Return whether a pending whiteout hides an absent backing name. */
int ovl_pending_at(const struct ovl_fs *fs, unsigned level, void *dir, const char *name);

/** Return the base mount, with the type's private state. */
struct vfs_mount *ovl_base(struct vfs_mount *mnt);

/** Close a directory stream's active backing layer and reset its position. */
void ovl_dir_reset(const struct ovl_fs *fs, struct ovl_file *f);

/** Whether an overlay handle is backed by its writable upper layer. */
int overlay_map_upper(const struct vfs_mount *mnt, const void *handle);

/** Add overlay namespace operations to the registered table. */
void ovl_names_ops(struct vfs_ops *ops);

/** Link a backing node under the destination's normal name locks. */
int ovl_link_real(const struct vfs_ref *dir, const char *name, void *node);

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

/** Return the upper inode after copying the named node up, if needed. */
int ovl_copy_up(struct vfs_mount *mnt, struct ovl_node *node);

#endif
