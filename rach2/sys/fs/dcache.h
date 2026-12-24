/* The name cache: one name in one directory, to its node or to no entry. */
#ifndef _VFS_DCACHE_H_
#define _VFS_DCACHE_H_

#include "../lib/kint.h"

struct vfs_mount;
struct walk_seen;

/*
 * The cache keeps the answers of a type's `lookup` for the types that set
 * `name_cache` in their `vfs_type`: a positive entry holds the node a name
 * found, and a negative entry records that the name was not there. Every
 * entry holds its directory too, so that no directory's address is reused
 * while an entry names it. The cache has at most DCACHE_LEAST entries, or
 * more on a machine whose heap has the room (`dcache_init`), and
 * gives back old entries, giving recently used ones a second chance; those
 * above DCACHE_LEAST it gives back when memory is short (`dcache_shrink`).
 *
 * The cache answers only for the resolver, after the resolver has checked
 * the caller's search permission on the directory, so a cached entry lets
 * nobody through who could not search there. Each mutator of vfs.c gives the
 * cache what its call left of the names it changed (`dcache_set`): the node of
 * one made or moved, nothing for one removed, as Linux's `d_instantiate`,
 * `d_delete` and `d_move` change the dentry; it forgets them when the call
 * failed or gave no node. One that removes a name forgets it before the
 * type's call as well, and an unmount forgets the mount's entries before the
 * type lets the mount go.
 *
 * Each chain of names has a count of the changes of the names that hash to
 * it, in the cache or not (`struct walk_count` in walkseq.h), which a mutator
 * moves around the whole of its change (`dcache_change_begin`). A walk
 * without the big lock notes the count of each name it comes through and
 * asks at its end whether all stand (`dcache_seen`, `dcache_seen_still`), as
 * Linux's compares each dentry's sequence, so a change of another name does
 * not send it to the lock but for one name in some thousands, which shares
 * the chain. A lookup that sleeps while a mutator of its name runs keeps its
 * answer out of the cache by the same count (`dcache_lookup`).
 *
 * The names of a type of VFS_NAMES_ASKED are never here: each is asked of the
 * type, and a change of one moves the count of its directory, the chain of the
 * empty name there, since the type may find a name by other spellings than the
 * one that was changed. Linux's vfat keeps such names under a hash that folds
 * them (`vfat_hashi`, fs/fat/namei_vfat.c).
 *
 * The names of /proc, /sys and /dev come from tables, which change without a
 * call of vfs.c. A positive entry of such a type (`lookup_name` in vfs.h)
 * stands for as long as no table has changed since the type was asked
 * (`vfs_tables_still`), and the next lookup after a change replaces it, as
 * Linux's kernfs revalidates a dentry by its directory's `rev`. A name that is
 * not there is asked for every time.
 *
 * The lists, the chains, their counts and the entry counts change under the
 * cache lock. A lookup reads its chain under RCU, with no lock, and holds a
 * found node only while the node lives. Hits are counted by processor. No
 * function here needs the big lock for itself; one that calls the type's
 * `lookup` or `put`, which may sleep and come after the entry has left the
 * lists, needs it for a type whose own calls do, any but one that sets
 * `file_locked`.
 */

/* The bounds of the number of names kept, which grows with the machine's
 * memory. Each name of ext2 keeps the record of its inode in memory. A sync
 * that writes the whole device visits, with interrupts off, only the records
 * with a list of blocks for their fsync (`ext2_device_write_begin`), so the
 * names kept add nothing to its time. */
#define DCACHE_LEAST 8192u
#define DCACHE_MOST  262144u

/**
 * Size the cache for a kernel heap of `heap_pages` pages: a name for each
 * two of them, from DCACHE_LEAST to DCACHE_MOST. A short name of ext2 takes
 * 1152 bytes of the heap with the inode it holds, so a full cache is at most
 * some 14 parts in 100 of the region. A desktop's programs name some 50,000
 * files, and a cache with room for fewer keeps none of those a start asks for
 * in turn. Called once, before the first lookup; without memory for the tables
 * the cache stays at DCACHE_LEAST.
 */
