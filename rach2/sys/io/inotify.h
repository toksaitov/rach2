#ifndef _INOTIFY_H_
#define _INOTIFY_H_

#include "../lib/kint.h"

/*
 * inotify: a descriptor that reports changes to the files a program watches,
 * as Linux's does. `inotify_add_watch` names a file or a directory and the
 * events wanted of it; the kernel queues an event on the descriptor when one
 * happens, and a read returns the queue as `struct inotify_event` records. A
 * watch of a directory also reports what happens to the names in it: a file
 * made, removed or moved, and the data events of a file opened by a name that
 * is in it now, under that name as it is now, but for the reads and writes of a
 * device or a FIFO, of which its own watches alone hear.
 *
 * The file systems do not know of it. The calls that change a file tell it:
 * the namespace operations of `vfs.c` with the mount, the directory's inode
 * number and the name, and its attribute changes and the descriptor calls
 * with the file's mount and inode number, the descriptor calls through the
 * open file description, which has both. A watch is kept by the base mount
 * of the file system (`vfs_mount_base`) and the inode number, so a change
 * seen through a bind mount reaches it. A caller tests `inotify_watches`
 * before it tells of a change, or `inotify_mount_watched` where it knows the
 * mount, and `inotify_desc` tests the latter itself, so a machine with no
 * watch, or none on the file's file system, pays one comparison for each. The
 * reports take a lock of inotify's own and need no other; the calls that read
 * and write ask `inotify_desc_wanted` first, which takes none.
 */

struct isr_params;
struct vfs_mount;
struct open_file;

/* The event bits and flags of Linux's inotify(7). */
#define IN_ACCESS        0x00000001u
#define IN_MODIFY        0x00000002u
#define IN_ATTRIB        0x00000004u
#define IN_CLOSE_WRITE   0x00000008u
#define IN_CLOSE_NOWRITE 0x00000010u
#define IN_OPEN          0x00000020u
#define IN_MOVED_FROM    0x00000040u
#define IN_MOVED_TO      0x00000080u
#define IN_CREATE        0x00000100u
#define IN_DELETE        0x00000200u
#define IN_DELETE_SELF   0x00000400u
#define IN_MOVE_SELF     0x00000800u
#define IN_UNMOUNT       0x00002000u
#define IN_Q_OVERFLOW    0x00004000u
#define IN_IGNORED       0x00008000u
#define IN_ALL_EVENTS    0x00000FFFu
#define IN_ONLYDIR       0x01000000u
#define IN_DONT_FOLLOW   0x02000000u
#define IN_EXCL_UNLINK   0x04000000u
#define IN_MASK_CREATE   0x10000000u
#define IN_MASK_ADD      0x20000000u
#define IN_ISDIR         0x40000000u
#define IN_ONESHOT       0x80000000u

/* In the mask of an event, and not of a watch, IN_EXCL_UNLINK says that it came
 * through a name that is gone, and it is kept from the watches with that
 * flag. */

/* How many watches the machine has; every hook does nothing while it is 0. */
extern int inotify_watches;

/**
 * Whether a watch is on the file system of `mnt`, which may be NULL, as
 * Linux's `fsnotify_sb_has_watchers` asks of a superblock before any event
 * (include/linux/fsnotify.h:34-37, 81): one word read, so that a read, an open
 * or a close of a file elsewhere takes no lock for inotify.
 */
int inotify_mount_watched(const struct vfs_mount *mnt);

/**
 * Whether a watch may want one of the events `mask` of the description `ofd`
 * (`inotify_desc`): 0 when none asks for it of the file, nor of the directory
 * it is in, as Linux's `__fsnotify_parent` and `fsnotify` read the inode's
 * `i_fsnotify_mask` before any lock (fs/notify/fsnotify.c). Takes no lock and
 * does not sleep, but to read a number that may have changed
 * (`vfs_numbers_move`), and that of a node of /dev, /proc or /sys, or of
 * another device's, for its first event. The answer 1 may be for another
 * file's watch, whose slot of the table the file shares, and is given while the
 * directory's number is not known, for the first event after a rename to
 * another directory among others.
 */
int inotify_desc_wanted(struct open_file *ofd, uint32_t mask);

/* fs.inotify, at Linux's defaults: the instances and the watches one user
 * may have, and the events an instance may queue before the next one is
 * lost and an IN_Q_OVERFLOW takes its place. A value written below what a
 * user or a queue holds takes nothing away; it refuses the next. */
extern int inotify_max_user_instances;
extern int inotify_max_user_watches;
extern int inotify_max_queued_events;

/** An event of the file `ino` of `mnt` itself, to its own watches: IN_ISDIR
 * is added for a watch of a directory, but to IN_MOVE_SELF. */
void inotify_file(struct vfs_mount *mnt, uint64_t ino, uint32_t mask);

/** `inotify_file` for the file `node` of `mnt`, which the caller holds, by the
 * number it has at that moment, on a type where a rename changes it too
 * (`inotify_renumber`). Reads the node's attributes, which may sleep. */
void inotify_node(struct vfs_mount *mnt, void *node, uint32_t mask);

/**
 * The file of `mnt` that had the number `was` has `now` from here on, and with
 * `swap` the file that had `now` has `was`: their watches go with them. Without
 * `swap` no file has `now` any more. A type whose numbers are its files' places
 * (`vfs_numbers_move`) calls it in the hold of the spinlock its `getattr` reads
 * the number under in which the number changes, so that an event of either file
 * meanwhile finds its own watches. Takes inotify's lock alone.
 */
