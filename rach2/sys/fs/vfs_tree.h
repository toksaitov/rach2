/* vfs_tree.h: the parts of the mount table that vfs.c, vfs_ns.c and
 * vfs_prop.c share and no one else calls. */
#ifndef _VFS_TREE_H_
#define _VFS_TREE_H_

#include "vfs.h"

/* The table's own lock, Linux's `mount_lock`: a spinlock that the changes of
 * what a reader without the tree lock (vfs.h) follows take besides. */

/** Take the table's lock, with interrupts off, or give it back with the flags
 * the first returned. */
uint32_t vfs_table_lock(void);
void vfs_table_unlock(uint32_t flags);

/*
 * A record's strings. They are copies from the heap, but for the empty one
 * and "/", `vfs_text_root`, which are constants, so that most records need no
 * heap for the strings they do not use. A string changes under the tree lock
 * and the mount table's, is never edited in place, and goes a grace period
 * after it is given back, so a reader with neither lock reads it in an RCU
 * read section.
 */

/** The string of a record that has none. */
extern const char vfs_text_none[];

/** A copy of `s` for a record, given back with `vfs_text_free`; NULL when the
 * heap has no room. */
const char *vfs_text_copy(const char *s);

/** A copy of `a` and then `b`, as `vfs_text_copy` gives; "/" when both are
 * empty. */
const char *vfs_text_join(const char *a, const char *b);

/** Give back a record's string; NULL and the two constants are no one's. */
void vfs_text_free(const char *s);

/** The length of the part of a mount's place that the places below it begin
 * with: 0 for "/", after which theirs begin with a slash of their own. */
uint32_t vfs_place_len(const struct vfs_mount *m);

/* What a mount is on: the mount `at.mnt`, its parent, NULL for none; the node
 * `at.node` there, NULL for a nameless mount; and the entry that a file was
 * reached by (`on` of struct vfs_mount), or NULL. */
struct vfs_spot {
    struct vfs_ref at;
    struct vfs_name *on;
};

/**
 * Another mount of what the mount `c` shows, from the same root and with the
 * same flags, propagation and source, on `to` at the place `path`, which it
 * takes over. The namespace of id `id` sees it once it is active; it is
 * VFS_MOUNTING. It holds its root and covered node, counts on its parent
 * and its base and has references of its own to the entries. NULL, with `path`
 * given back, when the heap has no room or `path` is NULL. Under the tree lock.
 */
struct vfs_mount *vfs_mount_clone(struct vfs_mount *c, const struct vfs_spot *to, const char *path,
                                  uint32_t id);

/** Put the mount `m` on `to`, with the counts and the holds of the new place,
 * and those of the old one in `*was`, for `vfs_place_put`. `m` keeps its
 * string. Under the tree lock, inside a change of what paths name. */
void vfs_mount_put_on(struct vfs_mount *m, const struct vfs_spot *to, struct vfs_spot *was);

/** Give back the count and the holds of a place a mount was on. The put may
 * sleep when nothing else holds the node, and the count may be the last on a
 * detached mount: the caller then does not hold the tree lock and reaps after
 * it (`vfs_reap_detached`). */
void vfs_place_put(struct vfs_spot *was);

/** The first mount of the chain that holds those covering the node
 * `covered` on `parent`, the rest through `hash_next`. The chain holds
 * other pairs too, so the caller compares both. Under the tree lock. */
struct vfs_mount *vfs_mount_chain(const struct vfs_mount *parent, const void *covered);

/** Give `m` the place `path`, which it takes over, as one step for a walk
 * with neither lock. Under the tree lock, or at boot. */
void vfs_mount_place_set(struct vfs_mount *m, const char *path);

/** The id of the one mount namespace that sees `m`, or -1 for a mount none
 * sees. */
int vfs_mount_ns_id(const struct vfs_mount *m);

/** An id for `vfs_mount_view_move` that no namespace has. */
#define VFS_NO_VIEW (~0u)

/** Have the mount namespace of id `id` see `m` in place of the one that does,
 * or none for VFS_NO_VIEW. 0, or -ENOMEM with nothing changed, which a move
 * to VFS_NO_VIEW or back to a namespace that saw it never gives. */
int vfs_mount_view_move(struct vfs_mount *m, uint32_t id);

