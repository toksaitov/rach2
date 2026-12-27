#ifndef _VFS_H_
#define _VFS_H_

/*
 * The VFS: the mount table, the resolver, and the operations every file
 * system type provides, with the wrappers that answer for an operation a
 * type does not have.
 *
 * The table is an array of records from the heap that grows as mounts are
 * made. Its first VFS_PERMANENT entries are made at boot and stay there,
 * though umount2(2) takes them from view; the rest are placed by mount(2)
 * and removed by umount2(2). A mount, a move or an unmount on a shared
 * mount is passed on to its peers and slaves (vfs_prop.c).
 *
 * A mount over a directory covers the directory's node, held through the
 * parent type's `hold` for the life of the mount: the resolver replaces the
 * node with the mount's root, `..` at the mount's root climbs back to it,
 * and unlink, rmdir and rename answer EBUSY for it while the mount exists.
 * A nameless mount, one on a synthetic type, such as /dev/shm or a tmpfs
 * over /sys/firmware, or one of the boot's in the root's directory, /dev,
 * /proc and /sys, covers no node and is entered by its path below its
 * parent's place.
 *
 * `vfs_resolve` walks a path one component at a time: a lookup of one name
 * in one directory on one mount, after the caller's search permission on
 * that directory is checked here, in the same way for every type. `..` is
 * physical: at the root of a mount over a directory it is taken again at
 * the covered node, at the root of a nameless mount it is the parent's root
 * directory, or the directory there that holds the mount when it is
 * entered by more than one name (/sys/kernel for /sys/kernel/debug), at
 * the walk's root and at the root of the root mount it stays,
 * and anywhere else it is the type's `lookup` of "..". A path that names a
 * missing or unsearchable directory before its `..` fails.
 *
 * The three synthetic types, of /dev, /proc and /sys, set `lookup_rest` in
 * place of `lookup` and are handed the rest of the path in one call, since
 * each namespace is a table classified by string. A `..` in the rest that
 * would climb above the mount's root is answered with VFS_CLIMB, and the
 * walk takes that `..` at the mount's root as at the root of any other
 * mount; a `..` first at that root is never handed to the type. A rest that
 * comes back to the mount's root directory in front of the name of a
 * nameless mount there is answered with VFS_ROOT, and the walk enters that
 * mount by its name; one that reaches the place of a nameless mount deeper
 * down, as debugfs's kernel/debug in /sys is, is answered with VFS_ENTER,
 * and the walk enters that mount there. A rest that goes
 * on past /proc/PID/fd/N, cwd or root, or /dev/fd/N, is answered with
 * VFS_LINK, and the walk goes on from the object the link refers to.
 * VFS_STEP returns a held process
 * directory and the suffix to walk from that inode.
 *
 * An operation a type does not have is a NULL pointer, and the wrapper of
 * the operation, below, gives the default answer for it.
 *
 * The lock order is an open file description's lock (fd.h), then a
 * mount's namespace lock, then buffers of the cache by the cache's rules
 * (bcache.h).
 */

#include "../block/block.h"
#include "../lib/idset.h"
#include "../lib/kerrno.h"
#include "../lib/rcu.h"
#include "../proc/mutex.h"
#include "../proc/wait_queue.h"
#include "sleeplock.h"

#define VFS_COVERED_PATH_MAX VFS_PATH_MAX /* of a mount's place, with its NUL */
#define VFS_NAME_MAX         255          /* one component, NUL not counted */

/* Mount states. An operation enters only an active mount (`vfs_enter`); a
 * mount being made or unmounted answers EBUSY. */
#define VFS_FREE       0
#define VFS_MOUNTING   1
#define VFS_ACTIVE     2
#define VFS_UNMOUNTING 3

/* The mount(2) flags this kernel honours or records, with Linux's values.
 * The wrappers below enforce MS_RDONLY; execve enforces MS_NOSUID and
 * MS_NOEXEC, and open MS_NODEV, with EACCES for a device node.
 * MS_NOSYMFOLLOW makes the walk refuse a symbolic link it would follow on
 * the mount, with ELOOP. MS_SYNCHRONOUS and MS_DIRSYNC make ext2 write
 * each change of metadata to the device before the next, and with
 * MS_SYNCHRONOUS a write(2) on a mount of any type ends as with O_DSYNC. The
 * access-time flags and MS_SILENT are recorded and change nothing. Any other
 * flag is EINVAL. */
#define VFS_MS_RDONLY      0x0001u
#define VFS_MS_NOSUID      0x0002u
#define VFS_MS_NODEV       0x0004u
#define VFS_MS_NOEXEC      0x0008u
#define VFS_MS_SYNCHRONOUS 0x0010u
#define VFS_MS_DIRSYNC     0x0080u
#define VFS_MS_NOSYMFOLLOW 0x0100u
#define VFS_MS_NOATIME     0x0400u
#define VFS_MS_NODIRATIME  0x0800u
#define VFS_MS_SILENT      0x8000u
#define VFS_MS_RELATIME    0x200000u
/* mount(2)'s changes of propagation, which `vfs_mount_propagation` takes and
 * no mount has among its flags. */
#define VFS_MS_UNBINDABLE  0x20000u
#define VFS_MS_PRIVATE     0x40000u
#define VFS_MS_SLAVE       0x80000u
#define VFS_MS_SHARED      0x100000u
/* The flags a remount by a caller without privilege may set but not clear,
 * as Linux locks them on the mounts of a less privileged namespace
 * (MNT_LOCK_READONLY and the others, fs/namespace.c). */
#define VFS_MS_LOCKED      (VFS_MS_RDONLY | VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC)

/* What `lookup_rest` returns when `..` would climb above the mount root;
 * when the remainder reaches, at the mount's root directory, the name of a
 * nameless mount there; and when it goes on past a link of /proc that refers
 * to an open file or a directory. */
#define VFS_CLIMB 1
#define VFS_ROOT  2
#define VFS_LINK  3
/* What `lookup_rest` returns when the remainder reaches the names of a
 * nameless mount entered by more than one, with the mount in its node. */
#define VFS_ENTER 4
#define VFS_STEP  6 /* continue below the returned proc directory */

#define VFS_XATTR_GET    0
#define VFS_XATTR_LIST   1
#define VFS_XATTR_SET    2
#define VFS_XATTR_REMOVE 3

/* One attribute operation in kernel memory; size zero queries GET or LIST. */
struct vfs_xattr {
    int op;           /* VFS_XATTR_* */
    const char *name; /* full name, NULL for LIST */
    void *value;      /* kernel input for SET, output for GET/LIST */
    uint32_t size;    /* buffer capacity, or SET's value length */
    int flags;        /* CREATE=1, REPLACE=2, or 0 */
};

struct vfs_mount;
struct vfs_stamp;
struct fc_inode;
struct vfs_ino_err;
struct vfs_name;
struct block_frames_done;
struct kernel_iovec;

/* What getattr reports and setattr changes. Times are seconds and
 * nanoseconds; `mode` includes the S_IF type bits. `blocks` is the 512-byte
 * units the node takes on its medium, which stat reports as st_blocks, when
 * `blocks_known` is set; a type that does not count them leaves it clear,
 * and stat rounds the size up instead. */
struct vfs_stat {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint64_t ino;
    uint64_t size;
    uint32_t rdev;
    int64_t atime_sec;
    int64_t atime_nsec;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t ctime_sec;
    int64_t ctime_nsec;
    /* When the file was made, on a type that keeps it: one that does not leaves
     * the three as they are, so whoever reads them clears them first. */
    int64_t btime_sec;
    int64_t btime_nsec;
    uint32_t btime_known;
    uint64_t blocks;
    uint32_t blocks_known;
    uint32_t flags;            /* the inode flags of FS_IOC_GETFLAGS */
    uint32_t generation;       /* and the generation of FS_IOC_GETVERSION */
    uint32_t flags_known;      /* 0 for a type that keeps no flags */
    uint32_t generation_known; /* 0 for a type that keeps no generation */
};

/* Which fields a setattr call is changing. */
#define VFS_SET_MODE  0x01
#define VFS_SET_UID   0x02
#define VFS_SET_GID   0x04
#define VFS_SET_ATIME 0x08
#define VFS_SET_MTIME 0x10
#define VFS_SET_SIZE  0x20
#define VFS_SET_FLAGS 0x40 /* the inode flags of FS_IOC_SETFLAGS */
#define VFS_SET_CTIME 0x80 /* change time alone, without an inotify event */

/* The inode flags the VFS enforces, as Linux names them: no change to the
 * file at all, and its data only appended to. */
#define VFS_FL_IMMUTABLE 0x00000010u
#define VFS_FL_APPEND    0x00000020u

/*
 * An entry's file type as getdents64 reports it in `d_type`: the type bits
 * of its mode shifted down twelve, which is what Linux's DT_* values are,
 * or VFS_DT_UNKNOWN when the file system cannot tell without more reading
 * than a listing does.
 */
#define VFS_DT_UNKNOWN  0
#define VFS_DT_DIR      4
#define VFS_DT_REG      8
#define VFS_DT_OF(mode) (((mode) >> 12) & 017)

/* One directory entry, as readdir fills it: `type` is a VFS_DT_* value,
 * VFS_DT_UNKNOWN until the type fills it, since `vfs_readdir` zeroes the
 * record first. */
struct vfs_dirent {
    char name[VFS_NAME_MAX + 1];
    uint64_t ino;
    int is_dir;
    int type;
};

/** Takes one entry of a listing (`vfs_iterate`), with the cursor after it in
 * `next`: 0 to have the listing go on behind it, or nonzero to end the listing
 * before it. It may run under the directory's lock, so it calls no file system
 * and touches no user memory, whose fault could. */
typedef int (*vfs_dirent_put)(void *arg, const struct vfs_dirent *ent, uint32_t next);

/* What statfs reports; the system call layer copies it out as a
 * `struct user_statfs`. */
struct vfs_statfs {
    uint32_t magic;
    uint32_t bsize;
    uint64_t blocks;
    uint64_t bfree;
    uint64_t reserved; /* of the free blocks, those only a privileged writer takes */
    uint64_t files;    /* the inodes, and the free ones, or 0 for a type that */
    uint64_t ffree;    /* has no fixed count of them */
    uint32_t namelen;
};

struct vfs_cachestat;

/*
 * The operations, one set per type. A node handle is the type's own: a heap
 * record of the mount's for KRFFS, FAT32, exFAT and ext2, and one of a
 * classified path for the synthetic types.
 * Whoever receives a node from `lookup`, `create`, `mknod` or a mount's
 * root owns one hold on it and must `put` it; open file descriptions,
 * working directories, process roots and covering mounts keep theirs for as
 * long as they refer to it. For a type with empty `hold` and `put` the
 * pointers may be NULL.
 *
 * `lookup`, `read`, `readdir`, `readlink`, `getattr`, `path`, `open`,
 * `release`, `hold`, `put` and `statfs` run beside any other call with no lock
 * of the caller's but where they say so, each taking the locks of what it
 * reads. A change of a file or of a name runs under the locks of its nodes
 * (`lock_node`), or on a type without them under the mount's namespace lock,
 * and such a type keeps it from its own readers itself; the synthetic types
 * have locks of their own for it. `getattr` and `walk_attrs` give the mode, the
 * owner and the group as one change left them, whatever runs beside them.
 */
