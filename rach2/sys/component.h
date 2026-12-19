/*
 * component.h: the parts of the kernel that register themselves at boot,
 * each from its own directory, and the step that starts them.
 */
#ifndef _COMPONENT_H_
#define _COMPONENT_H_

/*
 * A part kept in a directory of its own names its sources in that
 * directory's sources.mk, which rach2/sources.mk includes, and has a start,
 * declared here and called by `components_start`, which registers what the
 * part adds through the kernel's registration points:
 *
 *   * system calls, `syscall_register` (syscall.h);
 *   * file system types, `vfs_register_type`, and their operations
 *     `flush`, `map` and `umount_begin` (fs/vfs.h);
 *   * /proc/sys files, `sysctl_register`, and files of each /proc/<pid>,
 *     `proc_file_register` (fs/synthfs.h);
 *   * the hooks of fork, exec, exit and the charges of time and memory
 *     (proc/proc_hooks.h), and the device hook (fs/devfs.h);
 *   * packet hooks and forwarding (network/net_hook.h), netlink protocols
 *     (network/socket/netlink.h) and kinds of link (network/driver/netdev.h).
 *
 * Every registration is made here, at boot, before process 1 runs and after
 * the system call tables, the root, the stack and the drivers are up, so
 * that nothing registered is ever seen half made.
 */

/** Register what the kernel's own files add through the same points, the
 * namespaces' /proc/sys files (`ns_start`, proc/ns.h), /proc/PID/oom_score
 * (`mem_start`, mm/pressure.h), the overcommit policy's /proc/sys files
 * (`commit_start`, mm/commit.h), zswap's parameters and counts
 * (`zswap_start`, mm/zswap.h) and the calls that make a mount in steps
 * (`mountapi_start`, fs/vfs.h), start kueventd (`sysfs_dev_start`,
 * fs/sysfs_dev.h), then start each part below, in the order of this list. */
void components_start(void);

/* The starts, each in its part's directory. */
void cgroup_start(void);      /* proc/cgroup/ */
void controllers_start(void); /* proc/controllers/ */
void device_bpf_start(void);  /* proc/device-bpf/ */
void fuse_start(void);        /* fs/fuse/ */
void virtiofs_start(void);    /* fs/virtiofs/ */
void overlay_start(void);     /* fs/overlay/ */
void veth_start(void);        /* network/veth/ */
void bridge_start(void);      /* network/bridge/ */
void filter_start(void);      /* network/filter/ */
void uring_start(void);       /* io/uring/ */

#endif
