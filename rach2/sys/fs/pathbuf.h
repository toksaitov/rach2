#ifndef _PATHBUF_H_
#define _PATHBUF_H_

/*
 * pathbuf: where the kernel keeps the paths it is given. A path may be
 * VFS_PATH_MAX bytes, 4096 with its terminator, which is a quarter of a
 * process's kernel stack, so a system call copies its paths into pages
 * instead. Each process has a small set of them, taken one at a time the
 * first time a call needs that many at once and kept for the record's life:
 * after the first, a path costs no frame, and a count of frame allocations,
 * which `rach2.framefail` keeps, does not move with the paths a program
 * names. The working directory's path is here too: a short one is kept in
 * the `fs_struct` the record points to, and a longer one comes from the
 * heap.
 */

#include "../lib/kint.h"

struct fs_struct;
struct process;
struct vfs_mount;
struct vfs_ref;

/**
 * A page of `VFS_PATH_MAX` bytes for one path, from the calling process's
 * set; NULL, which the caller answers with ENOMEM, when the heap has no page
 * or every page of the set is in use. Outside a process the page is the
 * heap's and goes back to it at the put.
 */
char *path_buf_get(void);

/** Whether the calling thread has `n` pages that `path_buf_get` would give
 * without asking the heap for one, which may sleep. */
int path_buf_ready(int n);

/** Keep a relative proc pathname on its directory's mount until buf is put. */
void path_buf_set_mount(char *buf, struct vfs_mount *mnt);

/**
 * Keep the directory (`mnt`, `node`), whose path is `base`, as the start of
 * the walk of the path in `buf`, which is `base` joined to a relative name,
 * until the page is put, as Linux walks a relative name from the
 * descriptor's or the working directory's own pair (fs/namei.c `path_init`
 * in 6.12): the walk starts at the node, of any type, /dev, /proc and /sys
 * among them, with `base` the prefix it skips. A mount of /proc passed with
 * no node is kept as its root, and the walk skips only the mount's place.
 * Return 1 when the walk starts at the node kept, and 0 otherwise, for a
 * directory with no mount, node or path, whose name is walked from the root
 * by the joined path.
 */
int path_buf_set_dir(char *buf, struct vfs_mount *mnt, void *node, const char *base);

/** `path_buf_set_dir` for the caller's working directory, its pair and its
 * path, with the page marked as one whose start is the working directory,
 * as a name relative to AT_FDCWD is: also when the record has no pair, as
 * after a chdir to the KRFFS root's top, where the page keeps nothing and
 * its joined path is walked, so that a move to a pair is seen
 * (`path_buf_cwd_moved`). Under the big lock, under which they change. */
int path_buf_set_cwd(char *buf);

/** `path_buf_set_cwd` for a caller without the big lock, with the path the
 * directory had at that moment into the path page `cwd`, both read under the
 * lock of the `fs_struct`: 0; or -1, with nothing kept, for a directory on a
 * type whose holds are counted under the big lock, or with a path alone. */
int path_buf_take_cwd(char *buf, char *cwd);

/** Whether `path` is a page whose start is the working directory and the
 * working directory is no longer that pair, or no pair where the page
 * kept one, or one where the page kept none, as a chdir of a thread that
 * shares it (CLONE_FS) makes it. Takes the `fs_struct`'s lock and nothing
 * else; no sleep. */
int path_buf_cwd_moved(const char *path);

/**
 * Make the start of the page `path`, when it is the working directory
 * and that has moved (`path_buf_cwd_moved`), the working directory as it
 * is now, held as `path_buf_set_dir` holds it: a walk of a name relative
 * to AT_FDCWD takes the working directory with the root at each attempt,
 * as Linux's `path_init` does, so that it never pairs one thread's old
 * working directory with a root a shared chroot set since. The page's text
 * keeps the old directory's path, which is only the name the call reports.
 * Return 0, or -1 when the old or the new working directory is no pair,
 * whose walk is the joined path's: the text then names the old directory,
 * and the call must copy and join its path again, from its start. Under the
 * big lock; may sleep, in the old start's release.
 */
int path_buf_cwd_retake(const char *path);

/**
 * Whether a path page of any process keeps the directory `node`, on a mount
 * of the file system of `mnt`, as the start of a walk (`path_buf_set_dir`):
 * one the walk of a name relative to a descriptor or a working directory
 * on another namespace's mount stands on, which no description or working
 * directory may hold by then. A type that counts no holds on its nodes, the
 * KRFFS root and a KRFFS volume, refuses to remove a directory so kept, as
 * it refuses one a descriptor holds. The caller holds the big lock.
 */