void dcache_init(uint32_t heap_pages);

/**
 * Give back old names while memory is short, for each batch of kswapd's:
 * look at the `scan` oldest at most, pass over one that was hit since it was
 * last looked at and one whose put may write to the disk, and keep
 * DCACHE_LEAST. Returns the names given back, with those looked at in
 * `*scanned`. Their memory goes to the heap, whose own shrinker gives the
 * frames back. The caller holds the big lock and no file lock.
 */
uint32_t dcache_shrink(uint32_t scan, uint32_t *scanned);

/* The counters of /proc/stat. A miss is a lookup the cache passed to the
 * type, a directory read. */
struct dcache_counts {
    uint32_t hits;
    uint32_t misses;
    uint32_t entries;
    uint32_t negative;
};

/**
 * Look `name` up in `dir` of `mnt`, a mount's base, as the type's `lookup`
 * does and with its results: 0 with the node held in `*node`, -ENOENT, or
 * the type's error. `dir` NULL is the mount's root. The names of a type that
 * does not set `name_cache` or sets it to VFS_NAMES_ASKED, and "." and "..",
 * go to the type every time. A name
 * that a removed directory does not have is not kept, since its entry would
 * hold the directory's inode and blocks.
 */
int dcache_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node);

/**
 * `dcache_lookup_rcu` of the `len` bytes at `name`, one part of a path and
 * neither `.` nor `..`, on a type that keeps its names here: 0 with the node;
 * -ENOENT for a name kept as absent; or another error, for which `s` is left as
 * it was, but for a chain that is being changed.
 */
int dcache_step_rcu(struct vfs_mount *mnt, void *dir, const char *name, uint32_t len, void **node,
                    struct walk_seen *s);

/**
 * The answer of the cache alone for `name` in the directory `dir` of `mnt`,
 * a mount's base, in the caller's RCU read section, without the big lock: 0
 * with the node in `*node`, which only the section keeps until the caller
 * takes a hold (`hold_unless_gone` in vfs.h), -ENOENT for a negative entry,
 * -EAGAIN when the cache has no entry, the type keeps no names there, or the
 * name is "." or "..", or -EBUSY when the name could not be noted in `s`,
 * which it is first, as `dcache_seen` notes it. After -EAGAIN for a name the
 * cache may keep, `s` so tells of a change since for an answer of the type
 * too. Nothing need hold `dir`. The answer is not counted
 * (`dcache_count_hits`). Takes no lock and does not sleep. With NULL for `s`
 * nothing is noted, for a caller whose lock of `dir` keeps its names.
 */
int dcache_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **node,
                      struct walk_seen *s);

/**
 * Begin a change of the name `name` in `dir`, NULL for the root, of `mnt`, a
 * mount's base, before the type's call that makes it, and end it after the
 * cache and the records of open files (name.h) have the change: every walk
 * without the big lock that comes through the name between the two, or came
 * through it before the first and has not ended, goes to the lock. A change
 * of two names begins both before the type changes either. Changes may
 * overlap. Neither takes the big lock or sleeps.
 */
void dcache_change_begin(const struct vfs_mount *mnt, const void *dir, const char *name);
void dcache_change_end(const struct vfs_mount *mnt, const void *dir, const char *name);

/** Note in `s` the name `name` in the directory `dir` of `mnt`, a mount's base,
 * before the walk reads what it names, when the walk asks of its own path
 * (WALK_ASK_PATH): 1, or 0 with a change of it under way or no room in `s`, for
 * the walk to go again. */
int dcache_seen(struct walk_seen *s, const struct vfs_mount *mnt, const void *dir,
                const char *name);

/** Whether no name noted in `s` has changed since. */
int dcache_seen_still(const struct walk_seen *s);

/** Count `n` answers of `dcache_lookup_rcu` as hits, once the walk that
 * asked has used them, so that a walk begun again under the big lock
 * counts each name once. */
void dcache_count_hits(uint32_t n);

/**
 * `dcache_lookup` for a walk with RESOLVE_CACHED, which may not wait for a
 * device: -EAGAIN when the cache has no entry for `name` on a type that keeps
 * its names there, or when the type does not and stands on a device; the
 * type's lookup otherwise, as for "." and "..".
 */
