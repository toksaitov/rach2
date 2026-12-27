/* Linux FUSE wire fields used by the daemon in check.c. */

#ifndef FUSE_CHECK_WIRE_H
#define FUSE_CHECK_WIRE_H

#include <stdint.h>

#define FUSE_MAJOR        7u
#define FUSE_ROOT         1u
#define FUSE_MESSAGE_MAX  (36u * 1024u)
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
#define FUSE_FLUSH        25u
#define FUSE_INIT         26u
#define FUSE_OPENDIR      27u
#define FUSE_READDIR      28u
#define FUSE_RELEASEDIR   29u
#define FUSE_ACCESS       34u
#define FUSE_CREATE       35u
#define FUSE_INTERRUPT    36u
#define FUSE_DESTROY      38u
#define FUSE_BATCH_FORGET 42u
#define FUSE_RENAME2      45u
#define FUSE_TMPFILE      51u
#define FUSE_BIG_WRITES   (1u << 5)
#define FUSE_OPEN_DIRECT  1u
#define FUSE_ATTR_MODE    0x001u
#define FUSE_ATTR_SIZE    0x008u
#define FUSE_SUPER_MAGIC  0x65735546u

struct fuse_in {
    uint32_t len, opcode;
    uint64_t unique, nodeid;
    uint32_t uid, gid, pid, extensions;
};

struct fuse_out {
    uint32_t len;
    int32_t error;
    uint64_t unique;
};

struct fuse_init_in {
    uint32_t major, minor, max_readahead, flags, flags2, unused[11];
};

struct fuse_init_out {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write;
};

struct fuse_attr {
    uint64_t ino, size, blocks, atime, mtime, ctime;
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

struct fuse_open_out {
    uint64_t fh;
    uint32_t flags, padding;
};

struct fuse_io_in {
    uint64_t fh, offset;
    uint32_t size, io_flags;
    uint64_t lock_owner;
    uint32_t flags, padding;
};

/* The whole INIT reply of minor 23 and later. */
struct fuse_init_reply {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment;
    uint32_t flags2, unused[7];
};

struct fuse_setattr_in {
    uint32_t valid, padding;
    uint64_t fh, size, lock_owner, atime, mtime, ctime;
    uint32_t atime_nsec, mtime_nsec, ctime_nsec;
    uint32_t mode, unused, uid, gid, padding2;
};

struct fuse_mknod_in {
    uint32_t mode, rdev, umask, padding;
};

struct fuse_create_in {
    uint32_t flags, mode, umask, open_flags;
};

struct fuse_release_in {
    uint64_t fh;
    uint32_t flags, release_flags;
    uint64_t lock_owner;
};

struct fuse_mkdir_in {
    uint32_t mode, umask;
};

struct fuse_access_in {
    uint32_t mask, padding;
};

struct fuse_rename2_in {
    uint64_t newdir;
    uint32_t flags, padding;
};

struct fuse_dirent {
    uint64_t ino, off;
    uint32_t namelen, type;
};

struct fuse_statfs_out {
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t bsize, namelen, frsize, padding, spare[6];
};

#endif
