#ifndef _PATHOBJ_H_
#define _PATHOBJ_H_

/*
 * An O_PATH descriptor of an object that no file system has: a socket, a pipe
 * of pipe(2), or an anonymous one such as an eventfd, which a program opens by
 * the object's link in /proc/PID/fd.
 *
 * On Linux such a descriptor holds the object's inode and not the object: the
 * peer of a socket sees its end while one is open, and a stat of it still
 * answers. The record here is that inode: the attributes the object had when it
 * was opened, and the text of its link. A pipe, whose inode opens again as a
 * new end of it, is held too, without counting as an end.
 */

#include "../lib/kint.h"
#include "anon.h"

struct fd_entry;
struct pipe;

/* What a stat of the object gives. */
struct path_object_attrs {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    uint32_t mode; /* its type bits among them */
    uint32_t uid;
    uint32_t gid;
};

struct path_object {
    struct anon_obj anon; /* its name is `text`, whole */
    struct path_object_attrs attrs;
    uint32_t magic;    /* statfs's type of the object's file system */
    struct pipe *pipe; /* held by `pipe_ref`; NULL for another object */
    char text[80];
};

/**
 * A new record with the attributes `attrs`, the magic number `magic` and the
 * link text `text`, cut at its room, holding `pipe` unless that is NULL; or
 * NULL when the heap has no room for it.
 */
struct path_object *path_object_make(const struct path_object_attrs *attrs, uint32_t magic,
                                     const char *text, struct pipe *pipe);

/**
 * A new O_PATH descriptor of the caller's on the record `o`, close-on-exec when
 * `cloexec` is not 0, which takes the record and frees it with its last
 * reference. Returns the descriptor, or `fd_alloc`'s error with the record
 * freed.
 */
int32_t path_object_open(struct path_object *o, int cloexec);

/** The record the descriptor `e` is on, or NULL for any other descriptor. */
struct path_object *path_object_of(const struct fd_entry *e);

#endif /* _PATHOBJ_H_ */
