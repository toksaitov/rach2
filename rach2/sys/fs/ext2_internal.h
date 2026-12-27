/*
 * ext2_internal.h: what the files of the ext2 driver share: its constants,
 * the records of a mount, a node and the write batch, and the functions one
 * file calls in another.
 *
 * The locks, their order and what each covers are in ext2.Readme.md's
 * Locks section; in short, from the outermost: the mount's rename lock,
 * then directories' node locks, then other nodes', then a node's
 * `xattr_lock`, then `em->batch`, then the groups' locks, then
 * `em->super`, then buffers, then the spinlocks `em->count_lock` and a
 * batch's `wb->lock`. The rename lock is the mount's
 * (`vfs_mount.rename`), which the VFS takes for a rename between two
 * directories before it orders and locks them (`vfs_rename_lock`), so
 * `ext2_rename` and `is_below` run with it held. Related directories go
 * ancestor first; unrelated ones, and every inode after the directories,
 * go by inode number. A strict mount holds `em->batch` across a drain's
 * ordered writes, and a group's lock across the writes through of its
 * bitmap and descriptor, as `sync` asks.
 *
 * The VFS takes a directory's lock around a change of its entries and a
 * file's around a write, a truncation and a change of attributes, and the
 * lock of the node a name names in unlink, rmdir and rename; the operations
 * here take the same locks again by depth, and those of the nodes they
 * reach themselves. A reader takes its node's lock alone and lets it go
 * around a block the cache lacks. A copy to or from a user buffer under a
 * node lock brings no page in (BUFFER_NOFAULT); one that is not there is
 * brought in with the locks let go, or, when the caller holds a file lock of
 * its own, ends the call short (`user_refault`).
 *
 * The nodes in memory have locks of their own, as Linux's inodes do: the list
 * and the hash `em->table_lock`, and each node's state and last hold its
 * `state_lock`; an inode is found, held, loaded, ended and freed under them
 * (`ext2_node_for`, `ext2_put`).
 *
 * A mount's flags and `write_error` are the VFS's and change by its calls
 * (`vfs_mount_stop`), the record of a removed file's shared mappings has a lock
 * of its own (`ext2_put`), and so have the cache's writes (bcache.h). A reader,
 * `lookup`, `read`, `readdir`, `getattr`, `open`, `release`, `hold` and `put`
 * of a node the caller holds, sees a change of the mode, the owner and the
 * group whole (`ext2_node_rights_set`). A writer of a regular file's data,
 * `write`, `truncate`, `fallocate`, `fsync` and `fdatasync`, and a change of
 * any file's attributes, `setattr`, run under the file's node lock as Linux's
 * ext2 writes under the inode's `i_rwsem`, with the batch's, the groups' and
 * the superblock's locks for what they share with other files. A reader holds
 * its node's lock, which every writer of the node's blocks holds too, and reads
 * the batch's images under `wb->lock`, in the step that finds them.
 *
 * The operations on names, create, mknod, unlink, mkdir, rmdir, link, symlink
 * and rename, are admitted by `names_begin` (ext2_admit.c) and run under the
 * directories' locks the VFS took, as a writer of a file's data runs under its
 * node's. They search, decide and write under those locks and the groups', and
 * make, find and end inodes under the node table's. The walk of `..` entries in
 * `is_below` reads each block from a buffer it holds, as each write copies into
 * one.
 *
 * The node locks, `em->batch`, the groups' locks and `em->super` count in
 * their holder's `file_locks` (process.h), so that reclaim under any of them
 * does not enter a file system. The type record sets `file_locked`, so the
 * mount's namespace lock covers nothing here: a slow request on one file holds
 * up only the callers that need that file's lock.
 */

#ifndef _EXT2_INTERNAL_H_
#define _EXT2_INTERNAL_H_

#include "ext2.h"
#include "ext2xattr.h"
#include "posixacl.h"
#include "../arch/arch.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../block/block.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../rtc.h"
#include "../timer.h"
#include "bcache.h"
#include "ext2_journal.h"
#include "ext2_orphan.h"
#include "ext2_refused.h"
#include "ext4_csum.h"
#include "ext4_extents.h"
#include "ext4_htree.h"
#include "fatcommon.h"
#include "jbd2.h"
#include "sleeplock.h"

#define EXT2_SUPER_MAGIC 0xEF53u
#define EXT2_ROOT_INO    2u
#define EXT2_NDIR        12u
#define EXT2_NBLOCKS     15u
#define EXT2_NAME_MAX    255u
#define EXT2_FAST_LINK   60u         /* the bytes of `i_block`, where a shorter target is kept */
#define EXT2_XATTR_MAGIC 0xEA020000u /* h_magic of an extended-attribute block */

/* The bits of `i_flags` lsattr(1) sees, those that Linux's ext4 shows, and
   those chattr(1) may change. */
#define EXT2_FL_USER_VISIBLE    0x725BDFFFu
#define EXT2_FL_USER_MODIFIABLE 0x000380FFu
#define EXT2_PROJINHERIT_FL     0x20000000u /* a directory's files take its project */
#define EXT2_INDEX_FL           0x00001000u /* a hashed index lies behind the entries */
#define EXT2_HUGE_FILE_FL       0x00040000u /* i_blocks counts blocks of the volume */

#define EXT2_COMPAT_HAS_JOURNAL   0x0004u
#define EXT2_COMPAT_EXT_ATTR      0x0008u
#define EXT2_COMPAT_RESIZE_INODE  0x0010u
#define EXT2_COMPAT_DIR_INDEX     0x0020u
#define EXT2_COMPAT_SPARSE_SUPER2 0x0200u /* two groups alone keep a copy, by number */
#define EXT2_COMPAT_ORPHAN_FILE   0x1000u
#define EXT2_RO_SPARSE_SUPER      0x0001u
#define EXT2_RO_LARGE_FILE        0x0002u
#define EXT2_RO_HUGE_FILE         0x0008u /* i_blocks has 48 bits (`blocks_get`) */
#define EXT2_RO_UNINIT_BG         0x0010u /* the older checksum of descriptors */
#define EXT2_RO_DIR_NLINK         0x0020u
#define EXT2_RO_EXTRA_ISIZE       0x0040u
#define EXT2_RO_BIGALLOC          0x0200u /* the bitmaps count clusters of blocks */
#define EXT2_RO_METADATA_CSUM     0x0400u
#define EXT2_RO_ORPHAN_PRESENT    0x10000u /* the orphan file may have an orphan */
#define EXT2_INCOMPAT_FILETYPE    0x0002u
#define EXT2_INCOMPAT_RECOVER     0x0004u /* needs_recovery: the journal is not empty */
#define EXT2_INCOMPAT_64BIT       0x0080u
#define EXT2_INCOMPAT_FLEX_BG     0x0200u /* a group's tables may lie in another */
#define EXT2_INCOMPAT_CSUM_SEED   0x2000u /* the superblock has the checksums' seed */

#define EXT2_VALID_FS 0x0001u
#define EXT2_ERROR_FS 0x0002u

/* s_errors and the `errors=` option: what a fault met at run time does. */
#define EXT2_ERRORS_CONTINUE 1
#define EXT2_ERRORS_RO       2
#define EXT2_ERRORS_PANIC    3

#define S_IFMT_   0170000u
#define S_IFREG_  0100000u
#define S_IFDIR_  0040000u
#define S_IFLNK_  0120000u
#define S_IFCHR_  0020000u
#define S_IFBLK_  0060000u
#define S_IFIFO_  0010000u
#define S_IFSOCK_ 0140000u
#define S_ISGID_  0002000u

#define EXT2_FT_DIR 2u
#define EXT2_FT_MAX 7u

/* Directories climbed by `ext2_path` and by the rename check that a directory
 * is not moved below itself: a directory deeper than this has no path of
 * VFS_PATH_MAX bytes, since each level is a slash and at least one byte. */
#define PATH_DEPTH (VFS_PATH_MAX / 2)

/*
 * The fields of a large inode past its first 128 bytes, as offsets from the
 * start of the slot: `i_extra_isize`, which counts the bytes in use after the
 * first 128, then the extra words of the change, modification and access times,
 * and the creation time with its own. An extra word holds the nanoseconds in
 * its high 30 bits and, in its low two, the epoch: bits 32 and 33 added to the
 * signed 32-bit seconds, which reach 2446. EXT2_LARGE is the part of the slot
 * that a store without a journal writes, one with a journal the whole of it,
 * EXT2_SLOT the longest slot of a volume this driver mounts, and EXT2_EXTRA_NEW
 * the extra bytes a new inode has, which cover every field. The rest of the
 * slot has attributes.
 */
#define EXT2_GOOD_OLD     128u
#define EXT2_BLOCKS_HIGH  116u /* the high 16 bits of i_blocks, with `huge_file` */
#define EXT2_ACL_HIGH     118u /* the high 16 bits of i_file_acl, with `64bit` */
#define EXT2_EXTRA_ISIZE  128u
#define EXT2_CTIME_EXTRA  132u
#define EXT2_MTIME_EXTRA  136u
#define EXT2_ATIME_EXTRA  140u
#define EXT2_CRTIME       144u
#define EXT2_CRTIME_EXTRA 148u
#define EXT2_LARGE        160u
#define EXT2_SLOT         256u
#define EXT2_EXTRA_NEW    32u

/* The range of seconds an inode holds: 32 signed bits alone, and with the
 * two epoch bits of an extra word. */
#define EXT2_TIME_MIN       (-2147483647 - 1)
#define EXT2_TIME_MAX32     2147483647
#define EXT2_TIME_MAX_EXTRA (((int64_t)3 << 32) + 2147483647)

/*
 * The modes of a mount (`em->mode`). RO writes nothing but at its opening;
 * RW admits changes, allocates and keeps the superblock's state; STOPPED,
 * which a fault under EXT2_ERRORS_RO makes of RW, admits no change and
 * allocates nothing, while what is under way still finishes, rolls back,
 * reclaims and drains, as Linux's ext2 goes on under SB_RDONLY, until a
 * remount writable checks the volume, which makes it RW, or RO when the
 * check stops. A mount whose device write failed is
 * FAILED whatever its mode (`ext2_failed`), and writes nothing more.
 */
#define EXT2_MODE_RO      0
#define EXT2_MODE_RW      1
#define EXT2_MODE_STOPPED 2

/* The number of a block of the volume. ext2 and ext3 have 32 bits of it and
 * ext4 48. A block for a pointer of 32 bits is asked for with
 * EXT2_ALLOC_LOW. */
typedef uint64_t ext2_blk_t;

/* A handle on the mount's journal, on the stack of the operation that opened it
 * (`ext2_tx_begin`). `em` is NULL when there is nothing to end: on a volume
 * without a journal, and in a handle that joined another. */
struct ext2_tx {
    struct ext2_mount *em;
    struct ext2_tx *joined; /* the caller's handle this one shares, or NULL */
    uint32_t joins;         /* those that share this one and have not ended */
    struct ext2_tx *outer;  /* the caller's next handle, on another mount, or NULL */
    struct jbd2_handle handle;
};

/* The blocks a handle needs for the store of an inode (`ext2_inode_store`): its
 * table block, and the superblock's, where the store of a file of 2 GiB sets
 * `large_file`. */
#define EXT2_STORE_ROOM 2

/* A run of a file's blocks, as `ext2_map` gives it. */
struct ext2_run {
    ext2_blk_t phys; /* its first block on the volume, or 0 for a hole */
    uint32_t count;  /* its blocks, which follow each other in the file, and on the
                      * volume but for a hole */
    int state;       /* the EXT2_RUN_ bits */
};
#define EXT2_RUN_HOLE      1 /* no block: reads as zeros */
#define EXT2_RUN_UNWRITTEN 2 /* blocks the file has and nobody wrote: read as zeros */
#define EXT2_RUN_NEW       4 /* taken by this call: what they hold is another's */

