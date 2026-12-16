/*
 * local.h: the desktop's own files that a client pastes, as rdp-files reads
 * them: the copied ones and, under a copied directory, all that it holds.
 */

#ifndef RDP_REDIRECT_LOCAL_H
#define RDP_REDIRECT_LOCAL_H

#include <stddef.h>
#include <stdint.h>

/* The most files and directories one copy has. */
#define RDP_COPY_MAX 10000

/** One of them. */
struct local_file {
    char *path; /* on this machine */
    char *name; /* its path in the copy, with slashes */
    uint64_t size;
    int64_t mtime_ns;
    int dir;
};

/** A copy. */
struct local_copy {
    uint32_t id; /* 0 for none */
    struct local_file *file;
    size_t n;
    int fd; /* of the file read last, or -1 */
    size_t open;
};

/**
 * Collect what `uris`, lines of file URIs, name. Links are followed only for
 * a name the user copied. What cannot be read or sent is left out, with a
 * line in the log. Returns 0, -E2BIG past RDP_COPY_MAX, or -ENOMEM.
 */
int local_copy_make(struct local_copy *c, uint32_t id, const char *uris, size_t len);

/** Read of a file. Returns the bytes read, 0 at its end, or -errno. */
long local_copy_read(struct local_copy *c, size_t i, uint64_t offset, void *buf, size_t len);

/** Forget a copy. */
void local_copy_free(struct local_copy *c);

#endif