struct vfs_ops {
    /* One name in one directory, `..` included; `dir` NULL is the mount
     * root. The node comes back held. */
    int (*lookup)(struct vfs_mount *mnt, void *dir, const char *name, void **node);
    /* In place of `lookup`, for a synthetic type: the rest of the path, its
     * first `len` bytes, in one call. 0 with the node held; VFS_CLIMB with
     * `*left` at a `..` that climbs above the mount root, which the walk
     * takes there; VFS_ROOT with `*left` at the name of a nameless mount at
     * the mount root, which the walk enters; VFS_ENTER with a nameless mount
     * entered by more than one name in `*node`, entered, and `*left` past
     * those names, which the walk goes on in; VFS_LINK with the node of a
     * /proc/PID/fd/N, cwd or root link held and `*left` at the rest after
     * it, which the walk goes on with from the link's object; or a negative
     * errno. */
    int (*lookup_rest)(struct vfs_mount *mnt, const char *rest, uint32_t len, void **node,
                       const char **left, int use_real);
    void (*hold)(struct vfs_mount *mnt, void *node);
    void (*put)(struct vfs_mount *mnt, void *node);
    int (*getattr)(struct vfs_mount *mnt, void *node, struct vfs_stat *st);
    int (*setattr)(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st);
    /* Once for each open of the node, which `vfs_open_node` makes for a
     * description without O_PATH, a truncate(2), a program being run and a
     * loop device; `release` once at the end of that open, a description's
     * last close. The handle is the per-open object; a type that needs none
     * returns its node. `vfs_open_node` and `vfs_release` count the two, and
     * the record written at unmount gives both numbers. */
    int (*open)(struct vfs_mount *mnt, void *node, int flags, void **handle);
    void (*release)(struct vfs_mount *mnt, void *handle);
    int32_t (*read)(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                    uint64_t offset);
    int32_t (*write)(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                     uint64_t offset);
    /* Ftruncate and O_TRUNC request modification and change times even
     * at equal length. A pathname truncate requests only the size. */
    int (*truncate)(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times);
    int (*fsync)(struct vfs_mount *mnt, void *handle);
    /* One directory entry at `*cursor`, a position whose meaning belongs
     * to the file system (an image offset, a directory-entry index); the
     * call advances it past the entry it returns. A caller stores it
     * between calls and never interprets it. 1 with the entry filled, 0 at
     * the end, or a negative errno. */
    int (*readdir)(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent);
    /* The entries from `*cursor` on, each to `put` with `arg`, until it
     * refuses one, with the cursor moved past each it took: under one hold of
     * the directory's lock, which other readers share, as Linux's
     * `iterate_shared`. 0 at the end or when `put` ended it, or a negative
     * errno. NULL for a type that `vfs_iterate` reads by `readdir`. */
    int (*iterate)(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                   void *arg);
    /* The namespace. `rename` is within one mount; the system call layer
     * answers EXDEV across mounts. */
    int (*create)(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node);
    int (*unlink)(struct vfs_mount *mnt, void *dir, const char *name);
    int (*mkdir)(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode);
    int (*rmdir)(struct vfs_mount *mnt, void *dir, const char *name);
    int (*rename)(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                  const char *newname);
    int (*link)(struct vfs_mount *mnt, void *dir, const char *name, void *node);
    int (*readlink)(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);
    int (*statfs)(struct vfs_mount *mnt, struct vfs_statfs *st);
    int (*sync)(struct vfs_mount *mnt);
    /* The two halves of an unmount. The first writes the volume's last
     * metadata into cache buffers and dismantles nothing, so it can be
     * repeated or abandoned; the second frees the private state and is not
     * undone. The buffer cache is written between them.
     *
     * `abort_unmount` runs when the writeback or the flush fails after
     * `prepare_unmount` succeeded: the type puts back what it wrote for the
     * unmount, so the volume stays marked in use, and the unmount then goes
     * on. NULL for a type with nothing to put back. */
    int (*prepare_unmount)(struct vfs_mount *mnt);
    void (*abort_unmount)(struct vfs_mount *mnt);
    void (*unmount)(struct vfs_mount *mnt);
    /* The canonical path of a directory node within the mount, for a
     * directory descriptor's `*at` calls after a rename and for
     * `vfs_node_path`; NULL for a type whose directories do not move. 0,
     * -ENAMETOOLONG, -EIO for a read that fails, or -ENOENT for a
     * directory that has no name. */
    int (*path)(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);
    /* A symbolic link `name` in `dir` to `target`; NULL on a type without
     * them, which the common layer answers with EPERM. */
    int (*symlink)(struct vfs_mount *mnt, void *dir, const char *name, const char *target);
    /* A FIFO, a socket or a device node `name` in `dir`, by the S_IF type
     * bits of `mode`, with the device number `rdev` for a device. The node
     * comes back held, as `create` returns one. A type answers EPERM for a
     * kind it cannot keep; NULL on a type with none, which the common layer
     * answers with EPERM. */
    int (*mknod)(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
                 void **node);
    /* Make the mount read-only or writable, by VFS_MS_RDONLY in its new
     * `flags`, for mount(2) with MS_REMOUNT, before the VFS stores them: a
     * mount made read-only is synced and left as an unmount leaves its
     * volume, and one made writable is set up as a writable mount is; and
     * take the options of `options`, mount(2)'s data, NULL for none, that
     * the type lets a remount change. Called on every full remount.
     * NULL for a type that does none of this, whose remounts change only
     * the other flags. */
    int (*remount)(struct vfs_mount *mnt, uint32_t flags, const char *options);
    /* fallocate(2) on an open file, `mode` its FALLOC_FL_ bits: allocate
     * [offset, offset + len) ahead of its writes, the size grown to its end
     * unless FALLOC_FL_KEEP_SIZE, or punch a hole there. A mode the type does
     * not take is -EOPNOTSUPP; NULL for a type that takes none, which the
     * common layer answers with -EOPNOTSUPP. */
    int (*fallocate)(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                     uint64_t len);
    /* fdatasync(2): as `fsync`, but a change of the file's times alone need
     * not reach the medium. NULL for a type with nothing to leave out, whose
     * `fsync` then answers. */
    int (*fdatasync)(struct vfs_mount *mnt, void *handle);
    /* Take and give back the sleeping lock of the held node `node`
     * (sleeplock.h), for a type that sets `file_locked`; the lock covers
     * the node's attributes, its block map and a directory's entries. NULL
     * for any other type, whose changes the mount's namespace lock covers. */
    void (*lock_node)(struct vfs_mount *mnt, void *node);
    void (*unlock_node)(struct vfs_mount *mnt, void *node);
    /* Leave a mount for a power off, the root last (`kernel_shutdown`), for a
     * type whose namespace lock does not keep its writers out (`file_locked`):
     * close it to new writers for good, wait until the tick `deadline` for
     * those inside, holding no lock, and then do what `prepare_unmount` does. 0
     * when the volume is marked clean; -EBUSY when a writer is still inside at
     * the deadline, or another change is still owed, which leaves the volume
     * marked in use; or the error of the write. NULL for any other type, whose
     * shutdown takes the namespace lock and calls `prepare_unmount`. */
    int (*shutdown)(struct vfs_mount *mnt, uint64_t deadline);
    /* Extended attributes in kernel buffers: GET/LIST return bytes, SET/REMOVE
     * return 0, or -errno. Size zero queries length. The caller checks access
     * and holds the node lock for SET/REMOVE; GET/LIST run with no lock of the
     * caller's, beside a change, under a lock of the type's own. Flags are
     * Linux's CREATE=1 and REPLACE=2. */
    int (*xattr)(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg);
    /* Count the inclusive range of 4096-byte pages [first, last], clipped
     * to the file's size, into the zeroed `cs`. The caller holds the
     * description and no lock, so the count takes the file's own. Walk
     * resident entries or allocated map branches, read no disk block, and
     * offer scheduling during a long walk.
     * NULL for a type that keeps no file page in memory. */
    void (*cachestat)(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                      struct vfs_cachestat *cs);
    /* Drop a hold on `node` when it is not the last and the put has nothing
     * else to do: 1 when it did, 0 with nothing changed when the caller must
     * `put`, which may sleep. A type that sets `name_cache` or has `lookup_rcu`
     * has it, for a cached walk (`struct walk` in vfs.c); NULL for any other
     * type. */
    int (*put_unless_last)(struct vfs_mount *mnt, void *node);
    /* Copy the target of the symbolic link `node` into `buf` of `cap` bytes,
     * with a NUL, when the node in memory holds it, as Linux's `i_link` does
     * for a fast link: its length, or -1 for a target that must be read with
     * `readlink`. Takes no lock and does not sleep, for a cached walk, whose
     * read section or hold keeps the node; NULL for a type that keeps no target
     * so. */
    int (*readlink_cached)(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);
    /* Read pages `first` to `first + count - 1` of the regular file open as
     * `handle` into the page frames `frames`, a page each, with zeros in a
     * hole and past the end of the file, the device's transfer landing in
     * the frames where it can (`block_read_frames`), as Linux's
     * `readahead` of `address_space_operations` reads into the page
     * cache's folios. The pages filled, from the first, which stop short of
     * `count` only at the end of the file or at a failed read after the
     * first; 0 at or past the end; or a negative errno. A frame left
     * unfilled may still be a device's to fill (`block_read_frames`), and
     * the caller lets go of it and reads that page into another. A file's
     * page in memory is the type's only where the type says so: the caller
     * keeps what it reads in the file page cache. NULL for a type that
     * reads no page so, whose caller reads with `read`.
     *
     * With `done` not NULL the type starts the reads and returns without
     * waiting for the device, as Linux's `readahead` submits its bios
     * (fs/mpage.c), and calls `done->fn` once for each frame, with
     * `done->index` plus the frame's place in `frames`, whether from the
     * device's completion or in the call for a frame it fills itself
     * (`struct block_frames_done`); the answer is then the pages it
     * started, each of which the completion will be or was called for, and
     * the caller lets go of the frames from there on itself. The page the
     * file ends in may then have behind the end what the device had there,
     * which the completion clears. */
    int32_t (*read_frames)(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                           const uintptr_t *frames, const struct block_frames_done *done);
    /* The node an open handle holds, for a type whose `open` gives a handle
     * of its own; NULL for a type whose handle is its node. */
    void *(*handle_node)(void *handle);
    /* Move into the buffer cache what the type keeps dirty outside it and
     * has kept since tick `before` or longer, for the flusher (writeback.h),
     * which then writes the device's dirty buffers back, those just moved
     * among them: no flush, and no write of the device but those the cache
     * makes to free its buffers, and on ext4 the data of files being written,
     * whose blocks the volume then learns (ext2_fresh.c). Called with
     * admission and no lock, as `sync` is, at each turn of the flusher and
     * never with `before` 0. 1 when something moved, 0 when nothing was old
     * enough, or -errno, which the type has recorded. NULL for a type that
     * keeps nothing dirty outside the cache. */
    int (*writeback)(struct vfs_mount *mnt, uint64_t before);
    /* Take and give back the write lock of the held regular file `node`
     * (sleeplock.h): the lock that keeps the file's writes, truncations and
     * fallocates in order, as Linux's `i_rwsem` keeps them, taken before the
     * node's lock (`lock_node`), or on a type without one the mount's
     * namespace lock, and held across a whole write, a vector's included, while
     * the node's lock is let go around a fault on the writer's buffer. A fault
     * on a mapping of a file takes that file's node lock and never a write
     * lock, so a writer that holds one may fault. The holder takes it again by
     * depth. NULL for a type whose writes the description's lock and the
     * namespace lock keep in order. */
    void (*lock_write)(struct vfs_mount *mnt, void *node);
    void (*unlock_write)(struct vfs_mount *mnt, void *node);
    /* renameat2(2) with VFS_RENAME_EXCHANGE, which swaps the names
     * `oldname` in `olddir` and `newname` in `newdir`, both there, whatever
     * their kinds, or with VFS_RENAME_WHITEOUT, which renames as `rename`
     * does and leaves at the old name a whiteout, a character device of
     * number 0:0 and mode 0, owned as a new node is. The common layer has
     * made Linux's checks of both names, and the two names are of two
     * different nodes. 0, or the type's error. NULL for a type that takes
     * neither, which the common layer answers with -EINVAL, as Linux's ext2
     * does (fs/ext2/namei.c in 6.12), and which it answers too for a mount
     * that sets VFS_RENAMES_PLAIN. */
    int (*rename_flags)(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                        const char *newname, uint32_t flags);
    /* open(2) with O_TMPFILE: a new regular file of `mode` in the
     * directory `dir`, the root for NULL, with no name, which a hard link
     * may give it only when `linkable` is set, as Linux's I_LINKABLE allows;
     * that link, `link`, clears it. Owned as `create` owns a new file. 0
     * with the node held, its link count 0, so that its last put frees it;
     * -ENOENT for a removed directory, or the type's error. NULL for a type
     * without, which open(2) answers with -EOPNOTSUPP. */
    int (*tmpfile)(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node);
    /* Let the cache go of the clean blocks of the bytes [offset, offset +
     * len) of the regular file open as `handle`, which an O_DIRECT read or
     * write has just moved, so that no copy of them stays in memory, as
     * Linux's direct I/O leaves no page of the range in the file's cache; a
     * dirty block stays for its write. NULL for a type that keeps no copy
     * of a file's data apart from the file. */
    void (*uncache)(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len);
    /* How many bytes into a 512-byte sector of the medium the first byte of
     * the regular file open as `handle` lies: the phase a loop device over
     * the file records at attachment, under the file's lock. NULL for a type
     * that keeps a file's bytes in whole blocks. */
    uint32_t (*phase)(void *handle);
    /* The first byte at or after `offset` and before `end` of the regular
     * file open as `handle` that a block of the medium holds, or `end` when
     * only holes lie between, for an unaligned O_DIRECT read, which Linux's
     * ext2 answers with zeros where it meets only holes
     * (`iomap_dio_hole_iter`). NULL for a type that checks the alignment
     * of the whole read, as Linux's FAT and exFAT do
     * (`__blockdev_direct_IO`). */
    uint64_t (*data_at)(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t end);
    /* The answer of the POSIX access ACL of `node` for the `want` bits
     * (CRED_R, CRED_W, CRED_X) to a caller that does not own it, as Linux's
     * `check_acl` gives it: 0 when it grants them, -EACCES when it refuses
     * them, -EAGAIN when the node has none, so that its group and other
     * bits decide, or the error of reading it. `use_real` judges by the
     * real ids. Called on a held node with or without its lock, only on a
     * mount whose `sb_posixacl` is set; NULL for a type that keeps none. */
    int (*check_acl)(struct vfs_mount *mnt, void *node, int want, int use_real);
#define VFS_MAY_NOT_BLOCK 0x80 /* in `want`: -ECHILD in place of a sleep, Linux's MAY_NOT_BLOCK */
#define VFS_MAY_ACCESS    0x10 /* in `want`: Linux's MAY_ACCESS and MAY_CHDIR (`vfs_may_access`) */
    /* Read the mode, the owner IDs and the inode flags of a node, held or kept
     * by an RCU read section, for a cached path walk and for the guards of a
     * change of a name. Fill only mode, uid, gid, flags and flags_known. NULL
     * uses getattr. */
    void (*walk_attrs)(void *node, struct vfs_stat *st);
    /* Answer unlink of a name already found absent under the directory's
     * node lock. May check whether changes are admitted, but cannot change
     * the directory. NULL uses unlink. */
    int (*unlink_absent)(struct vfs_mount *mnt);
    /* What a close of a descriptor of the file open as `handle` does
     * before the descriptor's record locks go, at every close and not only
     * the last, as Linux's `flush`: FUSE's FLUSH request, which `owner`,
     * the closing descriptor table, names as Linux's lock owner names it.
     * 0, or an error that close(2) returns, the descriptor closed all the
     * same. NULL for a type with nothing to do (`vfs_flush`). */
    int (*flush)(struct vfs_mount *mnt, void *handle, const void *owner);
    /* Whether the file open as `handle` may be mapped, shared when `shared`
     * is 1, with the VM_PROT_ bits `prot`, and what the type must do first,
     * as Linux's `mmap` file operation: FUSE refuses a shared mapping of a
     * file opened for direct I/O, and an overlay copies a lower file up
     * before a shared writable mapping. 0, or the error mmap(2) returns.
     * NULL for a type whose files map through `read_frames` as they are
     * (`vfs_map_check`). */
    int (*map)(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot);
    /* Begin a forced unmount, umount2(2) with MNT_FORCE, before the
     * unmount waits for the operations in flight, as Linux's
     * `umount_begin`: FUSE aborts its connection, so that every request
     * waiting on a daemon ends with ENOTCONN. NULL for a type that a force
     * changes nothing for (`vfs_umount_begin`). */
    void (*umount_begin)(struct vfs_mount *mnt);
    /* Whether `open` itself cut the file of `handle` for O_TRUNC, as a
     * file server may; the open's `truncate` follows all the same. */
    int (*open_cut)(void *handle);
    /* Make a file as `create` does, or for a NULL `name` as `tmpfile` does,
     * for an open(2) with `flags`, in place of both, on a type whose server
     * makes a file and opens it in one request, which those flags must
     * reach, as Linux's `atomic_open`. The `open` of the node by the same
     * thread, with the same flags but for O_TRUNC, follows. NULL for any
     * other type (`vfs_create_open`, `vfs_tmpfile`). */
    int (*create_open)(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                       void **node);
    /* The block of the device that holds block `index` of the regular file
     * `node`, 0 for a hole, into `*block`, and the type's block size in
     * bytes into `*size`, as Linux's `bmap`; for a swap file, whose pages
     * swap writes straight to the device, so that the type first writes out
     * what the buffer cache still has to write of the block. 0 or a negative
     * errno. NULL for a type that keeps no such map, whose files swapon(2)
     * refuses. */
    int (*bmap)(struct vfs_mount *mnt, void *node, uint32_t index, uint64_t *block, uint32_t *size);
    /* The sleeping lock `lock_node` takes for the held node `node`, for a
     * caller that shares it (`vfs_node_share`). NULL for a type that does not
     * set `file_locked`, and for one whose lock is not to be shared. */
    struct sleep_lock *(*node_lock)(struct vfs_mount *mnt, void *node);
    /* Look `name`, neither `.` nor `..`, up in the directory `dir` for a walk
     * (`struct walk` in vfs.c), in its RCU read section and without the mount's
     * namespace lock, for a type whose names the name cache does not keep: 0
     * with the node in `*node`, which only the section keeps
     * (`hold_unless_gone`); -ENOENT; or -EAGAIN for the walk to go again.
     * Nothing need hold `dir` or be on the mount, whose `priv` an unmount may
     * have cleared. It does not sleep. A type that has it has `hold`,
     * `hold_unless_gone`, `put`, `put_unless_last`, `readlink`,
     * `readlink_cached`, `walk_attrs` and `getattr` too, and all but `put`, and
     * `check_acl` and `permission`, run so, on a node the caller holds or the
     * section keeps. NULL for any other type. */
    int (*lookup_rcu)(struct vfs_mount *mnt, void *dir, const char *name, void **node);
    /* Take a hold on `node`, which the caller found in an RCU read section and
     * nothing need hold any more: 1, or 0 when the node is going, after which
     * it is nobody's to take. The mount is entered. Does not sleep. A type a
     * cached walk stands on has it, and frees the memory of its nodes and of
     * what `lookup_rcu`, `walk_attrs`, `readlink_cached` and `check_acl` read a
     * grace period after they went. NULL for any other type. */
    int (*hold_unless_gone)(struct vfs_mount *mnt, void *node);
    /* Whether the held directory `dir` has lost its name, by an rmdir or a
     * rename over it, as Linux's S_DEAD and d_unlinked say: it reads the
     * node in memory alone, takes no lock and does not sleep. NULL for a
     * type that keeps no removed directory, or does not know of one
     * (`vfs_dir_removed`). */
    int (*dir_removed)(const void *dir);
    /* Look `name`, neither `.` nor `..`, up in the directory `dir` for a cached
     * walk (`walk_search`), on a type with `lookup_rest` that sets
     * `name_cache`: 0 with the node held in `*node`, which the name cache may
     * keep for as long as no table of /proc, /sys or /dev changes
     * (`vfs_tables_still`); VFS_NAME_ONCE with one it may not keep; -ENOENT; or
     * -EAGAIN for a name that `lookup_rest` must take, a place with a mount on
     * it in /dev among them. Called with no lock, and may sleep. NULL for any
     * other type. */
    int (*lookup_name)(struct vfs_mount *mnt, void *dir, const char *name, void **node);
    /* Put on the medium every file named or closed on the mount so far that it
     * may lack, with its bytes and its path, before a removal on another
     * volume (`vfs_given_write`). Called with no lock, by one thread at a time
     * for a mount, and may sleep. 0, or -errno. NULL for a type that never
     * calls `vfs_given`. */
    int (*give)(struct vfs_mount *mnt);
    /* Whether the removal of a name of `node` from the directory `dir`, both
     * locked, takes a file with bytes from the medium. NULL for a type of
     * which `getattr` tells it: no other name, and a size or a link's target
     * (`vfs_removal_waits`). */
    int (*removal_takes)(struct vfs_mount *mnt, void *dir, void *node);
    /* Write the `count` elements at `iov`, less than 2 GiB, at the end of the
     * file open as `handle`, for a type with files that grow without it, whose
     * end only the write itself finds, as one that passes through to a file of
     * another mount. They go there as one, with no other write of the file
     * between two of them: the bytes written, with `*end` past the last, cut at
     * the caller's RLIMIT_FSIZE, or -errno. A `count` of 0 writes nothing and
     * is 0; -EOPNOTSUPP, with nothing done, for a file whose size the type
     * knows, at which the caller writes. NULL for a type with no other. */
    int32_t (*append)(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov,
                      int count, uint64_t *end);
    /* The first byte at or after `from` of the regular file open as `handle`
     * that is data, or with `hole` that lies in a hole, into `*at`, for
     * lseek(2) with SEEK_DATA and SEEK_HOLE. A hole is what the type knows to
     * read as zeros without a block of its own, and the end of the file is one;
     * a byte the type is not sure of is data, since a copy leaves out what it
     * is told is a hole. 0; -ENXIO when `from` is at or past the end, or no
     * data follows; or the error of reading the map. Called with no lock of the
     * file, after what mappings stored in it went to the type
     * (`vfs_seek_extent`), and may sleep. NULL for a type that keeps no map of
     * its holes, whose files are data to their ends. */
    int (*seek_extent)(struct vfs_mount *mnt, void *handle, int hole, uint64_t from, uint64_t *at);
    /* Give the device what the cache has dirty of the file open as `handle`,
     * for sync_file_range(2), and wait for its answers, with no commit of a
     * journal and no flush of the disk's cache, so that a stop may still take
     * it back. 0, or -errno. NULL for a type with no such step, whose
     * `fdatasync` or `fsync` then does more, unless it has `write_range`. */
    int (*write_data)(struct vfs_mount *mnt, void *handle);
    /* The inode number `node` has, from memory, into `*ino`, for a type whose
     * `getattr` may ask a program that serves the mount: the one it gave last.
     * 0, or -1 before it gave one. Takes no lock and does not sleep. NULL for
     * any other type (`vfs_node_ino`). */
    int (*known_ino)(const void *node, uint64_t *ino);
    /* `write_data` of the bytes [from, end) alone, or of a little more, for a
     * type that knows where in the file its changed pages are. */
    int (*write_range)(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end);
    /* The failure of a write-back of the file open as `handle` that the handle
     * has not been told of, for a type that keeps those with the file, and tell
     * it: 0, or -errno. */
    int (*data_error)(struct vfs_mount *mnt, void *handle);
    /* Find the file whose inode has the number `ino` and the generation `gen`,
     * those of `getattr`, for a handle (`vfs_by_number`): 0 with it held in
     * `*node`, and when a name of it is at hand the directory, held, in `*dir`
     * with the name in `leaf`, else NULL in `*dir`; -ESTALE for one that is not
     * there; or -ENOMEM. A number that names no file is no damage, and nothing
     * is reported of it. The mount is entered. May sleep. NULL for a type of
     * which another file may take the identity, whose handles open nothing. */
    int (*by_number)(struct vfs_mount *mnt, uint64_t ino, uint32_t gen, void **node, void **dir,
                     char *leaf);
};

/* `lookup_name`'s answer for a node whose name the name cache may not keep. */
#define VFS_NAME_ONCE 1

/* Whether a mount with no device is synced (`nodev_sync`): never, which is
 * right for a type that keeps nothing to write; by syncfs(2) of a file of it
 * alone; or by sync(2) too. */
#define VFS_NODEV_NONE   0
#define VFS_NODEV_SYNCFS 1
#define VFS_NODEV_SYNC   2

/* `names_after_call` of a mount whose file system a program serves
 * (`vfs_served`). */
#define VFS_NAMES_SERVED 2

/* The open flag that with O_TMPFILE makes a file no link may name, O_EXCL in
 * x86's numbering. */
#define VFS_O_EXCL 0200

/* renameat2(2)'s flags, Linux's values. */
#define VFS_RENAME_NOREPLACE 1u
#define VFS_RENAME_EXCHANGE  2u
#define VFS_RENAME_WHITEOUT  4u

/* What a type's regular files take of O_DIRECT (`direct_io`): nothing,
 * which open(2) and fcntl(2) refuse with -EINVAL, as Linux refuses a file
 * without FMODE_CAN_ODIRECT; any offset, length and buffer, as Linux's
 * tmpfs takes them; or each a multiple of the device's sector, as Linux's
 * ext2 asks (fs/iomap/direct-io.c: `iomap_dio_bio_iter`). */
#define VFS_DIRECT_NONE   0
#define VFS_DIRECT_ANY    1
#define VFS_DIRECT_SECTOR 2

/* What cachestat(2) counts over a file's range of pages, in the order and
 * widths of Linux's struct cachestat. A page that was in memory and went is
 * counted by Linux as evicted, and as recently evicted when it went lately;
 * no type here keeps a trace of the pages it lets go, so both stay 0, and
 * so does `writeback`, a write-back never being under way between calls. */
struct vfs_cachestat {
    uint64_t cache;
    uint64_t dirty;
    uint64_t writeback;
    uint64_t evicted;
    uint64_t recently_evicted;
};

/* One file-system kind: the name mount(2) takes and /proc/filesystems
 * lists, the constructor, and the operations. The constructor validates the
 * volume, parses `options`, sets `mnt->priv` and `mnt->root`, and returns;
 * one that fails leaves nothing behind. */
struct vfs_type {
    const char *name;
    int (*mount)(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options);
    const struct vfs_ops *ops;
    /* Nonzero for a type that stands on no device, tmpfs, mqueue and the
     * three synthetic types: mount(2) takes any source string for one and
     * claims no sectors, and /proc/filesystems marks it `nodev`. */
    int nodev;
    /* Nonzero for a type whose names the name cache keeps (dcache.h): one whose
     * `hold` keeps a node at one address, takes at most a spinlock of the
     * type's own on a node already held, whose names compare byte for byte, and
     * whose namespace changes only through the wrappers of vfs.c. Its `getattr`
     * of a held node reads only the node, so a walk may judge a search
     * permission in its read section, and it has `put_unless_last`. ext2 and
     * the overlay are such types. Or a type of tables, proc, sysfs or devtmpfs,
     * whose `lookup_name` says which names may be kept, and whose nodes never
     * change. VFS_NAMES_ASKED for a type with such nodes whose names the cache
     * never keeps: FAT32 and exFAT, where several spellings name one file,
     * FUSE, whose server says how long a name stands, and KRFFS, which has no
     * hard links and one name for each node in the node itself. A walk asks the
     * type for each name, and a change of one counts for every name of its
     * directory. */
    int name_cache;
#define VFS_NAMES_ASKED 2
    /* Nonzero for a type that locks each file on its own (`lock_node`) in
     * place of the mount's namespace lock: a change locks the nodes it
     * changes, so that a slow request for one file stops only that file's
     * users. */
    int file_locked;
    /* Nonzero for a type whose directory cursor is a byte of the directory,
     * which its `readdir` moves to the next record's start when a seek or a
     * change of the directory leaves it elsewhere: lseek(2) takes any place
     * in such a directory through the mount's `max_bytes`, and SEEK_END,
     * SEEK_DATA and SEEK_HOLE from its size, as Linux's
     * `generic_file_llseek` does on an ext2 directory. Any other type's
     * `readdir` is given only a place it gave. */
    int dir_seeks_bytes;
    /* What the type's regular files take of O_DIRECT: a VFS_DIRECT_ value. */
    int direct_io;
    /* Whether the type takes the mount option `key`, with the text `value`
     * or NULL for a bare one: 0 or -EINVAL, which fsconfig(2) answers at
     * once. NULL for a type that judges its options at the mount alone. */
    int (*option)(const char *key, const char *value);
    /* Nonzero for a type whose `read` and `write` move the bytes of a
     * buffer in the caller's memory by the copies of usercopy.h
     * (`copy_to_buffer`), or hand it on to another type's through
     * `vfs_read` and `vfs_write`, since a page of it may go at any moment.
     * Those two give any other type a kernel buffer. */
    int user_buffers;
};

/* How a file system renders one of its options to the mount tables. */
enum vfs_option_format {
    VFS_OPT_WORD, /* complete option in the name */
    VFS_OPT_DEC,
    VFS_OPT_OCT,
    VFS_OPT_OCT3,
    VFS_OPT_OCT4,
    VFS_OPT_KIB
};
typedef void (*vfs_option_emit)(void *out, const char *name, uint64_t value,
                                enum vfs_option_format format);

/* What one processor counted on a mount: the operations that entered it and
 * those that left it, the references taken and given back, and the opens and
 * their releases. They fill a cache line, so that two processors that walk
 * through one mount or open files on it do not take a line from each other
 * each time, as Linux counts a mount's holds for each processor (`mnt_pcp`,
 * fs/mount.h). An operation may leave, and a reference be given back, on
 * another processor than the one it began on, so only the sums over all of
 * them say how many are left (`vfs_mount_visits`, `vfs_mount_refs`). All
 * wrap. */
struct vfs_visits {
    uint32_t entered;
    uint32_t left;
    uint32_t taken;
    uint32_t given;
    uint32_t opens;
    uint32_t releases;
    uint32_t rest[10];
};