/* What `ext2_map` does where the file has no block. */
#define EXT2_MAP_FIND    0 /* say so */
#define EXT2_MAP_TAKE    1 /* take blocks for data the caller writes */
#define EXT2_MAP_RESERVE 2 /* take blocks and leave them unwritten, for fallocate */
#define EXT2_MAP_WRITTEN 3 /* make unwritten blocks written, whose data goes first */

/* The most blocks one `ext2_map` that takes blocks or makes them written
 * changes in the caller's handle, beside the inode's own. With pointers 11:
 *
 *   3  the new pointer blocks of a triple tree, the last with the run's
 *      pointers; with fewer new ones, the block that names the first
 *   6  a bitmap and a descriptor's block for each, all in groups of their own
 *   2  the same for the run, which ends at the edge of its group
 * With extents 22: the five blocks of a tree below the inode and as many new
 * ones, 10 for the bitmaps and descriptors of those, and 2 for the run; and in
 * a directory the new block itself. */
#define EXT2_MAP_ROOM 24

/* The tables of a group, by the byte of its descriptor that names each. */
#define EXT2_BLOCK_BITMAP 0
#define EXT2_INODE_BITMAP 4
#define EXT2_INODE_TABLE  8

/* The counts of a group, by the byte of its descriptor that has the low half of
 * each: its free blocks, free inodes and directories, and with checksums the
 * inodes at the end of its table that nobody has used, whose slots may hold
 * anything (`ext2_gd_count`). */
#define EXT2_GD_FREE_BLOCKS 12
#define EXT2_GD_FREE_INODES 14
#define EXT2_GD_DIRS        16
#define EXT2_GD_UNUSED      28

/* The flags of a group, the 16 bits at byte 18 of its descriptor, which mean
 * something on a volume with checksums: its inode bitmap or its block bitmap
 * was never written, and its inode table was zeroed. */
#define EXT2_GD_FLAGS        18
#define EXT2_GD_INODE_UNINIT 1u
#define EXT2_GD_BLOCK_UNINIT 2u
#define EXT2_GD_INODE_ZEROED 4u

/*
 * The group descriptors of a mount in memory: EXT2_GD_PAGE of them in a page of
 * the heap, since a heap that has run for long has free pages and no long run
 * of them. Of each the first EXT2_GD_BYTES are kept, which have every field
 * there is; one of 32 bytes on the disk has zeros behind it here, so that the
 * high half of each field may be read whatever the size. `state` has the
 * EXT2_GROUP_ bits.
 */
#define EXT2_GD_BYTES 64u
#define EXT2_GD_PAGE  63u
struct ext2_gd_page {
    uint8_t raw[EXT2_GD_PAGE][EXT2_GD_BYTES];
    uint8_t state[EXT2_GD_PAGE];
};
#define EXT2_GROUP_CHECKED    1u /* its block bitmap has been checked (`bitmap_check`) */
#define EXT2_GROUP_BAD_BLOCKS 2u /* its block bitmap is damaged (`bitmap_spoil`) */
#define EXT2_GROUP_BAD_INODES 4u /* its inode bitmap is */

/* The most groups of a volume, 64 TiB of blocks of 4 KiB: their descriptors
 * take 33 MiB and the map of the volume's own blocks 16 at most. */
#define EXT2_GROUPS_MOST (1u << 19)

/* The most pages of that map (`ext2_zone_add`), and the owners in it beside the
 * inodes of the journal and of the orphan file: nobody, for the superblocks,
 * the descriptors, the bitmaps and the inode tables, and the inode that keeps
 * blocks for descriptors to come. */
#define EXT2_ZONE_PAGES 4096u
#define EXT2_ZONE_TABLE 0u
#define EXT2_RESIZE_INO 7u

/* The first inode a file may have on a volume of revision 0. Those below it,
 * the root's among them, are the volume's own, and a superblock of revision 1
 * may name a later one alone, as in Linux's ext4. */
#define EXT2_FIRST_INO 11u

/* A time of an inode: seconds, and nanoseconds where the inode keeps them. */
struct ext2_time {
    int64_t sec;
    uint32_t nsec;
};

/* The times `ext2_stamp` sets. */
#define T_ATIME 1
#define T_MTIME 2
#define T_CTIME 4

/* The states of a node in memory, changed under its `state_lock`, after
 * Linux's I_NEW and I_FREEING. A node is published in its mount's hash
 * N_LOADING before its inode is read, and a second caller that finds it so
 * takes a hold and sleeps on `em->node_wq`; N_LIVE once read or made;
 * N_FAILED when that failed, after which the holds go and the last frees it;
 * N_DYING from the last put of an inode that is then freed or stored. A node
 * without a hold, whatever its state, takes no new one, and a caller that
 * finds it sleeps until it has gone, but for one N_DYING on `em->reap` to be
 * stored, which goes back to N_LIVE (`node_revive`). */
#define N_LOADING 0
#define N_LIVE    1
#define N_DYING   2
#define N_FAILED  3

/* What `ext2_node_take_owed` answers for a node that was N_DYING. */
#define NODE_REVIVED 2

/* The bits of a node's `unstored` word. EXT2_MARKED: a field changed and no
 * store of it has succeeded since. EXT2_STORING: a store is under way, set in
 * place of the mark it took, so that the word is never 0 from the change to
 * the end of a store that succeeded, and a reader that finds it nonzero
 * without the lock waits for the store on the lock (`ext2_node_owes`). */
#define EXT2_MARKED  1
#define EXT2_STORING 2

/* The shared blocks a node lists for its `fsync` (`ext2_node_share`). */
#define EXT2_NODE_SHARED 8

/* The new names a directory keeps note of as not yet on the device
 * (`named_ino`): Nix makes a lock file, then the path beside it, and then
 * removes the lock. */
#define EXT2_NAMED 4

/* The runs of fresh blocks a file's note has room for. A file with more of them
 * is written in many places at once, and they go to the commit with their data.
 */
#define EXT2_FRESH_RUNS 32

/* What a file on ext4 has in memory and not yet on its volume (ext2_fresh.c):
 * the blocks that writes took and that the volume has as unwritten, in order
 * and none beside another, and its size there; and the blocks behind its end
 * that it has for the writes to come. All but the list under the node's lock.
 */
struct ext2_fresh {
    struct ext2_node *node;
    struct ext2_fresh *next, **link; /* the mount's list, under `em->fresh_lock` */
    uint32_t turn;                   /* the flusher's last turn that had the file, under it too */
    uint32_t call;                   /* the last call-back that had it (`ext2_ahead_call`), too */
    uint32_t serial;                 /* another for each note, and after each cut of the file */
    uint64_t size;                   /* the size the volume has, unless the file's is smaller */
    uint32_t count;
    struct ext2_fresh_run {
        uint32_t first, count;
    } run[EXT2_FRESH_RUNS];
    /* The blocks taken ahead, unwritten ones without data: `count` of them from
     * block `first` of the file on, the one behind its last. `phys` is the
     * place of the first on the volume, one behind that of the file's last
     * block, also with none left; 0 when that place is not known. */
    struct ext2_ahead {
        ext2_blk_t phys;
        uint32_t first, count;
    } ahead;
    /* The block behind the last fresh ones noted, and how many came before it
     * one after the other. */
    uint32_t tail, grown;
    int idle; /* the file has not grown into `ahead` since the flusher's last turn */
};

/* Every open holds its node. A non-directory needs no other state. */
struct ext2_handle {
    struct ext2_node *node;
};

/* The word `refs` of a node: its holds in the low bits, and above them four
 * marks, three of them the copies of a field of the node. A put with no lock
 * lowers the count only from a word with no mark (`ext2_put_unless_last`), and
 * a mark changes in an atomic step of the word, so a put that read the word
 * before the change does not lower the count after it. */
#define EXT2_REF_HOLDS    0x0FFFFFFFu
/* A put of the removed file has asked for the record of its mappings, and
 * nobody has opened the file since (`node_put`). */
#define EXT2_REF_ASKED    0x10000000u
#define EXT2_REF_KEPT     0x20000000u /* `kept` is not 0 */
#define EXT2_REF_MADE     0x40000000u /* `name_made` */
#define EXT2_REF_UNLINKED 0x80000000u /* `unlinked` */
#define EXT2_REF_MARKS    (EXT2_REF_ASKED | EXT2_REF_KEPT | EXT2_REF_MADE | EXT2_REF_UNLINKED)