int path_bufs_hold(const struct vfs_mount *mnt, const void *node);

/** Return the held mount for a spelling in a path page and skip its prefix.
 * A path outside such a page or prefix gives NULL and leaves *path alone. */
struct vfs_mount *path_buf_mount(const char **path, void **node);

/**
 * The start the page `path` keeps as a node and a prefix (`path_buf_set_dir`),
 * for a walk without the big lock: 1 with the pair, which the page holds, in
 * `*start` and the path after the prefix, which may be empty, in `*rest`; -1
 * for a page that keeps another start, whose walk needs the big lock; or 0 for
 * a path that is no kept page. Nothing here sleeps or takes a lock.
 */
int path_buf_start(const char *path, struct vfs_ref *start, const char **rest);

/** Give back a page `path_buf_get` returned; NULL is ignored. */
void path_buf_put(char *buf);

/** The working directory's absolute, canonical path in `fs`, for a caller
 * that holds the big lock, under which it changes, and shares `fs` or holds
 * it (`proc_fs_hold`). */
const char *fs_cwd(const struct fs_struct *fs);

/** `fs_cwd` of the calling thread, or of one that a fork builds. */
const char *proc_cwd(const struct process *p);

/** Copy the working directory's path into `out`, a path page, under the
 * lock of `p`'s `fs_struct`, for a caller without the big lock. */
void proc_cwd_read(const struct process *p, char *out);

struct vfs_ref;
/**
 * The root directory of `p`, any thread, or its working directory with
 * `root` 0, into `*out`, read under the locks of its record (`task_lock`)
 * and of its `fs_struct`: 0, with a NULL mount for the root of the mount
 * table and for a working directory with a path alone; or -ENOENT for a
 * thread that has none any more. Nothing is held, and the end of `p` lets
 * go of both directories without the big lock, so the node is only compared;
 * the mount stays while the caller does not sleep.
 */
int proc_dir_of(const struct process *p, int root, struct vfs_ref *out);

/** Copy the path the root of `p`, any thread, had at its chroot
 * (`vfs_root_name`) into `buf`, of `cap` bytes, read under the same locks: 0,
 * or -ENOENT when none is kept, it does not fit, or the thread has no root
 * any more. */
int proc_root_name_of(const struct process *p, char *buf, uint32_t cap);

/**
 * `proc_dir_of` with a hold on the node and a count on the mount, taken under
 * the two locks, as Linux's get_task_root and get_task_pwd take a reference
 * to the path (fs/proc/base.c). The caller gives a pair whose mount is not
 * NULL back with `vfs_desc_close`, and holds the big lock, under which the
 * types that do not set `reads_unlocked` count their nodes' holds.
 */
int proc_dir_hold(const struct process *p, int root, struct vfs_ref *out);

/** Whether the node `node` of the file system of `mnt` is a process's working
 * directory, or its root when `root`, through any mount of that file system,
 * a bind or a mount namespace's copy among them. */
int proc_dir_held(const struct vfs_mount *mnt, const void *node, int root);

/** Copy the path of the working directory of `p`, any thread, into `buf`,
 * as far as `cap` bytes allow and with no NUL: the bytes copied, or
 * -ENOENT. */
int proc_cwd_of(const struct process *p, char *buf, int cap);

/** The file-creation mask of `p`, any thread, or -1 when it has none. */
int proc_umask_of(const struct process *p);

/**
 * Make `path` the working directory's path in `fs`, which the caller shares
 * or holds (`proc_fs_hold`): 0, `-ENAMETOOLONG` past
 * `VFS_PATH_MAX`, or `-ENOMEM`, when the old path is kept. `path` may be the
 * current one. A caller that changes the directory too brackets both with
 * the walk sequence and the record's count (`vfs_dirs_change`), so that a
 * walk without the big lock never takes the new path with the old directory.
 */
int fs_cwd_set(struct fs_struct *fs, const char *path);

/** `fs_cwd_set` of the calling thread, or of one that a fork builds. */
int proc_cwd_set(struct process *p, const char *path);

/** Free a record's path pages. The working directory's path, a long one in
 * the heap included, belongs to the `fs_struct` and is freed with it when
 * its last reference goes (`proc_fs_put`). */
void path_bufs_free(struct process *p);

#endif /* _PATHBUF_H_ */
