/* Linux FUSE wire records used by the request layer on both x86 ABIs. */

#ifndef _FUSE_PROTOCOL_H_
#define _FUSE_PROTOCOL_H_

#include "transport.h"

#define FUSE_LOOKUP       1u
#define FUSE_FORGET       2u
#define FUSE_GETATTR      3u
#define FUSE_SETATTR      4u
#define FUSE_READLINK     5u
#define FUSE_SYMLINK      6u
#define FUSE_MKNOD        8u
#define FUSE_MKDIR        9u
#define FUSE_UNLINK       10u
#define FUSE_RMDIR        11u
#define FUSE_RENAME       12u
#define FUSE_LINK         13u
#define FUSE_OPEN         14u
#define FUSE_READ         15u
#define FUSE_WRITE        16u
#define FUSE_STATFS       17u
#define FUSE_RELEASE      18u
#define FUSE_FSYNC        20u
#define FUSE_SETXATTR     21u
#define FUSE_GETXATTR     22u
#define FUSE_LISTXATTR    23u
#define FUSE_REMOVEXATTR  24u
#define FUSE_FLUSH        25u
#define FUSE_INIT         26u
#define FUSE_OPENDIR      27u
#define FUSE_READDIR      28u
#define FUSE_RELEASEDIR   29u
#define FUSE_FSYNCDIR     30u
#define FUSE_GETLK        31u
#define FUSE_SETLK        32u
#define FUSE_SETLKW       33u
#define FUSE_ACCESS       34u
#define FUSE_CREATE       35u
#define FUSE_INTERRUPT    36u
#define FUSE_DESTROY      38u
#define FUSE_IOCTL        39u
#define FUSE_POLL         40u
#define FUSE_NOTIFY_REPLY 41u
#define FUSE_BATCH_FORGET 42u
#define FUSE_FALLOCATE    43u
#define FUSE_READDIRPLUS  44u
#define FUSE_RENAME2      45u
#define FUSE_LSEEK        46u
#define FUSE_COPY_RANGE   47u
#define FUSE_SYNCFS       50u
#define FUSE_TMPFILE      51u

/* The INIT flags of the first word that this kernel offers. */
#define FUSE_ASYNC_READ          (1u << 0)
#define FUSE_POSIX_LOCKS         (1u << 1)
#define FUSE_ATOMIC_O_TRUNC      (1u << 3)
#define FUSE_BIG_WRITES          (1u << 5)
#define FUSE_DONT_MASK           (1u << 6)
#define FUSE_FLOCK_LOCKS         (1u << 10)
#define FUSE_AUTO_INVAL_DATA     (1u << 12)
#define FUSE_DO_READDIRPLUS      (1u << 13)
#define FUSE_READDIRPLUS_AUTO    (1u << 14)
#define FUSE_WRITEBACK_CACHE     (1u << 16)
#define FUSE_NO_OPEN_SUPPORT     (1u << 17)
#define FUSE_PARALLEL_DIROPS     (1u << 18)
#define FUSE_POSIX_ACL           (1u << 20)
#define FUSE_MAX_PAGES           (1u << 22)
#define FUSE_CACHE_SYMLINKS      (1u << 23)
#define FUSE_NO_OPENDIR_SUPPORT  (1u << 24)
#define FUSE_EXPLICIT_INVAL_DATA (1u << 25)
#define FUSE_INIT_EXT            (1u << 30)

/* The second word, flags2, the bits above 31 of Linux's 64-bit flags. */
#define FUSE_HAS_EXPIRE_ONLY (1u << 3)
#define FUSE_PASSTHROUGH     (1u << 5)
#define FUSE_OVER_IO_URING   (1u << 9)

/* The most file systems stacked under one, Linux's
 * FILESYSTEM_MAX_STACK_DEPTH, which bounds a daemon's max_stack_depth. */
#define FUSE_STACK_MOST 2u

/* The notifications a daemon writes with identity 0, by their code in the
 * error field. */
#define FUSE_NOTIFY_POLL        1
#define FUSE_NOTIFY_INVAL_INODE 2
#define FUSE_NOTIFY_INVAL_ENTRY 3
#define FUSE_NOTIFY_STORE       4
#define FUSE_NOTIFY_RETRIEVE    5
#define FUSE_NOTIFY_DELETE      6
#define FUSE_EXPIRE_ONLY        1u /* fuse_notify_inval_entry_out.flags */

struct fuse_in {
    uint32_t len;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    uint16_t extlen; /* units of eight bytes */
    uint16_t padding;
};

struct fuse_init_in {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
    uint32_t flags2;
    uint32_t reserved[11];
};