void inotify_renumber(struct vfs_mount *mnt, uint64_t was, uint64_t now, int swap);

/** The calls of `inotify_renumber` so far, modulo 2^32: a file's number read
 * after it is the file's still while the count stands. */
uint32_t inotify_renumbers(void);

/** An event of the entry `name` of the directory `dir_ino` of `mnt`, to the
 * directory's watches, with `cookie` pairing the two events of a move. */
void inotify_child(struct vfs_mount *mnt, uint64_t dir_ino, const char *name, uint32_t mask,
                   uint32_t cookie);

/**
 * The file a watch knows the description `ofd` by: its mount, with its inode
 * number in `*ino`, or NULL for none. It is the file of a mount the
 * description is open on, or the node of /dev, /proc or /sys, or, for a device,
 * the one made by mknod, that it was opened through, while its mount is
 * watched. Reads the node's attributes, which may sleep.
 */
struct vfs_mount *inotify_desc_file(struct open_file *ofd, uint64_t *ino);

/** An event of an open file (`inotify_desc_file`): to its directory's watches
 * (`inotify_desc_dir`) and then to its own, but not to those with
 * IN_EXCL_UNLINK once the name it was opened by is gone; nothing while there is
 * no watch, or for a description of anything else. IN_ACCESS and IN_MODIFY of a
 * FIFO or a device go to its own watches alone, as on Linux. The caller holds
 * no lock of the file. May sleep. */
void inotify_desc(struct open_file *ofd, uint32_t mask);

/** `inotify_desc` for a change that Linux makes by `notify_change`, that of the
 * size by ftruncate(2) or O_TRUNC: the watches with IN_EXCL_UNLINK hear of it
 * after the name is gone too, since `fsnotify_change` gives the entry and no
 * path (include/linux/fsnotify.h in 6.18), of which alone `fsnotify` asks
 * whether it is unlinked. */
void inotify_desc_change(struct open_file *ofd, uint32_t mask);

/**
 * An event of the file of `ofd` to the watches of the directory it is in alone:
 * that of the entry it was opened by, wherever a rename or an exchange has
 * taken the entry since, and under its name there, as Linux's
 * `__fsnotify_parent` asks the opened dentry at that moment
 * (fs/notify/fsnotify.c in 6.18). An entry that was removed or replaced has the
 * directory and the name it had last. A directory or a node of /dev, /proc or
 * /sys opened while no watch was on its file system is told of where that has
 * it now (`vfs_dir_entry`). A change of attributes is told by this alone, since
 * `vfs_setattr` told the file's own watches, and also to the watches with
 * IN_EXCL_UNLINK, as on Linux. The caller holds no lock of the file. May sleep.
 */
void inotify_desc_dir(struct open_file *ofd, uint32_t mask);

/** The file `ino` of `mnt` has ended, with no name and no holder left:
 * IN_DELETE_SELF to its watches, then IN_IGNORED, and the watches go. A type
 * whose names are removed calls it at the last put of a removed file, before
 * the number can be another's, or at the removal where a removed file does not
 * keep its number or its mount: the KRFFS boot root, mqueue and cgroup2.
 * Nothing while no watch is on the file system. */
void inotify_gone(struct vfs_mount *mnt, uint64_t ino);

/** `mnt` is being unmounted: IN_UNMOUNT, with IN_ISDIR for a directory, and
 * IN_IGNORED to every watch of a file on it, and the watches go. A watch is
 * kept by the base mount, so the unmount of a bind mount ends none. */
void inotify_unmount(struct vfs_mount *mnt);

/** A new cookie, never 0, for the IN_MOVED_FROM and IN_MOVED_TO of one
 * rename. */
uint32_t inotify_cookie(void);

/** Whether the descriptor `fd` of the caller is an inotify instance. */
int inotify_is(int fd);

/**
 * Add the watch the caller's `inotify_add_watch` resolved to the instance
 * at `fd`: the file `ino` of `mnt`, a directory when `isdir`, for the events
 * of `mask`. A second watch of the same file by the same instance changes
 * the first, whose descriptor it returns. `ino` was read after
 * `inotify_renumbers` gave `seen`. Returns the watch descriptor, -EINVAL when
 * `fd` is not an instance, -EEXIST under IN_MASK_CREATE for a file already
 * watched, -ENOSPC past the user's watches, -ENOMEM, or -EAGAIN when a file has
 * taken another number since `seen`, and the caller reads it again.
 */
int32_t inotify_watch(int fd, struct vfs_mount *mnt, uint64_t ino, int isdir, uint32_t mask,
                      uint32_t seen);

/** inotify_init1(2) takes the flags IN_NONBLOCK and IN_CLOEXEC, and
 * inotify_init(2) none. Returns the descriptor of a new instance, -EINVAL
 * for another flag, -EMFILE past the user's instances (the sysctl
 * fs.inotify.max_user_instances) or the descriptors a process may have, or
 * -ENOMEM. */
long sys_inotify_init(struct isr_params *params);
long sys_inotify_init1(struct isr_params *params);

/** inotify_rm_watch(2) takes the instance and the watch descriptor, and
 * removes the watch with an IN_IGNORED event. Returns 0, -EBADF, or -EINVAL
 * for a descriptor that is not an instance or a watch it does not have. */
long sys_inotify_rm_watch(struct isr_params *params);

#endif /* _INOTIFY_H_ */
