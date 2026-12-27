#ifndef _PROCFS_H_
#define _PROCFS_H_

/*
 * procfs: the files of /proc and /sys, made from the kernel's tables when
 * they are opened, the targets of their links, and the inode numbers stat
 * gives them; the classification of their paths is synthfs.h's. A `pid`
 * argument is the kernel's id of a process or thread, as
 * `procfs_resolve_pid` and `procfs_resolve_id` give it, unless its comment
 * says otherwise.
 */

#include "../lib/kint.h"

struct vpath;
struct synth_view;
struct fd_entry;
struct synth_owner;
struct vfs_ref;
struct synth_dir;
struct vfs_mount;
struct procfs_text;

/*
 * The appenders of a registered file's text (`proc_file_register`,
 * synthfs.h), procfs's own. Each leaves room for a NUL after the text and,
 * when the heap has no room, appends nothing and marks the text, which the
 * open then refuses with ENOMEM, never served short.
 */

/** Append the character `c`. */
void procfs_put_char(struct procfs_text *t, char c);
/** Append the string `s`. */
void procfs_put_str(struct procfs_text *t, const char *s);
/** Append `v` in decimal, with a minus for a negative. */
void procfs_put_int(struct procfs_text *t, long v);
/** Append `v` in decimal. */
void procfs_put_u64(struct procfs_text *t, uint64_t v);

/** Judge a retained proc directory by its inode mode and permission hook.
 * A gone process base, task listing or fdinfo directory gives ESRCH. */
int proc_held_dir_permission(const struct vpath *vp, const struct synth_owner *own, int want,
                             int real);

/** Put into the high word of `*ino`, the number that stat reports of the /proc
 * node `vp`, the lifetime of the process or thread the node is of (`serial`,
 * proc/process.h), taken from `own`, the kept owner of a held directory or of
 * the one that a held file was found in (`vfs_proc_file_owner`), when it is not
 * NULL: 0, or -ENOENT when there is no such process. The numbers of /proc have
 * 32 bits and pass to the next process with the pid, so inotify keeps a watch
 * by this one, which does not, as Linux keeps it by an inode that is the
 * process's own. A node of no process keeps the number it has. */
int procfs_watch_ino(const struct vpath *vp, const struct synth_owner *own, uint64_t *ino);

/** The number by which inotify knows the node of /proc or /sys in `ref`, which
 * the caller holds, into `*ino`: the one that stat reports, a device's link of
 * /sys taken for the directory it leads to, and of a process's node with the
 * process's lifetime (`procfs_watch_ino`). 0, or a negative errno for one that
 * is gone. May sleep. In syscall_fs.c. */
int synth_node_ino(const struct vfs_ref *ref, uint64_t *ino);

/* st_dev for /proc nodes, distinct from KRFFS (0) and devfs (DEVFS_FSID). */
#define PROCFS_FSID 6u
/* The device number /sys reports for its nodes. */
#define SYSFS_FSID  7u
/* The device number of a namespace's file, which /proc/<pid>/ns's links
 * reach, Linux's nsfs's 0:4. */
#define NSFS_DEV    4u
/* The device numbers of a socket, of a pipe and of any other descriptor that
 * has no file system, as Linux's sockfs, pipefs and anon_inodefs have one
 * each: no mount has them, so that the pair of device and inode number of
 * such a descriptor is never a file's. */
#define SOCKFS_DEV  8u
#define PIPEFS_DEV  14u
#define ANONFS_DEV  15u

/** Give kid's number in the proc mount's namespace, or zero if invisible.
 * A zero namespace selects the caller's view for an unmounted path. */
uint32_t procfs_pid_number(uint32_t kid, uint32_t pidns_ino);

/** The kernel's id of the process or thread whose /proc directory has the
 * number `pid` in the given PID namespace, or of the caller's process for
 * SYNTH_PID_SELF; -1 when there is none that has not been reaped. */
int procfs_resolve_pid(int pid, uint32_t pidns_ino);

/** Whether the caller may see process `pid`'s memory map and descriptors,
 * as Linux's ptrace check with PTRACE_MODE_FSCREDS asks: a thread of its
 * own process, a privileged caller, or one whose file-system user and group
 * IDs are each of the process's three, while the process is dumpable and
 * not privileged. 0 when there is no such process. */
int procfs_may_read(int pid);