/* An inode in memory, from the heap, on its mount's list and in its hash. */
struct ext2_node {
    struct rcu_head rcu;     /* first, so that the callback's head is the block */
    struct ext2_node *next;  /* the mount's list of nodes in memory */
    struct ext2_node *prev;  /* the node before it on that list, or NULL */
    struct ext2_node *hnext; /* the next node in its bucket of the mount's hash */
    /* The holds, EXT2_REF_HOLDS, of which the last put frees the node, and
     * the marks, EXT2_REF_MARKS, changed atomically (`ext2_node_ref`,
     * `node_mark`). */
    uint32_t refs;
    /* Those of `refs` that entries of the name cache have, and whether one was
     * put there by the call that made or moved a name of this inode since
     * the inode's last close (`ext2_name_held`, `node_closed`). */
    uint32_t names;
    int name_made;
    /* Those of `refs` with which overlays keep the inode while they keep
     * their names of it (`ext2_kept`). */
    uint32_t kept;
    /* Keeps `names`, `kept`, `name_made`, `state`, `load_error` and `ending`,
     * and the step in which `refs` reaches 0 or leaves it, as Linux's
     * `i_lock` keeps `i_state` and the last count. Taken under
     * `em->table_lock` and the name cache's lock. */
    struct spinlock state_lock;
    uint32_t ino;
    uint32_t mode;
    uint32_t uid, gid;
    uint32_t flags; /* i_flags, which the VFS enforces in part */
    uint32_t nlink;
    uint64_t size; /* 64 bits for a regular file, 32 for the rest */
    /* Odd while `size`, `blocks`, or `mode`, `uid` and `gid`, change
     * (`node_seq_begin`). */
    uint32_t seq;
    uint64_t blocks;              /* i_blocks, in 512-byte units */
    uint32_t block[EXT2_NBLOCKS]; /* 12 direct, then single, double and triple indirect */
    struct ext2_time atime, mtime, ctime;
    struct ext2_time crtime; /* i_crtime, kept where `extra_isize` covers it */
    uint32_t extra_isize;    /* i_extra_isize; 0 for a 128-byte inode */
    uint32_t generation;     /* i_generation, new for each inode made */
    ext2_blk_t file_acl;     /* i_file_acl: the extended-attribute block, or 0 */
    /* A fast link, its target in `block`: decided once, when the inode is
     * read or the link made, as Linux sets `i_link` (`readlink_cached`). */
    int fast_target;
    /* The target of any other link once `ext2_readlink` has read it, as Linux
     * keeps it in the page cache, for a walk under RCU: set once, under the
     * node lock, and freed with the node's memory. NULL before. */
    char *link_text;
    uint32_t add_from;     /* a directory's offset of the block where the last entry went */
    uint32_t growth_block; /* a directory's new empty block owed before its next store, or 0 */
    /* A directory's block where its next lookup starts, the one its last
     * lookup found a name in, as Linux keeps `i_dir_start_lookup`
     * (fs/ext2/dir.c:356 and 395): one word, which lookups that share the
     * directory's lock set as they come. */
    uint32_t lookup_from;
    /* The block summaries, and how many there are, stored after them: made by
     * any holder of the directory's lock, replaced by a larger array only by
     * one that holds it alone (`dir_hints`). */
    struct ext2_dir_hint *volatile dir_hints;
    volatile uint32_t dir_hints_count;
    /* A directory's path from the volume's root, from the heap, or NULL, as
     * its last walk to the root found it: true while the mount's `dir_moves`
     * and the check's epoch are what they were then (ext2_dir.c,
     * `path_recall`). Under the node lock. */
    char *path;
    uint64_t path_moves;
    uint32_t path_epoch;
    /* The inode of the directory that a file's last lookup, creation, link
     * or rename named it in, or 0: where `ext2_path` looks first for the
     * file's name, which it checks, before it walks the volume. One word,
     * set and read without a lock. */
    uint32_t parent_hint;
    /* Entry changes, under the directory lock; not stored on disk. */
    uint64_t dir_version;
    /* A directory's last entries added, each the only name of a new inode,
     * all in one cache block since it last went dirty: the inodes, 0 for an
     * empty slot, the block, and the count of marks at which the block last
     * went dirty once the entries were in it (`bcache_dirtied`); a count of
     * 0 is none. While the block keeps that count the device has never had
     * the entries, and the removal of one writes nothing (ext2_dir.c,
     * `ext2_name_unwritten`). Under the directory lock. */
    uint32_t named_ino[EXT2_NAMED];
    uint32_t named_blk;
    uint64_t named_dirtied;
    /* EXT2_MARKED when a field `inode_encode` writes changed in memory and
     * no store of it has succeeded since, and EXT2_STORING while a store
     * runs, under the node lock: the mark is set by the primitive of every
     * change outside the batch and the load (`ext2_node_dirty`), traded for
     * EXT2_STORING by a store as it starts (`ext2_inode_write`), and the word
     * is cleared only by a store that succeeded or the inode's free
     * (`ext2_release_inode`), each change in one assignment, so a reader
     * without the lock that finds it 0 has nothing to wait for. The last
     * put, `sync`, `fsync` and a remount writable store a node whose word is
     * not 0, and every change of a directory's entries stores it first
     * (`ext2_dir_settle`). The batch sets no mark: it holds its nodes and its
     * drain stores them. */
    int unstored;
    /* Set when a store found a field changed in memory without the mark
     * (`ext2_inode_write`), so that what the node holds cannot be trusted,
     * and the node is Linux's bad inode (fs/bad_inode.c): nothing is written
     * through its number, its pointers or its attribute block, nothing they
     * name is freed, every operation on it but getattr is -EIO, and it
     * counts as marked for a sync, the valid bit and a remount's check
     * (`ext2_node_owes`) until it is dropped, at its last put without a store
     * or a free, even when unlinked. No store clears it. */
    int fenced;
    /* No name left; the inode and its blocks go at the last put. Set and
     * cleared with its mark in `refs` (`ext2_node_unlinked_set`). */
    int unlinked;
    /* The directory that a removed one was in, held from the removal until this
     * node leaves memory, as Linux's dentry holds its parent, or NULL: what its
     * `..` finds (`dir_nameless`, `ext2_lookup`). Set once, under the locks of
     * both. */
    struct ext2_node *up;
    int linkable;           /* nameless from O_TMPFILE, and a link may name it */
    int state;              /* N_LOADING, N_LIVE, N_DYING or N_FAILED */
    int load_error;         /* the -errno of a load that failed */
    int ending;             /* its only holder frees its inode (`ext2_node_claim`) */
    struct sleep_lock lock; /* the node lock (`ext2_node_lock`) */
    /* The write lock of a regular file (`vfs_ops.lock_write`), taken before
     * `lock` and held across a whole write, truncation or fallocate; no
     * fault and no reader takes it, so it does not count in `file_locks`. */
    struct sleep_lock write_lock;
    /* The lock of the attributes, Linux's `xattr_sem`: held by a change
     * of `file_acl`, of the block it names or of the attributes inside the
     * inode, inside the node lock and a handle, and by a read of them, which
     * getxattr, listxattr and an ACL's permission check make without the node
     * lock (`ext2_attr_get`). No handle is opened under it. Counts in
     * `file_locks`. */
    struct sleep_lock xattr_lock;
    /* The slot has attributes behind the fields (`ext2_attrs_inside`). Under
     * `xattr_lock` once the inode is loaded. */
    int attrs_inside;
    /* Set by the load of an inode without attributes, for a new one, and
     * under `xattr_lock` by a read that found no access ACL; cleared by every
     * change of the attributes: a permission check reads this one word without
     * the lock and does not look for an ACL while it is set. */
    int acl_absent;
    int queued;                  /* on `em->reap`, which no thread is freeing yet */
    struct ext2_node *reap_next; /* the next node on `em->reap` */
    /* The blocks other files share that were dirtied for this inode since
     * its last `fsync`, `nshared` of them: bitmaps, descriptors, the
     * superblock and the directory blocks that took a name for it
     * (`ext2_name_commit`). `shared_over` once more were, after which its
     * `fsync` writes the whole device. Its table block is not listed, since an
     * `fsync` always writes it. */
    uint32_t shared[EXT2_NODE_SHARED];
    int nshared, shared_over;
    /* Writes under way of blocks taken off the list (`node_blocks_write`),
     * which wake `node_wq` as the last ends. */
    int writing;
    /* Calls under way that write its table block: `fdatasync` writes that
     * block too while one is, since it cleared `dirty_meta` at its start. */
    int table_writing;
    /* Its list went to a write of the whole device that may not have reached
     * it yet (`ext2_device_write_begin`). */
    int unlisted;
    /* Made while a list lost with a node was not yet on the device
     * (`em->shared_lost`, `em->device_lost`), which may have been an earlier
     * node's of this inode: its blocks count as listed while either is set,
     * until a write of the whole device ends with neither (`table_names`). */
    int lost_list;
    /* Set at a last close that leaves the node to the name cache: its blocks
     * count as listed while a list is lost, as those of an inode with no node
     * do, whatever has the node since (`node_list_lost`, `table_names`). */
    int closed;
    /* In the mount's table (`node_insert`), and then its place on
     * `em->listed`, `listed_link` NULL off it (`ext2_node_relist`). */
    int tabled;
    struct ext2_node *listed_next, **listed_link;
    /* Set when a store changes a field of the inode other than its times,
     * and when the node is made, and cleared as an `fsync` writes the
     * table block: `fdatasync` writes that block only while it is set. */
    int dirty_meta;
    /* The changes of the file's bytes and size, one for the load or the
     * making of the node, counted under the node lock after each; and the
     * count that the last `fsync` which succeeded read at its start. While
     * they differ, what the file holds may not be on the medium, and a
     * rename over another file writes all older changes first
     * (`ext2_dir_replace`). `data_closed` is the count at the last close that
     * listed the file for the next removal of a name (`ext2_closed_note`). */
    uint32_t data_changes, data_synced, data_closed;
    /* The mark at which the file got the last of the names `name_only` noted,
     * or 0; and whether its first came while this node was in memory. Under
     * the node lock. */
    uint64_t named_at;
    int made_here;
    /* The transactions that last changed the inode, and that last changed its
     * size or map, on a volume with a journal (`ext2_tx_note`): what `fsync`
     * and `fdatasync` wait for. Under the node lock. */
    uint32_t sync_tid, datasync_tid;
    /* The transaction that made the inode and the cache's count of marks then,
     * while the node that made it is in memory on a volume with a journal, or
     * 0: what an older transaction names under its number, or was dirty
     * before, is of the file that had the number (`ext2_tx_data_drop`). */
    uint32_t made_tid;
    uint64_t made_at;
    struct ext4_extent_cache extent;
    struct ext2_fresh *fresh;       /* what the volume lacks of a file being written, or NULL */
    struct ext2_handle file_handle; /* shared by opens of a non-directory */
};

/* A directory open's cursor and version, under the node's lock. */
struct ext2_dir_handle {
    struct ext2_handle file;
    uint32_t cursor;            /* the last position returned, or ~0u before the first read */
    uint64_t dir_version;       /* the directory version at that position */
    struct ext4_dir_list *list; /* a listing in the order of the hashes, or NULL */
};

/* `ext2_write_bytes`'s ways to write on a strict mount (`ext2_em_strict`):
 * through to the device, with the flush of a write-through disk; through
 * without that flush, which a later flush covers; and, for the superblock's
 * counts and state and an attribute's block and inode, on a strict mount as
 * the first, the state then flushed on any disk (`sb_write`), and on a mount
 * that writes back to the medium before the call returns, after what the block
 * waits for in the cache (`durable_write`). 0, and the first two on any
 * other mount, leave the bytes dirty in the cache for `sync`. On any mount
 * WRITE_FIRST and WRITE_AFTER leave them dirty in the cache's two classes,
 * a `first` block reaching the device before any `after` one (bcache.h):
 * `ext2_punch` clears pointers first and bits after. */
#define WRITE_THROUGH      1
#define WRITE_UNFLUSHED    2
#define WRITE_DURABLE      3
#define WRITE_FIRST        4
#define WRITE_AFTER        5
/* `ext2_write_owned`'s mark of a pointer block at `level` of its file's tree, 1
 * for one that names data, added to one of the ways above; the cache then
 * writes it after the blocks below it (`bcache_dirty_pointer`). */
#define WRITE_LEVEL(level) ((level) << 4)
#define WRITE_WAY          15
/* The kind of the block a write changes, a READ_ kind, added to the above:
 * a write of part of a block the cache lacks reads it first under that
 * kind's rule (`read_failed`), so that a failed read is logged and reported
 * as the read primitive's of that kind is. */
#define WRITE_KIND(kind)   ((kind) << 8)
/* Added to the above for a pointer block of a file that has lost its last name,
 * on a mount that writes back: the block goes to the medium after the removal,
 * which is on the device by then (`bcache_after_names`). */
#define WRITE_AFTER_NAMES  (1 << 12)
/* Added to the above for a file's data in a block that is new to the file, or
 * that it has as unwritten: the disk has other bytes there (`bcache_data`). */
#define WRITE_FRESH        (1 << 13)

/*
 * The file-write batch's limits: the bytes it takes, its data and metadata
 * images, and the inodes it holds. Then its stages, drained in order: the
 * allocation bitmaps and descriptors, the data, the pointer blocks a level
 * at a time from those that name data up (WB_LEAF to WB_LEAF + 2), the
 * superblock's `large_file` flag, and the inode table blocks.
 */
#define EXT2_WB_BYTES       (1024u * 1024u)
/* What a process writes before em_balance asks it to write back. */
#define EXT2_BALANCE_SHARE  (1024u * 1024u)
/* The blocks a write or a drain handles between two offers of the processor
 * (`sched_service_point`): at some 58 us a block, the 15 ms of a whole batch
 * becomes about 1 ms. */
#define EXT2_SERVICE_BLOCKS 16u
#define EXT2_WB_DATA        256
#define EXT2_WB_META        32
#define EXT2_WB_NODES       16
#define WB_ALLOC            0
#define WB_DATA             1
#define WB_LEAF             2
#define WB_FEATURE          5
#define WB_INODE            6

/* The batch's private copy of a cache block it changes: the block, its
 * stage, whether the batch has changed it, the file it is of, and its
 * page. */
struct ext2_image {
    uint32_t block;
    int stage;
    int dirty;
    uint32_t owner; /* the inode a data or pointer block is of, or 0 */
    int fresh;      /* a data block new to its file */
    uint8_t *data;
};

/*
 * The file-write batch a mount keeps across calls: the images of the blocks
 * its writes change, `datas` and `metas` of them in use, and the `count`
 * inodes it holds; the bytes accepted since the last drain; the stage a
 * drain is at, where a failed one resumes; and the first failure's errno,
 * kept for the mount's life.
 */
struct ext2_writeback {
    struct ext2_image data[EXT2_WB_DATA];
    struct ext2_image meta[EXT2_WB_META];
    struct ext2_node *nodes[EXT2_WB_NODES];
    /* One heap page per buffer. A single run of 288 pages is more than a
     * reserve run of the heap can give, so it would have to come from the
     * ordinary region in one piece, and after the cache has moved much data
     * that region may have no such gap although memory is free, which would
     * fail a writable mount with ENOMEM. */
    uint8_t *slot[EXT2_WB_DATA + EXT2_WB_META];
    int datas, metas, count;
    uint32_t bytes;
    uint64_t born;        /* the tick of the first byte since the batch was empty */
    uint32_t inode_dirty; /* bit per `nodes` entry, until its table buffer is stored */
    int stage, error;
    /* Kept by `em->batch` and this spinlock together: `datas`, `metas`,
     * `count`, `nodes` and each image's `block` and `stage`; a holder of
     * either may read them. */
    struct spinlock lock;
};

