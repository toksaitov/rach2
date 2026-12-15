/* Linux FUSE wire records used by the request layer on both x86 ABIs. */

#ifndef _FUSE_PROTOCOL_H_
#define _FUSE_PROTOCOL_H_

#include "transport.h"

#define FUSE_FORGET       2u
#define FUSE_INIT         26u
#define FUSE_INTERRUPT    36u
#define FUSE_DESTROY      38u
#define FUSE_BATCH_FORGET 42u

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

#endif /* _FUSE_PROTOCOL_H_ */