/**
 * Whether hidepid= of the proc mount of view `v` hides the process or
 * thread `pid`, a kernel's id, from the caller, where the mount hides what
 * `least` names, PROC_HIDE_NOACCESS for what is in its directory and
 * PROC_HIDE_INVISIBLE for the directory: never from a caller who may trace
 * it, nor, but for PROC_HIDE_PTRACEABLE, from one in the mount's group. As
 * Linux's `has_pid_permissions`.
 */
int procfs_hides(const struct synth_view *v, int pid, uint32_t least, int use_real);

/** `procfs_may_read`, judged with `use_real` by the caller's real user and
 * group IDs and with privilege only for a real user ID of 0, as access(2)'s
 * credentials have it (`do_faccessat`, fs/open.c:439-460). */
int procfs_may_read_as(int pid, int use_real);

/** Whether process `pid` is the caller's own, a thread of the caller's
 * thread group, as Linux's same_thread_group asks: 1 or 0, 0 when there is
 * no such process. */
int procfs_same_group(int pid);

/** Return the kernel PID retained by an open proc inode, or -1 after
 * that PID lifetime ends. The process may end once it is given. */
int procfs_held_pid(const struct synth_owner *own);

struct synth_dir;
/** Return the directory's coordinates in the proc mount's PID namespace, or
 * -ENOENT if the retained task has exited or has no name in the mount. */
int procfs_dir_coords(const struct synth_dir *sd, int *pid, int *tid);

/** Replace a canonical proc directory name with its path through mnt.
 * Return zero, -ENOENT outside a bind root, or -ENAMETOOLONG. */
int procfs_dir_name(const struct vfs_mount *mnt, char *path, int cap);

/** Write a held proc directory's path relative to its mount root.
 * Return the byte count, or a negative errno. The string is terminated. */
int procfs_dir_relative(const struct synth_dir *sd, const struct vfs_mount *mnt, char *buf,
                        int cap);

/** The mode of the file `procfile` of a process's directory when only its
 * owner may open it, Linux's: 0400 for environ, auxv and syscall, 0600 for
 * mem; 0 for a file of another mode. */
uint32_t procfs_owner_mode(int procfile);

/** The id of the process, or of the thread for a path under
 * /proc/<pid>/task/<tid> or /proc/thread-self, whose files the path `vp`
 * shows; -1 when the process is gone or the thread is not one its task
 * directory lists: a thread of another process, or one that has ended other
 * than the leader. */
int procfs_resolve_id(const struct vpath *vp);

/** The link count of process `pid`'s task directory: 2 and one for each of
 * its live threads. */
uint32_t procfs_task_links(int pid);

/** The number of descriptors process `pid` has open or an unfinished open
 * has reserved, the size Linux's getattr gives its /proc/<pid>/fd directory:
 * 0 for a process with no descriptor table, a zombie's, and -ENOENT once the
 * process is gone. */
int procfs_fd_count(int pid);

/**
 * Open the file of /proc or /sys at the path `vp`, with open(2)'s `flags`,
 * in the calling process's table. Returns the descriptor or a negative
 * errno: -ENOENT for a file of a process that is gone, -EEXIST for O_CREAT
 * with O_EXCL, -ENOTDIR for O_DIRECTORY, -EACCES for an open for writing or
 * with O_CREAT of a file that takes no write, and for a caller who may not
 * open the file as it asks, -ENOMEM when the heap has no room for the text,
 * -EOVERFLOW for a /proc/disk text past its bound, or the error of making
 * the text, such as -EACCES for the memory of a process the caller may not
 * read.
 *
 * A file is a snapshot: its text is made at the open, and every read of the
 * open file description is served from it until the last close. The files
 * a write reaches have descriptors of their own, whose reads and writes
 * reach the value as it is then: /proc/<pid>/oom_score_adj and
 * /proc/<pid>/mem, and, opened for writing, a writable /proc/sys or /sys
 * file and /proc/<pid>/uid_map, gid_map and setgroups.
 */
int procfs_open(const struct vpath *vp, int flags);

/** The inode of /proc/irq for vector -1, its vector's directory at attr 0,
 * or its requested and effective mask files at attrs 1 and 2. */
uint32_t procfs_ino_irq(int vector, int attr);

/** The inode of /proc/irq. */
uint32_t procfs_ino_irqdir(void);

/** Whether an enabled message owns `vector`, under the PCI message lock. */
int procfs_irq_exists(int vector);