int dcache_lookup_cached(struct vfs_mount *mnt, void *dir, const char *name, void **node);

/**
 * The name of `node` in the directory `dir` of `mnt`, a mount's base, as a
 * positive entry has it, into `name` of `cap` bytes with its NUL: the
 * name's length, or -ENOENT when the cache has no such entry or the name
 * does not fit. The name is a current one, since every mutator changes its
 * names here too; a node with several names gives any one of them. Does
 * not sleep, and may run without the big lock.
 */
int dcache_name_of(const struct vfs_mount *mnt, const void *dir, const void *node, char *name,
                   uint32_t cap);

/**
 * The directory the directory `node` of `mnt`, a mount's base, is in, into
 * `*dir` with a hold, and its name there into `name`, as `dcache_name_of`
 * gives it: the name's length, or -ENOENT with nothing held. A directory has
 * one name, so its entry says both, as Linux's dentry does. Does not sleep,
 * and may run without the big lock.
 */
int dcache_parent_of(const struct vfs_mount *mnt, const void *node, void **dir, char *name,
                     uint32_t cap);

/**
 * Forget the entry `name` of `dir` on `mnt`, a mount's base: before a mutator
 * removes the name, so that the type finds none of the cache's holds on what
 * it removes, and after one that failed or that made the name and gave no
 * node (`dcache_set`). Inside the change of the name (`dcache_change_begin`),
 * which turns away the lookups under way, whose answers may predate it. May
 * sleep in the type's `put`.
 */
void dcache_forget(struct vfs_mount *mnt, void *dir, const char *name);

/**
 * Have the cache answer for `name` of `dir` on `mnt`, a mount's base, what a
 * mutator that succeeded has left there: `node`, which the caller holds, for a
 * name made or moved to it, or NULL for one removed. After the type's call
 * and inside the change of the name (`dcache_change_begin`), which turns away
 * the walks that came through its entry before and the answers of the lookups
 * under way, so that an entry changes in place. Without memory the name is
 * forgotten. An inode whose name was put here so is stored at its last close
 * all the same (`ext2_name_held`). May sleep.
 */
void dcache_set(struct vfs_mount *mnt, void *dir, const char *name, void *node);

/**
 * Before a mutator that removes or replaces `name` of `dir` on `mnt`, a
 * mount's base: forget the name's entry and every entry in the directory it
 * names, so that the type finds none of the cache's holds on what it
 * removes and frees it at once. Returns the node the name named, as a key
 * for `dcache_forget_dir` and never held, or NULL. May sleep.
 */
void *dcache_forget_victim(struct vfs_mount *mnt, void *dir, const char *name);

/**
 * After that mutator removed the name: forget again the entries in the
 * directory `key` names, which a lookup may have made while the mutator
 * slept. A key whose node was freed meanwhile matches nothing that is not
 * safe to forget. May sleep.
 */
void dcache_forget_dir(struct vfs_mount *mnt, void *key);

/** Forget every entry of `mnt`, a mount's base, for its unmount. May
 * sleep. */
void dcache_forget_mount(struct vfs_mount *mnt);

/**
 * Put the entries given back while their caller held a lock that kept
 * their puts for later, as far as the caller's own locks let it; the VFS
 * calls it when a caller gives back its last file lock. May sleep.
 *
 * A thread inside a loop device's transfer (`device_io`, block/loop.c)
 * puts none: it gives back its last file lock when it lets go of the file
 * under the device, while it holds the buffers of the device that it is
 * writing, and a put enters the file system of the entry's mount, which may
 * be the one on that device, and take a block of it below the ones held
 * (fs/bcache.c's hold rules). The next caller outside a transfer puts them,
 * as Linux's loop runs its transfers on a worker of its own
 * (`loop_queue_work`, drivers/block/loop.c:776-869), which runs none of the
 * submitter's work.
 */
void dcache_drain(void);

/** The counters, into `c`. */
void dcache_counts(struct dcache_counts *c);

#endif /* _VFS_DCACHE_H_ */
