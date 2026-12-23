/* Whether a process has a directory as its working directory or its root
 * (fs/pathbuf.h) for a host test of one thread, over its `proc_list`. */
#include "fs/pathbuf.h"
#include "fs/vfs.h"
#include "proc/process.h"

/** 1 when a record on the list has `node` of the mount `mnt` as its root,
 * with `root`, or else as its working directory. */
int proc_dir_held(const struct vfs_mount *mnt, const void *node, int root)
{
    const process_t *p;

    for (p = proc_list; p; p = p->next) {
        const struct fs_struct *fs = p->fs;

        if (fs && (root ? fs->root_mnt : fs->cwd_mnt) == mnt &&
            (root ? fs->root_node : fs->cwd_node) == node) {
            return 1;
        }
    }
    return 0;
}
