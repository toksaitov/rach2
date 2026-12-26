/* What check.c and writeback.c share in the boot of FUSE's splice,
 * passthrough and writeback cache. */

#ifndef FUSE_IO_H
#define FUSE_IO_H

#include <stdint.h>
#include <sys/ioctl.h>

#include "../core/wire.h"

#define PLACE   "/p" /* the mount of splice and passthrough */
#define BACKING "/b" /* the tmpfs of the daemon's own files */
#define DISK    "/d" /* the ext2 disk of a backing file */
#define WRITTEN "/n" /* the tmpfs of a backing file whose writers are counted */
#define STACKED "/t" /* the mount whose "p" passes through to that of PLACE */

#define FUSE_GETXATTR     22u
#define FUSE_FALLOCATE    43u
#define FUSE_MAX_PAGES    (1u << 22)
#define FUSE_INIT_EXT     (1u << 30)
#define FUSE_WRITEBACK    (1u << 16)
#define FUSE_PASSTHROUGH2 (1u << 5) /* of flags2 */
#define FOPEN_DIRECT_IO   1u
#define FOPEN_PASSTHROUGH 0x80u
#define FUSE_WRITE_CACHE  1u
#define FUSE_ATTR_MTIME   0x020u
#define FUSE_ATTR_CTIME   0x400u

/* The kinds of notification used here, Linux's `enum fuse_notify_code`. */
#define FUSE_NOTIFY_INVAL_ENTRY 3
#define FUSE_NOTIFY_DELETE      6

/* The nodes: "s", whose bytes are /b/s and move by splice; "p", which
 * passes through to /b/p or another backing file; "w", whose pages the
 * writeback cache keeps, its bytes in `shared.wb`; and "big", of which the
 * daemon counts the bytes written and reads zeros. */
#define NODE_S 2u
#define NODE_P 3u
#define NODE_W 4u
#define NODE_B 5u

#define MAX_PAGES 32u
#define MAX_WRITE (MAX_PAGES * 4096u)
#define WIRE_MAX  (MAX_WRITE + 4096u)
#define S_SIZE    (300u * 1024u)
#define P_SIZE    (64u * 1024u)
#define M_SIZE    (2u * 4096u + 100u) /* of the backing file on the disk */
#define W_SIZE    (256u * 1024u)
#define B_SIZE    (8u << 20)

/* Linux's FUSE_DEV_IOC_BACKING_OPEN and FUSE_DEV_IOC_BACKING_CLOSE. */
struct backing_map {
    int32_t fd;
    uint32_t flags;
    uint64_t padding;
};
#define BACKING_OPEN  _IOW(229, 1, struct backing_map)
#define BACKING_CLOSE _IOW(229, 2, uint32_t)

/* INIT's reply of minor 40, with the depth passthrough takes. */
struct init_out {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment;
    uint32_t flags2, max_stack_depth, unused[6];
};

struct open_out {
    uint64_t fh;
    uint32_t flags;
    int32_t backing_id;
};

struct write_out {
    uint32_t size, padding;
};

/* What a daemon counts and serves, in memory shared with init. */
struct shared {
    uint32_t ops[64];       /* requests by opcode */
    uint32_t init_flags2;   /* the second word of flags INIT offered */
    uint32_t splice;        /* the daemon reads and answers by splice */
    uint32_t spliced_in;    /* requests read by splice */
    uint32_t spliced_out;   /* answers written by splice */
    uint32_t small_pipe;    /* splice the next request into one page */
    uint32_t splice_eio;    /* splices refused with EIO */
    uint32_t pass;          /* OPEN of "p" answers FOPEN_PASSTHROUGH */
    uint32_t attrs_stand;   /* the attributes given stand for a day */
    int32_t backing_id;     /* with the backing file of this identity */
    int32_t stacked_id;     /* the same of the daemon of STACKED, which always does */
    uint32_t wb_offered;    /* INIT offered FUSE_WRITEBACK_CACHE */
    uint32_t wb_writes;     /* WRITEs of "w" that carry FUSE_WRITE_CACHE */
    uint32_t wb_plain;      /* WRITEs of "w" that do not */
    uint32_t wb_reads;      /* READs of "w" */
    uint32_t wb_fail;       /* answer WRITEs of "w" with EIO */
    uint32_t wb_ino;        /* the inode number of "w" and "big", 0 for their own */
    uint32_t wb_two;        /* "w" has a second name, "w2", and neither is kept */
    uint32_t wb_fail_times; /* answer SETATTRs of its times with EIO */
    uint32_t wb_slow;       /* leave each request queued a few milliseconds */
    uint32_t wb_hold;       /* keep the answer to a WRITE of "w" while set */
    uint32_t wb_held;       /* WRITEs whose answer was kept */
    uint32_t wb_size;       /* the size of "w" at the daemon */
    uint32_t wb_end;        /* the furthest end of a WRITE of "w" */
    uint32_t wb_setsize;    /* SETATTRs of "w" that set the size */
    uint32_t wb_settimes;   /* SETATTRs of "w" that set the modification time */
    uint32_t wb_fsync_size; /* the size of "w" at the daemon when FSYNC came */
    uint64_t wb_mtime;      /* the modification time "w" has at the daemon */
    uint32_t big_writes;    /* WRITEs of "big" that carry FUSE_WRITE_CACHE */
    uint32_t big_reads;     /* READs of "big" */
    uint64_t big_bytes;     /* the bytes those WRITEs carried */
    uint64_t big_size;      /* the size of "big" at the daemon */
    unsigned char wb[W_SIZE];
};

extern volatile struct shared *sh;

/** End a failing check, and power off if this is init. */
void require(int ok, const char *name);

/** Mount a FUSE file system of the type at `place` on a fresh /dev/fuse,
 * and return the descriptor. */
int mount_fuse(const char *place);

/** Check the writeback cache, on a mount of its own. */
void check_writeback(void);

#endif