/* One table entry. `covered` is the held node of the directory this mount
 * covers, on `parent`; the root and the nameless mounts cover nothing.
 * The references (`vfs_mount_refs`) are what keeps the mount from being
 * unmounted: the descriptions on it, the working directories and process
 * roots in it, the child mounts under it and the binds that show it. The
 * visits count the operations in flight, which is what unmount drains. Both
 * change in atomic steps (`vfs_mount_get`, `vfs_mount_put`, `vfs_enter`,
 * `vfs_leave`), and the unmount judges them under the tree lock, once the
 * mount's state keeps new ones out. */
struct vfs_mount {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    uint32_t id;         /* its number in mountinfo and statx, one more than its slot */
    const struct vfs_type *type;
    block_device_t *dev; /* NULL for the KRFFS root and a type with no device */
    /* st_dev of the files: the source device's at mount time, or the number
     * the type's constructor gives a file system with no device, as nsfs,
     * FUSE's control file system and a devpts instance have; 0 for none.
     * The walks of the table read it here, never behind the root, which a
     * mount being made does not have yet. */
    uint32_t source_dev;
    /* The mount's VFS_MS_ flags. On a base mount VFS_MS_RDONLY is the file
     * system's read-only state, Linux's SB_RDONLY, which a mount or a
     * remount without MS_BIND sets and a type, a failed write or a halt
     * may set later, and `mnt_rdonly` is the mount's own; on a bind it is
     * the bind's own, Linux's MNT_READONLY (`vfs_mount_flags`). */
    uint32_t flags;
    /* On a base mount, whether this mount alone is read-only, Linux's
     * MNT_READONLY: set by a mount read-only, or one its type made
     * read-only as it mounted, as mount(8) mounts again read-only on
     * Linux, and by MS_REMOUNT with MS_RDONLY, with MS_BIND while its file
     * system stays writable. Unused on a bind. */
    int mnt_rdonly;
    int sb_noexec; /* the file system forbids exec through every mount */
    /* On a base mount, Linux's SB_POSIXACL: the file system enforces POSIX
     * ACLs (`check_acl`) and applies the umask itself, where a directory
     * has no default ACL, so a creation hands it the mode unmasked. */
    int sb_posixacl;
    /* On a base mount of a type with `rename_flags`, what its mount found of
     * the volume: 0 for a type whose every mount takes the flags,
     * VFS_RENAMES_PLAIN for a volume that takes none, as ext2 without a
     * journal, where a stop could leave half of an exchange, and
     * VFS_RENAMES_WHOLE for one that does where another of the type may not
     * (`vfs_renames_flags`). */
    int sb_renames;
#define VFS_RENAMES_PLAIN 1
#define VFS_RENAMES_WHOLE 2
    /* Optional, on the base mount. Emits current file-system options. */
    void (*show_options)(const struct vfs_mount *, vfs_option_emit, void *);
    int state;
    struct vfs_mount *parent;
    /* The mounts whose `parent` it is, oldest first, linked through `sibling`
     * and `sibling_prev`, so that a walk of a tree reads the mounts on each of
     * its mounts and not the whole table (vfs_prop.c), as Linux's `mnt_mounts`
     * does. `listed_on` is the mount whose list holds this one: its parent, or
     * NULL once that record is freed with this one still on it. Changed with
     * `parent` (`mount_attach` in vfs.c), under the tree lock and the mount
     * table's; a walk without the tree lock reads the list under RCU. */
    struct vfs_mount *children;
    struct vfs_mount *children_last;
    uint32_t nameless; /* of `children`, those that cover no node */
    struct vfs_mount *sibling;
    struct vfs_mount *sibling_prev;
    struct vfs_mount *listed_on;
    void *covered;
    /* The entry by which the mount came over `covered`, a file, as a mount on
     * Linux is on a dentry: the mount is on that name alone and not on another
     * of the file's (`mount_covers` in vfs.c), follows a rename of it and goes
     * with it. A mount's record (`vfs_name_for_mount`), or NULL for a
     * directory, for a file of a type without `link`, which has one name, and
     * for one whose entry is not known, by whose every name a walk then comes
     * to the mount. Changed with `covered`, and read in a read section of
     * RCU. */
    struct vfs_name *on;
    /* The next mount in the chain of the hash that finds a mount by its parent
     * and the node it covers (`vfs_mount_chain`), as Linux's `lookup_mnt`
     * does, and the link that points at this one, NULL while it covers no
     * node. Changed with `covered`, under the tree lock and the mount table's;
     * a walk without the tree lock reads the chain under RCU. */
    struct vfs_mount *hash_next;
    struct vfs_mount **hash_at;
    /* While it is on a chain, the base of the mount it is on, as it was when
     * the mount went on the chain: compared and never followed, since the
     * parent's record may go before this one leaves the chain. */
    const struct vfs_mount *hash_base;
    /* Its place, the path of what it covers from the root of the mount
     * table, at most VFS_COVERED_PATH_MAX bytes: a string of the record
     * (vfs_tree.h). */
    const char *covered_path;
    /* Nonzero when the mount is one of its parent's references, as every one
     * but the permanent mounts is where the boot put them. */
    int on_parent;
    /* Nonzero once an unmount or the end of its namespace has taken the mount
     * from view. It then does not keep its parent, whose end takes it off
     * (`vfs_mount_off`), linked through `off_next` with the node it covered in
     * `off_node` of `off_from` until that is let go of. Under the tree lock. */
    int loose;
    struct vfs_mount *off_next, *off_from;
    void *off_node;
    struct vfs_name *off_on; /* what `on` was */
    /* Of its references, those of the fspick(2) contexts on the base of its
     * file system, which an unmount does not find busy. */
    uint32_t picks;
    /* The operations in flight, the references and the opens: a line of
     * `visits` for each of the first `visit_lines` processors, in the block
     * `visits_block` of the heap, and `visits_shared` for the others, which is
     * all of them on a machine of one processor, for a mount made before the
     * others started and when the heap had no room. */
    struct vfs_visits *visits;
    void *visits_block;
    uint32_t visit_lines;
    struct vfs_visits visits_shared;
    /* Of the visits, how many are the kernel's own (`vfs_enter_own`), or more
     * while one comes or goes: an unmount waits for those however long they
     * take, and takes any other that lasts for a user. */
    uint32_t own_visits;
    /* While an unmount waits for the visits to end and has not yet found
     * whether the mount goes, `draining` is set and `drain_since` the low
     * half of the tick it began at (`vfs_enter`). Under the tree lock. */
    int draining;
    uint32_t drain_since;
    /* While an unmount decides whether this mount goes with the one it was
     * asked for, a copy of that one, nobody enters it (`vfs_enter`). Set and
     * cleared in one hold of the tree lock, so that nobody who has the lock
     * finds it set (`vfs_copies_shut`). */
    unsigned int shut;
    /* An unmount that took this mount from view has waited its second for the
     * operations on it to end and waits no more: the one that ends last has it
     * unmounted (`outwaited_left` in vfs.c). Set under the tree lock. */
    int outwaited;
    /* On the base of a file system that a program serves, how many of the
     * visits are syncs that wait for that server (`mount_write` in vfs.c).
     * Under the tree lock. */
    uint32_t asking;
    /* On the base of a file system on a device, the number of the last
     * umount2(2) that took a mount of it from view, which waits for its end
     * when that was the last one (`volume_settle` in vfs.c). Under the tree
     * lock. */
    uint32_t taken_by;
    /* The namespace lock (`vfs_ns_lock`). */
    struct sleep_lock ns;
    /* On the base of a file-locked mount, changes of names share this
     * before taking any inode lock (vfs_name_lock_changes). A path retry
     * takes it exclusively. */
    struct rwsem name_walk;
    /* On a type that sets `file_locked`, the lock a rename between two
     * directories, or of a directory, takes before any directory's
     * (`vfs_rename_lock`), so that no other such rename changes which is
     * above the other while it asks, nor the paths of the mounts' places
     * while it brings them up to date. A bind's is its base's. */
    struct sleep_lock rename;
    void *root; /* the mount's root node, held for the mount's life */
    /* Of a bind of a file, the entry that is its root, as `on` records one: a
     * mount over that root is on this entry. */
    struct vfs_name *top;
    void *priv;
    struct fc_inode *filecache_files; /* cached inodes on the base, under fc_lock */
    /* The largest offset a file of the volume takes, Linux's `s_maxbytes`,
     * which the constructor of a type that sets `dir_seeks_bytes` sets and
     * lseek(2) of its directories is bounded by; a bind's is its base's. */
    uint64_t max_bytes;
    /* The error of the first failed write, 0 for none: the latch that
     * keeps the mount read-only for the rest of its life, which a remount
     * read-write refuses. A sync reports errors through `wb_err`. Of a base
     * mount alone, for its binds too; set in one step with the read-only flag
     * (`vfs_mount_stop`), and read as a word with no lock. */
    int write_error;
    /* On a base mount, how often a fault made it read-only (`vfs_mount_stop`),
     * by which a remount finds one that came while it ran. Under the table's
     * lock, as every change of `flags` once the mount is made. */
    uint32_t stops;
    /* On a base mount, set once the log has the record of the fault that made
     * it read-only for good, which it gets once (`stop_first` in vfs.c). */
    int stop_told;
    /* Set while a remount makes this mount read-only, from the check for
     * writers on (`fd_mount_readonly_begin`) to the flag's change: an open
     * for writing is refused with EROFS meanwhile (`fd_ofd_access`), as
     * Linux's s_readonly_remount makes mnt_is_readonly true: 1 through the
     * mount and, on a base, every bind of it, and 2 on a base whose own
     * flag alone changes (MS_BIND), through the base alone. Under fd.c's
     * lock of the descriptions. */
    int readonly_pending;
    /* The descriptions that hold a write or a swap reservation through this
     * very mount (`fd_ofd_access`), as Linux's mnt_writers; a base does not
     * count those through its binds. Under the same lock. */
    uint32_t writers;
    /* On a base mount, those through it and through every bind of it, in a
     * namespace or in none; 0 on a bind. Under the same lock. */
    uint32_t fs_writers;
    /* The write-back errors of the file system, on the base mount, as
     * Linux's errseq_t (lib/errseq.c): the last error's errno in the low
     * twelve bits, a bit set once a sync has reported it, and above them a
     * count that moves when a new error follows a reported one. fsync and
     * fdatasync report `wb_err`, Linux's mapping's `wb_err`, and syncfs
     * `sb_wb_err`, the superblock's `s_wb_err`, each once to each open
     * description, which keeps a cursor into each (`vfs_wb_err_sample`).
     * The `sb_wb_err` of an overlay is its upper layer's (`vfs_sync_base`).
     * Under `wb_err_lock` (vfs.c). */
    uint32_t wb_err;
    uint32_t sb_wb_err;
    /* On the base mount, the error sequences of the files whose mapped
     * pages failed a write-back, each kept as `wb_err` is, which fsync,
     * fdatasync and MS_SYNC report to the file's descriptions alone
     * (`vfs_ino_err_set`). Under `wb_err_lock` (vfs.c). */
    struct vfs_ino_err *ino_errs;
    /* The tick since which what a write-back of shared mappings' pages put
     * in the file system may have been dirty, the oldest kept, on the base
     * mount; 0 for none (`vfs_writeback_aged`). Under `aged_lock` (vfs.c). */
    uint64_t aged;
    /* On the base mount, the sessions whose programs have put files here that
     * the medium may lack, each the bit of its number modulo 32, and of them
     * those since the last write for a removal on another volume began; those
     * that a removal is to tell of a file here that lost bytes
     * (`vfs_ino_err_set`); and whether such a write is under way
     * (`vfs_given_write`): under `given_lock` (vfs.c). */
    uint32_t given_by, given_new, given_lost;
    int giving;
    int claim; /* the devfs claim on the source's sectors, or -1 */
    /* The source string mount(2) was given, for /proc/mounts: a string of
     * the record (vfs_tree.h). */
    const char *source;
    /* The ids of the live mount namespaces that see it (proc/ns.h): the
     * one it was made or copied in, or none once it is hidden. The memfd
     * mount, which no walk reaches, is the one record every namespace
     * sees. Its words are freed with the record (vfs_ns.c). */
    struct idset ns_seen;
    /* For the copy a new mount namespace made of a mount
     * (`vfs_mntns_copy`), the record it was copied from, and the record
     * that one was first copied from, the mount of the boot or of mount(2)
     * at the start of the chain; NULL for every other mount. Compared, never
     * followed, since the record copied may be gone. */
    const struct vfs_mount *copy_of;
    const struct vfs_mount *origin;
    /* The inotify watches on the file system, counted on its base mount
     * (`inotify_mount_watched`); changes under `mount_table_lock` and is
     * read without it as one word. */
    int inotify_watched;
    /* For a bind mount, the mount whose file system it shows, never itself
     * a bind, and the path of its root within that file system; NULL and
     * empty for every other mount. A bind has that mount's type, device,
     * private state and lock, and its own root, flags and place. */
    struct vfs_mount *bind_of;
    const char *bind_root; /* a string of the record (vfs_tree.h) */
    /* The order the mounts were made in, which /proc/PID/mountinfo lists
     * them by, so that a mount over another's root comes after it. */
    uint32_t seq;
    /* The peer group it is in and the one it receives from, 0 for none
     * (vfs_prop.c): /proc/PID/mountinfo's shared:N and master:N. */
    uint32_t group;
    uint32_t master;
    int unbindable; /* a bind of it is refused, and a recursive one skips it */
    /* Set on the copies that a mount namespace of another user namespace
     * was made with: one cannot be moved or unmounted by itself, which
     * would show what it hides. Linux's MNT_LOCKED. */
    int locked;
    /* Of the change of the tree of mounts under way (vfs_prop.c): the next
     * mount of its tree, the next tree made, its copy made last, the place
     * it moves to, and a MARK_ value. */
    struct vfs_mount *tree_next;
    struct vfs_mount *trees;
    struct vfs_mount *twin;
    const char *place_next;
    int mark;
    /* The root that a rename under way gives the bind (`vfs_binds_ready`), or
     * NULL, under the locks of that rename and the tree lock. */
    const char *root_next;
    /* Set when an unmount or a rename left the mount a place it no longer has,
     * for want of memory, until it has the right one (`vfs_places_settle`,
     * `vfs_places_look`). */
    int place_owed;
    /* On a base mount, the subtype mount(2) named after the type and a dot,
     * as "sshfs" of "fuse.sshfs", which the mount tables show the same way;
     * vfs_text_none for none. A string of the record (vfs_tree.h). */
    const char *subtype;
    /* Set on a base mount by a type whose create, unlink, mkdir, rmdir,
     * rename, link, symlink and mknod run before the change of what paths
     * name begins (walkseq.h), which then brackets only the VFS's own
     * records, since every walk of a path waits while a change is under
     * way: FUSE, whose daemon's own walks would wait for the change, so
     * that it could never answer, and which sets VFS_NAMES_SERVED, so that the
     * change of the name's own count waits for the call too; overlay, whose
     * layers' calls make changes of their own; ext2, whose calls wait for the
     * disk with the directories' locks held, which its lookups take, as Linux's
     * lookups wait for a rename only on the directories' `i_rwsem`; FAT32 and
     * exFAT, whose calls and lookups take a lock of the volume; and tmpfs,
     * whose lookups take the directories' too, and which needs the change of no
     * other record. Such a type whose lookup of `..` takes no lock that the
     * caller of a rename holds tells the walks of a directory with another
     * parent itself (`vfs_seq_dir_moved`). Nonzero, or VFS_NAMES_SERVED. */
    int names_after_call;
    /* On a base mount with no device, which syncs run the type's `sync`, a
     * VFS_NODEV_ value the type's mount sets. */
    int nodev_sync;
    /* Optional, set on a base mount by its type: the judgement of the `want`
     * bits of the held node `node` that `vfs_may_access` asks of a file of the
     * mount in place of its mode, as FUSE without default_permissions leaves
     * the decision to its daemon, and as tmpfs reads the mode, the owner and
     * the ACL in one hold of a lock, for the cached walk. `want` has
     * VFS_MAY_ACCESS too on a mount that a program serves (`vfs_served`).
     * `use_real` is access(2)'s real ids. 0 or a negative errno. */
    int (*permission)(struct vfs_mount *mnt, void *node, int want, int use_real);
};

/* A held place: one node on one mount. Whoever receives one from the
 * resolver ends it with `vfs_ref_release`. */
struct vfs_ref {
    struct vfs_mount *mnt;
    void *node;
};

/* Resolver flags. WALK_PARENT stops before the last component and returns
 * the held parent directory with the leaf name copied out, which is what
 * create, unlink, mkdir, rmdir and rename start from. WALK_REAL_IDS judges
 * search permission by the real ids, for access(2). WALK_NOFOLLOW leaves a
 * symbolic link at the last component as the link, for lstat, readlink and
 * the calls told not to follow one, by AT_SYMLINK_NOFOLLOW, O_NOFOLLOW,
 * O_CREAT|O_EXCL and the like; a link earlier in the path is always
 * followed. */
#define VFS_WALK_PARENT   0x1
#define VFS_WALK_REAL_IDS 0x2
#define VFS_WALK_NOFOLLOW 0x4
/* A walk of `vfs_resolve_scoped` that may end at a last name that does not
 * exist, as an open with O_CREAT may: it then returns VFS_MISSING with the
 * parent directory held and the name in `leaf`, after following a link at
 * the end to the name its target ends with, unless VFS_WALK_NOFOLLOW. For it
 * and for `vfs_resolve_entry`, which finds no missing name, the flag makes a
 * link at the end whose text ends in a slash EISDIR. */
#define VFS_WALK_CREATE   0x10
#define VFS_MISSING       1
/* Flags of `vfs_resolve_fd` for a final /proc/PID/fd/N link: MOUNT requires
 * the descriptor's mount in the caller's namespace, for a mount operation;
 * COVER moves on to the root of the last mount stacked over the descriptor's
 * node, as Linux's lock_mount and an unmount's final lookup do; SOURCE takes
 * a file whose name was removed, for a bind's source; and TREE, with MOUNT,
 * takes a mount of a detached tree too (`vfs_mount_detached`). With MOUNT
 * and VFS_WALK_NOFOLLOW the link itself is the answer. */
#define VFS_WALK_MOUNT    0x20
#define VFS_WALK_COVER    0x40
#define VFS_WALK_SOURCE   0x80
#define VFS_WALK_TREE     0x400
/* The walk may end on the root of a mount whose device has gone, for an unmount
 * and for a call that reads the attributes or a link's target of what it finds,
 * which the type has in memory (`vfs_getattr`). It looks up no name there. */
#define VFS_WALK_GONE     0x100
/* The caller of `vfs_resolve_cached` takes a node of /proc, /sys or /dev from
 * it (`vfs_synth_vpath`); any other gets none, but may get a file of a mount
 * below them. */
#define VFS_WALK_TABLES   0x1000
/* With VFS_WALK_NOFOLLOW, the entry the caller asked for is kept for a link at
 * the end of the path too: for a change of the link itself, which inotify tells
 * its directory of. */
#define VFS_WALK_LINK     0x2000

/** Whether the relative path `path` has no name in it, only "." and slashes,
 * and so names the directory it starts from. */
int vfs_path_names_start(const char *path);

/* openat2(2)'s RESOLVE_ restrictions, with Linux's values, which
 * `vfs_resolve_scoped` applies to its walk. BENEATH and IN_ROOT scope the
 * walk to its anchor. */
#define VFS_RESOLVE_NO_XDEV       0x01
#define VFS_RESOLVE_NO_MAGICLINKS 0x02
#define VFS_RESOLVE_NO_SYMLINKS   0x04
#define VFS_RESOLVE_BENEATH       0x08
#define VFS_RESOLVE_IN_ROOT       0x10
#define VFS_RESOLVE_CACHED        0x20

/* The bits of a process's `walk_replay` (`vfs_replay`). */
#define VFS_REPLAY_ON      0x1
#define VFS_REPLAY_MAGIC   0x2
#define VFS_REPLAY_TRIPPED 0x4 /* a walk of the replay answered -EAGAIN */
/* Symbolic links followed along one path before ELOOP. */
#define VFS_LINK_MAX       40
/* A path, terminator included: Linux's PATH_MAX, one page. A path a caller
 * names may be this long, and so may the absolute path a relative one makes
 * with the directory it is resolved from, and a followed link's target with
 * the rest of the path after the link; ENAMETOOLONG past it. The kernel
 * copies paths into pages from fs/pathbuf.c, not onto its stack. */
#define VFS_PATH_MAX       4096

/** Give each mount made before the processors past the first started its
 * line of visits for each processor (`struct vfs_visits`). The boot calls
 * it once they have. */
void vfs_cpus_started(void);

/**
 * Install the KRFFS root at entry zero and the other permanent mounts over
 * it, before any path is resolved. A later call installs nothing.
 */
void vfs_init(void);