/* The groups' locks a mount has, which the group numbers hash to by their
 * low bits, as Linux's `bgl_lock_ptr` hashes them to NR_BG_LOCKS; a power
 * of two. */
#define EXT2_GROUP_LOCKS 64

/* The buckets of a mount's hash of its nodes before it has more nodes than
 * that, which the mount's record holds; a power of two. */
#define EXT2_NODE_FIRST 64

/* The inodes a mount keeps note of as freed last (`ext2_freed`). */
#define EXT2_FREED 8

/* The blocks a mount may keep freed with their bits still set
 * (`ext2_late_free`), and the free blocks past the reserved ones below which
 * it keeps none, so that a decision of ENOSPC near the end of the volume
 * meets none kept. */
#define EXT2_LATE      64
#define EXT2_LATE_ROOM (4 * EXT2_LATE)

/* An inode freed with its bit cleared in the cache, and the count of marks
 * at which its bitmap's cache block last went dirty then (`bcache_dirtied`);
 * an `ino` of 0 is no note. While the block keeps that count the cleared
 * bit is not on the device, and an allocation may take the inode back
 * without a write of the bitmap first (ext2_alloc.c, `freed_take`). */
struct ext2_freed {
    uint32_t ino;
    uint64_t dirtied;
};

/* An inode bitmap's cache block that went dirty with a free's cleared bit
 * and has kept that count of marks since (`bcache_dirtied`), and how many
 * of the bits cleared since are still clear: no allocation took the inode
 * back (`freed_take`). A count of 0 leaves the block's bytes what the
 * device holds (ext2_alloc.c, `turn_settle`). A `blk` of 0 is no note. */
struct ext2_turn {
    uint32_t blk;
    uint32_t clears;
    uint64_t dirtied;
};

/* A directory of which the medium may lack a change, on a mount that writes
 * back. Its name: `ino`, made or since renamed in directory `dir` by an entry
 * in the cache block `blk`, in place at the mark `at` (`bcache_marks`), or ~0
 * until it is written, and 0 for a directory with its name on the medium (see
 * `ext2_path_commit`). And the names removed from it that are kept back, all in
 * its cache block `cut`, the last at the mark `cut_at`, 0 for none, with
 * `cutting` set while one is being removed (see `removal_keep`), and
 * `cut_written` the mark up to which they are written, noted when they are
 * written on account of one. */
struct ext2_newdir {
    struct ext2_newdir *next;
    uint32_t ino, dir, blk, cut;
    int cutting;
    uint64_t at, cut_at, cut_written;
};

/* The blocks of one group freed in one transaction, which no allocator gives
 * out before that transaction has committed (`ext2_held_add`). */
struct ext2_held {
    struct ext2_held *next; /* the next in its chain of `em->held` */
    uint32_t group, tid;
    uint32_t count; /* the blocks */
    uint8_t *bits;  /* a bitmap of the group's length, a bit for each of them */
};

/* The chains of `em->held`, which the group numbers hash to by their low bits,
 * a power of two. */
#define EXT2_HELD_CHAINS 64

/* The chains of a mount's new directories, a power of two, and how many it
 * keeps before it looks for the first time for those the medium has. */
#define EXT2_NEWDIR_HASH  256
#define EXT2_CLOSED       8 /* files closed since the last removal, listed */
#define EXT2_NEWDIR_SWEEP 256

/* A mounted volume, from the heap, at `mnt->priv`. */
struct ext2_mount {
    block_device_t *dev;
    struct vfs_mount *mnt;
#ifdef RACH2_LOCKDEP
    int lockdep_depth; /* the device's backing depth, fixed at mount */
#endif
    uint32_t block_size;
    uint32_t block_shift; /* log2 of the block size: the kernel has no 64-bit division */
    /* The bytes of a block of the cache on the volume's device, and their log2:
     * the volume's own block, or 4 KiB with a journal (`cache_fit`). */
    uint32_t cache_bytes;
    uint32_t cache_shift;
    uint64_t file_limit; /* the largest regular file with pointers (`ext2_file_limit`) */
    ext2_blk_t blocks;   /* the superblock's count */
    /* Its inode count, first data block, blocks and inodes per group, inode
     * size and first unreserved inode; the groups. */
    uint32_t inodes, first_data, bpg, ipg, groups, inode_size, first_ino;
    uint32_t desc_size;     /* the bytes of a group descriptor on the disk */
    uint32_t cluster_shift; /* log2 of the blocks a bit of a block bitmap stands for */
    uint32_t reserved_gdt;  /* blocks kept after each descriptor table for a grow */
    uint32_t backup[2];     /* with `sparse_super2`, the groups with a copy, or 0 */
    ext2_blk_t r_blocks;    /* blocks only a privileged caller may take */
    /* The inodes of the journal and of the orphan file, or 0, whose blocks are
     * the volume's own. */
    uint32_t journal_ino, orphan_ino;
    uint32_t compat, incompat, ro_compat;
    uint32_t new_extra; /* the i_extra_isize of an inode made here, 0 on 128-byte inodes */
    uint32_t state;     /* s_state: EXT2_VALID_FS and EXT2_ERROR_FS */
    /* `state` as the superblock was last read or stored: an error bit that this
     * lacks is known in memory alone. And s_lastcheck as it was read, which
     * `e2fsck` changes. */
    uint32_t state_stored, last_check;
    /* Odd while a check may repair the volume or a remount reads it again, and
     * even between: what a node keeps of blocks that were read in another
     * epoch, a directory's summaries and path and a file's run, is not used. */
    volatile unsigned int dir_check_epoch;
    /* What a fault met at run time does, an EXT2_ERRORS_ value: s_errors,
     * or `errors=` of the mount's or a remount's options; 0 only before
     * the constructor reads the superblock. */
    int errors;
    int disk_errors; /* the superblock's default error policy */
    /* The generation the next inode made gets, counted from the mount's
     * second, so a number reused for another file has another generation. */
    uint32_t next_generation;
    /* EXT2_MODE_RO, EXT2_MODE_RW or EXT2_MODE_STOPPED, asked only through
     * the predicates `ext2_admits`, `ext2_allocates`, `ext2_writes` and
     * `ext2_keeps_state`, and changed only by the mount, `ext2_mark_error`,
     * `finish_writes` and `remount_writable`, each under `em->super`, and on a
     * volume with a journal also by its abort, each under `em->count_lock`.
     * Read without a lock, as one word. */
    int mode;
    /* Set while a writable mount or remount checks and opens the volume,
     * before the mode is EXT2_MODE_RW: the only time a mount that is not
     * writable may write (`ext2_writes`). */
    int opening;
    /* The free counts, kept equal to the sums of the descriptors'. */
    uint64_t free_blocks, free_inodes;
    /* The notes of the last EXT2_FREED inodes freed, the oldest overwritten
     * first at `freed_next`, under `count_lock`. */
    struct ext2_freed freed[EXT2_FREED];
    uint32_t freed_next;
    /* The inode bitmaps' blocks that free cleared bits in, one a group
     * that freed last, the oldest overwritten first at `turn_next`, under
     * `count_lock`. */
    struct ext2_turn turns[EXT2_FREED];
    uint32_t turn_next;
    /* The `lates` blocks of small frees not yet made, whose pointers are
     * stored cleared, and the tick of the first, under `count_lock`: their
     * bits are set and the free counts leave them out (`ext2_late_free`). */
    uint32_t late[EXT2_LATE];
    uint32_t lates;
    uint64_t late_born;
    int valid_cleared; /* the superblock's valid bit was cleared by this mount */
    /* Why the volume may only be read, which a remount cannot change, or
     * NULL for a volume read-only because it was asked to be. */
    const char *readonly_why;
    /* The journal of ext3 and ext4, open while the mount is writable, or NULL:
     * with it a change of metadata is made in a handle (`ext2_tx_begin`) and
     * reaches its place after its commit. */
    struct jbd2 *journal;
    struct ext2_log log;
    /* What the parts of ext4 keep of the mount, each in the header of its own
     * file. */
    struct ext2_orphans orphans;
    struct ext2_refused refused;
    struct ext4_csum_seed csum;
    struct ext4_hash_seed hash;
    /* The blocks freed in transactions that have not committed, `held_count`
     * of them, which the free counts include. A free that had no memory for its
     * note sets `held_all`, and no block at all is given out until transaction
     * `held_all_tid` has committed. All under `held_lock`. */
    struct ext2_held *held[EXT2_HELD_CHAINS];
    uint32_t held_count;
    int held_all;
    uint32_t held_all_tid;
    struct spinlock held_lock;
    /* The notes of the files with fresh blocks, the last serial given to one,
     * and the counts of the flusher's turns and of the call-backs of blocks
     * ahead, all under `fresh_lock`, inside which nothing but a node's count is
     * touched. */
    struct ext2_fresh *fresh;
    uint32_t fresh_serial, fresh_turn, fresh_call;
    struct spinlock fresh_lock;
    /* The file-write batch, set up when a mount without a journal becomes
     * writable. */
    struct ext2_writeback *wb;
    ext2_blk_t alloc_hint;    /* the block after the last one given out */
    struct ext2_gd_page **gd; /* the group descriptors, by page (`ext2_gd`) */
    /* The map of the volume's own blocks, sorted, `block` of each run the inode
     * that has them or EXT2_ZONE_TABLE. Nothing changes it once the volume is
     * mounted. */
    struct jbd2_table zones;
    uint64_t overhead;       /* the blocks `statfs` leaves out of the volume's size */
    struct ext2_node *nodes; /* the nodes in memory, from the heap, linked both ways */
    /* Those of them with a list of shared blocks or a mark of one, the only
     * ones a write of the whole device changes (`ext2_device_write_begin`):
     * the name cache keeps some hundred thousand nodes, and a walk of all of
     * them held interrupts off for milliseconds. */
    struct ext2_node *listed;
    /* The same nodes by inode number: `node_buckets` chains, a power of
     * two, in `node_first` until the nodes outnumber them and in a table
     * from the heap after; NULL and 0 before the first node. The name cache
     * holds a node for each name it keeps, thousands of them, and every
     * lookup that reaches the driver asks for its node by number. */
    struct ext2_node **node_hash;
    uint32_t node_buckets;
    uint32_t node_count;
    struct ext2_node *node_first[EXT2_NODE_FIRST];
    /* The locks ext2.Readme.md's Locks section lists: the batch's
     * (`ext2_batch_lock`), the groups', which group `g` takes at
     * `g % EXT2_GROUP_LOCKS` (`ext2_group_lock`), and the superblock's
     * (`ext2_super_lock`). */
    struct sleep_lock batch;
    struct sleep_lock group_locks[EXT2_GROUP_LOCKS];
    struct sleep_lock super;
    /* Keeps `free_blocks`, `free_inodes`, `freed`, `late`, `alloc_hint`,
     * `next_generation`, `state`, `compat` and `ro_compat`
     * (`ext2_count_blocks` and the functions beside it). A 32-bit one of
     * them may be read alone as a single word, which is current at some
     * moment of the read. */
    struct spinlock count_lock;
    /* Keeps `writers`, `closing` and `holding`, which a writer changes or
     * reads on its admission (`em_enter`), and the nodes left for later,
     * `reap`, `reap_count` and each one's `queued` and `reap_next`. */
    struct spinlock admit_lock;
    /* Keeps the nodes in memory, `nodes`, the hash, `node_count` and
     * `nodes_gone`, as Linux's `s_inode_list_lock` and `inode_hash_lock` keep
     * a mount's inodes and the hash of all (fs/inode.c:32-62): a node leaves
     * the table under it before it is freed. A sync's walk of the cache takes
     * it under the cache's locks (`table_names`), so nothing under it calls
     * the cache. A node's `state_lock`, `admit_lock` and `share_lock` are
     * taken inside it. */
    struct spinlock table_lock;
    /* Keeps what an `fsync` reads of the lists of shared blocks: each
     * node's `shared`, `nshared`, `shared_over`, `writing`,
     * `table_writing`, `unlisted`, `lost_list`, `closed`, `dirty_meta`,
     * `tabled` and place on `listed`, and the mount's `listed`,
     * `shared_lost`, `device_lost` and `device_writes`, as
     * Linux keeps an inode's list of metadata buffers under the mapping's
     * `i_private_lock` (fs/buffer.c:475-486). Taken under the cache's walks
     * and its spinlock (`table_names`), so nothing under it calls the
     * cache. */
    struct spinlock share_lock;
    /* Where a caller sleeps for a node that is loading or dying, and a
     * writer for admission while `closing` is set. */
    wait_queue_t node_wq;
    /* Nodes left for `ext2_em_reap`, linked by `reap_next`: dying ones, whose
     * final put it is to end and which count in `writers`, and live ones,
     * which it is to store after their last close and which the closer's hold
     * keeps (`node_leave`). A list needs no hold on the mount: every path to
     * an unmount passes `ext2_sync`, which empties it, and the record
     * outlives it. */
    struct ext2_node *reap;
    uint32_t reap_count; /* the dying nodes on `reap` */
    uint32_t nodes_gone; /* nodes freed, so that a waiter sees one go */
    uint32_t writers;    /* writers and final puts under way */
    int closing;         /* nonzero while a remount keeps new writers out */
    /* Nonzero while the gate's owner holds the final puts back
     * (`ext2_em_hold`): each leaves its node on `reap`, which nobody reaps
     * until `ext2_em_open`. */
    int holding;
    /* A node with shared blocks listed was freed, or had its last close
     * (`node_list_lost`), so the next `fsync` of any file writes the whole
     * device. */
    int shared_lost;
    int device_writes; /* writes of the whole device under way */
    int device_lost;   /* one of them took over `shared_lost` */
    /* The directories whose names the medium may lack, by inode number; a
     * directory not here has its whole path on the medium. `newdir_sweep` is
     * the count at which an added one has those on the medium dropped
     * (`newdirs_sweep`). `linked_at` is a mark at which every `link` so far to
     * a file with a name was in place, and only grows; `removed` counts the
     * removals kept back so far, of which the first `removed_written` are
     * written (`ext2_removals_commit`). All under `newdir_lock`, a spinlock,
     * under which nothing calls the cache or the heap. */
    struct ext2_newdir *newdirs[EXT2_NEWDIR_HASH];
    uint32_t newdir_count, newdir_sweep;
    uint64_t linked_at, removed, removed_written;
    /* The marks of the names a removal waits for (`name_only`, `names_commit`),
     * under `newdir_lock` too: the last given; the last that is on the medium
     * with all before it; and the last of a file whose node left memory before
     * a name of it was known to be there (`ext2_name_lost`). Two names may have
     * one mark, so they are counted too: those given so far; how many of them
     * were when a removal last put all on the medium; and how many when one
     * last did so but for those in the cache block `only_but`. */
    uint64_t only_at, only_sure, only_lost;
    uint64_t only_names, only_clean, only_done, only_but;
    /* The files closed since the last removal of a name with bytes no `fsync`
     * has covered, each with the mark at its close, or an inode number of 0,
     * and the mark of the last there was no place for, or 0
     * (`ext2_closed_note`), under `newdir_lock` too. */
    struct ext2_closed {
        uint32_t ino;
        uint64_t at;
    } closed[EXT2_CLOSED];
    uint64_t closed_over;
    struct spinlock newdir_lock;
    /* The renames of directories begun and ended, under `newdir_lock`: a path
     * a node keeps holds while no such rename has begun or ended since. */
    uint64_t dir_moves;
};