/** Have the mount namespace of id `id` see `m` too. 0, or -ENOMEM. Under the
 * tree lock, or at boot. */
int vfs_mount_view_add(struct vfs_mount *m, uint32_t id);

/** Take `m` from the view of the namespace that sees it, as an unmount does:
 * it leaves its peer group, and the namespace's table has changed. */
void vfs_mount_unsee(struct vfs_mount *m);

/* Propagation (vfs_prop.c). The caller holds the tree lock, but where a
 * function says that it takes it. */

/** Take `m` out of its peer group. With `slave` it goes on receiving from
 * the group, when others are in it, and otherwise from where the group
 * received; without, from nowhere. Mounts that received from a group with
 * no one left receive from where it did. */
void vfs_mount_leave(struct vfs_mount *m, int slave);

/** Give the bind `top`, not yet active, binds of the mounts below the place
 * `full` that the namespace which sees `from` sees, each where it is
 * below `top`. An unbindable one is left out with what is below it. 0, or
 * -ENOMEM with some made, for the caller to give up the whole
 * (`vfs_tree_drop`). */
int vfs_tree_bind(struct vfs_mount *top, struct vfs_mount *from, const char *full);

/** Make the tree at `top` active, the mounts `vfs_tree_bind` gave it among
 * them, with a copy at the same place on each mount that receives from its
 * parent, all in one change of what paths name. 0; or -ENOMEM, or -ENOSPC for
 * a namespace with too many mounts, with the whole given up (`vfs_tree_drop`),
 * `top` itself too. */
int vfs_tree_join(struct vfs_mount *top);

/** `vfs_tree_join` in a hold of the tree lock that this takes, for a mount
 * whose record was made in an earlier one: its errors, or -EINVAL for a parent
 * that a lazy unmount has taken from every view meanwhile, with the whole
 * unmounted. May sleep. */
int vfs_tree_attach(struct vfs_mount *top);

/** Give up the tree at `top` and the copies made of it, none yet active: no
 * one sees them, and once the caller has let go of the lock and of what it
 * holds on them it unmounts them (`vfs_reap_detached`). */
void vfs_tree_drop(struct vfs_mount *top);

/** `vfs_mount_propagation` in the caller's hold of the lock, of a mount it has
 * checked. */
int vfs_tree_propagation(struct vfs_mount *m, uint32_t type, int rec);

/** Move the mount `m`, with what is below it, onto `to`, whose node is NULL for
 * a name of a synthetic directory, at the place `path`, and copy it to the
 * mounts that receive from the parent there. The namespace that sees that
 * parent sees the tree from then on. The caller has made the checks and holds
 * the covered node's lock. 0 with what `m` held of its old place in `*old`, for
 * `vfs_place_put`, and the path of that place in `*was`, for `vfs_tree_moved`;
 * or -ENOMEM or -ENOSPC with nothing moved, for the caller to reap the copies
 * (`vfs_reap_detached`). */
int vfs_tree_move(struct vfs_mount *m, const struct vfs_spot *to, const char *path,
                  struct vfs_spot *old, const char **was);

/** Move the mounts as pivot_root(2) does, each with what is below it: `to`,
 * a mount below the old root `old`, to the place of `old`, or to no place when
 * `old` has none, and `old` to the place `at`, which is on `to` or below it and
 * whose path is `path` before the move, over the node of `at` or, with
 * `nameless`, over none. What locks `old` to its place locks `to` from then on.
 * Nothing is copied to other mounts. The caller has made the checks and holds
 * the lock of the node of `at`. 0 with what the two held of their old places in
 * `was`, for `vfs_place_put`; or -ENAMETOOLONG for a mount whose place would
 * have too long a path, or -ENOMEM, with nothing moved. */
int vfs_tree_pivot(struct vfs_mount *to, struct vfs_mount *old, const struct vfs_ref *at,
                   int nameless, const char *path, struct vfs_spot was[2]);

/* What a pivot_root moved, for the directories of the processes: the new root
 * and the old one, which the caller holds, the places they were at, whether the
 * old one was the machine's root, which a process with a NULL root has, and
 * three path pages to work in. */
struct pivot_moved {
    struct vfs_ref to, old;
    const char *to_was, *old_was;
    int machine;
    char *text, *root, *made;
};