struct fuse_init_out {
    uint32_t major;
    uint32_t minor;
    uint32_t max_readahead;
    uint32_t flags;
    uint16_t max_background;
    uint16_t congestion_threshold;
    uint32_t max_write;
    uint32_t time_gran;
    uint16_t max_pages;
    uint16_t map_alignment;
    uint32_t flags2;
    uint32_t max_stack_depth; /* with FUSE_PASSTHROUGH */
    uint32_t reserved[6];
};

#define FUSE_ATTR_MODE  0x001u
#define FUSE_ATTR_UID   0x002u
#define FUSE_ATTR_GID   0x004u
#define FUSE_ATTR_SIZE  0x008u
#define FUSE_ATTR_ATIME 0x010u
#define FUSE_ATTR_MTIME 0x020u
#define FUSE_ATTR_FH    0x040u
#define FUSE_ATTR_CTIME 0x400u

#define FUSE_OPEN_DIRECT      0x001u
#define FUSE_OPEN_KEEP_CACHE  0x002u
#define FUSE_OPEN_CACHE_DIR   0x008u
#define FUSE_OPEN_NOFLUSH     0x020u
#define FUSE_OPEN_PASSTHROUGH 0x080u

#define FUSE_COMPAT_ATTR_SIZE  96u
#define FUSE_COMPAT_ENTRY_SIZE 120u
#define FUSE_COMPAT_IO_SIZE    24u

struct fuse_attr {
    uint64_t ino, size, blocks;
    uint64_t atime, mtime, ctime;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
    uint32_t mode, nlink, uid, gid, rdev, blksize, flags;
};

struct fuse_attr_out {
    uint64_t valid;
    uint32_t valid_nsec, padding;
    struct fuse_attr attr;
};

struct fuse_entry_out {
    uint64_t nodeid, generation, entry_valid, attr_valid;
    uint32_t entry_valid_nsec, attr_valid_nsec;
    struct fuse_attr attr;
};

struct fuse_setattr_in {
    uint32_t valid, padding;
    uint64_t fh, size, lock_owner;
    uint64_t atime, mtime, ctime;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
    uint32_t mode, unused, uid, gid, padding2;
};

struct fuse_open_out {
    uint64_t fh;
    uint32_t flags;
    int32_t backing_id; /* with FUSE_OPEN_PASSTHROUGH */
};

/* FUSE_DEV_IOC_BACKING_OPEN's argument: a descriptor of the daemon's whose
 * file passthrough opens may read and write. */
struct fuse_backing_map {
    int32_t fd;
    uint32_t flags;
    uint64_t padding;
};

/* READ, WRITE and READDIR have the same wire layout. */
struct fuse_io_in {
    uint64_t fh, offset;
    uint32_t size, io_flags;
    uint64_t lock_owner;
    uint32_t flags, padding;
};

struct fuse_create_in {
    uint32_t flags, mode, umask, open_flags;
};

/* GETXATTR's and LISTXATTR's request, and their answer to a size of 0. */
struct fuse_getxattr_in {
    uint32_t size, padding;
};

struct fuse_getxattr_out {
    uint32_t size, padding;
};

/* SETXATTR's request without FUSE_SETXATTR_EXT, before its name and value. */
struct fuse_setxattr_in {
    uint32_t size, flags;
};

struct fuse_fallocate_in {
    uint64_t fh, offset, length;
    uint32_t mode, padding;
};

struct fuse_release_in {
    uint64_t fh;
    uint32_t flags, release_flags;
    uint64_t lock_owner;
};

struct fuse_dirent {
    uint64_t ino, offset;
    uint32_t namelen, type;
};

/* READDIRPLUS's record: the entry LOOKUP would give, then the dirent. */
struct fuse_direntplus {
    struct fuse_entry_out entry;
    struct fuse_dirent dirent;
};

struct fuse_notify_inval_inode_out {
    uint64_t ino;
    int64_t off, len;
};

struct fuse_notify_inval_entry_out {
    uint64_t parent;
    uint32_t namelen, flags;
};

struct fuse_notify_delete_out {
    uint64_t parent, child;
    uint32_t namelen, padding;
};

struct fuse_notify_store_out {
    uint64_t nodeid, offset;
    uint32_t size, padding;
};

struct fuse_notify_retrieve_out {
    uint64_t notify_unique, nodeid, offset;
    uint32_t size, padding;
};

/* What NOTIFY_REPLY carries before the bytes a retrieve returns. */
struct fuse_notify_retrieve_in {
    uint64_t dummy1, offset;
    uint32_t size, dummy2;
    uint64_t dummy3, dummy4;
};

struct fuse_statfs_out {
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t bsize, namelen, frsize, padding, spare[6];
};

#endif /* _FUSE_PROTOCOL_H_ */
