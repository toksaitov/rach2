/* Held directory entries for open and executable files. */
#ifndef _VFS_NAME_H_
#define _VFS_NAME_H_

#include "../lib/kint.h"

struct vfs_name;
struct vfs_mount;
struct vfs_ref;
struct walk_seen;

/* Set up the lists of records, before the first is made. */
void vfs_names_init(void);

/* Capture the parent and leaf under the namespace lock. The record owns a
 * node hold and a mount reference until its final put. No lookup is made.
 * Types without counted node holds retain their existing per-node paths;
 * those types have no hard links. Return 0, or -ENOMEM. */
int vfs_name_capture(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out);
/* `vfs_name_capture` for a cached walk, which has noted the name in `seen`
 * (walkseq.h) among what it has read: -EAGAIN, with nothing kept, when any of
 * it has changed since, which the walk may have raced. */
int vfs_name_capture_at(const struct vfs_ref *parent, const char *leaf, struct walk_seen *seen,
                        struct vfs_name **out);
/* Bracket a change of a name that no count of its own tells the walks of, a
 * name of the KRFFS boot root, with the walk sequence and the places'
 * (`vfs_seq_begin`), so that a record captured by a cached walk across it is
 * refused (`vfs_name_capture_at`). Any context but an interrupt handler; may
 * nest. */
void vfs_name_change_begin(void);
void vfs_name_change_end(void);
/** Admit an unlink, rmdir or rename before it takes its inode locks. On a
 * file-locked mount, changes may overlap until a path retry waits. */
void vfs_name_lock_changes(struct vfs_mount *mnt);
/** Release the shared hold after the change and its name updates. */
void vfs_name_unlock_changes(struct vfs_mount *mnt);
struct vfs_name *vfs_name_ref(struct vfs_name *name);
void vfs_name_put(struct vfs_name *name);
int vfs_name_deleted(const struct vfs_name *name);
/** The directory `name` is an entry of, held in `*dir` as by a description,
 * for the caller to let go of by `vfs_desc_close`. */
void vfs_name_dir(const struct vfs_name *name, struct vfs_ref *dir);

/** The entry `name` records as it is now, a removed one as it last was, when
 * its directory is on the mount `mnt`: the directory's inode number in
 * `*dir_ino` and the entry's own name in `leaf`, of VFS_NAME_MAX + 1 bytes. 0,
 * or -1 for a directory on another mount or one whose number cannot be read.
 * The record keeps the number, which is asked for once in each directory. The
 * caller holds `name`. It may sleep. */
int vfs_name_entry(struct vfs_name *name, const struct vfs_mount *mnt, uint64_t *dir_ino,
                   char *leaf);

/** A word made of the inode number `ino`, never 0, for `vfs_name_dir_fold`. */
uint32_t vfs_ino_fold(uint64_t ino);

/** Whether the directory `name` is in is on the mount `mnt`, with the
 * `vfs_ino_fold` of its number in `*fold`, or 0 there until `vfs_name_entry`
 * has asked for the number. Takes no lock, so that a read or a write of the
 * file may ask each time. */
int vfs_name_dir_fold(const struct vfs_name *name, const struct vfs_mount *mnt, uint32_t *fold);

/** Whether `name`, not deleted, is the entry `leaf` of the directory `dir`. */
int vfs_name_is(const struct vfs_name *name, const struct vfs_ref *dir, const char *leaf);

/* Read the selected entry's path. On a file-locked mount, enter without inode
 * or namespace locks. A change during a sleeping walk restarts it with changes
 * excluded. Other types need the namespace lock. A deleted entry keeps its own
 * leaf. Return 0, a negative errno, or VFS_NAME_OUTSIDE with the path within
 * the file system for a file that has left the tree its bind shows, which has
 * the path "/" for whoever looks at it. */
#define VFS_NAME_OUTSIDE 1
int vfs_name_path(struct vfs_name *name, void *node, char *out, uint32_t cap, int *deleted);

/** Whether `a` and `b` record one entry, which has been removed: the same name
 * in the same directory. The caller holds both; it takes no lock. */
int vfs_name_alike(const struct vfs_name *a, const struct vfs_name *b);

/**
 * A record in `*out` of the entry `entry` names now, for a mount: over that
 * file, whose `on` it becomes, or of it, whose `top` it becomes (struct
 * vfs_mount). A rename and a removal change it as they do an open file's. It
 * holds the directory's node and no mount, so that no unmount finds one busy
 * for it: the mount whose record it is keeps the file system. It is no user of
 * the file for `vfs_name_unlink`. A walk compares it in a read section of RCU
 * with no reference, so its memory goes a grace period after the last put.
 * 0, or -ENOMEM.
 */
int vfs_name_for_mount(const struct vfs_name *entry, struct vfs_name **out);

/** Whether `a` and `b` record one entry, which is there still or was removed
 * (`vfs_name_alike`), or either is NULL, for one that is not known. The caller
 * holds both, or reads one in a read section of RCU. */
int vfs_name_one(const struct vfs_name *a, const struct vfs_name *b);

/** Whether a mount has a record of the entry `leaf` of `dir`, a directory of
 * the file system `mnt` shows (`vfs_name_for_mount`). */
int vfs_name_mounted(const struct vfs_mount *mnt, const void *dir, const char *leaf);

/** The path of the entry that `name` records, a mount's, as `mnt` shows it,
 * into `out` of `cap` bytes: the path of its directory (`vfs_node_path`) and
 * its name. 0, -ENAMETOOLONG or the error of the directory's path. May
 * sleep. */
int vfs_name_place(const struct vfs_name *name, struct vfs_mount *mnt, char *out, uint32_t cap);

/* Namespace notifications run only after successful mutation, under its
 * lock. A same-inode rename leaves both original entries unchanged. The unlink
 * and the rename return how many records named the entry removed or replaced,
 * but for those of mounts: 0 when no open file and no walk holds the file by
 * it. */
int vfs_name_unlink(struct vfs_mount *mnt, void *dir, const char *leaf);

/** Whether the entries `old` of `from` and `leaf` of `to` are one inode, when a
 * record names either: 1 or 0, or -ENOMEM, with which the caller fails its
 * rename before it has changed anything. Under the namespace lock. */
int vfs_name_same(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf);
int vfs_name_rename(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf);
/* After renameat2's RENAME_EXCHANGE: a record of `old` in `from` names
 * `leaf` in `to`, and one of `leaf` in `to` names `old` in `from`. */
void vfs_name_exchange(struct vfs_mount *mnt, void *from, const char *old, void *to,
                       const char *leaf);
/* A record of an O_TMPFILE file, which has no name: `leaf` in `parent`,
 * already deleted, as Linux's d_path shows such a file "/dir/#ino
 * (deleted)". Return 0, or -ENOMEM. */
int vfs_name_capture_deleted(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out);

#endif /* _VFS_NAME_H_ */