/* ---- bytes off the volume, through the cache ---- */

/* The plans of one piece or allocation that may meet a block the cache
 * lacks and start again; the next reads it under its locks. */
#define PLAN_TRIES 8

/*
 * The kinds of block the read primitive reads (`ext2_read_bytes`,
 * `ext2_block_get`), each with its rules in `read_rules` in ext2_meta.c: what
 * is checked before the read and whether a failed read is reported. QUIET is
 * the check's and the mount's, and a hint's that may not report; DATA a file's
 * data or a directory's entries; SLOT an inode's slot in its table; BITMAP a
 * block or inode bitmap; DESC a block of the group descriptors; SUPER the
 * superblock; MAP a pointer block a lookup or a map walks; RECLAIM one a free
 * walks; ATTR an attribute block read or replaced; and ATTR_FREE one whose
 * reference an inode's free drops.
 */
#define READ_QUIET     0
#define READ_DATA      1
#define READ_SLOT      2
#define READ_BITMAP    3
#define READ_DESC      4
#define READ_SUPER     5
#define READ_MAP       6
#define READ_RECLAIM   7
#define READ_ATTR      8
#define READ_ATTR_FREE 9
#define READ_KINDS     10

/* ---- the writer ---- */

/*
 * The order of writes, from ext2.Readme.md, in which a strict mount writes to
 * the device (`ext2_em_strict`) and which any other mount leaves to the
 * cache: an inode is freed by writing it zeroed with its deletion time
 * before its bitmap bit clears, and allocated by setting its bit before it
 * is written and named; a block is allocated in its bitmap before a pointer
 * names it, a pointer block is written before the pointer to it, and
 * `i_blocks` goes with the pointers and `i_size` last; an entry is removed
 * before the link count drops; a truncation shrinks the size first, then
 * clears pointers from the end, then frees blocks; a directory grows by a
 * zeroed block chained before the size covers it. A free of a file's blocks
 * is one batch whose order the cache keeps (`ext2_punch`), and a file's writes
 * go through the file-write batch, whose stages keep the same order
 * (`ext2_writeback_drain`).
 */

/* Store `v` at `p`, little-endian. The value is taken once: a count read
 * from the bytes being written, as `ext2_le16(gd + 12) - 1`, would otherwise be
 * read again after its low byte changed. */
#define LE16_PUT(p, v)                           \
    do {                                         \
        uint32_t put_ = (v);                     \
        (p)[0] = (uint8_t)(put_ & 0xFFu);        \
        (p)[1] = (uint8_t)((put_ >> 8) & 0xFFu); \
    } while (0)
#define LE32_PUT(p, v)                            \
    do {                                          \
        uint32_t put_ = (v);                      \
        (p)[0] = (uint8_t)(put_ & 0xFFu);         \
        (p)[1] = (uint8_t)((put_ >> 8) & 0xFFu);  \
        (p)[2] = (uint8_t)((put_ >> 16) & 0xFFu); \
        (p)[3] = (uint8_t)((put_ >> 24) & 0xFFu); \
    } while (0)

/*
 * One `ext2_punch`'s blocks, on its caller's stack: the `count` blocks whose
 * pointers are cleared and whose bits are not, of the `cap` that `blocks`
 * holds. Each punch has its own, so that two of them, of two files and
 * interleaved at their disk waits, share nothing but the cache's order.
 */
struct punch_list {
    uint32_t *blocks;
    int count, cap;
};

/* A file the check counts names for, one with more than one link or a live
 * inode the walk from the root did not reach: its inode, its link count, the
 * names found for it, and, for such an orphan, the flags below and the `..`
 * of an orphan directory, which a directory that names it must be, the byte
 * on the device of that entry's inode number (`up_at`), and its
 * subdirectories, against which its count is judged once every orphan tree
 * is walked. */
struct ext2_link {
    struct ext2_link *next;
    uint64_t up_at;
    uint32_t ino;
    uint32_t expect, found;
    uint32_t parent;
    uint32_t subdirs; /* an orphan directory's, found when walked as no entry's */
    uint8_t orphan;   /* an orphan no entry of a live directory has named yet */
    uint8_t dir;      /* the orphan is a directory, its entries walked apart */
    uint8_t bit;      /* the inode bitmap calls it free, so the check sets its bit */
    uint8_t empty;    /* the orphan directory, walked as no entry's, has only . and .. */
    uint8_t kept;     /* and a kept orphan directory's .. names it, so its count stays */
    uint8_t holes;    /* the orphan directory, walked as no entry's, has a hole */
};

/* Set field `f` of node `n` to `v` and mark the node (`ext2_node_dirty`) in
 * the same step: the primitive for a field of the inode that has no setter of
 * its own. The caller holds `n`'s lock or has the node alone. */
#define EXT2_NODE_SET(n, f, v) \
    do {                       \
        ext2_node_dirty(n);    \
        (n)->f = (v);          \
    } while (0)

/* One entry read at a byte position of a directory. */
struct ext2_scan {
    uint32_t ino;
    uint32_t rec_len;
    uint32_t name_len;
    uint32_t type;
    char name[EXT2_NAME_MAX + 1];
    int unread; /* the scan failed at a read of the directory's block */
};

/* How a scan may have a block's bytes at hand, bits of a window's `how`. */
#define WINDOW_SHARE 1 /* in the cache, shared: the scan's caller never sleeps */
#define WINDOW_COPY  2 /* in a copy of the block, from the heap */

/* One block of a directory, for a scan that reads its entries: the block is
 * looked up once and not twice for each entry. */
struct ext2_window {
    const uint8_t *data; /* the block's bytes, or NULL for a scan that reads each
                          * entry through the cache */
    int64_t index;       /* its block of the directory, or -1 for none */
    struct bbuf *shared; /* the buffer `data` is in, or NULL for the copy */
    uint8_t *copy;       /* a page for copies, or NULL */
    int how;             /* the WINDOW_ bits */
    int unread;          /* the last scan failed at a read of the directory's block */
};

/* Where a new entry goes in a directory, as `ext2_dir_find_room` found it. */
struct ext2_room {
    uint32_t need;          /* the length of the new entry's record */
    int found;              /* 0 when no entry has room and the directory grows */
    uint32_t at;            /* the byte offset of the entry with the room */
    struct ext2_scan entry; /* that entry */
};

/* How `ext2_dir_commit` keeps a change of a directory's entries in order. */
#define DIR_BACK  0 /* written back, with no order: nothing after it waits */
#define DIR_ORDER 1 /* the operation's later changes reach the device after it */
#define DIR_NOW   2 /* on the device before the call returns */
/* A rename's new name in the old one's directory: kept as DIR_BACK, with the
 * directory's notes left as they are (`name_note`), so that the removal of
 * the old name can still be proven unwritten (`rename_file`). */
#define DIR_MOVE  3

/*
 * One load and one store for each kind of metadata block (`ext2_meta_get`,
 * `ext2_meta_put`), so that a block a stranger's disk gives is checked at one
 * place before anyone reads it, its checksum is made at one place, and the
 * journal is asked at one place. The checks and the checksums are the rows of
 * `meta_rules` in ext2_meta.c, each a function of the file that owns the kind.
 */
#define META_SUPER        0 /* the superblock's block; its bytes are at 1024 of the volume */
#define META_DESC         1 /* a block of group descriptors */
#define META_BLOCK_BITMAP 2
#define META_INODE_BITMAP 3
#define META_INODE        4 /* a block of an inode table */
#define META_DIR          5 /* a directory's block, of entries or of its index */
#define META_ATTR         6
#define META_POINTERS     7  /* an indirect block */
#define META_EXTENT       8  /* a block of an extent tree */
#define META_ORPHAN       9  /* a block of the orphan file */
#define META_LINK         10 /* the target of a long symbolic link */
#define META_KINDS        11

/* What the caller of `ext2_meta_get` does with the block. */
#define META_READ   0 /* reads it */
#define META_CHANGE 1 /* changes it, in its handle */
#define META_NEW    2 /* fills it: just taken in its handle, given as zeros */

