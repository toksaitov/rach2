/*
 * cache.h: the listings of the client's directories, kept for a moment. The
 * client says what a file is only in the list of its directory, one entry a
 * round trip, so each look at a file would cost a whole listing.
 */

#ifndef RDP_REDIRECT_CACHE_H
#define RDP_REDIRECT_CACHE_H

#include <stddef.h>
#include <stdint.h>

/** A file or directory of a drive. */
struct cache_entry {
    char *name;
    uint64_t size;
    int64_t mtime_ns;
    int dir;
    int readonly;
};

/** Find a path of a drive; e->name is not set. Returns 0 or -errno. */
int cache_find(uint32_t drive, const char *path, struct cache_entry *e);

/** Call `fn` for each entry of a directory. Returns 0 or -errno. */
int cache_each(uint32_t drive, const char *path, void (*fn)(void *arg, const struct cache_entry *e),
               void *arg);

/**
 * Whether a directory is empty, by a listing made now: 0, -ENOTEMPTY when the
 * client named an entry, one left out of the listing too, -EIO when the
 * listing lost one, or another -errno.
 */
int cache_empty(uint32_t drive, const char *path);

/** A new file, or directory, is there. */
void cache_put(uint32_t drive, const char *path, int dir);

/** A path changed in a way that only a new listing tells. */
void cache_forget(uint32_t drive, const char *path);

/** A file has this length now, at least it, or this time. */
void cache_size(uint32_t drive, const char *path, uint64_t size);
void cache_grow(uint32_t drive, const char *path, uint64_t size);
void cache_time(uint32_t drive, const char *path, int64_t mtime_ns);

/** A drive came or went. */
void cache_drop(uint32_t drive);

/**
 * List a directory: its struct rdp_file_entry in *data, which the cache
 * frees, and in *count the number of entries that the client named. The
 * program that has the cache defines it. Returns 0 or -errno.
 */
int cache_fetch(uint32_t drive, const char *path, uint8_t **data, size_t *len, uint64_t *count);

#endif