/** Give every process whose root or working directory is the old root of `pv`
 * the new one, whatever namespace it is in, and bring the paths of the working
 * directories in the trees that moved up to date. It does not fail: what is
 * refused memory waits for reclaim. The caller has a change of what paths name
 * under way, so that no walk sees the moved mounts with an old root, and no
 * lock. May sleep. */
void vfs_pivot_dirs(const struct pivot_moved *pv);

/** Have the paths of the working directories in the tree `m`, which
 * `vfs_tree_move` moved from the place `was`, follow it, and free `was`. The
 * caller holds `m`, and neither the tree lock nor a node's, since the path of a
 * process's root takes those above it. May sleep. */
void vfs_tree_moved(struct vfs_mount *m, const char *was);

/** Link the mount `top` through `tree_next` to the mounts below it that the
 * namespace which sees it sees, each after the one it is on, or with a zero
 * `rec` to none. The list is good until the caller lets go of the lock or calls
 * another function here but `vfs_tree_propagation` of the same tree. */
void vfs_tree_list(struct vfs_mount *top, int rec);

/** Whether the tree at `m`, as the namespace that sees it sees it, has an
 * unbindable mount in it. */
int vfs_tree_unbindable(const struct vfs_mount *m);

/** What holds `m` besides the binds of its file system and the mounts on
 * it. */
uint32_t vfs_mount_users(const struct vfs_mount *m);

/** Whether an unmount of `m` is refused: something uses it or a mount is on
 * it, or, with `spread`, something uses a copy of it that would go with
 * it. */
int vfs_umount_busy(struct vfs_mount *m, int spread);

/** Let nobody enter the copies of `m` that an unmount of it takes along, until
 * `vfs_copies_open` in the same hold of the tree lock, and return one that an
 * operation is on, or NULL. With NULL no user comes to a copy before that call,
 * so that `vfs_umount_busy` answers for as long. */
struct vfs_mount *vfs_copies_shut(struct vfs_mount *m);

/** Let operations enter the copies that `vfs_copies_shut` shut. An unmount that
 * goes through has taken them from view by then. */
void vfs_copies_open(void);

/** Mark `m` as going, for `vfs_umount_take`. */
void vfs_umount_mark(struct vfs_mount *m);

/** Take the marked mounts from view, and with them the mounts at the same
 * places on the mounts that receive from their parents, but for one whose end
 * would give a mount that stays another place, and for one locked to a mount
 * that stays; a mount over the root of one that goes takes its place. The
 * copies of `named`, the mount that the unmount names, are locked no longer, as
 * by Linux's `propagate_mount_unlock` (fs/pnode.c). Each comes off the mount it
 * was on, but for a permanent one, one that the caller has begun to unmount,
 * and one locked to a mount that goes too, whose place must not come to light.
 * With `named` NULL no unmount names a mount, the marked ones being those over
 * a name that was removed and the mounts below them: then these alone go, since
 * the name is gone from no other place, and each that is on another that goes
 * stays on it, as Linux's `umount_tree` does with UMOUNT_CONNECTED and without
 * UMOUNT_PROPAGATE (fs/namespace.c). Nothing is unmounted: `vfs_reap_detached`
 * does that. One change of what paths name. Returns the chain of those that
 * covered a node, for `vfs_places_put`. */
struct vfs_mount *vfs_umount_take(const struct vfs_mount *named);

/** Take the mount `c`, which has left the view, off the mount it is on: it has
 * no parent from then on, and a `..` at its root stays there, as on Linux
 * (`__umount_mnt`, fs/namespace.c). Returns the chain `off`, with `c` before it
 * when `c` covered a node, for `vfs_places_put`, and with an operation of the
 * caller's on both mounts, so that neither ends before. Within a change of what
 * paths name. */
struct vfs_mount *vfs_mount_off(struct vfs_mount *c, struct vfs_mount *off);

/** Let go of the nodes that the mounts of the chain `off` covered
 * (`vfs_mount_off`), whose put may sleep while it frees a directory removed
 * since. The caller does not hold the tree lock and reaps afterwards. */
void vfs_places_put(struct vfs_mount *off);

/* Whether a mount has `place_owed` set. Under the tree lock. */
extern int vfs_places_owed;

#endif /* _VFS_TREE_H_ */