/* One block of metadata held in the cache, from `ext2_meta_get` to
 * `ext2_meta_put`. */
struct ext2_meta {
    struct ext2_mount *em;
    int kind;            /* META_ */
    int use;             /* META_READ, META_CHANGE or META_NEW */
    uint32_t ino;        /* the inode it belongs to, or its group for a bitmap, or 0 */
    uint32_t generation; /* that inode's, from `ext2_meta_get_node`, or 0 */
    ext2_blk_t blk;      /* its number */
    uint8_t *data;       /* its bytes, `em->block_size` of them */
    struct bbuf *b;      /* the buffer they are in */
    uint32_t at;         /* and where there */
};

/* A shutdown's wait on the mount `em`, which ends at the tick `deadline`
   whatever else holds. */
struct em_deadline {
    struct ext2_mount *em;
    uint64_t deadline;
};

/* ext2.c */
#ifdef RACH2_LOCKDEP
void ext2_lock_layer(struct sleep_lock *lock, int depth, const struct lockdep_key *keys);
#endif
void ext2_em_locks_init(struct ext2_mount *em);
int ext2_file_locks_held(void);
uint32_t ext2_le16(const uint8_t *p);
uint32_t ext2_le32(const uint8_t *p);
struct ext2_mount *ext2_em_of(struct vfs_mount *mnt);
void ext2_node_lock(struct ext2_node *n);
void ext2_node_unlock(struct ext2_node *n);
void ext2_node_lock_shared(struct ext2_node *n);
void ext2_node_unlock_shared(struct ext2_node *n);
void ext2_assert_node_locked(const struct ext2_node *n);
void ext2_batch_lock(struct ext2_mount *em);
int ext2_batch_lock_killable(struct ext2_mount *em);
void ext2_batch_unlock(struct ext2_mount *em);
void ext2_assert_batch_locked(struct ext2_mount *em);
void ext2_group_lock(struct ext2_mount *em, uint32_t g);
void ext2_group_unlock(struct ext2_mount *em, uint32_t g);
int ext2_group_held(struct ext2_mount *em, uint32_t g);
void ext2_assert_group_locked(struct ext2_mount *em, uint32_t g);
void ext2_super_lock(struct ext2_mount *em);
void ext2_super_unlock(struct ext2_mount *em);

/* ext2_super.c */
int ext2_statfs(struct vfs_mount *mnt, struct vfs_statfs *st);
int ext2_prepare_unmount(struct vfs_mount *mnt);
void ext2_abort_unmount(struct vfs_mount *mnt);
int ext2_remount(struct vfs_mount *mnt, uint32_t flags, const char *options);
int ext2_shutdown(struct vfs_mount *mnt, uint64_t deadline);
void ext2_unmount(struct vfs_mount *mnt);
int ext2_sb_note(struct ext2_mount *em);
int ext2_super_get(struct ext2_mount *em, int use, struct ext2_meta *m, uint8_t **sb);
uint64_t ext2_file_limit(uint32_t block_shift, int huge);
void ext2_count_blocks(struct ext2_mount *em, int delta, ext2_blk_t hint);
void ext2_count_inodes(struct ext2_mount *em, int delta);
uint64_t ext2_free_blocks(struct ext2_mount *em);
uint64_t ext2_free_inodes(struct ext2_mount *em);
ext2_blk_t ext2_alloc_hint(struct ext2_mount *em);
uint32_t ext2_generation_next(struct ext2_mount *em);
uint32_t ext2_state_change(struct ext2_mount *em, uint32_t set, uint32_t clear);
uint32_t ext2_feature_add(struct ext2_mount *em, uint32_t *word, uint32_t bits);
uint32_t ext2_feature_drop(struct ext2_mount *em, uint32_t *word, uint32_t bits);
int ext2_em_strict(const struct ext2_mount *em);
int ext2_em_sync(struct ext2_mount *em);
int ext2_failed(const struct ext2_mount *em);
int ext2_admits(const struct ext2_mount *em);
int ext2_allocates(const struct ext2_mount *em);
int ext2_writes(const struct ext2_mount *em);
int ext2_keeps_state(const struct ext2_mount *em);
int ext2_assert_writable(struct vfs_mount *mnt, struct ext2_mount *em);
void ext2_mark_error(struct ext2_mount *em);
int ext2_sb_store(struct ext2_mount *em);
int ext2_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options);

/* ext2_inode.c */
void ext2_node_drop(struct ext2_mount *em, struct ext2_node *n);
void ext2_nodes_free(struct ext2_mount *em);
void ext2_hold(struct vfs_mount *mnt, void *node);
void ext2_em_reap(struct ext2_mount *em);
int ext2_put_unless_last(struct vfs_mount *mnt, void *node);
int ext2_hold_unless_gone(struct vfs_mount *mnt, void *node);
void ext2_walk_attrs(void *node, struct vfs_stat *st);
int ext2_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st);
uint32_t ext2_now_seconds(void);
uint32_t ext2_table_lock(struct ext2_mount *em);
void ext2_table_unlock(struct ext2_mount *em, uint32_t flags);
struct ext2_node *ext2_node_find(struct ext2_mount *em, uint32_t ino);
int ext2_node_there(struct ext2_mount *em, uint32_t ino);
uint32_t ext2_node_ref(struct ext2_node *n, int delta);
void ext2_node_opened(struct ext2_node *n);
void ext2_node_unlinked_set(struct ext2_node *n, int on);
int ext2_node_hold_live(struct ext2_node *n);
int ext2_node_take_owed(struct ext2_mount *em, struct ext2_node *n);
int ext2_node_claim(struct ext2_node *n);
void ext2_node_size_set(struct ext2_node *n, uint64_t size);
void ext2_node_size_batch(struct ext2_node *n, uint64_t size);
void ext2_node_rights_set(struct ext2_node *n, int what, const struct vfs_stat *st);
struct ext2_node *ext2_node_make(struct ext2_mount *em);
int ext2_node_publish(struct ext2_mount *em, struct ext2_node *n, uint32_t ino);
void ext2_node_unhold(struct ext2_mount *em, struct ext2_node *n);
void ext2_node_settle(struct ext2_mount *em, struct ext2_node *n, int rc);
int ext2_extra_has(const struct ext2_node *n, uint32_t end);
int ext2_fast_link(const struct ext2_mount *em, const struct ext2_node *n);
int ext2_inode_load(struct ext2_mount *em, uint32_t ino, struct ext2_node *n);
int ext2_inode_check_load(struct ext2_mount *em, uint32_t ino, struct ext2_node *n);
int ext2_nodes_same(struct ext2_mount *em);
int ext2_stale(struct ext2_mount *em, uint32_t ino);
struct ext2_node *ext2_node_for(struct ext2_mount *em, uint32_t ino, int *rc);
struct ext2_node *ext2_node_try(struct ext2_mount *em, uint32_t ino, int *rc);
int ext2_by_number(struct vfs_mount *mnt, uint64_t ino, uint32_t gen, void **node, void **dir,
                   char *leaf);
void ext2_put(struct vfs_mount *mnt, void *node);
void ext2_node_relist(struct ext2_mount *em, struct ext2_node *n);
struct ext2_time ext2_time_fit(const struct ext2_node *n, uint32_t extra_end, int64_t sec,
                               int64_t nsec);
void ext2_node_dirty(struct ext2_node *n);
void ext2_node_blocks_batch(struct ext2_node *n, uint64_t sectors);
void ext2_node_blocks_set(struct ext2_node *n, uint64_t sectors);
void ext2_node_blocks_add(struct ext2_node *n, uint32_t sectors);
void ext2_node_blocks_sub(struct ext2_node *n, uint32_t sectors);
uint32_t ext2_node_blocks_room(const struct ext2_mount *em, const struct ext2_node *n);
void ext2_node_slot_set(struct ext2_node *n, uint32_t *slot, uint64_t slot_at, uint32_t b);
void ext2_node_nlink_set(struct ext2_node *n, uint32_t nlink);
void ext2_stamp(struct ext2_node *n, int which);
void ext2_stamp_batch(struct ext2_node *n, int which);
uint64_t ext2_inode_offset(const struct ext2_mount *em, uint32_t ino);
int ext2_slot_at(struct ext2_mount *em, int kind, uint32_t ino, uint64_t *at);
int ext2_slot_clear(struct ext2_mount *em, uint32_t ino, uint32_t dtime, int how);
void ext2_node_meta_dirty(struct ext2_mount *em, struct ext2_node *n);
int ext2_inode_encode(struct ext2_mount *em, struct ext2_node *n, uint8_t *raw, uint32_t len);
int ext2_inode_write(struct ext2_mount *em, struct ext2_node *n, int fresh, int how);
int ext2_inode_store(struct ext2_mount *em, struct ext2_node *n);
int ext2_large_ready(struct ext2_mount *em, const struct ext2_node *n, uint64_t size);
int ext2_inode_ready(struct ext2_mount *em, const struct ext2_node *n, uint64_t size);
int ext2_inode_times_later(struct ext2_mount *em, struct ext2_node *d);
void ext2_block_fetch(struct ext2_mount *em, uint64_t at);
int ext2_release_inode(struct ext2_mount *em, struct ext2_node *n);

/* ext2_tx.c: handles on the journal; without one each does nothing */
int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *tx, uint32_t blocks, uint32_t revokes);
int ext2_tx_holds(struct ext2_mount *em, uint32_t blocks, uint32_t revokes);
int ext2_tx_more(struct ext2_mount *em, uint32_t blocks, uint32_t revokes);
int ext2_tx_room(struct ext2_mount *em, uint32_t blocks, uint32_t revokes);
void ext2_tx_end(struct ext2_tx *tx);
int ext2_tx_access(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len, int fresh);
int ext2_tx_dirty(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len);
int ext2_tx_forget(struct ext2_mount *em, ext2_blk_t blk);
int ext2_tx_untake(struct ext2_mount *em, ext2_blk_t blk);
int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len);
void ext2_tx_data_drop(struct ext2_mount *em, const struct ext2_node *n);
void ext2_tx_data_cut(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t blk,
                      uint32_t count);
void ext2_tx_note(struct ext2_mount *em, struct ext2_node *n, int data);
uint32_t ext2_tx_tid(const struct ext2_mount *em);
int ext2_tx_wait(struct ext2_mount *em, uint32_t tid);

/* ext2_orphan.c */
int ext2_orphan_add(struct ext2_mount *em, struct ext2_node *n);
int ext2_orphan_del(struct ext2_mount *em, struct ext2_node *n);

/* ext2_meta.c */
int ext2_meta_sound(const struct ext2_mount *em, const struct bbuf *b, uint32_t at, int kind,
                    uint32_t ino);
int ext2_meta_get(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t blk, int use,
                  struct ext2_meta *m);
int ext2_meta_get_node(struct ext2_mount *em, int kind, const struct ext2_node *n, ext2_blk_t blk,
                       int use, struct ext2_meta *m);
int ext2_meta_put(struct ext2_meta *m, int changed);
int ext2_device_lost(const struct ext2_mount *em);
int ext2_memory_wait(const struct ext2_mount *em);
int ext2_mount_again(const struct ext2_mount *em, int rc);
struct ext2_mount *ext2_mount_record(block_device_t *dev);
void *ext2_mount_zalloc(const struct ext2_mount *em, uint32_t size);
void ext2_plan_begin(struct ext2_mount *em, int tries);
uint64_t ext2_plan_end(struct ext2_mount *em);
int ext2_zone_check(struct ext2_mount *em, uint32_t ino, const char *what, ext2_blk_t b);
struct bbuf *ext2_block_get(struct ext2_mount *em, int kind, uint32_t ino, ext2_blk_t b, int *rc);
struct bbuf *ext2_block_share(struct ext2_mount *em, int kind, ext2_blk_t b, const uint8_t **data);
/**
 * Cache block `blk` of the volume, held, as `bcache_get` gives it, or as
 * `bcache_get_blank` with `blank` set, waiting while the cache has no buffer
 * to give, as Linux's `__getblk_slow` waits for memory: reclaim and the
 * holders of the cache's buffers are given a turn (`ext2_memory_wait`) and the
 * get is made again, the caller's locks and buffers kept. NULL with `*rc` -EIO
 * for a failed read, a block outside the device, or a refusal once the device
 * has failed or gone, which no wait ends; or -ENOMEM with interrupts off, where
 * no wait may be made. A refusal is never a fault of the volume: the callers
 * report only -EIO.
 */