/** Whether `e` is a descriptor of a /proc/PID/mem, whose offset is an
 * address. */
int procfs_is_mem(const struct fd_entry *e);

/**
 * A copy of the descriptor /proc/<pid>/fd/<fd> names into `*out`, for a caller
 * that may trace the process, by its real ids with `use_real`: it is judged
 * and the copy taken as one program has them, as Linux's `call_proc_get_link`
 * does. The caller gives the copy back with `fd_peek_drop`. 0, -EACCES for a
 * caller that may not, or -ENOENT for no such process or no such open
 * descriptor. May sleep.
 */
int procfs_fd_hold(int pid, int fd, int use_real, struct fd_entry *out);

/**
 * The target of /proc/<pid>/fd/<fd> into `buf` of `cap` bytes, at least
 * one, cut to `cap` - 1 bytes and NUL-terminated. Returns its length, an
 * error of `procfs_fd_hold`, or -ENOMEM.
 */
int procfs_readlink_fd(int pid, int fd, char *buf, int cap);

/** The text of the link in /proc/PID/fd of the descriptor `e`, which the caller
 * holds, into `buf`, as `procfs_readlink_fd` makes it of a descriptor's number:
 * its length, with the text and its NUL cut at `cap` bytes, or -ENOMEM. */
int procfs_fd_text(struct fd_entry *e, char *buf, int cap);

/**
 * The target of the link of the descriptor `e`, which the caller holds, into
 * `buf` of `cap` bytes, when `e` is a node of /dev or an anonymous object,
 * whose names do not change while it is open: its length, NUL-terminated; 0 for
 * any other descriptor or a name that does not fit; or -ENOMEM. Takes no lock.
 */
int procfs_object_path(const struct fd_entry *e, char *buf, int cap);

/** The path of the file `vp` of /proc or /sys, no directory and no link, from
 * the root of the mount table, with the ids of its mount's PID namespace, into
 * `out` of `cap` bytes: 0, -ENAMETOOLONG or -ENOMEM. Whether the file is still
 * there is for the caller to ask. */
int procfs_file_path(const struct vpath *vp, char *out, int cap);

/**
 * The target of /proc/<pid>/exe, the path of the program `pid` runs, into
 * `buf` of `cap` bytes with no terminator: the present path of the program's
 * selected entry, relative to the reader's root, followed by " (deleted)"
 * after that entry is removed, even if another hard link survives. Types
 * without a recorded entry use their per-node path and link count; the
 * saved exec path is used when no present path can be read.
 * Its length, -ENOENT for no such process or no program, -EACCES for a
 * caller that may not read the process's memory, as Linux asks a ptrace
 * read check of the reader, or -ENOMEM, with which a call waits for reclaim
 * and runs again.
 */
int procfs_readlink_exe(int pid, char *buf, int cap);

/** The same text without the " (deleted)": the name an execve of the link
 * gives its new image. */
int procfs_exe_name(int pid, char *buf, int cap);

/**
 * The text of /proc/self, the caller's process ID, or of /proc/thread-self,
 * "PID/task/TID" of the calling thread, as the PID namespace of `vp`'s mount
 * numbers them (`synth_self_link`), into `buf` of `cap` bytes with no
 * terminator, cut to fit. Returns its length, -ENOENT for a caller that
 * namespace does not see, or -EINVAL for `vp` that is neither link.
 */
int procfs_readlink_self(const struct vpath *vp, char *buf, int cap);

/**
 * The text of /proc/<pid>/cwd, or of /proc/<pid>/root with `root` set, into
 * `buf` of `cap` bytes: the present path of the working directory, or of the
 * directory chroot or pivot_root made the root, from the caller's own root as
 * exe's is (`dpath_seen`). So the caller's own cwd reads as getcwd gives it,
 * less its "(unreachable)", and the root "/" for a caller that shares it, and
 * "/" when neither made one. Returns the length, -ENOENT for a process that is
 * gone, -EACCES for a caller that may not read its memory, as Linux asks of
 * these links what it asks of exe, -ENOMEM, or the error of finding the
 * root's path (`vfs_node_path`).
 */
int procfs_readlink_dir(int pid, int root, char *buf, int cap);

/** The path of the calling process's root from the root of the mount table,
 * into the VFS_PATH_MAX bytes at `out`: "/" for a process with no root of its
 * own. 0; -EBUSY for a root on a mount being unmounted; or the error
 * `vfs_node_path` gives for the root. May sleep. */
