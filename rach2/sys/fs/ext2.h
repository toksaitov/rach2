#ifndef _EXT2_H_
#define _EXT2_H_

/* The ext2 file system, the type `ext2` of mount(2) and of the disk root. */

#include "vfs.h"

/**
 * The type `ext2`, read and written through the buffer cache;
 * ext2.Readme.md has the contract in full.
 *
 * The constructor takes the option `errors=continue`, `errors=remount-ro`
 * or `errors=panic`, which overrides the superblock's s_errors, ignores
 * the others, and reads three mount flags: VFS_MS_RDONLY, and
 * VFS_MS_SYNCHRONOUS and VFS_MS_DIRSYNC, either of which puts each
 * metadata write on the medium before the next. It returns -EINVAL, with
 * the record `ext2: refused: WHAT`, for a volume whose superblock, features
 * or group descriptors it does not take, whose root inode is not a
 * directory, or for another value of `errors=`; -EIO when the device fails
 * a read, and -ENOMEM. It mounts read-only, with the reason recorded, a
 * volume with an unknown read-only-compatible feature or with blocks below
 * 4096 bytes; a remount to writable of such a volume is -EROFS. A writable
 * mount or remount of a volume whose valid bit is clear or whose error bit
 * is set checks the volume first and is writable whatever the check finds,
 * as Linux's: a fault sets the error bit, and a check stopped at a limit of
 * its own leaves the volume unchecked, its valid bit clear at unmount. A
 * fault met at run time sets the error bit and then continues, makes the
 * mount read-only or stops the kernel, as `errors=` says.
 *
 * `file_locked` is set: the operations lock each inode on its own
 * (`node_lock`), the mount's allocator apart, and the VFS
 * takes a file's or a directory's lock, not the mount's, around a change,
 * so that a slow request on one file holds up only that file's callers. Of
 * the operations it leaves out `lookup_rest`, `pin` and `unpin`.
 */
extern const struct vfs_type vfs_ext2_type;

/** The types `ext3` and `ext4` of the same driver, with the same constructor
 * and operations: a volume mounts as any of the three, and its features alone
 * say what is done with it. */
extern const struct vfs_type vfs_ext3_type;
extern const struct vfs_type vfs_ext4_type;

/** Whether the type `type`, not NULL, is one of this driver's three. */
#define ext2_drives(type) ((type)->ops == vfs_ext2_type.ops)

/** Whether a `put` of the held `node` of `mnt`, were it the last, would write
 * nothing and only free memory: the inode is linked, no change of it waits
 * for a store, no block it shares waits for its fsync, and the mount has no
 * other inode to end. A look without a lock: another holder may change the
 * inode right after it. */
int ext2_put_writes_nothing(const struct vfs_mount *mnt, const void *node);

/**
 * The name cache has taken a hold on `node`, a held inode, for an entry it
 * names or whose directory it is, or with `delta` -1 is about to give one
 * back. `made` is set when a call has just made or moved the name: the last
 * close of the inode then stores a change no store has put in the block
 * cache, though the entry holds the inode still, as it does with no entry
 * (`ext2_put`). Called under the cache's spinlock; takes a spinlock and does
 * not sleep.
 */
void ext2_name_held(void *node, int delta, int made);

/**
 * Take a hold on `node`, which the caller holds too, for an overlay that keeps
 * a name of the inode in memory, or with `delta` -1 say that one is about to
 * be put. The last close of the inode passes over such a hold as over one of
 * the name cache, whether a call made the name or not (`ext2_put`), since an
 * overlay finds its inodes without the name cache. Takes a spinlock and does
 * not sleep.
 */
void ext2_kept(void *node, int delta);

/** The nodes in memory that every ext2 mount's search for an inode by its
 * number has read since boot, for /proc/stat: one or two for each search
 * while the mounts' hashes keep their chains short. */
uint32_t ext2_node_visits(void);

#endif /* _EXT2_H_ */