struct bbuf *ext2_cache_get(struct ext2_mount *em, uint64_t blk, int blank, int *rc);
int ext2_plan_has(struct ext2_mount *em, uint64_t blk);
void ext2_volume_fetch(struct ext2_mount *em, uint64_t blk);
int ext2_read_bytes(struct ext2_mount *em, int kind, uint32_t ino, uint64_t off, void *dst,
                    uint32_t len);
int ext2_read_reclaim(struct ext2_mount *em, int kind, uint32_t ino, uint64_t off, void *dst,
                      uint32_t len);
/** The descriptor of group `g` in memory, EXT2_GD_BYTES of it. */
uint8_t *ext2_gd(const struct ext2_mount *em, uint32_t g);
/** The EXT2_GROUP_ bits of group `g`, which its lock keeps. */
uint8_t *ext2_gd_state(const struct ext2_mount *em, uint32_t g);
/** The first block of the table of group `g` that `which` names,
 * EXT2_BLOCK_BITMAP, EXT2_INODE_BITMAP or EXT2_INODE_TABLE. */
ext2_blk_t ext2_gd_place(const struct ext2_mount *em, uint32_t g, int which);
/** The count `which` of the descriptor `gd` in memory, an EXT2_GD_ offset, and
 * its store. */
uint32_t ext2_gd_count(const uint8_t *gd, int which);
void ext2_gd_count_set(uint8_t *gd, int which, uint32_t count);
/** The byte of the volume where the first copy of group `g`'s descriptor is. */
uint32_t ext2_gd_bytes(const struct ext2_mount *em);
uint64_t ext2_gd_at(const struct ext2_mount *em, uint32_t g);
/** Take memory for the descriptors of `em->groups` groups, zeroed, or give it
 * back. 0 or -ENOMEM, with nothing taken. */
int ext2_gds_make(struct ext2_mount *em);
void ext2_gds_free(struct ext2_mount *em);
/** The group of block `blk`, which is in the volume, with the block's bit there
 * in `*bit`; and the first block of group `g`. */
uint32_t ext2_group_of(const struct ext2_mount *em, ext2_blk_t blk, uint32_t *bit);
ext2_blk_t ext2_group_first(const struct ext2_mount *em, uint32_t g);
uint32_t ext2_group_blocks(const struct ext2_mount *em, uint32_t g);
int ext2_has_super(const struct ext2_mount *em, uint32_t g);
uint32_t ext2_gd_blocks(const struct ext2_mount *em);
uint32_t ext2_inode_table_blocks(const struct ext2_mount *em);
int ext2_zone_add(const struct ext2_mount *em, struct jbd2_table *t, ext2_blk_t first,
                  uint32_t count, uint32_t ino);
int ext2_zones_settle(struct jbd2_table *t);
int ext2_run_ok(const struct ext2_mount *em, uint32_t ino, ext2_blk_t blk, uint32_t count);
int ext2_data_run_ok(const struct ext2_mount *em, ext2_blk_t blk, uint32_t count);
int ext2_data_block_ok(const struct ext2_mount *em, ext2_blk_t b);
int ext2_write_owned(struct ext2_mount *em, uint32_t owner, uint64_t off, const void *src,
                     uint32_t len, int sync);
int ext2_write_bytes(struct ext2_mount *em, uint64_t off, const void *src, uint32_t len, int sync);
int ext2_write_headed(struct ext2_mount *em, uint64_t off, const void *head, uint32_t len,
                      int sync);
void ext2_data_mark(const struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len,
                    uint32_t owner, int fresh);
int ext2_write_unnamed(struct ext2_mount *em, uint64_t off, const void *src, uint32_t len,
                       uint64_t dirtied);

/* ext2_map.c */
int ext2_map_find(struct ext2_mount *em, const struct ext2_node *n, uint32_t index, uint32_t most,
                  struct ext2_run *run);
int ext2_map(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t most, int how,
             struct ext2_run *run);
int ext2_unmap(struct ext2_mount *em, struct ext2_node *n, uint32_t from, uint32_t to);
int ext2_block_at(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                  ext2_blk_t *out);
uint32_t ext2_pointer_levels(const struct ext2_mount *em, uint32_t index);
int ext2_punch(struct ext2_mount *em, struct ext2_node *n, uint32_t keep);
int ext2_blocks_lose(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t count);
int ext2_map_alloc(struct ext2_mount *em, struct ext2_node *n, uint32_t index, uint32_t *out,
                   int *fresh);
int ext2_bytes_zero(struct ext2_mount *em, struct ext2_node *n, uint64_t at, uint32_t len);
int ext2_tail_clear(struct ext2_mount *em, struct ext2_node *n);
int ext2_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                   uint64_t len);

/* ext2_sync.c */
int ext2_node_behind(const struct ext2_node *n);
int ext2_node_owes(const struct ext2_node *n);
int ext2_nodes_settle(struct ext2_mount *em, int owner);
int ext2_sync_volume(struct vfs_mount *mnt, int *settle, int owner);
int ext2_sync_by(struct vfs_mount *mnt, int owner);
int ext2_sync(struct vfs_mount *mnt);
int ext2_writeback_old(struct vfs_mount *mnt, uint64_t before);
void ext2_device_write_begin(struct ext2_mount *em);
void ext2_device_write_end(struct ext2_mount *em);
int ext2_em_write_out(struct vfs_mount *mnt);
void ext2_em_balance(struct ext2_mount *em);
void ext2_node_share(struct ext2_mount *em, struct ext2_node *n, uint32_t block);
void ext2_node_share_group(struct ext2_mount *em, struct ext2_node *n, uint32_t g, uint32_t bitmap);
int ext2_node_write_marked(struct ext2_mount *em, struct ext2_node *n);
int ext2_fsync(struct vfs_mount *mnt, void *handle);
int ext2_fdatasync(struct vfs_mount *mnt, void *handle);
int ext2_write_data(struct vfs_mount *mnt, struct ext2_node *n);
int ext2_commit_data(void *arg, uint64_t file, uint64_t first, uint64_t last, uint64_t upto);
int ext2_commit_all(struct ext2_mount *em);
int ext2_node_commit(struct ext2_mount *em, struct ext2_node *n, int data_only);
int ext2_node_commit_strict(struct ext2_mount *em, struct ext2_node *n);
int ext2_data_place(struct ext2_mount *em, struct ext2_node *n);

/* ext2_fresh.c */
int ext2_fresh_ready(struct ext2_mount *em, struct ext2_node *n, uint64_t at, uint32_t len);
void ext2_fresh_drop(struct ext2_mount *em, struct ext2_node *n);
void ext2_fresh_see(const struct ext2_node *n, uint32_t index, struct ext2_run *run);
void ext2_fresh_add(struct ext2_node *n, uint32_t index, uint32_t count);
void ext2_fresh_cut(struct ext2_mount *em, struct ext2_node *n, uint32_t from);
int ext2_fresh_end(struct ext2_mount *em, struct ext2_node *n);
int ext2_fresh_place(struct ext2_mount *em, struct ext2_node *n);
uint32_t ext2_ahead_most(struct ext2_mount *em, const struct ext2_node *n, uint32_t index,
                         uint32_t need);
void ext2_ahead_keep(struct ext2_node *n, uint32_t index, ext2_blk_t phys, uint32_t count);
uint32_t ext2_ahead_reach(const struct ext2_mount *em, const struct ext2_node *n, uint64_t at,
                          uint32_t len);
void ext2_ahead_use(struct ext2_node *n, uint32_t count);
int ext2_ahead_back(struct ext2_mount *em, struct ext2_node *n);
int ext2_ahead_call(struct ext2_mount *em);
void ext2_fresh_close(struct ext2_mount *em, struct ext2_node *n);
void ext2_fresh_write(struct ext2_mount *em, struct ext2_node *n);
void ext2_fresh_turn(struct ext2_mount *em);

/* ext2_seek.c */
int ext2_seek_extent(struct vfs_mount *mnt, void *handle, int hole, uint64_t from, uint64_t *at);

/* ext2_admit.c */
int ext2_em_admit(struct ext2_mount *em);
void ext2_em_enter_node(struct ext2_mount *em, struct ext2_node *n);
void ext2_em_leave(struct ext2_mount *em);
void ext2_em_hold(struct ext2_mount *em);
int ext2_em_unheld(void *arg);
void ext2_em_close(struct ext2_mount *em);
void ext2_em_wait_until(struct em_deadline *d, wq_cond_fn cond);
int ext2_em_close_until(struct ext2_mount *em, uint64_t deadline);
void ext2_em_open(struct ext2_mount *em);
void ext2_em_finish_node(struct ext2_mount *em, struct ext2_node *n);
int ext2_space_again(struct ext2_mount *em, int rc, int *tries);

/*
 * ext2_dir.c. A name's entry is found (`ext2_dir_find`, `ext2_dir_find_room`),
 * put in (`ext2_dir_add`), taken out (`ext2_dir_remove_at` in ext2_order.c) and
 * listed (`ext2_readdir`) by these alone, whether the directory has an index
 * or not: a place in it, `at`, is a byte of the directory in both, and a
 * position of a listing is whatever `ext2_readdir` gave. A scan reads by bytes
 * (`ext2_dir_scan`), so one that goes on after a change can miss a name that
 * a split moved.
 */
void ext2_dir_changed(struct ext2_node *d);
void ext2_window_open(struct ext2_window *w, int how);
void ext2_window_close(struct ext2_window *w);
int ext2_dir_scan_in(struct ext2_mount *em, const struct ext2_node *d, struct ext2_window *w,
                     uint32_t *cursor, struct ext2_scan *sc, uint32_t wanted);
int ext2_dir_scan(struct ext2_mount *em, const struct ext2_node *d, uint32_t *cursor,
                  struct ext2_scan *sc);
int ext2_dir_realign(struct ext2_mount *em, struct ext2_node *d, uint32_t *cursor, int *unread);
int ext2_dir_damaged(struct ext2_mount *em, uint32_t ino, const char *why);
int ext2_names_equal(const char *a, const char *b);
uint32_t ext2_dirent_room(const struct ext2_scan *sc);
void ext2_dir_hint_removed(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t room);
int ext2_dir_find(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *at,
                  uint32_t *prev_at, struct ext2_scan *sc);
int ext2_dir_find_from(struct ext2_mount *em, struct ext2_node *d, const char *name, uint32_t *at,
                       uint32_t *prev_at, struct ext2_scan *sc);
int ext2_dir_find_room(struct ext2_mount *em, struct ext2_node *d, const char *name,
                       uint32_t name_len, struct ext2_room *room);
int ext2_dir_block_at(struct ext2_mount *em, const struct ext2_node *d, uint32_t at, uint64_t *off);
int ext2_shared_block_new(struct ext2_mount *em, uint64_t off, const void *head, uint32_t len,
                          int how);
void ext2_dir_blank(const struct ext2_mount *em, uint8_t head[8]);
void ext2_dir_block_note(struct ext2_mount *em, uint64_t off);
int ext2_dir_settle(struct ext2_mount *em, struct ext2_node *d);
int ext2_name_settle(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n);
int ext2_dir_add(struct ext2_mount *em, struct ext2_node *d, const char *name, struct ext2_node *n,
                 int how, const struct ext2_room *room);