int procfs_root_path(char *out);

/**
 * The target of /proc/<pid>/ns/<kind>, "KIND:[INUM]", into `buf` of `cap`
 * bytes with no terminator; `kind` is one of proc/ns.h's NS_ values.
 * Returns its length, -ENOENT for no such process or namespace, or -EACCES
 * for a caller that may not read the process's memory.
 */
int procfs_readlink_ns(int pid, int kind, char *buf, int cap);

/** Open process `pid`'s namespace of `kind` with open(2)'s `flags`: a
 * descriptor on the namespace (`nsfs_open`), -ENOENT, or -EACCES as for the
 * link's text, and for an open for writing. */
int procfs_open_ns(int pid, int kind, int flags);

struct ns_common;
/** Process `pid`'s namespace of `kind` in `*out`, with a reference the
 * caller drops with `ns_put`, as following /proc/<pid>/ns/<kind> reaches
 * it: 0, or -ENOENT or -EACCES as for the link's text, with `*out` NULL.
 * The caller is judged by its real ids with `use_real`. May sleep. */
int procfs_ns_hold(int pid, int kind, int use_real, struct ns_common **out);

/**
 * The file /proc/<pid>/exe reaches, which the resolver goes on from: the
 * mount and the node of the program's file the process's address space keeps
 * (`mm_exe_open`), counted and held for the caller, which gives them back with
 * `vfs_desc_close`, since the process's end may let go of the file at any
 * moment. With `entry`, `*entry` is the entry the same program was selected by,
 * held, or NULL if none is recorded. 0, -ENOENT for no such process or no
 * program, or -EACCES as for the link's text, with nothing held and `*entry` as
 * it was. May sleep.
 */
struct vfs_name;
int procfs_exe_file(int pid, struct vfs_ref *out, struct vfs_name **entry, int use_real);

/**
 * The object the /proc link `vp` refers to, which the resolver goes on from
 * when more of a path comes after the link: for /proc/PID/fd/N, the mount and
 * the node of the file or directory the descriptor is open on; for
 * /proc/PID/cwd and root, those of the process's working directory and root.
 * The mount is counted and the node held under the lock of the descriptor table
 * or of the process's directories, since a close and the process's end let go
 * of them, and the caller gives them back with `vfs_desc_close`. A positive
 * length gives a pathname in buf, with no node: when out->mnt is set the name
 * is relative to that mount's root, and the mount is counted for the caller,
 * who gives it back with `vfs_desc_drop`; otherwise it is absolute.
 * Returns 0 with an object, the path's length, or a negative errno: -ENOENT for
 * no such process or descriptor, -EACCES for a caller that may not read the
 * process's memory, as Linux asks a ptrace read check of these links, and
 * -ENOTDIR for a descriptor on anything that is neither a file nor a directory,
 * a pipe, a socket or a device, which no path goes on past.
 */
int procfs_link_target(const struct vpath *vp, struct vfs_ref *out, char *buf, int cap,
                       int use_real);

/* What a descriptor link is followed for (`procfs_fd_ref`). */
#define PROCFS_FD_DIR    0 /* chdir: a directory */
#define PROCFS_FD_MOUNT  1 /* a mount's target or unmount: any node in the namespace */
#define PROCFS_FD_SOURCE 2 /* a bind's source, which may have lost its name */
#define PROCFS_FD_TREE   3 /* a mount's, which may be in a detached tree */

struct fd_kept;

/**
 * Follow a descriptor link, subject to the proc ptrace check, for `how`.
 * Return 0 with the node held and its mount entered, and the descriptor's
 * copy kept in `*kept` (`fd_keep`), which the caller releases with
 * `fd_unkeep` once it has released the node and every lock. If `path` is
 * given, write the node's mount-table path there, of VFS_PATH_MAX bytes, or for
 * chdir an empty one for a directory that was removed. For a mount operation,
 * return -EINVAL if the descriptor has no node or its mount is outside the
 * caller's namespace, and -ENOENT for a file whose name was removed unless
 * `how` is PROCFS_FD_SOURCE. For chdir, return -ENOTDIR if the descriptor
 * holds no directory node. On an error nothing is held. May sleep.
 */
int procfs_fd_ref(const struct vpath *vp, struct vfs_ref *out, char *path, int how,
                  struct fd_kept **kept);

