/*
 * wire.h: the messages between a connection and rdp-files, the user's program
 * that shows the client's drives and copied files as a FUSE file system and
 * reads the files the client pastes.
 *
 * They are messages of session/proto.h, on a socket of their own which the
 * connection makes and the session hands to rdp-files. Several threads send at
 * either end, so each packet says whose it is: a list too long for one is
 * several messages, each with its structure first and whole entries after it,
 * and RDP_MSG_MORE on all but the last.
 */

#ifndef RDP_REDIRECT_WIRE_H
#define RDP_REDIRECT_WIRE_H

#include <stdint.h>

/* The most file data one message has. */
#define RDP_FILE_CHUNK 32768
/* The longest path, in UTF-8 with its end. */
#define RDP_FILE_PATH  2048

enum rdp_file_type {
    /* The connection tells rdp-files. */
    RDP_FILE_DRIVE = 100, /* struct rdp_file_drive: a drive came, or went */
    RDP_FILE_PASTE,       /* struct rdp_file_paste, then struct rdp_file_entry: the
                           * client's copied files, answered when they are in place */
    RDP_FILE_COPY,        /* struct rdp_file_paste, then the desktop's file URIs, a line
                           * each, answered by a RDP_FILE_REPLY with the entries */
    RDP_FILE_FETCH,       /* struct rdp_file_ask: PASTED, of a copy's entry */
    RDP_FILE_REPLY,       /* both: struct rdp_file_reply, then the data */
                          /* rdp-files asks the connection. */
    RDP_FILE_ASK,         /* struct rdp_file_ask, then its path or data */
};

/* What is asked. Those on a drive name a path there, with slashes, from its
 * root, which is "". */
enum rdp_file_op {
    RDP_FILE_LIST = 1, /* the directory's entries, struct rdp_file_entry each; the
                        * value of the last reply is how many the client named */
    RDP_FILE_OPEN,     /* flags RDP_OPEN_*; the reply's value is the handle */
    RDP_FILE_READ,     /* size bytes at offset of the handle; fewer at its end */
    RDP_FILE_WRITE,    /* the data, at offset */
    RDP_FILE_CLOSE,
    RDP_FILE_MKDIR,
    RDP_FILE_RMDIR,
    RDP_FILE_UNLINK,
    RDP_FILE_RENAME, /* the new path follows the old one's end; flags 1 replaces */
    RDP_FILE_SIZE,   /* make the file `size` bytes long */
    RDP_FILE_TIMES,  /* atime and mtime */
    RDP_FILE_SPACE,  /* the reply's value is the drive's size, other what is free */
    RDP_FILE_PASTED, /* size bytes at offset of entry `handle` of list `drive`, or
                      * the entry's length as the reply's value when size is 0 */
};

#define RDP_OPEN_READ   0x1
#define RDP_OPEN_WRITE  0x2
#define RDP_OPEN_CREATE 0x4 /* the file must not exist */

/** A drive of the client's. */
struct rdp_file_drive {
    uint32_t id;
    uint32_t present; /* 0 when it went */
    char name[256];
};

/** The start of a list of files, RDP_FILE_PASTE's or RDP_FILE_COPY's. */
struct rdp_file_paste {
    uint32_t id;   /* the reply's, and the list's in what is asked of it later */
    uint32_t gone; /* 1 to forget the list, which has no answer */
};

/** A question. */
struct rdp_file_ask {
    uint32_t id; /* the asker's, below 1 << 31, repeated in the reply */
    uint32_t op;
    uint32_t drive;
    uint32_t handle;
    uint32_t flags;
    uint32_t pad;
    uint64_t offset;
    uint64_t size;
    int64_t atime_ns, mtime_ns; /* from the epoch; INT64_MIN leaves a time */
};

/** The answer. */
struct rdp_file_reply {
    uint32_t id;
    int32_t error; /* 0, or an errno */
    uint64_t value;
    uint64_t other;
};

/** A file or directory, then `len` bytes of its path, which has slashes. */
struct rdp_file_entry {
    uint64_t size;    /* UINT64_MAX when the client did not say */
    int64_t mtime_ns; /* from the epoch; INT64_MIN when the client did not say */
    uint32_t dir;
    uint32_t readonly;
    uint32_t len;
    uint32_t pad;
};

/** The bytes an entry takes, its path padded to a multiple of eight. */
#define RDP_FILE_ENTRY_SIZE(len) \
    (sizeof(struct rdp_file_entry) + (((size_t)(len) + 7) & ~(size_t)7))

#endif
