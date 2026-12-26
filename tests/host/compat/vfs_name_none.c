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
