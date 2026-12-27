/* Models with no captured entry must not silently accept a real record. */
#include "fs/name.h"

/** Admit a change in a model that has no name walks to exclude. */
void vfs_name_lock_changes(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** End the model's change of names. */
void vfs_name_unlock_changes(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Begin a change of names; the model has no walk sequence to move. */
void vfs_name_change_begin(void)
{}

/** End the change of names that vfs_name_change_begin began. */
void vfs_name_change_end(void)
{}

/** No model's file system knows a node's number without its attributes. */
int vfs_node_ino(struct vfs_mount *mnt, void *node, uint64_t *ino)
{
    (void)mnt;
    (void)node;
    (void)ino;
    return -1;
}

/** Without a record nothing is let go of by a name (`fd_ofd_unref`). */
int vfs_name_deleted(const struct vfs_name *name)
{
    if (name) {
        __builtin_trap();
    }
    return 0;
}

/** Without a record no entry is a mount's. */
int vfs_name_mounted(const struct vfs_mount *mnt, const void *dir, const char *leaf)
{
    (void)mnt;
    (void)dir;
    (void)leaf;
    return 0;
}

/** Without a record none is of an entry. */
int vfs_name_is(const struct vfs_name *name, const struct vfs_ref *dir, const char *leaf)
{
    (void)dir;
    (void)leaf;
    if (name) {
        __builtin_trap();
    }
    return 0;
}

/** A name that is not known may be any. */
int vfs_name_one(const struct vfs_name *a, const struct vfs_name *b)
{
    if (a || b) {
        __builtin_trap();
    }
    return 1;
}

/** Without a record no two are of one entry. */
int vfs_name_alike(const struct vfs_name *a, const struct vfs_name *b)
{
    if (a || b) {
        __builtin_trap();
    }
    return 0;
}

/** Without a record no name of a file is let go of. */
void vfs_name_unused(struct vfs_mount *mnt, void *node, const struct vfs_name *name)
{
    (void)mnt;
    (void)node;
    if (name) {
        __builtin_trap();
    }
}

void vfs_name_put(struct vfs_name *name)
{
    if (name) {
        __builtin_trap();
    }
}

struct vfs_name *vfs_name_ref(struct vfs_name *name)
{
    if (name) {
        __builtin_trap();
    }
    return name;
}

int vfs_name_capture(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out)
{
    (void)parent;
    (void)leaf;
    *out = 0;
    return 0;
}