/** `procfs_fd_ref` for the caller's own descriptor `fd`, which no path
 * names: -EBADF when it is not open. */
int procfs_own_fd_ref(int fd, struct vfs_ref *out, char *path, int how, struct fd_kept **kept);

/** The listing of the process directories: the kernel's id of the process
 * with the least number at or above `*number` in the PID namespace of the
 * view `v`, among those the caller sees there, one for each thread group;
 * `*number` is set to its number. -1 past the last. A listing goes on from
 * the number after the one it gave, so a process that ends meanwhile moves
 * no other, as with Linux's `next_tgid`. */
int procfs_next_pid(uint32_t *number, const struct synth_view *v);

/*
 * The inode numbers stat gives /proc and its files outside /proc/<pid>, one
 * function for each, named for the file: /proc itself (`procfs_ino_dir`),
 * the links /proc/self and /proc/thread-self,
 * /proc/cmdline, /proc/net and /proc/net/dev (`procfs_ino_netdir`,
 * `procfs_ino_netdev`), /proc/disk, /proc/stat (`procfs_ino_statsys`) and
 * the rest. Each number is fixed.
 */
uint32_t procfs_ino_dir(void);
uint32_t procfs_ino_self(void);
uint32_t procfs_ino_thread_self(void);
uint32_t procfs_ino_cmdline(void);
uint32_t procfs_ino_netdir(void);
uint32_t procfs_ino_netdev(void);
uint32_t procfs_ino_disk(void);
uint32_t procfs_ino_uptime(void);
uint32_t procfs_ino_statsys(void);
uint32_t procfs_ino_meminfo(void);
uint32_t procfs_ino_cpuinfo(void);
uint32_t procfs_ino_loadavg(void);
uint32_t procfs_ino_diskstats(void);
uint32_t procfs_ino_version(void);
uint32_t procfs_ino_partitions(void);
uint32_t procfs_ino_vmstat(void);
uint32_t procfs_ino_slabinfo(void);
uint32_t procfs_ino_swaps(void);
uint32_t procfs_ino_locks(void);
uint32_t procfs_ino_lockdep(void);
uint32_t procfs_ino_lockdep_stats(void);
uint32_t procfs_ino_global(int kind);
/** The inode of the /proc/sys entry `entry`, and of /proc/sys itself. */
uint32_t procfs_ino_sys(int entry);
uint32_t procfs_ino_sysdir(void);
uint32_t procfs_ino_mounts(void);
uint32_t procfs_ino_usb(void);
uint32_t procfs_ino_audio(void);
uint32_t procfs_ino_loop(void);
uint32_t procfs_ino_interrupts(void);
uint32_t procfs_ino_console(void);
uint32_t procfs_ino_filesystems(void);
uint32_t procfs_ino_devices(void);
uint32_t procfs_ino_netroute(void);
uint32_t procfs_ino_netarp(void);
uint32_t procfs_ino_nettcp(void);
/** The inode of the /proc/net file of origin `origin`, one with a name from
 * `synth_net_name`: those `synth_net_file` gives and the two files of
 * /proc/net/stat. */
uint32_t procfs_ino_net(int origin);
struct vfs_mount;
/** The device stat gives the files of the mount `m`, entry `i` of the
 * table (`vfs_fill_stat64`): its record's `source_dev` when it has one, the
 * node of /dev it was mounted from, in Linux's encoding, or the number its
 * type gave it, as a devpts instance's; 0 on the KRFFS root; else the
 * synthetic types' own numbers, and the entry's index plus 16 for any other
 * mount. It reads the record alone, so a walk of the table may ask it of a
 * mount being made or unmounted, and needs no lock for a mount of a type
 * with no device, whose source is any text. */
uint32_t procfs_mount_dev(int i, const struct vfs_mount *m);

/** The name of the `idx`-th file system type /proc/filesystems lists, in
 * `*name`, which sysfs(2) numbers the types by: 1 when the type stands on
 * no device, 0 when it does, or -1 past the last. */
int procfs_filesystem_at(int idx, const char **name);

/** The id /proc/PID/mountinfo gives the mount `m`, its entry's index plus
 * one, which statx reports as STATX_MNT_ID; 0 for NULL or a mount not in
 * the table. */
uint32_t procfs_mount_id(const struct vfs_mount *m);

