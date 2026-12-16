/*
 * cache.c: the listings of the client's directories. Each is good for two
 * seconds, or for a few times as long as it took to make, and the changes
 * made here are put into it. Threads that want the same listing wait for the
 * one that makes it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cache.h"
#include "wire.h"

#define GOOD_MS   2000
#define GOOD_PART 5 /* times what the listing took */
#define MAX_DIRS  64

/** A directory's listing. */
struct dir {
    struct dir *next;
    uint32_t drive;
    char *path;
    int loading; /* a thread is making it */
    int changed; /* something happened in it meanwhile */
    long long until_ms;
    struct cache_entry *entry;
    size_t n;
    size_t hidden; /* the client's entries that are not in entry[] */
    int whole;     /* the listing has every entry that the client named */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t loaded = PTHREAD_COND_INITIALIZER;
static struct dir *dirs; /* the newest first */

/** Milliseconds of the monotonic clock. */
static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/** Empty a listing. */
static void clear_dir(struct dir *d)
{
    size_t i;

    for (i = 0; i < d->n; i++)
        free(d->entry[i].name);
    free(d->entry);
    d->entry = NULL;
    d->n = 0;
    d->hidden = 0;
    d->whole = 0;
}

/** Take a listing off the list and free it. */
static void remove_dir(struct dir *d)
{
    struct dir **p;

    for (p = &dirs; *p != d; p = &(*p)->next)
        ;
    *p = d->next;
    clear_dir(d);
    free(d->path);
    free(d);
}

/** Find the listing of a path's first `len` bytes. */
static struct dir *find_dir(uint32_t drive, const char *path, size_t len)
{
    struct dir *d;

    for (d = dirs; d; d = d->next)
        if (d->drive == drive && strlen(d->path) == len && memcmp(d->path, path, len) == 0)
            return d;
    return NULL;
}

/** Add an entry. Returns it, with its name, or NULL. */
static struct cache_entry *add_entry(struct dir *d, const char *name, size_t len)
{
    struct cache_entry *e;
    char *copy = strndup(name, len);

    if (copy && d->n % 64 == 0) {
        e = realloc(d->entry, (d->n + 64) * sizeof(*e));
        if (!e) {
            free(copy);
            return NULL;
        }
        d->entry = e;
    }
    if (!copy)
        return NULL;
    e = &d->entry[d->n++];
    memset(e, 0, sizeof(*e));
    e->name = copy;
    return e;
}

/**
 * Read what the client listed, `count` entries by the connection's count. A
 * name that no file here can have is left out but counted in d->hidden, and
 * so is one that finds no memory; the listing is whole when every entry came
 * and could be read.
 */
static void parse(struct dir *d, const uint8_t *data, size_t len, uint64_t count)
{
    uint64_t seen = 0;

    while (len >= sizeof(struct rdp_file_entry)) {
        const char *name = (const char *)data + sizeof(struct rdp_file_entry);
        struct rdp_file_entry f;
        struct cache_entry *e = NULL;

        memcpy(&f, data, sizeof(f));
        if (f.len > RDP_FILE_PATH || RDP_FILE_ENTRY_SIZE(f.len) > len)
            return;
        if (f.len && f.len <= 255 && !memchr(name, '/', f.len) && !memchr(name, '\0', f.len) &&
            !(f.len <= 2 && memcmp(name, "..", f.len) == 0))
            e = add_entry(d, name, f.len);
        if (e) {
            e->size = f.size;
            e->mtime_ns = f.mtime_ns;
            e->dir = f.dir != 0;
            e->readonly = f.readonly != 0;
        } else {
            d->hidden++;
        }
        seen++;
        data += RDP_FILE_ENTRY_SIZE(f.len);
        len -= RDP_FILE_ENTRY_SIZE(f.len);
    }
    d->whole = !len && seen == count;
}

/** Drop the oldest listing when there are too many. */
static void make_room(void)
{
    struct dir *d, *last = NULL;
    int n = 0;

    for (d = dirs; d; d = d->next, n++)
        if (!d->loading)
            last = d;
    if (n >= MAX_DIRS && last)
        remove_dir(last);
}

/**
 * Have the listing of a path's first `len` bytes, with the lock held before
 * and after but not while the client is asked. `fresh` wants one made now.
 * Returns 0 with it in *out, or -errno.
 */
static int load(uint32_t drive, const char *path, size_t len, int fresh, struct dir **out)
{
    struct dir *d;
    uint8_t *data = NULL;
    size_t size = 0;
    uint64_t count = 0;
    long long began, took;
    int err;

    while ((d = find_dir(drive, path, len)) && d->loading)
        pthread_cond_wait(&loaded, &lock);
    if (d && !fresh && now_ms() < d->until_ms) {
        *out = d;
        return 0;
    }
    if (!d) {
        make_room();
        d = calloc(1, sizeof(*d));
        if (!d || !(d->path = strndup(path, len))) {
            free(d);
            return -ENOMEM;
        }
        d->drive = drive;
        d->next = dirs;
        dirs = d;
    }
    d->loading = 1;
    d->changed = 0;
    pthread_mutex_unlock(&lock);
    began = now_ms();
    err = cache_fetch(drive, d->path, &data, &size, &count);
    took = now_ms() - began;
    pthread_mutex_lock(&lock);
    d->loading = 0;
    pthread_cond_broadcast(&loaded);
    if (err) {
        remove_dir(d);
        return err;
    }
    clear_dir(d);
    parse(d, data, size, count);
    free(data);
    d->until_ms = d->changed ? 0 : now_ms() + GOOD_MS + took * GOOD_PART;
    *out = d;
    return 0;
}

/** Split a path into its directory's length and its name. */
static const char *split(const char *path, size_t *len)
{
    const char *slash = strrchr(path, '/');

    *len = slash ? (size_t)(slash - path) : 0;
    return slash ? slash + 1 : path;
}

/** Find a name in a listing. */
static struct cache_entry *find_entry(struct dir *d, const char *name)
{
    size_t i;