int ext2_dir_remove_new(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                        const struct ext2_scan *sc, struct ext2_node *gone);
int ext2_dir_is_empty(struct ext2_mount *em, const struct ext2_node *d, int *empty);

/* Where the `..` entry of a directory is, once `ext2_dir_set_dotdot` found it:
 * the byte of the directory and that of the volume, 0 before. */
struct ext2_dots {
    uint32_t at;
    uint64_t off;
};
int ext2_dir_set_dotdot(struct ext2_mount *em, struct ext2_node *d, uint32_t parent,
                        struct ext2_dots *dots);
int ext2_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node);
int ext2_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent);
int ext2_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                 void *arg);
uint32_t ext2_ftype_of(uint32_t mode);

/* ext2_names.c */
int ext2_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);
int ext2_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);
int ext2_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node);
int ext2_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node);
int ext2_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node);
void ext2_child_give(struct ext2_mount *em, struct ext2_node *c);
int ext2_unlink(struct vfs_mount *mnt, void *dir, const char *name, struct ext2_node **held);
int ext2_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode);
int ext2_rmdir(struct vfs_mount *mnt, void *dir, const char *name, struct ext2_node **held);
int ext2_link(struct vfs_mount *mnt, void *dir, const char *name, void *node);
int ext2_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target);
int ext2_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                const char *newname);
int ext2_rename_place(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname, uint32_t flags);
int ext2_rename_flags(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname, uint32_t flags);

/* ext2_path.c */
void ext2_dir_moved(struct ext2_mount *em);
int ext2_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap);

/* ext2_order.c */
void ext2_newdir_drop(struct ext2_mount *em, uint32_t ino);
void ext2_newdir_named(struct ext2_mount *em, uint32_t ino, uint32_t dir, uint64_t blk);
void ext2_newdirs_free(struct ext2_mount *em);
int ext2_removals_commit(struct ext2_mount *em);
void ext2_name_lost(struct ext2_mount *em, const struct ext2_node *n);
void ext2_closed_note(struct ext2_mount *em, struct ext2_node *n);
int ext2_dir_commit(struct ext2_mount *em, uint64_t off, uint32_t len, int how);
int ext2_newdir_add(struct ext2_mount *em, uint32_t ino, uint64_t at);
int ext2_removal_settle(struct ext2_mount *em, uint32_t ino);
int ext2_removal_order(struct ext2_mount *em, const struct ext2_node *d, uint64_t off);
int ext2_path_commit(struct ext2_mount *em, const struct ext2_node *d);
void ext2_link_mark(struct ext2_mount *em);
int ext2_links_commit(struct ext2_mount *em, const struct ext2_node *n);
int ext2_name_unwritten(struct ext2_mount *em, struct ext2_node *d, const struct ext2_node *gone,
                        uint64_t off);
int ext2_name_noted(struct ext2_mount *em, const struct ext2_node *d, const struct ext2_node *n);
int ext2_free_follows(const struct ext2_mount *em, const struct ext2_node *n);
int ext2_name_commit(struct ext2_mount *em, struct ext2_node *d, struct ext2_node *n, uint64_t off,
                     uint32_t len, int how);
int ext2_inode_commit(struct ext2_mount *em, const struct ext2_node *n);
int ext2_dir_remove_at(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                       const struct ext2_scan *sc, struct ext2_node *gone);
int ext2_dir_remove_kept(struct ext2_mount *em, struct ext2_node *d, uint32_t at, uint32_t prev_at,
                         const struct ext2_scan *sc, const struct ext2_node *gone);
int ext2_dir_replace(struct ext2_mount *em, struct ext2_node *d, uint64_t off,
                     const struct ext2_scan *sc, struct ext2_node *n);
int ext2_give(struct vfs_mount *mnt);
int ext2_removal_takes(struct vfs_mount *mnt, void *dir, void *node);

/* ext2_file.c */
int ext2_read_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t off, void *dst,
                   uint32_t len, int *unread);
uint64_t ext2_size_limit(const struct ext2_mount *em, const struct ext2_node *n);
int ext2_past_limit(const struct ext2_mount *em, const struct ext2_node *n, const char *op,
                    uint64_t offset);
int ext2_cut_finish(struct ext2_mount *em, struct ext2_node *n, int nameless);
int32_t ext2_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                   uint64_t offset);
int ext2_open(struct vfs_mount *mnt, void *node, int flags, void **handle);
void ext2_release(struct vfs_mount *mnt, void *handle);
int32_t ext2_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset);
int32_t ext2_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                         const uintptr_t *frames, const struct block_frames_done *done);
int ext2_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st);
int ext2_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times);
int32_t ext2_file_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                        uint64_t offset);
void ext2_uncache(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t len);
/** The `data_at` of `vfs_ops` for regular file `node`: the first byte in
 * [`offset`, `end`) that a data block holds, or `end` for only holes. */
uint64_t ext2_data_at(struct vfs_mount *mnt, void *node, uint64_t offset, uint64_t end);
void ext2_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                    struct vfs_cachestat *cs);

/* ext2_alloc.c. What the blocks are for that `ext2_alloc_run` takes. */
#define EXT2_ALLOC_NODE 1 /* a node of an extent tree: one of those kept for that will do */
#define EXT2_ALLOC_LOW  2 /* a pointer of 32 bits */
#define EXT2_ALLOC_HERE 4 /* a run that goes on at the hint, or nothing */
int ext2_held_any(const struct ext2_mount *em);
void ext2_held_drop(struct ext2_mount *em, uint32_t tid);
void ext2_held_end(struct ext2_mount *em);
int ext2_gd_store(struct ext2_mount *em, uint32_t g);
int ext2_bit_first_clear(struct ext2_mount *em, uint32_t g, int which, uint32_t from,
                         uint32_t count, uint32_t *out);
int ext2_may_use_reserved(void);
int ext2_block_refused(struct ext2_mount *em, uint32_t g, uint32_t bit);
int ext2_inode_alloc(struct ext2_mount *em, uint32_t parent_ino, int is_dir, struct ext2_node *n);
int ext2_inode_bit_free(struct ext2_mount *em, uint32_t ino, int was_dir);
int ext2_attr_release(struct ext2_mount *em, uint32_t ino, ext2_blk_t b);
int ext2_bitmap_turn(struct ext2_mount *em, uint32_t g);
void ext2_group_fetch(struct ext2_mount *em, ext2_blk_t hint);
int ext2_alloc_block(struct ext2_mount *em, ext2_blk_t hint, uint32_t *out);
int ext2_alloc_node(struct ext2_mount *em, ext2_blk_t hint, ext2_blk_t *out);
int ext2_alloc_run(struct ext2_mount *em, ext2_blk_t hint, int what, uint32_t most,
                   ext2_blk_t *first);
uint32_t ext2_node_spare(const struct ext2_mount *em);
uint64_t ext2_blocks_spare(struct ext2_mount *em, int node);
void ext2_block_unwind(struct ext2_mount *em, ext2_blk_t b);
/* What `ext2_block_free` is told of the blocks: they held metadata, which the
 * journal forgets; or they are unwritten ones that nothing was ever put into,
 * as every tree on the disk that names them says too, so that another file may
 * have them before the commit. */
#define EXT2_FREE_META   1
#define EXT2_FREE_UNUSED 2
int ext2_block_free(struct ext2_mount *em, struct ext2_node *n, ext2_blk_t blk, uint32_t count,
                    int how);
int ext2_punch_free(struct ext2_mount *em, struct ext2_node *n, struct punch_list *list);
int ext2_late_free(struct ext2_mount *em);
int ext2_blocks_fit(struct ext2_mount *em, uint64_t need);
int ext2_late_old(struct ext2_mount *em, uint64_t before);
void ext2_late_drop(struct ext2_mount *em);
void ext2_gd_fetch(struct ext2_mount *em, uint32_t g);

/* ext2_batch.c */
void ext2_writeback_free(struct ext2_writeback *wb);
int ext2_writeback_has(struct ext2_mount *em, uint32_t block);
int ext2_writeback_copy(struct ext2_mount *em, uint64_t off, void *buf, uint32_t len, int into);
int ext2_writeback_give(struct ext2_mount *em, uint32_t block, uint32_t at, uint8_t *dst,
                        uint32_t *len);
int ext2_batch_pending(const struct ext2_mount *em);
int ext2_writeback_holds(const struct ext2_mount *em, const struct ext2_node *n);
int ext2_writeback_keeps(struct ext2_mount *em, const struct ext2_node *n);
int ext2_writeback_error(struct ext2_mount *em, int rc);
int ext2_write_killed(void);
int ext2_writeback_drain(struct ext2_mount *em);
void ext2_writeback_close(struct ext2_mount *em, const struct ext2_node *node);
int ext2_writeback_contiguous(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                              uint32_t count);
int ext2_writeback_space(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                         uint32_t count);
int32_t ext2_writeback_fit(struct ext2_mount *em, struct ext2_node *n, uint64_t offset,
                           const uint8_t *src, uint32_t len);
int ext2_writeback_room(struct ext2_mount *em, int synchronous);
int ext2_writeback_init(struct ext2_mount *em);

/* ext2_xattr_ops.c: the attributes of a node, for the ACLs too */

int ext2_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg);

/** Whether the whole slot `slot` of the inode of `n`, whose `extra_isize` is
 * loaded, has attributes behind the fields. */
int ext2_attrs_inside(const struct ext2_mount *em, const struct ext2_node *n, const uint8_t *slot);

/** Read the value of the entry `name` of index `index` of node `n` into
 * `value` of `size` bytes, under its `xattr_lock`, which it takes with or
 * without the node lock: its bytes, -ENODATA, -ERANGE, or the error of
 * reading the block; -EIO for a fenced node. */
int ext2_attr_get(struct ext2_mount *em, struct ext2_node *n, int index, const char *name,
                  void *value, uint32_t size);
/** Set or remove the entry of index `index` that `arg` names, as
 * `ext2_xattr_edit` takes it, under `xattr_lock`. The caller holds `n`'s
 * lock, is admitted (`ext2_em_enter_node`) and on a volume with a journal has a
 * handle open. 0 or -errno; -EIO for a fenced node. */
int ext2_attr_set(struct vfs_mount *mnt, struct ext2_node *n, int index,
                  const struct vfs_xattr *arg);

/* ext2_acl.c */

/** getxattr, setxattr and removexattr of the ACL of `index` of node `n`,
 * as Linux's `do_get_acl` and `do_set_acl` answer them, the value in the
 * xattr form. For a change the caller holds `n`'s lock and is admitted. */
int ext2_acl_xattr(struct vfs_mount *mnt, struct ext2_node *n, int index, struct vfs_xattr *arg);
/** The `check_acl` of `vfs_ops`, Linux's `check_acl` over ext2's ACLs. */
int ext2_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real);
/** Before a creation of mode `*mode`, its type included, in directory
 * `dir`, whose lock the caller holds: the ACLs the new inode takes from
 * `dir`'s default ACL into `out`, with `*mode` fitted to them, or the
 * umask applied where `dir` has none, as Linux's `posix_acl_create`. 0, or
 * the error of reading the default ACL, with `out` empty. */
int ext2_acl_inherit(struct ext2_mount *em, struct ext2_node *dir, uint32_t *mode,
                     struct posix_acl_new *out);
/** Store the ACLs `ext2_acl_inherit` gave on the new node `n`, whose lock
 * the caller holds, before any entry names it, and free them, as Linux's
 * `ext2_init_acl`. 0 or -errno. */
int ext2_acl_init(struct vfs_mount *mnt, struct ext2_node *n, struct posix_acl_new *acls);
/** After a change of node `n`'s mode, under its lock and admitted, give its
 * access ACL the new permission bits, as Linux's `posix_acl_chmod`. */
int ext2_acl_chmod(struct vfs_mount *mnt, struct ext2_node *n);

/* ext2_check.c */
int ext2_check_volume(struct ext2_mount *em);

#endif