/** The id of the /dev, /proc, /sys or devpts mount a file of device `dev`,
 * DEVFS_FSID, PROCFS_FSID, SYSFS_FSID or an instance's `pts_dev`, is on:
 * `hint`'s when its files are of that device, else the first such mount the
 * caller sees; 0 for another device. */
uint32_t procfs_synth_mount_id(uint64_t dev, const struct vfs_mount *hint);

/** The inode of /proc/net/stat. */
uint32_t procfs_ino_netstatdir(void);
/** The inodes of /proc/sysvipc and of its file of origin `origin`. */
uint32_t procfs_ino_sysvipcdir(void);
uint32_t procfs_ino_sysvipc(int origin);
/** The inodes of /proc/acpi and of /proc/acpi/call. */
uint32_t procfs_ino_acpidir(void);
uint32_t procfs_ino_acpicall(void);
/** The inodes of /proc/fs and of /proc/fs/lockwait. */
uint32_t procfs_ino_fsdir(void);
uint32_t procfs_ino_lockwait(void);
/** The inode of /proc/pressure's file of resource `res` (mm/psi.h), or of
 * /proc/pressure with `res` -1. */
uint32_t procfs_ino_pressure(int res);
uint32_t procfs_ino_pressuredir(void);
/** The inode of /proc/asound's file `file`, as hdmi_audio_proc_text numbers
 * them, or with `file` negative of /proc/asound, `card` -1, or of its card0,
 * `card` 0; and that of /proc/asound. */
uint32_t procfs_ino_asound(int file, int card);
uint32_t procfs_ino_asounddir(void);
/** The inode of /proc/bus/input's file `file` (evdev.h's EVDEV_PROC_), or
 * with `file` negative of /proc/bus, `dir` -1, or of its input, `dir` 0;
 * and that of /proc/bus. */
uint32_t procfs_ino_bus(int file, int dir);
uint32_t procfs_ino_busdir(void);

/** Whether `e`, a descriptor of type FD_TYPE_PROC, is open on a file of
 * /sys, which fstat and fstatfs report as sysfs's. */
int procfs_fd_is_sys(struct fd_entry *e);

/** The inode of the /sys directory `node`, with its device `key`, when
 * `file` is 0, and of its attribute `file` - 1 when `file` is positive; a
 * PCI function or a USB device has its uevent as `file` 1 and its link as
 * `file` 2. */
uint32_t sysfs_ino(int node, int key, int file);

/** The key of the `n`th device of `node`, SYSFS_PCI_DEVICE,
 * SYSFS_USB_DEVICE or SYSFS_CPUN, counting from zero, or -1 when there are
 * no more. */
int sysfs_device_key(int node, int n);

/** Whether the device, interface, disk node or processor `key` of the keyed
 * /sys directory `node` (SYSFS_KEYED) is there. */
int sysfs_device_exists(int node, int key);

/** Whether the PCI function `key` is there and of the VGA class, so that
 * its directory has boot_vga. */
int sysfs_pci_is_vga(int key);

/** The length in bytes of standard BAR `bar` of the PCI function `key`, 0
 * for a BAR that decodes nothing or a function that is not there. */
uint64_t sysfs_pci_bar_size(int key, int bar);

/** Whether the file `attr` of the directory of the PCI function `key` is
 * there: boot_vga for a VGA function alone, resourceN for a BAR with a
 * length alone, resourceN_wc for a prefetchable memory BAR with
 * write-combining available, and every other file always. */
int sysfs_pci_attr_present(int key, int attr);

/** The inode an open descriptor of /proc or /sys, `e`, has by the file it
 * was opened on, so that fstat reports what the stat of its path does; 0
 * when `e` is no such descriptor. */
uint32_t procfs_fd_ino(struct fd_entry *e);

/** The inode of the node `vp` under /proc/PID of the process or thread of the
 * kernel's id `id`: one for each of its directories, files and links, and
 * others for the same under PID's `task`, so that a walk of the tree meets no
 * directory inside itself. It takes the low 21 bits of `id`, and of a
 * descriptor's number the low six. */
uint32_t procfs_ino_node(const struct vpath *vp, int id);

/** The owner of a node of process `pid` under /proc, whose full type and
 * permission bits are `mode`: its effective IDs for a directory of mode
 * 0555, even after the address space is gone, and for any other node while
 * its address space is dumpable; root otherwise. Returns 0,
 * with the IDs in `*uid` and `*gid`, or -ENOENT for no such process. */