/**
 * Resolve `path` to a held node, in `out`.
 *
 * The walk starts at the calling process's root, the root of the mount table
 * unless chroot gave it another, when `path` begins with '/' or `start` is
 * NULL, and at `start`, the directory of an `*at` call, otherwise. A path that
 * begins with two slashes starts at the root of the mount table and keeps the
 * caller's root for `..` and absolute links. The caller needs no lock.
 *
 * On success `out` has the node, held, and the mount it is on, with that
 * mount's count of operations in progress taken, so the mount cannot be
 * unmounted while the caller uses the node; the caller ends both with
 * `vfs_ref_release`. With VFS_WALK_PARENT, `out` is the parent directory,
 * its search permission checked, and the last component, which need not
 * exist, is copied into `leaf` of `leafcap` bytes.
 *
 * A walk that finds that something it has read has changed since starts again
 * (walkseq.h), with an error too. The stamp of the walk that finishes is left
 * with the calling thread, for a call that changes what the walk found to take
 * (`vfs_stamp_get`) and check again under the locks of its change
 * (`vfs_stamp_still`).
 *
 * Returns 0 or a negative errno: the type's, from `lookup`, `getattr` or
 * `readlink`; EACCES or ENOTDIR from the search check; EACCES for a link of
 * /proc to another process's file or directory that the caller may not read,
 * and ENOTDIR for a path past such a link to a pipe, a socket or a device;
 * ENOTDIR for a link at the end whose text ends in a slash and that leads to no
 * directory;
 * ENAMETOOLONG for a component over VFS_NAME_MAX, a leaf over `leafcap` or a
 * link's expansion over VFS_PATH_MAX; ELOOP past VFS_LINK_MAX links; ENOENT
 * for an empty link target or before a root is installed; EINVAL for a parent
 * walk of a path with no component; EIO on a mount whose device has gone;
 * EBUSY on a mount that is not active; and ENOMEM.
 */
int vfs_resolve(const struct vfs_ref *start, const char *path, int flags, struct vfs_ref *out,
                char *leaf, uint32_t leafcap);

/**
 * Hold the calling thread's working directory by its pair, for a call on an
 * empty pathname, as a walk of "." would: the pair is held, its sequence
 * checked and its stamp left with the thread (`vfs_stamp_set`), so that the
 * call checks its change against it as against a walk's. The caller releases
 * `ref` with `vfs_ref_release`. 0; 1, with nothing held, when the pair is NULL
 * and the caller walks the working directory's path; or the errors of
 * `vfs_resolve`'s start, -EINTR with the call marked to run again among them.
 * May sleep.
 */
int vfs_resolve_cwd(struct vfs_ref *ref);

/** Ask for the calling thread's system call to run again from its start,
 * for a call that found its walk's stamp moved before it changed anything
 * and has let go of everything: -EINTR with RESTART_NOINTR, as Linux
 * restarts a call with -ERESTARTNOINTR, or -EAGAIN for a kernel thread,
 * which no call restarts. */
int vfs_call_again(void);

/** The end of a thread's system call, and of the thread: reap the detached
 * mounts the call left to its end (`vfs_reap_detached`), and let the changes of
 * names that its walks kept back go on (`vfs_seq_lost_end`). The caller holds
 * no lock and is on no mount. May sleep. */
void vfs_call_end(void);

struct fd_kept;

/**
 * Resolve `path` as vfs_resolve and follow a final proc descriptor link to its
 * held node. Return 1 for that link, with the descriptor's copy kept in `*kept`
 * until the caller has released the node and every lock and gives it to
 * `fd_unkeep` (`procfs_fd_ref`), and, if `fd_path` is given, its mount-table
 * path in VFS_PATH_MAX bytes, empty for a removed directory. Return 0 for other
 * paths, with `*kept` NULL, or a negative errno with no reference, copy or lock
 * held. Flags are the VFS_WALK_ ones for descriptor links above. The caller
 * does not hold the tree lock; may sleep.
 */
int vfs_resolve_fd(const char *path, int flags, struct vfs_ref *out, char *fd_path,
                   struct fd_kept **kept);

/** Begin `seen` (walkseq.h) for the one attempt of the calling thread
 * (`vfs_resolve_cached`), before it reads its root or its working directory: 1,
 * or 0 for a path the caller resolves whole, while a mount or one of the two
 * changes, and once after a stamp of the thread no longer held
 * (`vfs_stamp_failed`). */
int vfs_walk_begin(struct walk_seen *seen);

/* `vfs_resolve_cached`'s answer for a path it leaves to the whole walk. */
#define VFS_CACHED_MISS 1

/**
 * Resolve `path` by one attempt of `vfs_resolve`'s walk that never asks the one
 * sequence, from the names in memory and those the type looks up, which may
 * read the disk: an absolute path from the caller's root, and a relative one
 * from `start`, a directory the caller holds, or with `start` NULL from the
 * caller's working directory. 0 with `out` held and its mount entered, for
 * `vfs_cached_release`, on a type that such a walk may stand on; -ENOENT for a
 * name that is not there, or the -errno of a lookup that failed; or
 * VFS_CACHED_MISS with nothing taken, for a path the caller resolves again by
 * `vfs_resolve`. The caller began `seen` before it took `start`
 * (`vfs_walk_begin`): an answer stands only if nothing the walk has read has
 * changed since, and is a miss otherwise. `flags` takes VFS_WALK_NOFOLLOW,
 * VFS_WALK_REAL_IDS, VFS_WALK_CREATE and VFS_WALK_TABLES. With `entry` given a
 * file at the last name that is neither a directory nor a link has its
 * directory entry recorded there, as `vfs_resolve_entry` records it.
 * VFS_WALK_CREATE with `entry` given leaves the mode and the owner of that
 * name's directory in `seen` when it is sticky, by which the open is judged. A
 * creation itself goes by `vfs_resolve`. `*entry` is NULL on every other
 * answer.
 */
int vfs_resolve_cached(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                       int flags, struct vfs_ref *out, struct vfs_name **entry);

/**
 * `vfs_resolve_cached` for a caller that reads the attributes of the file, or
 * the target of a link, and nothing else: the same one attempt, which here ends
 * at a node of /proc, /sys or /dev too, found by its name alone. `out` goes
 * back with `vfs_cached_release`. With `start` NULL a relative path is walked
 * from the working directory. `flags` takes VFS_WALK_NOFOLLOW and
 * VFS_WALK_REAL_IDS, and the walk is always one with VFS_WALK_GONE. May sleep.
 */
int vfs_resolve_attrs(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                      int flags, struct vfs_ref *out);

/**
 * The caller's working directory for a cached walk (`vfs_resolve_cached`): its
 * path into `text`, a path page, and, on a type such a walk may stand on, its
 * pair, entered and held, into `start`, both read at once under the lock of the
 * caller's `fs_struct`. 0 with `start` taken, which `vfs_cached_release` gives
 * back; -1 with `start` NULL for a directory such a walk does not start from.
 * Nothing here sleeps.
 */
int vfs_cwd_take(char *text, struct vfs_ref *start);

/**
 * The caller's working directory of any type, for a path page or a call that
 * keeps it across a sleep: its path into `text`, a path page or NULL for none,
 * and its pair into `at`, held as a descriptor holds its file
 * (`vfs_desc_hold`), both of one moment, under the lock of the caller's
 * `fs_struct`. The caller gives a pair whose mount is not NULL back with
 * `vfs_desc_close`.
 */
void vfs_cwd_hold(char *text, struct vfs_ref *at);

/** Hold the object `r`, which a lock of the caller's keeps where it was found,
 * as a descriptor holds its file: the node, and the mount's count, for
 * `vfs_desc_close`; nothing for a NULL mount. Does not sleep, so the caller's
 * lock may be a spinlock. */
void vfs_desc_hold(const struct vfs_ref *r);

/** Give back what `vfs_cwd_take` or `vfs_resolve_cached` took, if anything; may
 * sleep, for a last put. */
void vfs_cached_release(struct vfs_ref *ref);

/**
 * Resolve `path` from the caller's root, as `vfs_resolve` does with no
 * `start`, and put in `real`, of VFS_PATH_MAX bytes, the path the walk took
 * to the node it holds: from the caller's root, with each symbolic link the
 * walk followed replaced by its target and each `..` it took applied, so that
 * it names that node by the names the walk looked up. It is realpath(3)'s
 * answer, taken from the walk that found the node, so a link replaced
 * afterwards does not change it. A link of /proc or /dev that refers to an
 * object stays a name. `real` is an empty string when the path does not fit,
 * and undefined on an error. VFS_WALK_PARENT is ignored. Returns as
 * `vfs_resolve` does.
 */
int vfs_resolve_real(const char *path, int flags, struct vfs_ref *out, char *real);

/*
 * The walk of an openat2(2) path. `anchor` is the directory the call names,
 * held by the caller, where a relative path starts and, for BENEATH and
 * IN_ROOT, the root of the walk; `anchor_real` is its path from the
 * caller's root, `anchor_len` bytes, as `vfs_resolve_real` gives it.
 */
struct vfs_scope {
    uint32_t resolve; /* VFS_RESOLVE_* */
    struct vfs_ref anchor;
    const char *anchor_real;
    uint32_t anchor_len;
};

/*
 * What the walk of an openat2 path found at its end, which the open's
 * replay of that walk gives the open (`vfs_replay`), so that the open
 * keeps what an open that looked the name up keeps.
 */
struct vfs_found {
    struct vfs_ref node;    /* the node reached, not held; NULLs for none */
    struct vfs_name *entry; /* its entry, held, or NULL */
    struct vfs_stat dir;    /* the last name's directory; mode 0 for none */
};

/**
 * Resolve `path` as openat2(2) does, with `scope`'s restrictions, and put in
 * `real`, of VFS_PATH_MAX bytes, the path the walk took, as
 * `vfs_resolve_real` does. A relative path starts at the anchor; an
 * absolute one at the caller's root, or at the anchor under IN_ROOT, and is
 * -EXDEV under BENEATH.
 *
 * Under BENEATH, `..` at the anchor and a link whose target is absolute are
 * -EXDEV; under IN_ROOT, `..` at the anchor stays there and an absolute
 * target starts at the anchor. A scoped walk takes a `..` only while
 * nothing has changed what a path names since its attempt began, and
 * otherwise goes again from its start, so it never climbs past the anchor
 * by a path that no longer exists; Linux answers -EAGAIN there and leaves
 * the retry to the caller. NO_SYMLINKS makes every link the walk would
 * follow -ELOOP, NO_MAGICLINKS every link of /proc to an object (a
 * descriptor, a working directory, a root, a program or a namespace), and
 * a scoped walk answers such a link -EXDEV. NO_XDEV is -EXDEV at any step
 * onto another mount than the one the walk started on: a mount crossed
 * downward or by `..`, a nameless mount entered, an absolute link to a root
 * on another mount. CACHED is -EAGAIN for a name of a type that keeps its
 * names in the name cache when the cache does not have it, or of a type on
 * a device that does not. The checks run in Linux's order: ELOOP before
 * EXDEV.
 *
 * `flags` takes VFS_WALK_NOFOLLOW and VFS_WALK_CREATE, whose
 * missing name goes in `leaf`, of VFS_NAME_MAX + 1 bytes. What the walk
 * found goes in `found`: the node `out` holds, for 0 alone; the entry of a
 * file that is no directory, as `vfs_resolve_entry` captures it, for the
 * caller to put; and the attributes of the directory the last name was
 * looked up in, as `vfs_resolve_entry` reads them. Its entry is NULL and
 * its node NULLs on any other answer.
 * Returns 0 or VFS_MISSING with `out` held, or `vfs_resolve`'s errors and
 * those above.
 */
int vfs_resolve_scoped(const struct vfs_scope *scope, const char *path, int flags,
                       struct vfs_ref *out, char *leaf, char *real, struct vfs_found *found);

/* What `vfs_resolve_cached_scoped` tells of its walk beside the node, and where
 * it puts it. */
struct vfs_scoped {
    struct vfs_name **entry; /* for the file's entry, or NULL */
    char *real;              /* VFS_PATH_MAX bytes for the path the walk took */
    char *leaf;              /* VFS_NAME_MAX + 1 bytes for a missing name, or NULL */
    int anchored;            /* `real` starts at the anchor, and not at the caller's root */
};

/**
 * `vfs_resolve_scoped` by one attempt, as `vfs_resolve_cached` makes it, with
 * that call's `seen`, `flags`, `out` and entry and its answers beside those of
 * the rules. The anchor needs no path: `scope`'s has 0 bytes, and `end->real`
 * takes the path the walk took from the anchor, or from the caller's root for
 * an absolute path that does not start at the anchor and after an absolute link
 * that does not, as `end->anchored` says; it is an empty string for a path that
 * does not fit. An absolute path of a scope with neither BENEATH nor IN_ROOT
 * needs no anchor, which is then NULLs. With VFS_WALK_CREATE and `end->leaf` a
 * last name that is not there is 0 too, with its directory in `out` and the
 * name in `end->leaf`, which is "" on every other answer. The walk climbs by
 * `..` only to a directory it came down from, so none above the anchor. An
 * anchor inside /proc, /sys or /dev is a miss.
 */
int vfs_resolve_cached_scoped(const struct vfs_scope *scope, struct walk_seen *seen,
                              const char *path, int flags, struct vfs_ref *out,
                              struct vfs_scoped *end);

/** Move the walk sequence (`vfs_seq_begin`, walkseq.h) for a change of
 * what a mount namespace sees mounted where: a mount, an unmount, a copy, a
 * hide, a `pivot_root`, or a process joining or leaving a namespace. */
void vfs_mounts_changed(void);

/**
 * Make every walk of the calling thread a replay of the walk an openat2
 * checked, until `vfs_replay_end`: the path it is given is the real path
 * that walk took, whose page keeps the node the walk reached, or the parent
 * of a last name it may create, as its start (`path_buf_set_dir`), so that
 * the replay goes on from that node and no change elsewhere can show it
 * another file. It may follow no link but those of /proc to an object,
 * which `magic` allows; one that meets another link, which only a change
 * of that last name puts there, answers -EAGAIN instead of going where the
 * checked walk did not. A non-NULL `xdev`, which the caller keeps held, is
 * the mount NO_XDEV preserves, including when a descriptor link changes its
 * target before the replay follows it. `found`, which the caller keeps
 * until the end, is what the checked walk found (`vfs_resolve_scoped`): a
 * walk of the replay that ends at its node with no name of its own looked
 * up there takes its entry and its directory's attributes
 * (`vfs_resolve_entry`).
 */
void vfs_replay(int magic, struct vfs_mount *xdev, const struct vfs_found *found);

/**
 * End the calling thread's replay (`vfs_replay`). Returns 1 when a walk of
 * the replay met a link it may not follow and answered -EAGAIN, so the
 * caller may walk again, and 0 if not.
 */
int vfs_replay_end(void);

/* Resolve and capture the last name's entry in the same walk, of a file that
 * is neither a directory nor a link. The returned name owns its parent and
 * mount; the caller puts or transfers it even if a later open fails. No entry
 * is returned for a mount root. With `dir` not NULL, the attributes of the
 * directory the path's last name was looked up in go there, after any link at
 * the end is followed, as Linux's nd->dir_mode and dir_vfsuid; its mode is 0
 * when the walk ended on no name of a directory: the root, a mount entered by
 * name, or a node of /dev, /proc or /sys. A walk of an openat2's replay that
 * ends at the node the checked walk found takes both from that walk
 * (`vfs_replay`). */
int vfs_resolve_entry(const char *path, int flags, struct vfs_ref *out, char *real,
                      struct vfs_name **entry, struct vfs_stat *dir);

/* The protections of Linux's /proc/sys/fs that Rach2 keeps, each its
 * sysctl's value: protected_hardlinks and protected_symlinks 0 or 1,
 * protected_fifos and protected_regular 0, 1 or 2 (fs/namei.c:1048-1085). */
extern int vfs_protected_hardlinks;
extern int vfs_protected_symlinks;
extern int vfs_protected_fifos;
extern int vfs_protected_regular;

/** Take another hold on `r`'s node, on a type that counts holds. */
void vfs_ref_hold(const struct vfs_ref *r);

/** Put back the hold on `r`'s node and clear `r`; a cleared `r` puts
 * nothing. The put may sleep. */
void vfs_ref_put(struct vfs_ref *r);

/** Put the node back and leave the mount: the pair every resolution ends
 * with. `vfs_resolve` returns with the mount's in-progress count taken, so
 * the mount cannot unmount while the caller still uses the node. */
void vfs_ref_release(struct vfs_ref *r);

/*
 * The tree lock, Linux's `namespace_sem`: whoever makes, moves, hides or ends a
 * mount, or changes its place, its flags, its propagation or who sees it, holds
 * it, and whoever holds it reads the table as it stands (vfs.c has the whole
 * rule). It is a mutex, not to be taken twice, that comes after the locks of a
 * node, of a rename and of a file system's names. Its holder walks no path,
 * waits for no file system and gives back no node's last hold. What a call
 * found by a walk it checks by the walk's stamp once it holds the lock, and
 * makes its change in the same hold.
 */

/** Take the tree lock, or give it back. The first may sleep. */
void vfs_tree_lock(void);
void vfs_tree_unlock(void);

/** How many mount numbers there are now; the array grows as mounts are made, so
 * one that does not hold the tree lock reads it again before it goes on. */
int vfs_mount_slots(void);

/** "/", the root of a file system as a record's `bind_root`, which the
 * constructor of a type that makes binds may give it. */
extern const char vfs_text_root[];

/** Whether the mount `c` is `top` or below it, by the chain of parents. Under
 * the tree lock or in a read section of RCU. */
int vfs_mount_within(const struct vfs_mount *c, const struct vfs_mount *top);

/** The table entry at `idx` (0..vfs_mount_slots()-1), or NULL when free; for
 * the readers of the whole table, /proc/mounts among them. The record stays
 * while the caller holds the tree lock or does not sleep; one who goes on with
 * it begins an operation (`vfs_enter`) before it sleeps. */
struct vfs_mount *vfs_mount_at(int idx);

/** Call `visit` with `arg` for each file system of `type` that is mounted,
 * once, whatever binds show it. `visit` runs in a read section of RCU, which
 * keeps the mount's record, and must not sleep; a mount made or taken away
 * meanwhile is visited or not. */
void vfs_type_visit(const struct vfs_type *type, void (*visit)(struct vfs_mount *mnt, void *arg),
                    void *arg);

/** The slot of mount `m` in the table, read under the table's lock, so a
 * caller without the tree lock may ask; -1 when `m` has none. */
int vfs_mount_index(const struct vfs_mount *m);

/* The mount namespaces' views of the table (vfs_ns.c). */

/** Whether the caller's mount namespace sees the mount `m`. A caller without
 * the tree lock is in an RCU read section or has a spinlock. */
int vfs_mount_seen(const struct vfs_mount *m);

/** Begin a remount, which ends at the matching `vfs_mntns_release`: wait
 * for the remount under way to end, then hold off other remounts until the
 * release, so that a remount that sleeps between its checks and its store
 * of the flags finds the flags as it left them. Rach2's own lock: Linux
 * 6.12 serialises a remount on the superblock's s_umount and the mount
 * hash lock instead. Each takes the tree lock for its own count, and may
 * sleep. */
void vfs_mntns_hold(void);
void vfs_mntns_release(void);

/** Whether no live mount namespace sees the mount `m`. */
int vfs_mount_unseen(const struct vfs_mount *m);

/** Give the new record `m`, whose view is empty, the view of a mount made
 * by the caller: its own mount namespace alone, or the first when no
 * process runs, as at boot. 0, or -ENOMEM. */
int vfs_mount_view_new(struct vfs_mount *m);

/**
 * mount(2) with one of the VFS_MS_ propagation types alone: change how the
 * mount `m` passes on and receives mounts and unmounts, and with `rec` how
 * every mount the caller sees below it does. VFS_MS_SHARED puts a mount in a
 * peer group, its own when it is in none; VFS_MS_SLAVE leaves it receiving
 * from the group it was in; VFS_MS_PRIVATE and VFS_MS_UNBINDABLE cut it off,
 * and the last refuses a bind of it too. A change counts as one of the
 * mount table of `m`'s namespace, which wakes its pollers (`mntns_touch`).
 * 0, or with nothing changed -ENOMEM, or -EINVAL for a mount the caller's
 * namespace does not see (vfs_prop.c). May sleep.
 */
int vfs_mount_propagation(struct vfs_mount *m, uint32_t type, int rec);

/** The group nearest above `m`, of those it receives from, that has a mount
 * the namespace of id `ns` sees at or below `root`, or 0: what
 * /proc/PID/mountinfo gives as propagate_from:N (vfs_prop.c). */
uint32_t vfs_mount_sender(const struct vfs_mount *m, uint32_t ns, const struct vfs_mount *root);

/** Free the words of the view of `m`, whose record is let go of. */
void vfs_mount_view_free(struct vfs_mount *m);

/** The mount the caller's mount namespace sees as `m`: `m` itself, or the
 * copy the namespace has of it, by `copy_of` with `immediate` and by
 * `origin` otherwise; NULL when it has none. */