    for (i = 0; i < d->n; i++)
        if (strcmp(d->entry[i].name, name) == 0)
            return &d->entry[i];
    return NULL;
}

int cache_find(uint32_t drive, const char *path, struct cache_entry *e)
{
    const struct cache_entry *found;
    struct dir *d;
    size_t len;
    const char *name = split(path, &len);
    int err;

    pthread_mutex_lock(&lock);
    err = load(drive, path, len, 0, &d);
    if (!err) {
        found = find_entry(d, name);
        if (found)
            *e = *found;
        else
            err = -ENOENT;
        e->name = NULL;
    }
    pthread_mutex_unlock(&lock);
    return err;
}

int cache_each(uint32_t drive, const char *path, void (*fn)(void *arg, const struct cache_entry *e),
               void *arg)
{
    struct dir *d;
    size_t i;
    int err;

    pthread_mutex_lock(&lock);
    err = load(drive, path, strlen(path), 0, &d);
    for (i = 0; !err && i < d->n; i++)
        fn(arg, &d->entry[i]);
    pthread_mutex_unlock(&lock);
    return err;
}

int cache_empty(uint32_t drive, const char *path)
{
    struct dir *d;
    int err;

    pthread_mutex_lock(&lock);
    err = load(drive, path, strlen(path), 1, &d);
    if (!err && (d->n || d->hidden))
        err = -ENOTEMPTY;
    else if (!err && !d->whole)
        err = -EIO;
    pthread_mutex_unlock(&lock);
    return err;
}

/**
 * Find the entry of a path in the listing that is there, to change it, with
 * the lock held. A listing on its way is marked, since it may have missed the
 * change.
 */
static struct cache_entry *find_kept(uint32_t drive, const char *path, struct dir **out)
{
    size_t len;
    const char *name = split(path, &len);
    struct dir *d = find_dir(drive, path, len);

    *out = d && !d->loading ? d : NULL;
    if (d && d->loading)
        d->changed = 1;
    return *out ? find_entry(d, name) : NULL;
}

void cache_put(uint32_t drive, const char *path, int dir)
{
    struct cache_entry *e;
    struct timespec now;
    struct dir *d;
    size_t len;
    const char *name = split(path, &len);

    clock_gettime(CLOCK_REALTIME, &now);
    pthread_mutex_lock(&lock);
    e = find_kept(drive, path, &d);
    if (d && !e)
        e = add_entry(d, name, strlen(name));
    if (e) {
        e->size = 0;
        e->dir = dir;
        e->readonly = 0;
        e->mtime_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    }
    pthread_mutex_unlock(&lock);
}

void cache_forget(uint32_t drive, const char *path)
{
    size_t len = strlen(path);
    struct dir *d, *next;

    pthread_mutex_lock(&lock);
    if (find_kept(drive, path, &d) || d)
        d->until_ms = 0;
    /* What was listed at the path and under it is of another file now. */
    for (d = dirs; d; d = next) {
        next = d->next;
        if (d->drive != drive || strncmp(d->path, path, len) != 0 ||
            (d->path[len] && d->path[len] != '/'))
            continue;
        if (d->loading)
            d->changed = 1;
        else
            remove_dir(d);
    }
    pthread_mutex_unlock(&lock);
}

void cache_size(uint32_t drive, const char *path, uint64_t size)
{
    struct cache_entry *e;
    struct dir *d;

    pthread_mutex_lock(&lock);
    e = find_kept(drive, path, &d);
    if (e)
        e->size = size;
    pthread_mutex_unlock(&lock);
}

void cache_grow(uint32_t drive, const char *path, uint64_t size)
{
    struct cache_entry *e;
    struct timespec now;
    struct dir *d;

    clock_gettime(CLOCK_REALTIME, &now);
    pthread_mutex_lock(&lock);
    e = find_kept(drive, path, &d);
    if (e) {
        if (e->size < size)
            e->size = size;
        e->mtime_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    }
    pthread_mutex_unlock(&lock);
}

void cache_time(uint32_t drive, const char *path, int64_t mtime_ns)
{
    struct cache_entry *e;
    struct dir *d;

    pthread_mutex_lock(&lock);
    e = find_kept(drive, path, &d);
    if (e)
        e->mtime_ns = mtime_ns;
    pthread_mutex_unlock(&lock);
}

void cache_drop(uint32_t drive)
{
    struct dir *d, *next;

    pthread_mutex_lock(&lock);
    for (d = dirs; d; d = next) {
        next = d->next;
        if (d->drive != drive)
            continue;
        if (d->loading)
            d->changed = 1;
        else
            remove_dir(d);
    }
    pthread_mutex_unlock(&lock);
}
