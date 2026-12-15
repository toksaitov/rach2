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
#define FUSE_OPEN         14u
#define FUSE_READ         15u
#define FUSE_WRITE        16u
#define FUSE_BATCH_FORGET 42u
#define FUSE_INIT         26u
#define FUSE_BIG_WRITES   (1u << 5)
#define FUSE_OPEN_DIRECT  1u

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

#endif