const struct vfs_mount *vfs_mount_seen_as(const struct vfs_mount *m, int immediate);

/** The machine's root, the root of the first mount namespace: the mount of
 * entry zero until a pivot_root there gives its place to another, after which
 * that one may be unmounted and freed. The answer stays while the caller is in
 * a read section of RCU or holds the tree lock; one that keeps it longer takes
 * a hold there (`vfs_desc_open`). */
struct vfs_mount *vfs_root_mount(void);

/** The machine's root into `r`, held as a descriptor holds its directory, for
 * `vfs_desc_close`: read and held in one hold of the tree lock, under which an
 * unmount decides, so that it is no mount on its way out. Without the tree
 * lock; may sleep. */
void vfs_root_open(struct vfs_ref *r);

/** Forget every name the cache keeps of the file system the calling
 * process's root lies on, which a chroot or a mount namespace may have put
 * on another than entry zero's. The names' nodes that nothing else holds
 * leave memory. May sleep; the caller holds no spinlock and no namespace
 * lock. */
void vfs_root_forget_names(void);

/** Whether the inode number of a file of `m` changes while the file is there,
 * of which its driver tells each time (`vfs_ino_renumber`): on FAT32
 * and exFAT it is the file's place in a directory, which a rename and a removal
 * change, on a KRFFS volume the node's place, which a write that grows the file
 * changes too, and on the boot root it is made from the directory and the name,
 * which a rename changes. A directory's number stays but on a KRFFS volume. */
int vfs_numbers_move(const struct vfs_mount *m);

/** Add `delta` to the count of inotify watches on the base mount `m`
 * (`inotify_watched`), whose record the table holds. Takes
 * `mount_table_lock`. */
void vfs_mount_watches(const struct vfs_mount *m, int delta);

/** Whether the device under `mnt` has gone, by its own flags or, for a
 * partition window, by those of the disk under it (`block_flags`); 0 for a
 * mount with no device. */
int vfs_mount_gone(const struct vfs_mount *mnt);

/** The mount whose file system `m` shows: the one a bind mount was made
 * from, or `m` itself. A file is the same file by its inode number on the
 * base mount through every mount that shows it. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m);

/** The flags of the mount `m` alone, Linux's `mnt_flags`: a bind's own, or
 * a base's with VFS_MS_RDONLY from its `mnt_rdonly`, not from its file
 * system's state. A bind made of `m` copies them. */
uint32_t vfs_mount_flags(const struct vfs_mount *m);

/** Whether the file system `m` shows is read-only, Linux's `sb_rdonly`,
 * through every mount that shows it: the base's VFS_MS_RDONLY. W_OK of a
 * regular file, directory or link there is EROFS before any permission
 * check, as Linux's `sb_permission` answers. */
int vfs_sb_rdonly(const struct vfs_mount *m);

/** Whether a write through `m` is refused with EROFS, Linux's
 * `__mnt_is_readonly`: the mount's own flag (`vfs_mount_flags`) or its
 * file system's (`vfs_sb_rdonly`). */
int vfs_mount_rdonly(const struct vfs_mount *m);

/** Whether a root is installed at entry zero, of any type, read under the
 * mount table's lock, so a caller needs no lock of its own. */
int vfs_root_mounted(void);

/**
 * Install a root of another type at entry zero before any process runs,
 * with the other permanent mounts over it as `vfs_init` places them: the
 * ext2, ext3 or ext4 root, from a partition window the kernel found itself.
 * `claim` is the window's claim on its disk, kept with the entry so that a
 * mount(2) of the same partition is EBUSY. `flags`, VFS_MS_RDONLY or 0, and
 * `options`, or NULL, go to the constructor as mount(2)'s do. Returns 0, the
 * constructor's error, after which nothing is installed and the cache has
 * dropped what it read of `dev`, -ENOMEM, or -EBUSY once a root is installed.
 */
int vfs_init_root(const struct vfs_type *type, struct block_device *dev, const char *source,
                  int claim, uint32_t flags, const char *options);

/**
 * Put a root of `type` on `dev`, a loop device over a file of the root
 * installed now, at entry zero before any process runs, and leave the old
 * root mounted as a nameless mount entered by `place`, one name below the
 * new root, as /dev is: the root from an image file, `rach2.rootimage=`.
 * The permanent mounts move to the new root. `*host` is the old root's
 * mount, which a shutdown writes out after the new root, since the new
 * root's blocks go to a file on it. Returns 0, -ENOENT with no root
 * installed, -EINVAL for a `place` of more than one name, -ENOMEM, or the
 * constructor's error, after which the old root stays at entry zero.
 */
int vfs_root_over_image(const struct vfs_type *type, struct block_device *dev, const char *source,
                        const char *place, struct vfs_mount **host);

/** The `idx`-th type mount(2) finds by name, or NULL past the last; the
 * order /proc/filesystems lists them in. */
const struct vfs_type *vfs_type_at(int idx);

/** The type of `vfs_type_at` named `name`, or NULL. */
const struct vfs_type *vfs_type_named(const char *name);

/** The instance of devpts (pty.h) mounted at `pts` in the directory `dir`,
 * which an open of a ptmx there takes its pair from, as Linux's `path_pts`
 * finds it, held once for the caller, who drops it (`pts_drop`); 0, the
 * system's, when none is; or the walk's error, as -ENOMEM. Not under a mount's
 * lock: the walk may sleep. */
int vfs_pts_beside(const struct vfs_ref *dir);

/** The node of the slave numbered `number` in the devpts whose ptmx a
 * master was opened through on `mnt`, held in `out`, and in `*path` its path
 * from the root of the mount table, from the heap: on `mnt` itself for a
 * devpts, or at "pts/N" from the root of any other, as Linux's
 * `devpts_ptmx_path` finds the peer's mount for TIOCGPTPEER. 0, or a negative
 * errno with nothing held, -ENOENT when no devpts holds the name.
 * Not under a mount's lock: the walk may sleep. */
int vfs_pts_peer(struct vfs_mount *mnt, int number, struct vfs_ref *out, char **path);

/* The most types `vfs_register_type` adds to the built-in ones. */
#define VFS_REGISTERED_TYPES 16

/**
 * Let mount(2) find the type `type` by its name, after the built-in types,
 * in the order /proc/filesystems lists them; `type` is kept, and must last.
 * Called at boot, before process 1 runs, from a part's start
 * (component.h). Returns 0, -EEXIST for a name mount(2) finds already, or
 * -ENOSPC past VFS_REGISTERED_TYPES.
 */
int vfs_register_type(const struct vfs_type *type);

/**
 * The `n`-th nameless mount entered by name from the root directory of
 * `parent`, as /dev, /proc and /sys are from the root's and /dev/shm and
 * /dev/mqueue from /dev's: its name in `name`, and the inode number of its
 * root, or 0 when the type reports none or the mount is going, in `*ino`,
 * unless `ino` is NULL, which asks only whether there is one. 1, or 0 past the
 * last. May sleep for the number.
 * The synthetic directories list them with their own entries. A mount
 * entered by more than one name, which is no entry of that directory, is
 * left out.
 */
int vfs_named_mount(const struct vfs_mount *parent, int n, char name[VFS_NAME_MAX + 1],
                    uint64_t *ino);

struct process;
struct fs_struct;

/* What `vfs_dirs_store` makes of a `fs_struct`. A part whose pointer is NULL
 * stays as it is. */
struct vfs_dirs_new {
    const char *path;           /* the working directory's path */
    const struct vfs_ref *cwd;  /* that directory, or a NULL mount for one kept by its path alone */
    const struct vfs_ref *root; /* the root, or a NULL mount for that of the mount table */
    /* The new root's path (`vfs_text_copy`), which the call takes over whatever
     * it answers, for the link of /proc to show once the directory is removed
     * and no file system can name it (`procfs_readlink_dir`). With NULL a root
     * that stays the same directory keeps its name, and another has none. */
    const char *root_name;
    /* The count `fs_dirs_read` gave, for a store made from what it read, or
     * NULL. */
    const uint32_t *since;
};

/**
 * Store `to` in `fs`, which the caller shares or holds (`proc_fs_hold`): the
 * working directory, where relative names start, its path, and the root, where
 * the resolver starts an absolute path, stops `..` and restarts an absolute
 * symbolic link's target, all in one hold of the lock of `fs`, so that no
 * reader takes the path of one directory with the pair of another. Each
 * directory is a reference on its mount, which unmount then answers EBUSY for,
 * and holds its node on a type that counts holds; the caller keeps its own. The
 * new ones are stored before the old ones are let go of, a put that may sleep.
 *
 * Nothing changes, and the answer is -EAGAIN, when the walk of the stamp `st`,
 * NULL for none, no longer stands, or the record changed after `to->since`:
 * both are asked under the lock, which the move of a mount and pivot_root take
 * to change the paths of the processes they concern after they began their
 * change of the places, so that a path from before such a change is never
 * stored after it. Otherwise 0; -ENOMEM; or -ENAMETOOLONG for a path past
 * VFS_PATH_MAX, with nothing changed. May sleep.
 */
int vfs_dirs_store(struct fs_struct *fs, const struct vfs_dirs_new *to, const struct vfs_stamp *st);

/** Whether the directory `dir` of `mnt`, which the caller holds, has lost its
 * name and lives for its holders alone, as Linux's d_unlinked says. 0 on a
 * type that cannot say (`dir_removed`). It does not sleep. */
int vfs_dir_removed(const struct vfs_mount *mnt, const void *dir);

/** Fill `to`, which no record leads to yet and which has nothing, with what
 * `from` has at one moment, under its lock, as Linux's copy_fs_struct does
 * (fs/fs_struct.c): the umask, the working directory's path, the two
 * directories with holds of its own, and the root's name. 0 or -ENOMEM. */
int vfs_dirs_copy(struct fs_struct *to, struct fs_struct *from);
/** Let go of the working directory's and the root's holds of `fs`, and of the
 * root's name, when its last holder has let it go, so that no record leads to
 * it. May sleep. */
void vfs_dirs_put(struct fs_struct *fs);

/**
 * Count one operation in progress on `mnt`; refused with -EBUSY unless the
 * mount is active or its unmount has waited for less than a second and not yet
 * found whether the mount goes.
 * The unmount path is the one path that does not take it, because it is the
 * path that waits for the count to reach zero.
 */
int vfs_enter(struct vfs_mount *mnt);
/** `vfs_enter` for a caller that holds `mnt`, by an open file, a root or a
 * working directory on it. An unmount that is just deciding refuses everybody
 * for that moment, although it will find this hold and leave the mount, so the
 * refusal is asked again once it has decided. -EBUSY for a mount whose unmount
 * has waited a second for its operations. The caller holds neither the tree
 * lock nor a lock taken after it, nor a spinlock. May sleep. */
int vfs_enter_held(struct vfs_mount *mnt);
/* A mount that an unmount lets nobody enter, and its slot in the table, for
 * `vfs_ending_wait`. `mnt` is only compared, since the record may be freed. */
struct vfs_ending {
    const struct vfs_mount *mnt;
    int slot;
};
/** `vfs_enter` for who is to write all that `mnt` has to its medium. -EBUSY for
 * a mount that is not active, with `end->mnt` set when an unmount of it is
 * under way, whose end `vfs_ending_wait` waits for, and otherwise NULL. An
 * unmount that waits for operations is not entered, since syncs that overlap
 * would hold it up for ever; Linux's sync waits there too, behind the unmount
 * that waits for `s_umount`. The
 * caller found `mnt` in the table in the read section of RCU it is still in, or
 * holds the tree lock. */
int vfs_enter_sync(struct vfs_mount *mnt, struct vfs_ending *end);
/** `vfs_enter` for work of the kernel's own, which ends when the medium or the
 * server of the type has answered: the flusher's, a sync's and the put of a
 * node that nobody names any more. An unmount waits for it however long it
 * takes. `vfs_leave_own` ends it. */
int vfs_enter_own(struct vfs_mount *mnt);
/** Leave `mnt`, which `vfs_enter_own` or `vfs_enter_sync` entered. */
void vfs_leave_own(struct vfs_mount *mnt);
/** Wait until the unmount that `vfs_enter_sync` met has ended, with all it had
 * to write on the medium, or is refused: 0, and the caller looks for the mount
 * again; or -EINTR for a thread that is to end. The unmount may
 * need any lock, so the caller holds none, and is on no mount. */
int vfs_ending_wait(struct vfs_ending *end);
/** For a power off, wait until no mount of a disk is being unmounted, a KRFFS
 * boot root among them, until the tick `deadline` at most. 1, or 0 when that
 * has come. Called as `vfs_ending_wait` is. */
int vfs_unmounts_wait(uint64_t deadline);
/** End an operation `vfs_enter` counted, on this processor or another, and
 * wake an unmount that waits for the mount's operations to end. */
void vfs_leave(struct vfs_mount *mnt);
/**
 * The operations in flight on `mnt`. With the tree lock held and the mount no
 * longer active, 0 says that none is and that none comes; otherwise none was at
 * one moment of the call. Panics when more operations left the mount than
 * entered it.
 */
uint32_t vfs_mount_visits(const struct vfs_mount *mnt);

/** Take a reference to `mnt`, which keeps it from being unmounted, in one
 * atomic step. */
void vfs_mount_get(struct vfs_mount *mnt);

/** Drop a reference `vfs_mount_get` took, in one atomic step, and return
 * whether it was the last one on a mount that no live namespace sees, which
 * the caller then has unmounted (`vfs_reap_detached`). Two that drop the last
 * two at once may both hear so. */
int vfs_mount_put(struct vfs_mount *mnt);

/** The references on `mnt`: with the tree lock held and the mount seen by no
 * namespace or no longer active, 0 says that nothing holds it and nothing comes
 * to; otherwise nothing held it at one moment of the call. Panics when more
 * were given back than taken. */
uint32_t vfs_mount_refs(const struct vfs_mount *mnt);

/**
 * Whether the calling process holds the namespace lock of any mount, or a
 * file lock (`ns_locks` and `file_locks` in process.h).
 *
 * The buffer cache checks it before it writes back a buffer of a device
 * that is a file, a loop device: that write takes the lock of the mount
 * that has the file, and a caller that already holds another mount's lock
 * could wait for that lock while its holder waits for the caller's.
 */
int vfs_ns_held_by_caller(void);

/** Whether the calling process holds a file lock, or the namespace lock of
 * a mount whose base is not that of `mnt`; the name cache puts a node of
 * `mnt` only when it holds neither (dcache.h). */
int vfs_ns_held_other(const struct vfs_mount *mnt);

/** Take the namespace lock of `mnt`, which a bind shares with its base,
 * sleeping until it is free; a signal does not end the wait. It is taken by
 * every namespace change and by the constructor and the unmount. The holder
 * may take it again, since a type's own operations lock for the callers
 * that arrive unlocked (`write`, `sync`, a last `put`) and are also called
 * under it. On a file system that a program serves (`vfs_served`), whose
 * holder may wait for ever, SIGKILL ends the wait and the killed caller goes on
 * without the lock: its requests fail with -EINTR, unsent, and the type keeps
 * its own state under a lock of its own. */
void vfs_ns_lock(struct vfs_mount *mnt);
/** Release one taking of the lock, if the caller has it; the last one lets the
 * next waiter in. */
void vfs_ns_unlock(struct vfs_mount *mnt);

/**
 * Take the namespace lock of `mnt` as `vfs_ns_lock` does, never to give it
 * back, for a power off, which takes the locks of all mounts on disks one
 * after another. The lock checker is told that the lock was given back, since
 * the next mount's would otherwise look like a second take of it.
 */
void vfs_ns_keep(struct vfs_mount *mnt);

/** Take the namespace lock of `mnt` to keep it until the machine stops, for a
 * shutdown, waiting for it until the tick `until`, not 0: 0 with the lock kept,
 * which nobody has again, or -EBUSY. The lock checker is told that it was given
 * back, since the locks a stopping machine takes under it say nothing of
 * their order elsewhere. */
int vfs_ns_keep_until(struct vfs_mount *mnt, uint64_t until);

/** Whether a program serves the file system of `mnt`, as FUSE's: a call of its
 * type may wait for ever, and only for SIGKILL, so no lock that others need is
 * held across one. */
int vfs_served(const struct vfs_mount *mnt);

/** Whether the program that serves `mnt` judges the access to its files, as
 * FUSE's without default_permissions: each request carries the caller's IDs for
 * it, and the kernel checks no mode (`permission` of struct vfs_mount). */
int vfs_server_judges(const struct vfs_mount *mnt);

/** The type, the mode, the owner and the number of the held node `node` of
 * `mnt`, and on a mount that no program serves its other attributes too, for a
 * caller that needs no more of them. A program that serves the mount is not
 * asked, and what it gave last is the answer, so a server that no longer knows
 * the file has its say at the request that follows, as on Linux. 0 or a
 * negative errno. */
int vfs_kept_attrs(struct vfs_mount *mnt, void *node, struct vfs_stat *st);

/** The attributes that a check of the `want` bits of the held node `node` of
 * `mnt` goes by: `vfs_kept_attrs` where the server judges
 * (`vfs_server_judges`), which Linux too asks for nothing before the check but
 * the mode of a regular file to be run; and otherwise `vfs_getattr`'s. */
int vfs_check_attrs(struct vfs_mount *mnt, void *node, int want, struct vfs_stat *st);

/**
 * Whether `mnt`, or the file system a bind shows, locks each file on its own
 * (`vfs_type.file_locked`): 1 or 0.
 */
int vfs_file_locked(const struct vfs_mount *mnt);

/**
 * Take the lock that covers a change to the node `ref`: the node's own on a
 * type that sets `file_locked`, through the type's `lock_node`, and the
 * mount's namespace lock on any other. A NULL node is the mount's root.
 * The holder may take it again. Sleeps until the lock is free; a signal
 * does not end the wait.
 *
 * Node locks go in this order: a mount's rename lock, then directories,
 * an ancestor before what is below it and unrelated ones by inode number,
 * then the other nodes by inode number. A walk holds none while it looks
 * names up, so a caller that checked something before it took the lock of
 * a directory checks it again under the lock.
 */
void vfs_node_lock(const struct vfs_ref *ref);
/**
 * `vfs_node_lock` for a caller that changes the file without asking the
 * program that serves it, as a write does into the pages of FUSE's writeback
 * cache or into a backing file: 0 with the lock, or -EINTR without it, when
 * SIGKILL ended the wait (`vfs_ns_lock`). `vfs_node_unlock` follows either.
 */
int vfs_node_lock_killable(const struct vfs_ref *ref);
/** Give back one take of the lock `vfs_node_lock` took for `ref`. */
void vfs_node_unlock(const struct vfs_ref *ref);

/** Take the lock of the regular file `ref` together with the others that share
 * it, for a caller that changes nothing it covers, as a fault that brings a
 * page of the file into memory: a write, a truncation and any other change of
 * the file, which take the lock alone (`vfs_node_lock`), come before the share
 * or after it, as Linux's come under the mapping's `invalidate_lock`. A type
 * that gives no lock of each file (`vfs_ops.node_lock`) has it taken alone. The
 * caller holds no lock of a file and none of a mount's namespace, and takes the
 * lock in no other way before `vfs_node_unshare`. Sleeps.
 */
void vfs_node_share(const struct vfs_ref *ref);
/** Give back the share `vfs_node_share` took of `ref`'s lock. */
void vfs_node_unshare(const struct vfs_ref *ref);

/**
 * Take the write lock of the regular file `ref` (`vfs_ops.lock_write`) on a
 * type that has one, and nothing on any other. A write, a
 * truncation and a fallocate take it before the file's node lock
 * (`vfs_node_lock`) and hold it to their end, so that one never sees
 * another half done, even while the writer lets the node's lock go to
 * bring its buffer in. It is taken with no node lock of a regular file
 * held, and no fault takes it. Sleeps until it is free; a signal does not
 * end the wait.
 */
void vfs_write_lock(const struct vfs_ref *ref);
/** Give back one take of the lock `vfs_write_lock` took for `ref`. */
void vfs_write_unlock(const struct vfs_ref *ref);

/**
 * Hold and lock the node named `name` in the directory `dir`, whose lock
 * (`vfs_node_lock`) the caller holds, into `child`, on a type that sets
 * `file_locked`, so that a check of the node's owner or flags and the change
 * it allows see one node. 0 with `child->node` NULL on any other type, 0
 * with the node held and locked, or the lookup's error, including -ENOENT
 * when the name is absent. The caller gives both back with `vfs_child_unlock`.
 * The name is looked up through the name cache (`dcache_lookup`), as Linux's
 * `lookup_one_qstr_excl` looks in the dcache first (fs/namei.c): a type
 * changes a directory's names only under its lock, and the change forgets
 * the name, so the cache's answer holds while the caller keeps the lock,
 * and an unlink of a name already found absent reads no directory. While
 * the caller holds the lock, the cache defers the release of the entries
 * it gives up (`vfs_ns_held_other`).
 */
