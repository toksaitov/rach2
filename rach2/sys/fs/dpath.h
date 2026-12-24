#ifndef _DPATH_H_
#define _DPATH_H_

/*
 * dpath: the path by which the caller sees a place that something holds, a
 * working directory, a root or an open file, as Linux's fs/d_path.c gives it.
 * It is made from the held node each time, so it follows every rename and
 * every move of a mount.
 */

struct vfs_mount;
struct vfs_ref;

/* The answer for a place outside the caller's root: the path is the one from
 * the top of the tree of mounts the place is in, as for a directory of a mount
 * that a lazy unmount took, or, for a directory that has left the tree its bind
 * shows, from the root of the file system. getcwd(2) puts "(unreachable)" in
 * front of it, and the links of /proc show it as it is. */
#define DPATH_OUTSIDE 1

/**
 * Make `path`, the path from the root of the mount table that `vfs_node_path`
 * or `vfs_name_path` gave for a node of `mnt`, the path that the caller has for
 * it, in place. 0 for a place at or below the caller's root; DPATH_OUTSIDE; or,
 * with `path` as it was, -ENOMEM or the error of finding the root's path. The
 * caller holds `mnt`, and neither a spinlock nor the lock of a node. May sleep.
 */
int dpath_seen(struct vfs_mount *mnt, char *path);

/**
 * Put the path that the caller has for the directory `dir`, which it holds,
 * into `out`, a path page. The path is one the directory had at one moment,
 * unless renames of directories or changes of mounts came between at each of
 * several tries. 0 or DPATH_OUTSIDE; -ENOENT for a directory without a name;
 * -ENAMETOOLONG; -ENOMEM; -EBUSY for a mount that cannot be entered; or the
 * type's error. The caller holds no lock of a node or of the mount table. May
 * sleep.
 */
int dpath_dir(const struct vfs_ref *dir, char *out);

#endif /* _DPATH_H_ */
