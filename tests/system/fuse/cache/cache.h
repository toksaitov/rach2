/* What check.c and attrs.c share in the boot of the FUSE caches. */

#ifndef FUSE_CACHE_H
#define FUSE_CACHE_H

#include <stdint.h>

#include "../core/wire.h"

#define PLACE "/c"

#define FUSE_SETXATTR        21u
#define FUSE_GETXATTR        22u
#define FUSE_LISTXATTR       23u
#define FUSE_REMOVEXATTR     24u
#define FUSE_NOTIFY_REPLY    41u
#define FUSE_FALLOCATE       43u
#define FUSE_READDIRPLUS     44u
#define FUSE_ASYNC_READ      (1u << 0)
#define FUSE_ATOMIC_O_TRUNC  (1u << 3)
#define FUSE_AUTO_INVAL_DATA (1u << 12)
#define FUSE_DO_READDIRPLUS  (1u << 13)
#define FUSE_PARALLEL_DIROPS (1u << 18)
#define FUSE_POSIX_ACL       (1u << 20)
#define FUSE_MAX_PAGES       (1u << 22)
#define FUSE_CACHE_SYMLINKS  (1u << 23)
#define FUSE_OPEN_KEEP_CACHE 2u

/* The flags INIT must offer and the daemon takes. */
#define OFFERED                                                                            \
    (FUSE_ASYNC_READ | FUSE_AUTO_INVAL_DATA | FUSE_DO_READDIRPLUS | FUSE_PARALLEL_DIROPS | \
     FUSE_POSIX_ACL | FUSE_MAX_PAGES | FUSE_CACHE_SYMLINKS | FUSE_ATOMIC_O_TRUNC)

#define NOTIFY_INVAL_INODE 2
#define NOTIFY_INVAL_ENTRY 3
#define NOTIFY_STORE       4
#define NOTIFY_RETRIEVE    5
#define NOTIFY_DELETE      6

/* The nodes: the file "f" kept long, the file "g" kept never, the
 * directory "d" of ENTRIES files "e000" on, the link "l" to "f", the file
 * "acl" with an ACL, the file O_TMPFILE makes, the directory "m" and the
 * file "new" CREATE makes, "signal", which it makes as a signal comes, as MKNOD
 * makes "node", "mute", which MKNOD makes and whose OPEN the daemon never
 * answers, and "reused", whose number the daemon gives to one file after
 * another. */
#define NODE_F     2u
#define NODE_G     3u
#define NODE_D     4u
#define NODE_L     5u
#define NODE_A     6u
#define NODE_T     7u
#define NODE_M     8u
#define NODE_N     9u
#define NODE_S     10u
#define NODE_U     11u
#define NODE_R     12u
#define NODE_E     16u
#define ENTRIES    300u
#define NODES      (NODE_E + ENTRIES)
#define FILE_SIZE  (512u * 1024u)
#define MAX_PAGES  64u
#define LONG_VALID 100000u
#define RETRIEVE   0x7777u

/* The handle CREATE and TMPFILE give, which no OPEN does. */
#define MADE_HANDLE 1000u

/* What the daemon counts and serves, in memory shared with init. */
struct shared {
    uint32_t ops[64];        /* requests by opcode */
    uint32_t lookups[NODES]; /* references given by LOOKUP and READDIRPLUS */
    uint64_t forgets[NODES]; /* references given back by FORGET */
    uint32_t read_max;       /* the largest READ asked */
    uint32_t write_max;      /* the largest WRITE sent */
    uint32_t hold_read;      /* hold the next READ of "f" at 0 for the next */
    uint32_t read_parallel;  /* READs of "f" at 0 and past it met at the daemon */
    uint32_t keep_cache;     /* OPEN answers FOPEN_KEEP_CACHE */
    uint32_t mtime;          /* the file "f"'s modification time */
    uint32_t init_flags;     /* the flags INIT offered */
    uint32_t init_readahead; /* the readahead INIT offered */
    uint32_t retrieved;      /* the bytes of NOTIFY_REPLY, or ~0 if wrong */
    uint32_t parallel;       /* both slow lookups reached the daemon */
    uint32_t cut;            /* the OPENs that cut "f", empty from then on */
    uint32_t acl_uid;        /* the owner of "acl" */
    uint32_t acl_mode;       /* the permission bits of "acl" */
    uint32_t made_mode;      /* the mode TMPFILE asked */
    uint32_t made_umask;     /* the umask TMPFILE carried */
    uint32_t dir_mode;       /* the mode MKDIR asked, 0 before */
    uint32_t dir_umask;      /* the umask MKDIR carried */
    uint32_t falloc_mode;    /* the mode of the last FALLOCATE */
    uint32_t hold_release;   /* the next RELEASE waits for the next request */
    uint32_t release_late;   /* a held RELEASE was answered, and taken */
    uint32_t read_fail;      /* answer the READ of "f" at 0 with EIO */
    uint32_t made_flags;     /* the open flags CREATE or TMPFILE carried */
    uint32_t write_flags;    /* the open flags the last WRITE carried */
    uint32_t write_handle;   /* the handle it went through */
    uint32_t writes;         /* the WRITEs of "f" logged below, up to 8 */
    uint32_t hold_change;    /* hold the next request of this opcode for a GETATTR */
    uint32_t change_held;    /* it is held */
    uint32_t changes;        /* the held ones carried out, the change time of "g" */
    uint32_t made_asked;     /* a GETATTR of "signal" or "node" came */
    uint32_t muted;          /* the OPEN of "mute" came */
    uint32_t reused;         /* the generation of "reused", a directory from 3 on */
    uint32_t write_at[8];    /* each one's offset */
    uint32_t write_len[8];   /* and length */
    unsigned char content[FILE_SIZE];
};

extern volatile struct shared *sh;
extern int dev;

/** End a failing check, and power off if this is init. */
void require(int ok, const char *name);

/** Answer `in` with `error`, or with the `len` bytes of `body`, by writev. */
void answer(const struct fuse_in *in, int error, const void *body, uint32_t len);

/** Fill `e` with the entry of node `id`, or of an absent name for 0. */
void entry(uint64_t id, struct fuse_entry_out *e);

/** Wait until the daemon has taken every request queued before now. */
void settle(void);

/** Whether `len` bytes at `at` of `buf` are the daemon's bytes there. */
int served(const unsigned char *buf, uint32_t at, uint32_t len);

/** Read `len` bytes at `at` through `fd` into `buf`, wholly. */
void read_at(int fd, unsigned char *buf, uint32_t len, uint32_t at, const char *name);

/** Fill `a` with the attributes of the node `id` attrs.c serves: 1, or 0
 * for a node it does not. */
int attrs_of(uint64_t id, struct fuse_attr *a);

/** The node of the name `name` of the root that attrs.c serves, or 0. */
uint64_t attrs_named(const char *name);

/** Serve a request of attrs.c's: 1, or 0 for one it does not take. */
int attrs_serve(const struct fuse_in *in);

/** Hold a change of "g" that init has asked for (`hold_change`) until the next
 * GETATTR, whose answer, good for long, has the attributes of before it and
 * goes out only with the request after; and the OPEN of "mute" for good: 1
 * when `in` was held, or 0. */
int attrs_hold(const struct fuse_in *in);

/** Check extended attributes, ACLs from two users and a user namespace
 * across a change of owner, O_TMPFILE, the umask, fallocate, answers of
 * GETATTR older than a change, and an open that makes its file as a signal
 * or SIGKILL comes. */
void check_attrs(void);

#endif