int vfs_child_lock(const struct vfs_ref *dir, const char *name, struct vfs_ref *child);
/** Unlock and put what `vfs_child_lock` gave `child`, if anything, and
 * leave `child->node` NULL. */
void vfs_child_unlock(struct vfs_ref *child);

/*
 * The locks a rename holds (`vfs_rename_lock`): its directories' and the
 * nodes its names have. A node is NULL for none.
 */
struct vfs_rename_hold {
    struct vfs_mount *renaming; /* the mount whose rename lock is held, or NULL */
    struct vfs_ref dir[2];      /* the directories, in the order locked */
    struct vfs_ref child[2];    /* the nodes of the names, in the order locked */
    void *from;                 /* that of the old name; NULL when both name one file */
    void *to;                   /* that of the new name, or NULL */
    /* One of those nodes is a directory, or a file with a mount on that name of
     * it or a bind of it by that name (`vfs_name_mounted`). */
    int dirs;
    /* The paths of the two names within the file system, for the roots of the
     * binds of a part of it (`vfs_binds_ready`); NULL when it has none. */
    char *was, *now;
    /* The rename may have moved the places of mounts or the roots of binds
     * (`vfs_rename`), and it exchanged the two names. */
    int moved;
    int swap;
};

/**
 * Lock for a rename of `oleaf` in the directory `opar` to `nleaf` in `npar`,
 * both on one mount, which the caller walked to with nothing held, into
 * `h`. On a type without `file_locked` this is the mount's namespace lock.
 *
 * On one with it, two directories take the mount's rename lock first and
 * find which is above the other by walking up from each through `..`, then
 * lock the one above first, or the lower inode number first when neither
 * is; then the nodes of both names, by inode number, each once. A rename
 * within one directory takes the rename lock first too when a name is a
 * directory's or a mount's, on it or its source, so that no two renames move
 * directories or mounts of one file system at once and `vfs_rename_unlock`
 * finds the tree at rest. A node of a name that is a directory above the other
 * directory is left unlocked, since the rename is refused (EINVAL for the
 * source, ENOTEMPTY for the target) and its lock would come after a directory
 * below it. A name that changed while the locks were taken starts the order
 * again. Returns 0 with the locks held, or the walk's error with none, or
 * -ENOMEM when there is no memory for the roots of the binds that the rename
 * may move (`vfs_binds_ready`). The caller looks both names up again under the
 * locks and gives them back with `vfs_rename_unlock`.
 */
int vfs_rename_lock(const struct vfs_ref *opar, const char *oleaf, const struct vfs_ref *npar,
                    const char *nleaf, struct vfs_rename_hold *h);
/**
 * Give back what `vfs_rename_lock` took into `h`. After a rename that moved
 * the roots of binds or the places of mounts, those are brought up to date
 * once the nodes' locks are given back, since a path is read upwards, each
 * directory under its own lock, and before the rename lock is
 * (`vfs_binds_renamed`, `vfs_places_renamed`). A place that finds no memory is
 * owed: the caller calls `vfs_places_settle` once it holds no lock. May sleep.
 */
void vfs_rename_unlock(struct vfs_rename_hold *h);

/**
 * Wait until the places of the mounts on the file system `mnt` shows follow
 * every rename there whose change a walk that has ended may have met: for a
 * bind, which reads the mounts below its source by their places. The caller
 * holds no lock of a node and checks its walk's stamp after it, which finds
 * the renames that come later. A file system that a daemon serves
 * (`vfs_served`), whose rename lasts as long as its daemon likes, is not waited
 * for. Places that are owed are settled first (`vfs_places_settle`). May sleep.
 */
void vfs_rename_settle(struct vfs_mount *mnt);

/**
 * Make ready what the rename of `oleaf` in `opar` to `nleaf` in `npar` needs to
 * give the binds of what it moves, and of the files below a directory, their
 * new roots (`bind_root`): the paths of the names in the hold `h`, and for each
 * bind its new root (`root_next`). A root is a text that no later pass could
 * put right, and after the rename a wait for memory would keep reclaim from the
 * locks held then, which it needs for a loop device whose file lies there. The
 * caller holds the locks `vfs_places_renamed` asks for. 0, or -ENOMEM with
 * nothing kept, before anything has changed. May sleep.
 */
int vfs_binds_ready(struct vfs_rename_hold *h, const struct vfs_ref *opar, const char *oleaf,
                    const struct vfs_ref *npar, const char *nleaf);

/**
 * Give the binds the roots that `vfs_binds_ready` made for the hold `h`, when
 * its rename has moved them (`moved`), and let go of what is left of them. The
 * caller holds the same locks. May sleep, but not for memory.
 */
void vfs_binds_renamed(struct vfs_rename_hold *h);

/**
 * Bring up to date the places of the mounts on the files and below the
 * directories that renames on the file system of `base` have moved. The caller
 * holds the rename lock of `base`, or its namespace lock on a type without
 * `file_locked`, and no lock of a node. Whether places are owed for want of
 * memory (`place_owed`), which `vfs_places_settle` puts right. May sleep, but
 * not for memory.
 */
int vfs_places_renamed(struct vfs_mount *base);

/** `vfs_places_renamed` for a caller that holds no lock of a node or a mount:
 * it takes the one that is asked for, but none on a file system that a daemon
 * serves (`vfs_served`), where a rename at that moment makes the passes itself
 * once more. 0, -ENOMEM with places owed, or without `wait` -EBUSY when that
 * lock is not free. May sleep. */
int vfs_places_follow(struct vfs_mount *base, int wait);

/** Put right the places that are owed, waiting for reclaim until there is
 * memory (`refusal_wait_made`), past a SIGKILL too; a victim of the OOM killer
 * leaves them to the next call that comes here or to `vfs_places_look`. The
 * caller holds no lock of a node, a mount or a rename: reclaim writes to the
 * file of a loop device, and takes the locks of the file system it lies on. May
 * sleep. */
void vfs_places_settle(void);

/** `vfs_places_settle` for a reader of places, as the tables of mounts and
 * getcwd(2), which Linux works out from the names at each read
 * (fs/proc_namespace.c:118 in 6.18). It passes over a file system whose lock is
 * taken, whose holder may wait for a program that reads a table itself, as the
 * daemon under a loop device's file does; and it does nothing for a caller with
 * the lock of a file or a mount. May sleep. */
void vfs_places_look(void);

/** Make the rename lock of `m` a free one, of the kind `rename`. */
void vfs_rename_lock_init(struct vfs_mount *m);

/**
 * Take the lock of the directory `tref` that a mount or a bind is about to
 * cover (`vfs_node_lock`), and answer -ENOENT when the directory lost its last
 * name before the lock was had: its `rmdir` holds the same lock, the node's or
 * the mount's namespace lock, while it looks for a mount on it, so the two
 * cannot pass each other. 0 otherwise. The lock is held either way; the
 * caller gives it back with `vfs_node_unlock` once the mount is placed.
 */
int vfs_cover_lock(const struct vfs_ref *tref);

/**
 * mount(2), after the system call layer has checked the caller's privilege
 * and copied the strings: a mount of the type named `type` from `source`
 * over the directory `target` names, with `flags`, and `options` for the
 * constructor.
 *
 * The target is resolved and held, and its path and what it is are
 * checked. Then, under the parent mount's namespace lock, the target is
 * checked for a mount already over it, the source is resolved to a device
 * and its sectors claimed, and a slot is taken as VFS_MOUNTING. The
 * constructor runs under the new mount's own lock, and the mount becomes
 * active when it succeeds. A failure releases what the steps before it
 * took. The target is recorded by its path from the root of the mount table
 * (`vfs_node_path`). A read-only device (BLOCK_READ_ONLY) makes the mount
 * read-only whatever `flags` asks. On a shared mount, copies of the new
 * one are made where it is passed on.
 *
 * Returns 0 or a negative errno: ENODEV for an unknown type; EINVAL for a
 * flag not listed above; the resolver's errors for the target; ENAMETOOLONG
 * for a target path of VFS_COVERED_PATH_MAX bytes or more; EINVAL for a
 * target whose path names some other place of its synthetic type; EBUSY for
 * a target that is covered or is reserved by a mount being made; ENOTDIR
 * for a target that is no directory; the source's errors (`devfs_window_claim`)
 * and EBUSY for a claimed range or a device with a mount already; ENOMEM;
 * ENOSPC for a namespace with no room for more mounts; and the
 * constructor's error. `*own` is set when the error is the source's or the
 * constructor's, whose ENOMEM the caller does not ask again after: every claim
 * is taken, or the type has asked for its memory as often as it does. Any other
 * ENOMEM is one of the VFS's own memory. Nothing is changed after either, so
 * that a call that found no frame free runs again (`mem_no_frame`).
 */
int vfs_do_mount(const char *source, const char *target, const char *type, uint32_t flags,
                 const char *options, int *own);

/* How `vfs_do_umount` and `vfs_do_detach` take their target: it named a
 * directory by its end, and must reach one; a symbolic link at its end is
 * not followed; and the type's `umount_begin` runs first. */
#define VFS_UMOUNT_DIR      1
#define VFS_UMOUNT_NOFOLLOW 2
#define VFS_UMOUNT_FORCE    4

/**
 * umount2(2), after the system call layer has checked the caller's
 * privilege and copied the target: unmount the mount whose root `target`
 * names, found as `how` says (VFS_UMOUNT_).
 *
 * The mount goes to VFS_UNMOUNTING, which no new operation enters after a
 * second (`vfs_enter`); the operations in progress drain; the reference count
 * is checked, and a
 * mount something holds returns to VFS_ACTIVE; the type's `sync` and
 * `prepare_unmount` run, the cache writes the device's dirty buffers, the
 * device flushes its own cache, and the cache drops the device's buffers;
 * then the type's `unmount` runs, and the covered node, the parent's
 * reference, the claim and the slot are released. A failed write does not
 * keep the mount, as Linux's `generic_shutdown_super` ignores the result of
 * its sync (fs/super.c:618): after a failed `sync`, or on a device whose
 * earlier write failed, the preparation and the writeback are skipped; a
 * writeback or a flush that fails after the preparation has the type's
 * `abort_unmount` put back the volume's in-use mark; buffers still dirty or
 * held are dropped (`bcache_drop`); and the failure is logged as `vfs:
 * unmount: PATH: STEP failed (ERR): N dirty buffers dropped`. A bind is put
 * back with nothing written. On a device that has gone the sync, the
 * preparation, the writeback and the flush are skipped. A permanent mount,
 * and one whose file system a bind still shows, only leaves the view; the
 * second is unmounted after its last bind. On a shared parent the unmount is
 * passed on, and takes the mounts at the same place there.
 *
 * The walk may end on a mount whose device has gone. A walk that meets
 * such a device on the way answers EIO, and the mount is found instead by
 * its recorded path, when exactly one active mount below a removed device
 * has the target's path.
 *
 * Returns 0 or a negative errno: the resolver's errors; ENOTDIR for a
 * target named as a directory that reached something else; EINVAL for a
 * node that is no mount's root, and for a mount the caller's user namespace
 * was given; and EBUSY for a mount with no parent, one that is not active,
 * or one that something uses, or uses a copy of where the unmount is passed
 * on, or that has a mount on it. A failed write is
 * not returned, as Linux's umount returns none: it is logged, and the
 * volume, left marked in use, has the next mount check it.
 *
 * With 0 the volume of a device is on its medium and its device is free, a
 * loop device's file with it, unless something still keeps the volume: a mount
 * in some view, an open file, a root or a working directory. The caller is on
 * no mount (`vfs_enter`). Sleeps for as long as the device takes.
 */
int vfs_do_umount(const char *target, int how);

/**
 * umount2(2) with MNT_DETACH: take the mount whose root `target` names, and
 * every mount below it, from the caller's mount namespace at once, however
 * busy they are; `how` is as `vfs_do_umount` takes it. A target that names a
 * working directory outside the caller's root is walked from the reference the
 * process holds, and a "." goes on to the last mount stacked over it, as the
 * old root is over the new one after pivot_root(".", "."). A mount no live
 * namespace sees any more is unmounted once nothing holds it
 * (`vfs_reap_detached`); a volume that nothing holds at the call is written and
 * its device free at the return, as for `vfs_do_umount`, but for a type that
 * waits for a server (`umount_begin`), which is waited for a second at most.
 * Returns 0 or a negative errno: the resolver's errors; ENOTDIR and EINVAL
 * as `vfs_do_umount` gives them; EINVAL for the root of the namespace's tree,
 * which has no parent; and EBUSY for a mount that is not active.
 */
int vfs_do_detach(const char *target, int how);

/**
 * Unmount every mount that no live mount namespace sees and that nothing
 * holds any more: the mounts a lazy unmount took from the last view of
 * them, and those a namespace's end left busy. A hold's or a description's
 * end on such a mount calls it, and so does the end of a namespace. The
 * operations in progress on such a mount are waited for, for a second at most,
 * which a caller that is on a mount itself (`vfs_enter`) leaves to the end of
 * its system call. Without the tree lock, which it takes; may sleep.
 */
void vfs_reap_detached(void);

/**
 * pivot_root(2): the mount whose root `new_root` names takes the place of the
 * mount of the caller's root, and that one goes to `put_old`, a directory at or
 * below `new_root`, each with what is mounted below it, both paths from the
 * caller's root. Every process, of whatever namespace, whose root or working
 * directory is the old root has the new one instead; any other directory stays,
 * and so does a root that chroot(2) put elsewhere. With `put_old` the new root
 * itself the old root is stacked over it, where an unmount of "." finds it.
 *
 * The whole is one change of what paths name, the processes' directories too:
 * the mounts are checked and moved in one hold of the tree lock if nothing has
 * changed what a path names since the caller's root was read, and otherwise all
 * of it is done again. The caller has checked the privilege. 0, or the
 * resolver's errors; ENOTDIR for a path that names no directory; ENOENT for one
 * that was removed; EBUSY for a `new_root` or a `put_old` on the caller's root
 * mount; ENAMETOOLONG when a mount would get a place of 4096 bytes; ENOMEM; and
 * EINVAL for a `new_root` that is no mount's root or is in /dev, /proc or /sys,
 * for a caller whose root is no mount's root, for a `put_old` not at or below
 * `new_root`, for a `put_old` on a shared mount, a shared mount under either
 * root, and for a new root that the caller's user namespace was given. May
 * sleep.
 */
int vfs_do_pivot(const char *new_root, const char *put_old);

/**
 * mount(2) with MS_BIND: the file or directory `source` names is shown at
 * the matching kind of node `target` names, with the mount's flags, as
 * `vfs_do_mount` places a mount; with `rec`, the mounts below it are shown
 * below the new one too, as MS_REC asks, but for the unbindable ones. The
 * bind is a peer of a shared source, and is passed on as a mount is.
 * Returns 0 or a negative errno: the resolver's errors; ENOTDIR for unlike
 * kinds; EINVAL for an operand outside the caller's mount namespace, an
 * unbindable source, an operand whose path names some other place of its
 * synthetic type, and without `rec` for a source with a mount below it that
 * the caller's user namespace was given;
 * ENAMETOOLONG for a source whose path within its file system would not
 * fit; the errors `vfs_do_mount` gives for its target; EBUSY for a target
 * covered already; and ENOMEM.
 */
int vfs_do_bind(const char *source, const char *target, int rec);

/* A place a mount call names: the absolute path `path` or, when that is
 * NULL, what the caller's descriptor `fd` is open on; with `nofollow` a
 * symbolic link at the end of the path is not followed. */
struct vfs_place {
    const char *path;
    int fd;
    int nofollow;
};

/** Hold what `at` names in `out`, as `vfs_resolve_fd` does with `flags` and
 * with the descriptor's copy in `*kept`. -EBADF for a descriptor that is
 * not open, or the errors of `vfs_resolve_fd`. */
int vfs_place_resolve(const struct vfs_place *at, int flags, struct vfs_ref *out,
                      struct fd_kept **kept);

/**
 * open_tree(2) with OPEN_TREE_CLONE: a bind of the place `source`, with the
 * mounts below it when `rec` is nonzero, placed nowhere, as the root of the
 * detached namespace `ns` (`mntns_detached`), into `*made`. The caller
 * holds `ns`, and opens the mount before it lets go of it. 0 or the errors
 * of `vfs_do_bind` for its source.
 */
int vfs_tree_open(const struct vfs_place *source, int rec, struct mntns *ns,
                  struct vfs_mount **made);

/**
 * The file system fsconfig(2)'s FSCONFIG_CMD_CREATE makes: a mount of the
 * type mount(2) knows as `type`, from `source` with the VFS_MS_ `flags` of
 * a file system and `options`, that has no place and that no namespace
 * sees, into `*base`, with a reference that `vfs_fs_put` gives back. The VFS's
 * own memory for it is asked for again (`mem_ask_again`). 0, or the errors
 * `vfs_do_mount` gives for its type, source and options. May sleep.
 */
int vfs_fs_make(const char *type, const char *source, uint32_t flags, const char *options,
                struct vfs_mount **base);

/** The base of the file system `m` shows, with a reference for fspick(2),
 * which keeps the file system and lets its mounts be unmounted. */
struct vfs_mount *vfs_fs_pick(struct vfs_mount *m);

/** Give back the reference of `vfs_fs_make`, or with `picked` that of
 * `vfs_fs_pick`; the last of a file system no mount shows unmounts it. May
 * sleep. */
void vfs_fs_put(struct vfs_mount *base, int picked);

/** fsmount(2): a mount of the whole file system of `base`, with the mount
 * flags `flags`, as the root of the detached namespace `ns`, into `*made`.
 * 0, -ENOMEM or -ENOSPC. */
int vfs_fs_mount(struct vfs_mount *base, uint32_t flags, struct mntns *ns, struct vfs_mount **made);

/** FSCONFIG_CMD_RECONFIGURE: change the flags `mask` of the file system of
 * `base` to those of `flags`, and give it `options`, through every mount
 * that shows it. The errors of `vfs_remount`. May sleep. */
int vfs_fs_reconfigure(struct vfs_mount *base, uint32_t flags, uint32_t mask, const char *options);

/** Whether the type mount(2) knows as `type` is there: 0, with the function
 * that judges its options in `*option`, NULL for one that judges them all
 * at the mount, or -ENODEV. */
int vfs_type_options(const char *type, int (**option)(const char *key, const char *value));

/** Whether `m` is in a detached tree, one no process's namespace sees
 * (`mntns_detached`). */
int vfs_mount_detached(const struct vfs_mount *m);

/** The last close of the descriptor of the detached namespace `ns`: give
 * back its reference, which unmounts what is still in it. May sleep. */
void vfs_tree_closed(struct mntns *ns);

/** Register fsopen(2), fsconfig(2), fsmount(2), fspick(2), open_tree(2),
 * move_mount(2) and mount_setattr(2) (mountapi.c), at boot. */
void mountapi_start(void);

/* What mount_setattr(2) asks of a mount: the mount flags to set and to
 * clear, the VFS_MS_ propagation type or 0, and whether of the mounts below
 * it too. */
struct vfs_attr_change {
    uint32_t set;
    uint32_t clear;
    uint32_t propagation;
    int rec;
};

/**
 * mount_setattr(2) on the mount `m`, of the caller's namespace or a
 * detached tree: every mount changes or none. 0; 1 with nothing changed
 * when what a path names changed since `st`; -EPERM when the change clears
 * a flag of VFS_MS_LOCKED and the caller is not `privileged`; -EBUSY when a
 * mount made read-only has a description open for writing; or -ENOMEM. May
 * sleep.
 */
int vfs_mount_setattr(struct vfs_mount *m, const struct vfs_attr_change *ch, int privileged,
                      const struct vfs_stamp *st);

/**
 * mount(2) with MS_MOVE and move_mount(2): the mount whose root `source`
 * names, with every
 * mount the caller sees below it, goes from its place to the one `target`
 * names, where it may cover another mount, the root's among them, and to
 * the same place wherever the target's mounts are passed on. What has files
 * or a working directory in it keeps them, and getcwd(2) gives the new path.
 * Returns 0 or a negative errno: the resolver's errors; EINVAL for a source
 * that is no mount's root, is the root of the tree of mounts, is below the
 * root of a detached tree, is on a shared mount, or is one the caller's user
 * namespace was given, for a target of the other kind of file, and for an
 * unbindable mount that a shared target would pass on; ELOOP for a target
 * inside the source; EBUSY for a target where a mount is being made; ENOSPC
 * and ENOMEM.
 */
int vfs_do_move(const struct vfs_place *source, const struct vfs_place *target);

