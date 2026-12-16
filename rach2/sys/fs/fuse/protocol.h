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
#define FUSE_ACCESS       34u
#define FUSE_CREATE       35u
#define FUSE_INTERRUPT    36u
#define FUSE_DESTROY      38u
#define FUSE_BATCH_FORGET 42u
#define FUSE_RENAME2      45u
#define FUSE_SYNCFS       50u

#define FUSE_BIG_WRITES (1u << 5)
#define FUSE_INIT_EXT   (1u << 30)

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
    uint32_t reserved[7];
};

#define FUSE_ATTR_MODE  0x001u
#define FUSE_ATTR_UID   0x002u
#define FUSE_ATTR_GID   0x004u
#define FUSE_ATTR_SIZE  0x008u
#define FUSE_ATTR_ATIME 0x010u
#define FUSE_ATTR_MTIME 0x020u
#define FUSE_ATTR_FH    0x040u
#define FUSE_ATTR_CTIME 0x400u

#define FUSE_OPEN_DIRECT  0x001u
#define FUSE_OPEN_NOFLUSH 0x020u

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
    uint32_t flags, padding;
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

struct fuse_release_in {
    uint64_t fh;
    uint32_t flags, release_flags;
    uint64_t lock_owner;
};

struct fuse_dirent {
    uint64_t ino, offset;
    uint32_t namelen, type;
};

struct fuse_statfs_out {
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t bsize, namelen, frsize, padding, spare[6];
};

#endif /* _FUSE_PROTOCOL_H_ */