int procfs_pid_owner(int pid, uint32_t mode, uint32_t *uid, uint32_t *gid);

/** The owner of the files of process `pid` under /proc,
 * whose effective user ID may write its oom_score_adj beside a privileged
 * caller: the process's effective user and group IDs while it has an address
 * space that is dumpable, and 0 otherwise. 0, or -ENOENT when there is no
 * such process. */
int procfs_oom_owner(int pid, uint32_t *uid, uint32_t *gid);

/** Give the descriptors open on the node `vp` names the owner a lookup of
 * its path gives it now, as Linux's lookup sets the owner of the inode they
 * share, when its inode keeps that owner (struct synth_owner): a file of
 * /proc/<pid> outside its net directory, a descriptor's fdinfo file, a
 * process's fd, fdinfo or task directory, or its exe, cwd, root, descriptor
 * or namespace link. Returns -ENOENT and detaches held descriptor inodes
 * when their slot is closed, leaving their metadata as it was. Otherwise
 * returns 0. */
int procfs_lookup_owner(const struct vpath *vp);

/** Put `o`, the zeroed record of a descriptor just opened on the node `vp`
 * names, on the list of kept owners when that node's inode keeps its owner
 * (`procfs_lookup_owner`), and give it and the node's other records the
 * owner of this lookup, the open's. Any other node, or a process gone,
 * leaves `o` off the list, with `kept` 0. */
void procfs_owner_keep(struct synth_owner *o, const struct vpath *vp);

/** Register a new holder of a retained inode, including after task exit. */
void procfs_owner_copy(struct synth_owner *to, const struct synth_owner *from);

/** Check search or open of a proc descriptor directory with the selected
 * filesystem IDs. Returns 0, -EACCES, or -ENOENT for a process gone. */
int procfs_fd_dir_access(int kind, int pid, int want, int use_real);

/** The type and mode of the link /proc/`pid`/fd/`fd`, into `*mode`, as
 * Linux's `tid_fd_update_inode` sets them from the descriptor's access
 * (fs/proc/fd.c:122-133): S_IFLNK with read and execute for the owner when
 * the descriptor reads, write and execute when it writes, and no bit for an
 * O_PATH one. 0, or -ENOENT when the process or the descriptor is gone. */
int procfs_fd_link_mode(int pid, int fd, uint32_t *mode);

/** The inode number of descriptor link `vp` for the resolved process
 * `id`, distinct from any earlier unlinked inode whose holder remains. */
uint32_t procfs_fd_link_ino(const struct vpath *vp, int id);

/** Store the owner `uid` and group `gid` a chown of the descriptor's link
 * `vp` gives it, -1 keeping one, in every kept owner of its node, as Linux's
 * `proc_setattr` stores them in the inode until a lookup sets them again:
 * the node `held` keeps when it is on the list, and otherwise the node `vp`
 * names now. */
void procfs_owner_chown(const struct vpath *vp, const struct synth_owner *held, uint32_t uid,
                        uint32_t gid);

/** Take `o` off the list of kept owners, if it is on it, under the list's own
 * lock; at the last close of the description that holds it, before its record
 * is freed. */
void procfs_owner_drop(struct synth_owner *o);

/** The owner of a descriptor open on a file of /proc/<pid> or an fdinfo
 * file, into `*uid` and `*gid`: what the last lookup of its path gave it
 * (`procfs_lookup_owner`), the open's own among them, which a change of the
 * process's dumpable flag or IDs since then leaves as it was, and which
 * stays once the process is gone. Returns 1 for oom_score_adj, uid_map,
 * gid_map, setgroups and comm, whose mode lets the owner write them, and 0
 * for another file; -1 when `e` is no such descriptor. */
int procfs_fd_owner(struct fd_entry *e, uint32_t *uid, uint32_t *gid);

/** Apply the ptrace permission hook of an open fdinfo file, using the
 * selected IDs; 0 for any other descriptor. */
int procfs_fdinfo_access(const struct fd_entry *e, int use_real);

/** The permission bits of `e` when it is open on a /proc/sys file, a /sys
 * file a privileged caller may write, or /proc/acpi/call: 0600 for
 * /proc/acpi/call, which root alone reads, a /proc/sys file's mode as
 * Linux's table gives it, and 0644 for the others; 0 when `e` is no such
 * descriptor. */
int procfs_fd_writable(struct fd_entry *e);

#endif /* _PROCFS_H_ */
