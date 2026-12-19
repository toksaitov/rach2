/* The cgroup2 mount and its control files. */
#ifndef RACH2_CGROUP2_H
#define RACH2_CGROUP2_H

#include "../../proc/cgroup/tree.h"

struct vfs_mount;
struct vfs_stat;

enum cg2_file {
    CG2_DIR,
    CG2_PROCS,
    CG2_THREADS,
    CG2_CONTROLLERS,
    CG2_SUBTREE,
    CG2_TYPE,
    CG2_EVENTS,
    CG2_KILL,
    CG2_STAT,
    CG2_CPU_STAT,
    CG2_IO_PRESSURE,
    CG2_MEM_PRESSURE,
    CG2_CPU_PRESSURE,
    CG2_CONTROLLER_FILE
};

/** Register cgroup2 and the system mount point at boot. */
void cgroup2_start(void);

/** Mount the hierarchy at /sys/fs/cgroup after controller registration. */
void cgroup2_mount_boot(void);

/** Fill the attributes of a node, including the directory or file type. */
void cgroup2_attrs(const struct cgroup_node *node, struct vfs_stat *st);

/** Read a built-in control file. */
int32_t cgroup2_read_control(struct cgroup_node *node, void *buf, uint32_t count, uint64_t offset);

/** Apply a built-in write to a control file. The bytes are in kernel memory. */
int32_t cgroup2_write_control(struct vfs_mount *mnt, struct cgroup_node *node, const char *buf,
                              uint32_t count);

/** Check permission to move from source to dst, through mnt. */
int cgroup2_may_move(struct vfs_mount *mnt, struct cgroup *source, struct cgroup *dst);

/** Post an inotify modification of a controller's file in group to each
 * mounted view, as Linux's cgroup_file_notify, with the big lock held. */
void cgroup2_file_changed(struct cgroup *group, const struct cgroup_file *file);

/** Post an inotify modification of the group's cgroup.events to each
 * mounted view, for a change of its frozen state, with the big lock held. */
void cgroup2_events_changed(struct cgroup *group);

/** Find the group whose directory the caller's descriptor fd has open, as
 * Linux's cgroup_get_from_fd finds it for bpf(2). Return 0 with the group,
 * which the descriptor holds for the call, in *out, -EBADF for a descriptor
 * that is not of a cgroup2 directory, or -ENOENT for a removed group. */
int cgroup2_fd_group(int fd, struct cgroup **out);

/** Return nonzero if nsdelegate is enabled for the unified hierarchy. */
int cgroup2_nsdelegate(void);

#endif