/**
 * mount(2) with MS_REMOUNT and MS_BIND: the flags of the mount `m` alone
 * become `flags`, as Linux changes a bind mount's; its file system is not
 * remounted, and the copies other mount namespaces have of `m` keep their
 * own. Without `privileged`, for a caller without privilege over the
 * mount, the remount is -EPERM for a clear of a flag of VFS_MS_LOCKED that
 * `m` has, judged after the wait for another remount, which may have set the
 * flag. The caller holds `m` across the call,
 * which may sleep. 0, -EINVAL for a flag not listed above, -EBUSY for a
 * mount that is not active or, made read-only, through which a description
 * is open for writing (`fd_mount_readonly_begin`), as Linux's
 * mnt_make_readonly answers (fs/namespace.c). A read-only file system
 * still refuses writes if the mount flag is cleared. With `st`, the stamp
 * of the walk that found `m`, the call answers 1 and changes nothing when
 * what a path names changed by the end of that wait (`vfs_stamp_still`),
 * for the caller to walk again.
 */
int vfs_remount_bind(struct vfs_mount *m, uint32_t flags, int privileged,
                     const struct vfs_stamp *st);

/**
 * mount(2) with MS_REMOUNT: apply the file-system flags to the base and
 * the per-mount flags to the active mount `m`. A change of the file
 * system between read-only and writable goes through the type's
 * `remount`, and is EINVAL on a type without one; a change of
 * VFS_MS_SYNCHRONOUS or VFS_MS_DIRSYNC goes through it when the type has
 * one, which may settle its writes first; a read-only device
 * (BLOCK_READ_ONLY), or a mount that has failed a write, stays read-only,
 * EROFS. The options of `options`, mount(2)'s data or NULL, go to the
 * type's `remount` too, and a type without one ignores them. EINVAL for a
 * flag not listed above, EBUSY for a mount that is not active, EIO for
 * one whose device has gone, or the type's error. The per-mount flags
 * change on `m` alone, and the file system's through every mount that
 * shows it, the copies other mount namespaces have among them. A change
 * to read-only first refuses new writers and is EBUSY while a description
 * open for writing on the file system lives, a writable shared mapping's
 * among them
 * (`fd_mount_readonly_begin`), as Linux's sb_prepare_remount_readonly
 * (fs/namespace.c:665); then the dirty pages of its files' shared mappings
 * are written (`filemap_sync_mount`), whose failure is the answer, with the
 * mount still writable, as Linux syncs the file system before the change
 * (fs/ext2/super.c:1334). The caller holds `m`, by a reference or an
 * operation (`vfs_enter`), across the call, whose wait for another remount
 * (`vfs_mntns_hold`) may outlast every other hold on it.
 */
int vfs_remount(struct vfs_mount *m, uint32_t flags, const char *options);

/** `vfs_remount` for a mount a walk found, whose stamp is `st`: 1, with
 * nothing changed, when what a path names changed by the end of the wait
 * for another remount (`vfs_stamp_still`), for the caller to walk again. */
int vfs_remount_walked(struct vfs_mount *m, uint32_t flags, const char *options,
                       const struct vfs_stamp *st);

/**
 * A write to `dev` failed at `lba` with `rc`: every mount on the device goes
 * read-only for the rest of its life, and each file system on the device keeps
 * the first such error in `write_error` and records this one once for the
 * syncs to report (`vfs_wb_err_set`), however many binds show it, so that a
 * sync between two records does not report one failure twice. The kernel log
 * gets one record for each file system, at its first failure. The buffer cache
 * calls it for a failed write or flush (`bcache_flush`) and for a device that
 * has gone.
 * It needs no lock, and the caller may hold the cache's: it does not sleep,
 * since the end of its change (`vfs_seq_end`) writes back only what an outer
 * change of the thread's put off, and leaves that to the outer one's end.
 */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc);

/** Change the flags `mask` of `m`, a word that a failed write, a halt, a
 * remount and a fault of the volume each change a part of, to those of `flags`
 * in one step beside every other change of them. Does not sleep. */
void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags);

/** Have a fault make the file system of the base mount `base` read-only, as
 * Linux sets SB_RDONLY, and keep `error`, a negative errno, as its first failed
 * write, or 0 for a fault that failed none. A remount under way does not undo
 * it. Returns whether the file system was writable. Does not sleep. */
int vfs_mount_stop(struct vfs_mount *base, int error);

/**
 * The file system `base` shows halted after an error its own check must repair:
 * `base` and every bind of it go read-only for the rest of their lives, with
 * one record in the kernel log, as Linux's ext4 does after an error
 * (errors=remount-ro). Nothing is recorded for the syncs to report, since no
 * write of the device failed: a type whose halt keeps dirty blocks from the
 * device records that itself (`vfs_wb_err_set`).
 */
void vfs_mount_halted(struct vfs_mount *base);

/**
 * Record the write-back error `rc`, a negative errno, in the file system
 * `mnt` shows, for each description's next fsync, fdatasync and syncfs to
 * report, as Linux's mapping_set_error records it in the mapping and the
 * superblock (include/linux/pagemap.h:43). Any context; takes a spinlock
 * with interrupts off.
 */
void vfs_wb_err_set(struct vfs_mount *mnt, int rc);

/** Record the write-back error `rc` for syncfs alone (`sb_wb_err`), for a type
 * that keeps each file's own errors with the file. As `vfs_wb_err_set`. */
void vfs_sb_err_set(struct vfs_mount *mnt, int rc);

/**
 * Record the failure `rc` of a write-back of the shared mappings' pages of
 * the file `ino` of the file system `mnt` shows, or of new blocks that its
 * type could not give the file on the disk, in the file's own error
 * sequence, which each description of the file reports once through its
 * fsync, fdatasync or MS_SYNC (`vfs_ino_err_check`), and for syncfs in
 * `sb_wb_err`, as Linux's mapping_set_error records it in the inode's
 * mapping and the superblock (include/linux/pagemap.h:43); the fsync of
 * another file of the file system hears nothing of it. When the heap has
 * no room for the file's sequence, the file system's `wb_err` takes the
 * error instead. A positive `rc` or one past the errno bits records EIO.
 * The next removal on another volume by each session that gave this one files
 * fails too, since the file may be a copy of what it removes (`vfs_given`).
 * Not for interrupt context, since it may allocate the file's sequence.
 */
void vfs_ino_err_set(struct vfs_mount *mnt, uint64_t ino, int rc);

/**
 * The cursor a new description of the file `ino` of `mnt` starts with into
 * the file's error sequence: at the error last reported, or before an
 * error no sync has reported yet, or before any error at all, so that the
 * first sync through the description after a failure nobody has reported
 * sees it, as Linux's open samples the mapping's `wb_err` with
 * errseq_sample (fs/open.c:911, lib/errseq.c:122).
 */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino);

/**
 * The report of the file `ino` of `mnt`'s own error sequence to the
 * description whose cursor is `*seen` (`vfs_ino_err_sample`): the errno of
 * a failure recorded since the cursor last looked, with the sequence marked
 * reported and the cursor moved past it, else 0, as Linux's
 * `file_check_and_advance_wb_err` (mm/filemap.c:726). Serialised with
 * every other report, so that two syncs of one description report an error
 * once.
 */
int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen);

/** `vfs_ino_err_check` for the file `node` of `mnt`, which the caller holds and
 * whose number was `ino` at its open, by the number it has now on a type where
 * that changes (`vfs_numbers_move`). May sleep. */
int vfs_node_err_check(struct vfs_mount *mnt, void *node, uint64_t ino, uint32_t *seen);

/** `vfs_ino_err_set` for the file `node`, as `vfs_node_err_check` finds it. */
void vfs_node_err_set(struct vfs_mount *mnt, void *node, uint64_t ino, int rc);

/** The file of `mnt` that had the number `was` has `now`, as `inotify_renumber`
 * says: the errors kept for it (`vfs_ino_err_set`) go with it, as its watches
 * do. Under the driver's spinlock. */
void vfs_ino_renumber(struct vfs_mount *mnt, uint64_t was, uint64_t now, int swap);

/** Whether a write to a file of `mnt` waits for the disk and answers what it
 * refuses, so that no `fsync` has more to say of that write: FAT32, exFAT and a
 * KRFFS volume. */
int vfs_write_waits(const struct vfs_mount *mnt);

/**
 * Forget what is kept of the file `ino` of `mnt` by its inode number alone,
 * as the number is freed and may name another file: at the free of an
 * unlinked inode, once nothing holds it. Its error sequence goes, when it has
 * one, and each inotify watch that is still on it, with IN_DELETE_SELF and
 * IN_IGNORED, as Linux ends them at an unlinked file's last put
 * (`dentry_unlink_inode`, fs/dcache.c:460-480 of 6.18). The removal of its last
 * name ended those it found; one added since, through a descriptor that is
 * open on the file or by a call beside the removal, held the file as it was
 * added, so it is found here.
 */
void vfs_ino_forget(struct vfs_mount *mnt, uint64_t ino);

/**
 * The cursors a new description of a file of `mnt` starts with: `*file`
 * into the errors fsync reports and `*fs` into those syncfs reports, each
 * at the error last reported, or before an error no sync has reported yet,
 * so that the first description to sync after a failure sees it, as Linux's
 * errseq_sample answers 0 for an unseen error (lib/errseq.c:122).
 */
void vfs_wb_err_sample(struct vfs_mount *mnt, uint32_t *file, uint32_t *fs);

/**
 * syncfs(2)'s report for a description of a file of `mnt` whose cursor is
 * `*seen`: the errno of a write-back error recorded since the cursor last
 * looked, with the cursor moved past it, else 0, as Linux's syncfs checks
 * `s_wb_err` (fs/sync.c:166). Serialised with every other report.
 */
int vfs_syncfs_error(struct vfs_mount *mnt, uint32_t *seen);

/**
 * The fsync report alone for a description of a file of `mnt` whose cursor
 * is `*seen`: the errno of a write-back error recorded in the file system's
 * `wb_err` since the cursor last looked, with the cursor moved past it, else
 * 0, as Linux's `file_check_and_advance_wb_err` (mm/filemap.c:726). For a
 * sync that failed before the file system's fsync could run, whose failure
 * it has recorded and answered. Serialised with every other report.
 */
int vfs_fsync_error(struct vfs_mount *mnt, uint32_t *seen);
/** What a sync that ended with `rc` answers when `next`, of the file's other
 * records, is taken after it, each 0 or a negative errno: the first failure,
 * but for a want of memory, which gives way, since a recorded error is told
 * once and a call that has taken one does not run again. */
static __inline__ int vfs_sync_told(int rc, int next)
{
    return rc == 0 || (rc == -ENOMEM && next != 0) ? next : rc;
}

/**
 * How many holds the mounts on `dev` account for: one for each mount, and one
 * for each of its references (`refs`) and operations in flight. An unmount
 * waits out the operations and answers EBUSY while anything else refers to the
 * mount. Zero when nothing is mounted from the device, which the stick and loop
 * drivers wait for before they free one. A mount that comes or goes meanwhile
 * may be missed or counted.
 */
int vfs_device_holds(block_device_t *dev);

/**
 * The base mount of the file system that has what is written through `m`: its
 * own (`vfs_mount_base`), or for an overlay that of its upper layer, which has
 * every change of it. It is what syncfs(2) writes, and its errors are those
 * syncfs tells. The caller keeps `m`, and by it the base.
 */
struct vfs_mount *vfs_sync_base(struct vfs_mount *m);

/** sync(2)'s half for the mounts: for every active mount, not a bind, with a
 * device that is still there, the type's `sync`, then the cache's dirty buffers
 * of the device and the device's own flush; and for one with no device the
 * type's `sync` when its `nodev_sync` asks for it. A mount whose unmount writes
 * is waited for (`vfs_ending_wait`), so that what it had is on the medium at
 * the return, as Linux's sync waits for `s_umount`; only a thread that is to
 * end waits for none. `asked` is NULL for sync(2), and for syncfs(2) the mount
 * its file is on, whose file system alone is then written (`vfs_sync_base`), as
 * Linux's syncfs writes one superblock (fs/sync.c): the answer is what the
 * `sync` of that file system gave when it has no device; on a device -EIO when
 * the device has gone, -ENOMEM when there was no memory to write all of it, and
 * otherwise 0, as the device's failure is recorded for the caller to find
 * (`vfs_syncfs_error`). The caller is on no mount but by a reference.
 * Sleeps. */
int vfs_sync_all(struct vfs_mount *asked);

/** The half of the flusher `own` for its mounts (writeback.h), NULL for the one
 * that serves the devices without one of their own: for every active mount that
 * `vfs_sync_all` syncs, the type's `writeback` of what has waited since tick
 * `before`, then the cache's write-back of the device's buffers dirty since
 * mark `since` (`bcache_writeback`), or of all of them when the type moved
 * something into the cache, as Linux writes all of an expired inode's pages; a
 * mount whose `aged` is at or before a nonzero `before` is written whole, its
 * `aged` cleared first; no flush. A failure is recorded as the type and the
 * cache record it. */
void vfs_writeback_by(const struct writeback_own *own, uint64_t before, uint64_t since);

/** Note that the calling program has just named or closed the file `ino` on the
 * base mount `mnt`, which the medium may lack: a removal on another volume by a
 * program of the same session then waits for it (`vfs_given_write`), and fails
 * when the file has lost bytes (`vfs_ino_err_set`). Called once the file system
 * would find the file for its `give`. */
void vfs_given(struct vfs_mount *mnt, uint64_t ino);

/** Whether the removal of a name of `node` from the directory `dir` of `mnt`,
 * both locked where the type locks them, is to wait for `vfs_given_write`: it
 * takes a file with bytes, and the caller's session has put one on another
 * volume that its medium may lack. `node` may be NULL where the type has no
 * lock of its own for it, and is then looked up by `name`. */
int vfs_removal_waits(struct vfs_mount *mnt, void *dir, void *node, const char *name);

/**
 * Put on their media the files that programs of the caller's session have put
 * on any volume but that of `mnt`, whose operation the caller is in
 * (`vfs_enter`), so that a file moved from one volume to another, by a copy
 * and a removal, is on one of the two after a power cut. A mount whose unmount
 * has not decided is entered, and one whose unmount writes is waited for. The
 * caller holds no lock of a file system. 0, or the first error, which each
 * volume gives once: the caller then leaves the file. A volume that wrote all
 * but lost bytes of a file that may be one of them is -EIO too.
 */
int vfs_given_write(const struct vfs_mount *mnt);

/** Keep on the base of `mnt` that what was just written to one of its files
 * may have been dirty since tick `born`, as shared mappings' pages are
 * written into the file system with no age of their own: once `born` is as
 * old as the flusher's expiry, `vfs_writeback_by` writes the mount whole,
 * the type's pending writes and every dirty buffer of its device, as Linux
 * writes an expired inode's pages whatever their own age. The oldest of
 * the ticks given is kept. The caller keeps the mount. */
void vfs_writeback_aged(struct vfs_mount *mnt, uint64_t born);

/**
 * A description opened on `mnt`: the mount's reference count goes up; the
 * node's hold is the one the resolution already took, moved rather than
 * retaken.
 */
void vfs_desc_open(struct vfs_mount *mnt);

/** Give back the count `vfs_desc_open` took, for a holder of the mount alone
 * and of no node on it. A mount detached meanwhile may go. May sleep. */
void vfs_desc_drop(struct vfs_mount *mnt);

/** Allocate an active, unlisted mount with one reference, or return NULL.
 * The caller supplies its type, root inode and mount flags. */
struct vfs_mount *vfs_kernel_mount(const struct vfs_type *type, void *root, uint32_t flags);
/**
 * The last close of a description on `mnt`: release the handle, put the
 * node, drop the reference. A description opened with O_PATH has a NULL
 * handle, since the type's `open` never ran, and its `release` does not
 * run either. The put and the release may sleep.
 */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle);

/*
 * The wrappers: each answers for an operation the type does not have, so
 * that each default is written once, and passes the base of a bind to the
 * type. Every wrapper but `vfs_release` answers
 * -EIO once the mount's device has gone, and each that writes answers
 * -EROFS on a read-only mount, or a
 * bind whose base is read-only, before it calls the type. `vfs_setattr`,
 * `vfs_fallocate` and the wrappers that remove, rename or link a name
 * enforce the immutable and append-only flags a type reports with
 * `flags_known`, by Linux's rules, with -EPERM. After a namespace change or
 * a setattr succeeds, the wrapper tells inotify while any watch exists. A
 * write drops from the file cache the pages of its bytes, and those from the
 * file's old end on when it starts past it, a truncation those from the
 * shorter of the old and the new end on, and an fallocate or a size change
 * every page of the file.
 */
/** The type's read: the bytes read, 0 at the end, -EINVAL for a type without
 * `read`, or the type's error. `buf` may be the caller's memory: a type that
 * does not set `user_buffers` then reads into a kernel buffer, and the copy
 * out of it, which may sleep on a fault, comes after the type has let its
 * locks go; the read ends at the first byte the caller cannot write, and is
 * -EFAULT when that is the first. */
int32_t vfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset);
/** The type's `read_frames`, with `done` as it takes it: the
 * pages filled, or started for `done`, 0 at the end, -ENOSYS for a type
 * without it, or the type's error. */
int32_t vfs_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                        const uintptr_t *frames, const struct block_frames_done *done);
/** The type's write: the bytes written, -EROFS for a type without `write`,
 * or the type's error. `buf` may be the caller's memory, which is copied
 * into a kernel buffer first as `vfs_read` copies out of one; a write longer
 * than that buffer is several of the type's. */
int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset);
/** The type's append of a vector: the bytes written, with `*end` past the last,
 * -EOPNOTSUPP for a type or a file without one, where the caller writes at the
 * file's size, -EROFS, or the type's error. A `count` of 0 only asks. */
int32_t vfs_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov, int count,
                   uint64_t *end);
/** Truncate through `handle`, the handle of an open of the file: 0, -EBUSY for
 * a file that backs a loop device, -EROFS for a type without `truncate`, or the
 * type's error. */
int vfs_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times);
/** Count into `*cs`, zeroed first, the pages from `first` to `last` of the
 * regular file `node` of `mnt` that are in memory, by the type's
 * `cachestat`, up to the file's size; the caller has the file open and
 * holds no lock. Nothing for a mount that is gone or a type that keeps no
 * page. */
void vfs_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                   struct vfs_cachestat *cs);
/** fallocate(2) through an open handle: the type's operation, -EOPNOTSUPP
 * for a type without one, -EROFS on a read-only mount, -EBUSY for a file
 * that backs a loop device, and -EPERM for an immutable file or a mode
 * other than FALLOC_FL_KEEP_SIZE on an append-only one. */
int vfs_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                  uint64_t len);
/**
 * Whether the caller's RLIMIT_FSIZE lets a file reach `end` bytes: 0, or -EFBIG
 * with SIGXFSZ sent to the calling thread, as Linux answers a write that starts
 * at the limit and a truncation past it. 0 outside a process.
 */
int32_t vfs_fsize_refused(uint64_t end);
/** The part of `count` bytes written at `pos` that the caller's RLIMIT_FSIZE
 * lets the file take: `count`, less, or 0 from the limit on. */
uint32_t vfs_fsize_fit(uint64_t pos, uint32_t count);
/**
 * Whether the caller's RLIMIT_FSIZE lets a file of `size` bytes be set to
 * or allocated up to `end`, the growth half of Linux's inode_newsize_ok
 * (fs/attr.c:258 in 6.12): 0, or `vfs_fsize_refused`'s -EFBIG with SIGXFSZ
 * when `end` is past both the size and the limit, since only growth is
 * checked. A type's `fallocate` calls it once it has taken the mode and
 * holds the lock that keeps `size` current, so that a mode it refuses is
 * -EOPNOTSUPP with no signal, as on Linux.
 */
int32_t vfs_newsize_ok(uint64_t size, uint64_t end);
/** The type's fsync, or for a type without one a write of the device's
 * dirty buffers, then the device's flush, a failure of which makes the
 * device's mounts read-only (`vfs_device_failed`). `seen` is the cursor of
 * the description that syncs (`vfs_wb_err_sample`): a write-back error
 * recorded since it last looked is the answer when the sync itself
 * succeeds, and the cursor moves past it whatever the sync's answer, as
 * Linux's `file_check_and_advance_wb_err` (mm/filemap.c:726). 0 or a
 * negative errno. */
int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen);
/** `vfs_fsync` by the type's fdatasync, or by its fsync for a type without
 * one. 0 or a negative errno. */
int vfs_fdatasync(struct vfs_mount *mnt, void *handle, uint32_t *seen);
/** The type's `write_range` of the bytes [from, end), or its `write_data` of
 * the whole file, or for a type with neither its fdatasync or fsync, or a write
 * of the device's dirty buffers. No cursor of a description moves, so a failure
 * that is recorded is still told by the next fsync. 0 or a negative errno. */
int vfs_write_data(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end);
/** The type's `data_error`, 0 for a type without one, whose write-backs that
 * failed `vfs_fsync_error` and `vfs_ino_err_check` tell. */
int vfs_data_error(struct vfs_mount *mnt, void *handle);
/** For a file that another file system keeps, open as `*handle` on `*mnt`, put
 * the mount and the handle of the file behind it there and return 1: the file
 * of a layer for one of an overlay (`overlay_behind`), the backing file for a
 * passthrough file of FUSE (`fuse_backing_behind`). 0 for any other file, with
 * both as they were. The caller holds the file open, and the file behind it
 * stays the same as long. In syscall_fs.c. */
int vfs_behind(const struct vfs_mount **mnt, void **handle);
/** Whether a write to the file of `mnt` open as `handle` is to a mount with
 * `sync`, and so ends with the file's fdatasync: `mnt`, or that of a file
 * behind it (`vfs_behind`), as Linux's `ovl_write_iter` writes through the file
 * on the upper layer, which syncs by its own mount. In syscall_fs.c. */
int vfs_write_syncs(const struct vfs_mount *mnt, void *handle);
/** The type's getattr, or -EINVAL for a type without one. On a mount whose
 * device has gone, -EIO for any node but the mount's root, which the type
 * holds in memory. May sleep. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st);

/** The inode number of `node` of `mnt`, which the caller holds, into `*ino`:
 * `getattr`'s, but with no request to a program that serves the mount, whose
 * last word for it is the answer (`known_ino`), and of /proc and /sys, whose
 * `getattr` has none, the one inotify knows it by (`synth_node_ino`). 0, or a
 * negative number for one that is not known. A request refused memory waits for
 * it (`refusal_wait`), since an event is told once its change is made. May
 * sleep. */
int vfs_node_ino(struct vfs_mount *mnt, void *node, uint64_t *ino);
/** The type's setattr of the fields `what` gives: 0, -EBUSY for a size change
 * of a file that backs a loop device, whose length is the device's, -EROFS for
 * a type without `setattr`, -EPERM for a change other than of the flags to an
 * immutable or append-only file, or the type's error. A change made is told to
 * the file's own inotify watches; the caller, which knows the name, tells its
 * directory's. */
int vfs_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st);
/** `vfs_setattr` with nobody told: for a caller that knows the entry, and tells
 * the directory's watches first and then the file's own, as Linux does. */
int vfs_setattr_untold(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st);
/** The inotify events of a setattr of `what`, by Linux's `fsnotify_change`:
 * the size and the modification time alone are a change of the data, and
 * both times together are utime's change of the attributes; 0 for none. */
uint32_t vfs_setattr_events(int what);
/** Open `node` for the handle in `*handle`, the node itself on a type
 * without `open`, and count the open: 0 or the type's error. */
int vfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle);
/** Whether that open has itself cut the file for O_TRUNC, on a type whose
 * server does it: the open then stands, whatever its path names since. */
int vfs_open_cut(const struct vfs_mount *mnt, void *handle);
/** End an open `vfs_open_node` made, and count the release; it runs on a
 * mount whose device has gone too. */
void vfs_release(struct vfs_mount *mnt, void *handle);
/** The type's `flush` of `handle`, for a close of a descriptor of the
 * table `owner`: 0, or its error; 0 for a type without. */
int vfs_flush(struct vfs_mount *mnt, void *handle, const void *owner);
/** The type's `map` of `handle`: 0, or its error; 0 for a type without. */
int vfs_map_check(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot);
/** The type's `umount_begin` on the base of `mnt`, for a forced unmount;
 * nothing for a type without. */
void vfs_umount_begin(struct vfs_mount *mnt);
/** The type's readdir into `ent`, zeroed first: 1, 0 at the end, -EINVAL
 * for a type without `readdir`, or the type's error. */
int vfs_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent);
/** Give the entries of the directory of `handle` from `*cursor` on to `put`,
 * with `arg`, until it refuses one or the directory ends, and move the cursor
 * past each it took: by the type's `iterate`, or by its `readdir` one at a
 * time. 0, or `vfs_readdir`'s errors, after the entries before the one that
 * failed. */
int vfs_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                void *arg);
/*
 * Each wrapper that makes or removes a name, `vfs_create`, `vfs_create_open`,
 * `vfs_mkdir`, `vfs_link`, `vfs_symlink`, `vfs_mknod`, `vfs_unlink_name`,
 * `vfs_rmdir` and the renames, is one change of its name (`name_begin` in
 * vfs.c), with the name cache's entries for the name forgotten inside it, so
 * that a walk that read the name before, a negative answer among them, starts
 * again. A caller that sets the new node's mode or owner after it is made
 * holds a change of what paths name around both (`node_make` in
 * syscall_fs.c).
 */

/** The type's create of the regular file `name` in `dir`, held in `*node`:
 * 0, -EROFS for a type without `create`, or the type's error. */
int vfs_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node);
/** `vfs_create` for an open(2) with `flags`, whose `vfs_open_node` follows:
 * the type's `create_open`, or its `create` for a type without one. */
int vfs_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                    void **node);
/** The type's `tmpfile`, or its `create_open`: a regular file of `mode` with
 * no name, on the file system of the directory `dir`, held in `*node`, for
 * an open(2) with `flags`, as O_TMPFILE makes, which a link may name unless
 * they hold O_EXCL. 0, -EROFS on a read-only mount, -EPERM when `dir` is
 * immutable, -EOPNOTSUPP for a type without either, or the type's error. */
int vfs_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int flags, void **node);
/** The type's `uncache` of bytes [`offset`, `offset` + `len`) of the file
 * the open handle `handle` holds, after an O_DIRECT read or write; nothing
 * on a type without it or a mount whose device has gone. */
void vfs_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len);

/** The type's `data_at` for the file open as `handle`: the first byte in
 * [`offset`, `end`) that the medium holds, or `end` when only holes lie
 * there; `offset` for a gone mount and a type without `data_at`, whose
 * every byte counts as held. */
uint64_t vfs_data_at(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t end);
/** The first byte at or after `from` of the regular file `ofd` is open on that
 * is data, or with `hole` that lies in a hole, into `*at`, by the type's
 * `seek_extent` (vfs_seek.c). A file of a type without one, or whose mapped
 * pages cannot be written to it first, is data to its end, which is a hole. 0,
 * -ENXIO for a `from` at or past the end or with no data behind it, or an error
 * of the type's. The caller holds the description and no lock of the file. May
 * sleep. */
int vfs_seek_extent(const struct open_file *ofd, int hole, uint64_t from, uint64_t *at);
/** The type's unlink of `name` in `dir`: 0, -EROFS for a type without
 * `unlink`, -EPERM when the directory or the file is immutable or
 * append-only, or the type's error. A file that backs a loop device loses
 * its name and the attachment's open keeps the node, as Linux's loop device
 * keeps the inode. If `missing` is set, the
 * caller has already found that the name is absent and still holds the
 * directory's node lock. `child` is the caller's lock and hold on the file
 * (`vfs_child_lock`), or NULL without one: while a watch is on the file system
 * they are let go here, so that the watches of a file nobody else holds end
 * before those of the directory hear of the removal, as on Linux. */
int vfs_unlink_name(struct vfs_mount *mnt, void *dir, const char *name, int missing,
                    struct vfs_ref *child);
/** The type's mkdir of `name` in `dir`: 0, -EROFS for a type without
 * `mkdir`, or the type's error. */
int vfs_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode);
/** The type's rmdir of `name` in `dir`: 0, -EROFS for a type without
 * `rmdir`, -EPERM when the directory or the one removed is immutable or
 * append-only, or the type's error. `child` is `vfs_unlink_name`'s. */
int vfs_rmdir(struct vfs_mount *mnt, void *dir, const char *name, struct vfs_ref *child);
/** End the watches of the file `node`, which the caller holds, if it has no
 * link left and descriptions hold it by other removed names but none by `name`,
 * the one just let go of, or NULL for one that nothing held: Linux ends a
 * file's watches with the first of its names to go once the last link has
 * (`dentry_unlink_inode`, fs/dcache.c), though the file is open by another. A
 * file with one name keeps its watches to its last hold (`inotify_gone`). The
 * caller asks only while a watch is on the file system. It may sleep. */
void vfs_name_unused(struct vfs_mount *mnt, void *node, const struct vfs_name *name);
/**
 * The type's rename of `oldname` in `opar` to `newname` in `npar`: 0,
 * -EROFS for a type without `rename`, -EPERM by Linux's rules for the
 * immutable and append-only flags (`rename_guarded`), or the type's error.
 * A replaced file that backs a loop device is kept by the attachment's
 * open, as an unlinked one is (`vfs_unlink_name`). The caller holds the
 * rename's locks in `h` (`vfs_rename_lock`), where a directory moved from
 * above a mount is noted for `vfs_rename_unlock`.
 * inotify is told IN_MOVED_FROM and IN_MOVED_TO with one cookie to the two
 * directories, IN_MOVE_SELF to the file moved, and to a file the new name
 * replaced what its removal would have told.
 */
int vfs_rename(const struct vfs_ref *opar, const char *oldname, const struct vfs_ref *npar,
               const char *newname, struct vfs_rename_hold *h);
/**
 * renameat2(2)'s VFS_RENAME_EXCHANGE or VFS_RENAME_WHITEOUT in `flags`, with
 * VFS_RENAME_NOREPLACE beside the second, through the type's `rename_flags`:
 * `vfs_rename`'s answers, and -EINVAL for a mount that takes no flags
 * (`vfs_renames_flags`). An exchange swaps the names in the records of open
 * files too, and tells inotify of two moves. The caller holds the rename's
 * locks in `h` and has found the two names of two nodes for an exchange.
 */
int vfs_rename_flags(const struct vfs_ref *opar, const char *oldname, const struct vfs_ref *npar,
                     const char *newname, uint32_t flags, struct vfs_rename_hold *h);
/** Whether `mnt` takes `vfs_rename_flags`: its type has the operation, and its
 * volume does not do without (`sb_renames`). It does not change while the mount
 * stands. */
int vfs_renames_flags(const struct vfs_mount *mnt);
/** The type's link of `node` as `name` in `dir`: 0, -EPERM for a type
 * without `link`, for an immutable or append-only file or for an immutable
 * directory, or the type's error. */
int vfs_link(struct vfs_mount *mnt, void *dir, const char *name, void *node);
/** A symbolic link `name` in `dir` to `target`: EROFS on a read-only mount,
 * EPERM on a type without the operation. */
int vfs_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target);
/** A FIFO, a socket or a device node, as the `mknod` operation makes one:
 * EROFS on a read-only mount, EPERM on a type without the operation. */
int vfs_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
              void **node);
/** The type's statfs into `st`, zeroed first: 0, -EINVAL for a type without
 * `statfs`, or the type's error. */
int vfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st);

/**
 * Whether the caller sees a mount at `name` inside directory `node` of `mnt`: a
 * nameless mount entered by that name, or a mount over the node the name
 * reaches, of a file by that name of its names, a mount still being made
 * included, on `mnt` or on another mount of its file system in the caller's
 * namespace, as Linux's `is_local_mountpoint` judges the name on whichever
 * mount it was reached (fs/namespace.c). The node is looked up only if a mount
 * covers a node of the file system at all. This is how a namespace change sees
 * a mount point the type's own lookup cannot know: unlink, rmdir and rename
 * answer EBUSY for it, and a directory cannot be removed or renamed while a
 * constructor sleeps over it. A caller that holds the lock of the node at the
 * name keeps a mount from coming over it (`vfs_cover_lock`). 1, 0, or -ENOMEM.
 * May sleep.
 */
int vfs_leaf_mount(struct vfs_mount *mnt, void *node, const char *name);
/**
 * `vfs_leaf_mount` for a call that is about to take the name away, by a
 * removal or by a rename over it. On an answer of 0, `*held` has the node of
 * the name, held, when a mount may cover it that the caller does not see,
 * another namespace's, and NULL otherwise and on every other answer. The
 * caller gives it to `vfs_covered_gone` once its change has ended.
 */
int vfs_leaf_mount_held(struct vfs_mount *mnt, void *node, const char *name, void **held);
/**
 * Let go of `held`, a node of `mnt` that `vfs_leaf_mount_held` gave or NULL.
 * With `gone`, its name was removed or renamed over: the mounts on that name,
 * in whichever namespaces, leave every view with the mounts below them,
 * as after a lazy unmount, since no path leads to them any more; Linux's
 * `vfs_rmdir`, `vfs_unlink` and `vfs_rename` call `detach_mounts` for this
 * (fs/namei.c). A mount on another name of the file stays. The caller holds
 * no lock of a node. May sleep.
 */
void vfs_covered_gone(struct vfs_mount *mnt, void *held, int gone);

/** Whether the caller sees a nameless mount entered by `name` from `node` of
 * `mnt`, which mkdir and the other calls that make a name answer EEXIST for. A
 * mount over a node needs no look from them, since the name of that node
 * exists. */
int vfs_leaf_named(struct vfs_mount *mnt, const void *node, const char *name);

/**
 * The path of `node` of `mnt` from the root of the mount table, into `out` of
 * `cap` bytes: the path of the directory the mount covers followed by the
 * node's path inside the mount, which the type rebuilds from the volume and so
 * gives after a rename too. On a bind, the path below the bind's place. Returns
 * 0, -ENAMETOOLONG, the type's error, or -ENOENT on a type without a `path`
 * operation, the synthetic types and mqueue, on the tmpfs of memfd_create,
 * which no path reaches, and through a bind for a node outside the tree the
 * bind shows. The caller holds the mount and the node. A rename or a move of a
 * mount meanwhile may give a path that never was, so a caller that no lock
 * keeps them from judges it by a walk begun before the call
 * (`walk_seen_above_still`). May sleep.
 */
int vfs_node_path(struct vfs_mount *mnt, void *node, char *out, uint32_t cap);

/**
 * The directory the directory `node` of `mnt`, which the caller holds, is in,
 * its inode number into `*dir_ino`, and the name it has there, into `leaf` of
 * VFS_NAME_MAX + 1 bytes, as Linux reads a dentry's `d_parent` and `d_name`: as
 * the name cache has them (`dcache_parent_of`), or the type itself, on a tmpfs
 * and for a name that the cache does not have. For any node of /dev, /proc or
 * /sys, by the path its tables give it, which no rename changes there. 0; 1 for
 * a directory that is in none, the root of the file system or a removed one; or
 * -1 when the name cannot be had. May sleep.
 */
int vfs_dir_entry(struct vfs_mount *mnt, void *node, uint64_t *dir_ino, char *leaf);

/** A record (name.h) of the entry `vfs_dir_entry` finds, into `*out`: 0; what
 * that answers; -EAGAIN beside a change of the entry, of which the record might
 * not be told as it should; or -1 without memory. NULL in `*out` but for 0. May
 * sleep. */
int vfs_dir_name(struct vfs_mount *mnt, void *node, struct vfs_name **out);

/** Whether a handle opens a file of `mnt` by its number (`vfs_by_number`). */
int vfs_has_numbers(const struct vfs_mount *mnt);

/**
 * Find the file of the file system of `mnt`, which the caller has entered, that
 * has the inode number `ino` and the generation `gen`, whether `mnt` shows it
 * or not, as Linux's `fh_to_dentry` does: into `*ref`, on `mnt`, held, with a
 * record (name.h) of a name of it in `*name` when one is at hand, else NULL
 * there, as for a directory, which has no need of one. The record is that of an
 * entry the file had after the call began. 0; -ESTALE for a file that is gone,
 * or that a rename moved during the search, which the caller makes again when a
 * name has changed; or -ENOMEM. May sleep.
 */
int vfs_by_number(struct vfs_mount *mnt, uint64_t ino, uint32_t gen, struct vfs_ref *ref,
                  struct vfs_name **name);

/**
 * The path of the caller's root from the root of the mount table, into `out` of
 * `cap` bytes, which the caller judges as it does `vfs_node_path`'s: "/" for a
 * process with no root of its own. 0, or -1 for a root that cannot be held or
 * named so, such as a directory below the root of a mount a cached walk does
 * not stand on.
 */
int vfs_root_path(char *out, uint32_t cap);

/** Take the calling process's root, or the root of the mount table for a
 * process with none of its own, into `r`, its mount entered and its node held,
 * for `vfs_ref_release`: 0, or -EBUSY for a mount that cannot be entered. May
 * sleep. */
int vfs_root_take(struct vfs_ref *r);

struct vpath;
/** The classification stored in a synthetic node, or NULL when `mnt` is not
 * a mount of one of the three synthetic types. */
const struct vpath *vfs_synth_vpath(struct vfs_mount *mnt, void *node);

/** Put the path from the root of the mount table of the directory `at` of /dev,
 * /proc or /sys, below the root of its mount and held by the caller, into
 * `out`, a path page, by its class and the mount's place: 0, -ENAMETOOLONG, or
 * -ENOENT for one that is gone or that its bind does not show. It does not
 * sleep. */
int vfs_table_path(const struct vfs_ref *at, char *out);

/** Whether the node `node` of the synthetic mount `mnt` is the mount's root, by
 * its class: a walk may make a record of its own for the root it comes back to.
 * Both are held by the caller. It takes no lock. */
int vfs_synth_is_root(const struct vfs_mount *mnt, const void *node);

struct synth_owner;
/** Borrow the retained task identity of a resolved proc directory. */
const struct synth_owner *vfs_proc_dir_owner(const struct vfs_ref *ref);

/** The kept owner of the directory of a process in which a lookup found `ref`,
 * a file there or of its fdinfo, which says whose the file is after that
 * process has ended too; NULL for any other node, and for a file that no lookup
 * by name found. It lives as long as the caller's hold on `ref`. */
const struct synth_owner *vfs_proc_file_owner(const struct vfs_ref *ref);

/* The types defined in vfs.c: the three synthetic types and debugfs, whose
 * operations are debugfs.c's. */
extern const struct vfs_type vfs_devfs_type;
extern const struct vfs_type vfs_procfs_type;
extern const struct vfs_type vfs_sysfs_type;
extern const struct vfs_type vfs_devpts_type;
extern const struct vfs_type vfs_debugfs_type;

/* The permanent mounts, entries 0 to VFS_PERMANENT - 1: the root, /dev,
 * /proc, the tmpfs /dev/shm, a nameless mount in /dev's root directory, the
 * tmpfs of memfd_create's files, which no path reaches, /sys, the mqueue
 * file system /dev/mqueue, nameless in /dev as /dev/shm is, and debugfs at
 * /sys/kernel/debug, nameless in /sys and entered by the names
 * kernel/debug. Their records stay when umount2 takes them from view, but for
 * the root's once a pivot_root has made another mount the machine's root. */
#define VFS_PERMANENT 8

struct synth_view;
/** What the synthetic file system that `mnt` shows was mounted to show
 * (synthfs.h). */
const struct synth_view *vfs_synth_view(const struct vfs_mount *mnt);

/**
 * Mount a new file system of `t` at `path` inside /sys, a nameless mount
 * of /sys entered by the names of `path` below it, as /sys/kernel/debug is,
 * with `source` and the VFS_MS_ `flags`, for a mount the kernel makes at
 * boot that umount2 may take away, as /sys/fs/pstore. 0, -EINVAL before
 * /sys is mounted or for a path outside it, -ENOMEM, or the error of the
 * type's constructor, which is called with no device and no options.
 */
int vfs_mount_in_sys(const struct vfs_type *t, const char *path, const char *source,
                     uint32_t flags);

/** The tmpfs memfd_create makes its files on: no path reaches it, no
 * listing shows it, and it lasts as long as the kernel. */
struct vfs_mount *vfs_memfd_mount(void);

/**
 * Whether the caller may have the `want` bits (CRED_R, CRED_W, CRED_X) of
 * the held node `node` of `mnt`, whose attributes `st` holds, as Linux's
 * `generic_permission` answers: the owner by the owner bits, anyone else by
 * the node's POSIX access ACL where the type keeps one and the group bits
 * are not 0, else by the group or other bits; then the DAC capabilities for
 * a node whose ids are mapped. A mount whose type judges access itself
 * (`permission` of struct vfs_mount) is asked in place of all of these.
 * `want` has VFS_MAY_ACCESS for access(2), chdir(2), fchdir(2) and chroot(2),
 * after which no request need follow that a server could refuse, so that one
 * that judges is asked by this check itself. `use_real` judges by the real ids,
 * for access(2). 0, -EACCES, or the error of reading the ACL or of the type's
 * judgement.
 */
int vfs_may_access(struct vfs_mount *mnt, void *node, const struct vfs_stat *st, int want,
                   int use_real);

/** Extended attributes on a held node, in kernel buffers. The caller checks
 * permission, and holds the node lock for a change; a GET or a LIST needs no
 * lock, as Linux's `__vfs_getxattr` takes none (fs/xattr.c in 6.18).
 * Unsupported types list empty and return -EOPNOTSUPP otherwise. Enforces
 * read-only and inode flags. */
int vfs_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg);
/** `vfs_xattr` with nobody told, as `vfs_setattr_untold`. */
int vfs_xattr_untold(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg);

#endif /* _VFS_H_ */
