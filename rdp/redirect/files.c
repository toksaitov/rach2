/*
 * files.c: rdp-files, the user's program that shows the files of the client
 * connected to the session: its shared drives under drives/ and the files it
 * copied under clipboard/, in a FUSE file system that only the user enters.
 * It also reads the desktop's files that the client pastes.
 *
 * The session starts it with the connection's socket on descriptor 3 and it
 * ends with that socket. One thread receives; the threads that serve the file
 * system ask the connection and wait for their answers; one more reads the
 * desktop's files, apart from the first, since such a file may lie on a
 * drive shown here.
 */

#define _GNU_SOURCE
#define FUSE_USE_VERSION 35
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <fuse.h>

#include "cache.h"
#include "local.h"
#include "proto.h"
#include "wire.h"

#define SOCK       3
/* The pieces of one read or write that are on their way at once. */
#define PIECES     4
/* How long the client may keep silent before a question fails. */
#define SILENT_S   60
/* The lists of copied files that are kept, above what the connection keeps. */
#define MAX_COPIES 8

/** A question to the connection that waits for its answer. */
struct ask {
    struct ask *next;
    uint32_t id;
    int done;
    int error;
    uint64_t value, other;
    uint8_t *data;
    size_t len;
    time_t heard; /* when a part of the answer last came */
    int patient;  /* waits through an interrupt: a write, whose outcome counts */
    int unknown;  /* it failed with its outcome unheard: the client may still act */
};

/** A file or directory that the client copied. */
struct pasted {
    char *path;     /* from the list's top, with slashes */
    uint32_t index; /* its place in the client's list */
    int dir;
    uint64_t size;    /* UINT64_MAX until it is asked for */
    int64_t mtime_ns; /* INT64_MIN when the client did not say */
};

/** A list of them, in the order of their paths once it is complete. */
struct paste {
    struct paste *next;
    uint32_t id;
    int complete;
    int refused;    /* a path climbs out of it with `..`, so it is shown empty */
    uint32_t count; /* that came, those left out too */
    struct pasted *file;
    size_t n;
};

/** A drive of the client's. */
struct drive {
    struct drive *next;
    uint32_t id;
    char name[256]; /* empty after removal */
    int writing;    /* a write or truncate holds this entry */
    int lost;       /* an unanswered change may still reach the client */
};

/** What a path in the file system names. */
struct place {
    enum { TOP, DRIVES, DRIVE, CLIPBOARD, PASTE } kind;
    uint32_t id;      /* the drive's or the list's */
    const char *rest; /* the path in it, "" for its top */
};

/**
 * A file of a drive that is open for writing, by its name now: a rename here
 * moves it, and the removal of its name leaves it with none, so that a file
 * made later under the old name is another.
 */
struct open_file {
    struct open_file *next;
    uint32_t drive;
    int users;     /* the handles that write it */
    uint64_t size; /* its length, as the writes here left it */
    char *path;    /* NULL once it has no name here */
};

/** An open file: of a drive, or of a list. */
struct handle {
    struct place at;        /* without its path */
    uint32_t handle;        /* the client's number, or the place in its list */
    struct open_file *file; /* what it writes, or NULL when it only reads */
};

/** Work for the thread that reads the desktop's files. */
struct job {
    struct job *next;
    uint32_t type;           /* RDP_FILE_COPY or RDP_FILE_FETCH */
    struct rdp_file_ask ask; /* of a fetch */
    uint32_t id, gone;       /* of a copy */
    char *uris;
    size_t len;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t answered; /* an answer came, or a part of one */
static pthread_cond_t write_done = PTHREAD_COND_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static struct ask *asks;
static uint32_t next_id = 1;
static struct drive *drives;
static struct paste *pastes;
static struct open_file *open_files;
static struct job *jobs, **last_job = &jobs;
static struct fuse *fs; /* NULL when nothing could be mounted */
static time_t started;

/** Seconds of the monotonic clock. */
static time_t now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/** Put a question to the connection, with its path or data after it. The
 * answer is had by finish_ask(). Returns NULL without memory. */
static struct ask *start_ask(struct rdp_file_ask *q, const void *data, size_t len)
{
    struct ask *a = calloc(1, sizeof(*a));

    if (!a)
        return NULL;
    pthread_mutex_lock(&lock);
    a->id = q->id = next_id++ & 0x7fffffff;
    a->heard = now_s();
    a->next = asks;
    asks = a;
    pthread_mutex_unlock(&lock);
    if (rdp_msg_send_head(SOCK, RDP_FILE_ASK, 0, q, sizeof(*q), data, len) < 0) {
        pthread_mutex_lock(&lock);
        a->done = 1;
        a->error = EIO;
        a->unknown = 1;
        pthread_mutex_unlock(&lock);
    }
    return a;
}

/**
 * Wait for an answer and free the question. Its data goes to *data, for the
 * caller to free, when that is wanted. Returns 0 or -errno, -EINTR when the
 * program that waits was interrupted and the question is not patient, and
 * -ETIMEDOUT when the client kept silent for SILENT_S. *unknown, when given,
 * is set when the question failed with its outcome unheard.
 */
static int finish_ask_as(struct ask *a, uint64_t *value, uint64_t *other, uint8_t **data,
                         size_t *len, int *unknown)
{
    struct ask **p;
    int err;

    if (!a)
        return -ENOMEM;
    pthread_mutex_lock(&lock);
    while (!a->done) {
        struct timespec until;
        int stop;

        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec++;
        pthread_cond_timedwait(&answered, &lock, &until);
        stop = !a->patient && fuse_interrupted();
        if (!a->done && (stop || now_s() - a->heard > SILENT_S)) {
            a->error = stop ? EINTR : ETIMEDOUT;
            a->unknown = 1;
            break;
        }
    }
    for (p = &asks; *p != a; p = &(*p)->next)
        ;
    *p = a->next;
    pthread_mutex_unlock(&lock);
    err = -a->error;
    if (value)
        *value = a->value;
    if (other)
        *other = a->other;
    if (unknown)
        *unknown = a->unknown;
    if (data && !err) {
        *data = a->data;
        *len = a->len;
        a->data = NULL;
    }
    free(a->data);
    free(a);
    return err;
}

/** Wait for an answer as finish_ask_as() does, and free the question. */
static int finish_ask(struct ask *a, uint64_t *value, uint64_t *other, uint8_t **data, size_t *len)
{
    return finish_ask_as(a, value, other, data, len, NULL);
}

/** Ask something of a path on a drive and wait. Returns 0 or -errno. */
static int ask_path(struct rdp_file_ask *q, const char *path, uint64_t *value, uint64_t *other)
{
    return finish_ask(start_ask(q, path, strlen(path) + 1), value, other, NULL, NULL);
}

/** List a directory of a drive for the cache. */
int cache_fetch(uint32_t drive, const char *path, uint8_t **data, size_t *len, uint64_t *count)
{
    struct rdp_file_ask q = {.op = RDP_FILE_LIST, .drive = drive};

    return finish_ask(start_ask(&q, path, strlen(path) + 1), count, NULL, data, len);
}

/** Find the drive of a name, with the lock held. */
static struct drive *find_drive(const char *name, size_t len)
{
    struct drive *d;

    for (d = drives; d; d = d->next)
        if (d->name[0] && strlen(d->name) == len && memcmp(d->name, name, len) == 0)
            return d;
    return NULL;
}

/** Find the link to a drive by its client ID, with the lock held. */
static struct drive **drive_link(uint32_t id)
{
    struct drive **p;

    for (p = &drives; *p && (*p)->id != id; p = &(*p)->next)
        ;
    return p;
}

/** Drop a removed drive once it has no writer or unanswered change. */
static void forget_drive(struct drive **p)
{
    struct drive *d = *p;

    if (d && !d->name[0] && !d->writing && !d->lost) {
        *p = d->next;
        free(d);
    }
}

/**
 * Reserve the drive for a write or truncate. Return its entry through *out,
 * held until end_write(), or -errno. An unanswered change blocks further
 * writes even after close or rename, since names do not identify client
 * files and a directory listing can precede a late write.
 */
static int begin_write(uint32_t id, struct drive **out)
{
    struct drive *d;
    int err = 0;

    pthread_mutex_lock(&lock);
    while ((d = *drive_link(id)) && d->name[0] && !d->lost && d->writing)
        pthread_cond_wait(&write_done, &lock);
    if (!d || !d->name[0])
        err = -ENODEV;
    else if (d->lost)
        err = -EIO;
    else {
        d->writing = 1;
        *out = d;
    }
    pthread_mutex_unlock(&lock);
    return err;
}

/** Release the drive with its outcome, with the lock held. */
static void end_write(struct drive *d, int lost)
{
    d->lost = lost;
    d->writing = 0;
    forget_drive(drive_link(d->id));
    pthread_cond_broadcast(&write_done);
}

/** Find a complete list by its number, with the lock held. */
static struct paste *find_paste(uint32_t id)
{
    struct paste *p;

    for (p = pastes; p; p = p->next)
        if (p->id == id)
            return p->complete ? p : NULL;
    return NULL;
}

/** Find what a path names down to its drive or list. Returns 0 or -ENOENT. */
static int locate(const char *path, struct place *at)
{
    static const char drives_dir[] = "/drives", clip_dir[] = "/clipboard";
    const char *name, *end;
    char *rest;
    int err = 0;

    memset(at, 0, sizeof(*at));
    at->rest = "";
    if (strcmp(path, "/") == 0)
        at->kind = TOP;
    else if (strcmp(path, drives_dir) == 0)
        at->kind = DRIVES;
    else if (strcmp(path, clip_dir) == 0)
        at->kind = CLIPBOARD;
    else if (strncmp(path, drives_dir, sizeof(drives_dir) - 1) == 0 &&
             path[sizeof(drives_dir) - 1] == '/')
        at->kind = DRIVE;
    else if (strncmp(path, clip_dir, sizeof(clip_dir) - 1) == 0 &&
             path[sizeof(clip_dir) - 1] == '/')
        at->kind = PASTE;
    else
        return -ENOENT;
    if (at->kind != DRIVE && at->kind != PASTE)
        return 0;
    name = path + (at->kind == DRIVE ? sizeof(drives_dir) : sizeof(clip_dir));
    end = strchrnul(name, '/');
    at->rest = *end ? end + 1 : end;
    pthread_mutex_lock(&lock);
    if (at->kind == DRIVE) {
        struct drive *d = find_drive(name, (size_t)(end - name));

        err = d ? 0 : -ENOENT;
        at->id = d ? d->id : 0;
    } else {
        at->id = (uint32_t)strtoul(name, &rest, 10);
        err = rest == end && *name >= '1' && *name <= '9' && find_paste(at->id) ? 0 : -ENOENT;
    }
    pthread_mutex_unlock(&lock);
    return err;
}

/** Find a path on a drive. A place elsewhere is not to be changed: -EROFS. */
static int locate_drive(const char *path, struct place *at)
{
    int err = locate(path, at);

    if (err)
        return err;
    return at->kind == DRIVE ? 0 : -EROFS;
}

/** Order the files of a list by path. */
static int by_path(const void *a, const void *b)
{
    return strcmp(((const struct pasted *)a)->path, ((const struct pasted *)b)->path);
}

/** Find a file of a list, with the lock held. */
static struct pasted *find_pasted(uint32_t id, const char *path)
{
    struct paste *p = find_paste(id);
    struct pasted key = {.path = (char *)path};

    return p ? bsearch(&key, p->file, p->n, sizeof(key), by_path) : NULL;
}

/** Fill in what every file here has in common. A `mtime_ns` of INT64_MIN,
 * which the client did not give, shows as the time the mount began. */
static void fill_stat(struct stat *st, int dir, int readonly, uint64_t size, int64_t mtime_ns)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? S_IFDIR | (readonly ? 0500 : 0700) : S_IFREG | (readonly ? 0400 : 0600);
    st->st_nlink = 1;
    st->st_uid = getuid();
    st->st_gid = getgid();
    st->st_size = (off_t)(dir ? 0 : size);
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_blksize = RDP_FILE_CHUNK;
    if (mtime_ns == INT64_MIN)
        mtime_ns = (int64_t)started * 1000000000;
    st->st_mtim.tv_sec = mtime_ns / 1000000000;
    st->st_mtim.tv_nsec = mtime_ns % 1000000000;
    if (st->st_mtim.tv_nsec < 0) {
        st->st_mtim.tv_sec--;
        st->st_mtim.tv_nsec += 1000000000;
    }
    st->st_atim = st->st_ctim = st->st_mtim;
}

/** The attributes of a file of a list, whose length the client may have to be
 * asked for. Its mode lets the owner write, though nobody can here, since a
 * copy of it takes the mode with it. */
static int stat_pasted(const struct place *at, struct stat *st)
{
    struct rdp_file_ask q = {.op = RDP_FILE_PASTED, .drive = at->id};
    struct pasted *f, copy;
    uint64_t size;
    int err;

    pthread_mutex_lock(&lock);
    f = find_pasted(at->id, at->rest);
    if (f)
        copy = *f;
    pthread_mutex_unlock(&lock);
    if (!f)
        return -ENOENT;
    if (!copy.dir && copy.size == UINT64_MAX) {
        q.handle = copy.index;
        err = finish_ask(start_ask(&q, NULL, 0), &size, NULL, NULL, NULL);
        if (err)
            return err;
        copy.size = size;
        pthread_mutex_lock(&lock);
        f = find_pasted(at->id, at->rest);
        if (f)
            f->size = size;
        pthread_mutex_unlock(&lock);
    }
    fill_stat(st, copy.dir, 0, copy.size, copy.mtime_ns);
    return 0;
}

/** Find the file open for writing that has a path now, with the lock held. */
static struct open_file *find_open(uint32_t drive, const char *path)
{
    struct open_file *f;

    for (f = open_files; f; f = f->next)
        if (f->drive == drive && f->path && strcmp(f->path, path) == 0)
            return f;
    return NULL;
}

/** Whether `path` is `top` or lies under it. */
static int under(const char *path, const char *top)
{
    size_t len = strlen(top);

    return strncmp(path, top, len) == 0 && (!path[len] || path[len] == '/');
}

/**
 * Take the name away from each open file at `path` or under it, which the
 * client removed or gave to another file, with the lock held.
 */
static void unname_open(uint32_t drive, const char *path)
{
    struct open_file *f;

    for (f = open_files; f; f = f->next)
        if (f->drive == drive && f->path && under(f->path, path)) {
            free(f->path);
            f->path = NULL;
        }
}

/**
 * Move the open files at `from` and under it to `to`, which replaced what was
 * there, after the client renamed it. Takes the lock.
 */
static void rename_open(uint32_t drive, const char *from, const char *to)
{
    size_t len = strlen(from);
    struct open_file *f;

    if (strcmp(from, to) == 0)
        return;
    pthread_mutex_lock(&lock);
    unname_open(drive, to);
    for (f = open_files; f; f = f->next) {
        char *path;

        if (f->drive != drive || !f->path || !under(f->path, from))
            continue;
        if (asprintf(&path, "%s%s", to, f->path + len) < 0)
            path = NULL;
        free(f->path);
        f->path = path;
    }
    pthread_mutex_unlock(&lock);
}

/**
 * The attributes of a file of a drive. The client's list may lag behind what
 * was written, and a shorter length would have the next append overwrite it,
 * so a file open for writing here is as long as its writes left it. After a
 * change whose outcome went unheard, read the directory again and report
 * the larger of its length and the acknowledged writes.
 */
static int stat_drive(const struct place *at, struct stat *st)
{
    struct cache_entry e;
    struct open_file *f;
    struct drive *d;
    int lost;
    int err;

    pthread_mutex_lock(&lock);
    d = *drive_link(at->id);
    lost = d && d->lost;
    pthread_mutex_unlock(&lock);
    if (lost)
        cache_forget(at->id, at->rest);
    err = cache_find(at->id, at->rest, &e);
    if (err)
        return err;
    pthread_mutex_lock(&lock);
    f = find_open(at->id, at->rest);
    if (f && (!lost || f->size > e.size))
        e.size = f->size;
    pthread_mutex_unlock(&lock);
    fill_stat(st, e.dir, e.readonly && !e.dir, e.size, e.mtime_ns);
    return 0;
}

/**
 * FUSE's getattr: the attributes of a path, from the cache of the client's
 * listings, the lengths that writes here left, or the client's list of a
 * copy. Returns 0 or -errno: -ENOENT for a name the client does not list.
 */
static int files_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    struct place at;
    int err = locate(path, &at);

    (void)fi;
    if (err)
        return err;
    if (!at.rest[0]) {
        fill_stat(st, 1, at.kind != DRIVE, 0, INT64_MIN);
        return 0;
    }
    return at.kind == PASTE ? stat_pasted(&at, st) : stat_drive(&at, st);
}

/** What readdir passes to each_entry(). */
struct filling {
    void *buf;
    fuse_fill_dir_t fill;
};

/** Add an entry of a drive's directory to a listing. */
static void each_entry(void *arg, const struct cache_entry *e)
{
    struct filling *f = arg;

    f->fill(f->buf, e->name, NULL, 0, 0);
}

/** List the files directly in a directory of a list. */
static void list_pasted(const struct place *at, struct filling *f)
{
    size_t len = strlen(at->rest), i;
    struct paste *p = find_paste(at->id);

    for (i = 0; p && i < p->n; i++) {
        const char *name = p->file[i].path;

        if (len) {
            if (strncmp(name, at->rest, len) != 0 || name[len] != '/')
                continue;
            name += len + 1;
        }
        if (!strchr(name, '/'))
            f->fill(f->buf, name, NULL, 0, 0);
    }
}

/**
 * FUSE's readdir: the names of a directory, all at once, from the cache of
 * the client's listings for a drive's directory and from the lists of copies
 * for the rest. Returns 0 or -errno.
 */
static int files_readdir(const char *path, void *buf, fuse_fill_dir_t fill, off_t offset,
                         struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    struct filling f = {buf, fill};
    struct place at;
    struct paste *p;
    struct drive *d;
    char name[16];
    int err = locate(path, &at);

    (void)offset;
    (void)fi;
    (void)flags;
    if (err)
        return err;
    fill(buf, ".", NULL, 0, 0);
    fill(buf, "..", NULL, 0, 0);
    if (at.kind == TOP) {
        fill(buf, "drives", NULL, 0, 0);
        fill(buf, "clipboard", NULL, 0, 0);
        return 0;
    }
    if (at.kind == DRIVE)
        return cache_each(at.id, at.rest, each_entry, &f);
    pthread_mutex_lock(&lock);
    if (at.kind == DRIVES) {
        for (d = drives; d; d = d->next)
            if (d->name[0])
                fill(buf, d->name, NULL, 0, 0);
    } else if (at.kind == CLIPBOARD) {
        for (p = pastes; p; p = p->next) {
            snprintf(name, sizeof(name), "%u", p->id);
            if (p->complete)
                fill(buf, name, NULL, 0, 0);
        }
    } else {
        list_pasted(&at, &f);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

/**
 * Remember an open file. One that `writes` joins the others that write the
 * file at its path, which has `size` bytes unless they wrote it longer; one
 * that was just `made` there is another file than theirs. Returns 0 or
 * -ENOMEM.
 */
static int keep_handle(struct fuse_file_info *fi, const struct place *at, uint32_t handle,
                       int writes, int made, uint64_t size)
{
    struct handle *h = calloc(1, sizeof(*h));
    struct open_file *f = NULL;

    if (!h)
        return -ENOMEM;
    h->at = *at;
    h->at.rest = NULL;
    h->handle = handle;
    pthread_mutex_lock(&lock);
    if (writes && made)
        unname_open(at->id, at->rest);
    if (writes && !(f = find_open(at->id, at->rest)) && (f = calloc(1, sizeof(*f)))) {
        f->drive = at->id;
        f->size = size;
        f->path = strdup(at->rest);
        if (!f->path) {
            free(f);
            f = NULL;
        } else {
            f->next = open_files;
            open_files = f;
        }
    }
    if (f)
        f->users++;
    pthread_mutex_unlock(&lock);
    if (writes && !f) {
        free(h);
        return -ENOMEM;
    }
    h->file = f;
    fi->fh = (uintptr_t)h;
    return 0;
}

/** Open a file of a drive with RDP_OPEN_* `flags`. */
static int open_drive(const struct place *at, uint32_t flags, struct fuse_file_info *fi)
{
    struct rdp_file_ask q = {.op = RDP_FILE_OPEN, .drive = at->id, .flags = flags};
    struct cache_entry e = {.size = 0};
    uint64_t handle = 0;
    int err = 0;

    if ((flags & RDP_OPEN_WRITE) && !(flags & RDP_OPEN_CREATE))
        err = cache_find(at->id, at->rest, &e);
    if (!err)
        err = ask_path(&q, at->rest, &handle, NULL);
    if (err)
        return err;
    err = keep_handle(fi, at, (uint32_t)handle, (flags & RDP_OPEN_WRITE) != 0,
                      (flags & RDP_OPEN_CREATE) != 0, e.size);
    if (err) {
        struct rdp_file_ask c = {.op = RDP_FILE_CLOSE, .drive = at->id};

        c.handle = (uint32_t)handle;
        (void)finish_ask(start_ask(&c, NULL, 0), NULL, NULL, NULL, NULL);
    }
    return err;
}

/**
 * FUSE's open: open a drive's file at the client, or a file of a copy, which
 * is only read. The handle in fi->fh is freed by files_release(). Returns 0
 * or -errno: -EROFS for a copy's file opened to write.
 */
static int files_open(const char *path, struct fuse_file_info *fi)
{
    int mode = fi->flags & O_ACCMODE;
    struct pasted *f;
    struct place at;
    uint32_t index = 0;
    int err = locate(path, &at);

    if (err)
        return err;
    if (at.kind == DRIVE)
        return open_drive(
            &at, (mode != O_WRONLY ? RDP_OPEN_READ : 0) | (mode != O_RDONLY ? RDP_OPEN_WRITE : 0),
            fi);
    if (mode != O_RDONLY)
        return -EROFS;
    pthread_mutex_lock(&lock);
    f = find_pasted(at.id, at.rest);
    if (f)
        index = f->index;
    pthread_mutex_unlock(&lock);
    return f ? keep_handle(fi, &at, index, 0, 0, 0) : -ENOENT;
}

/**
 * FUSE's create: make a new file on a drive and open it; the mode is the
 * client's to choose. Returns 0, -EEXIST when the client has the name, or
 * another -errno.
 */
static int files_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct place at;
    int err = locate_drive(path, &at);

    (void)mode;
    if (err)
        return err;
    err = open_drive(&at, RDP_OPEN_READ | RDP_OPEN_WRITE | RDP_OPEN_CREATE, fi);
    if (!err)
        cache_put(at.id, at.rest, 0);
    else if (err == -EEXIST)
        cache_forget(at.id, at.rest);
    return err;
}

/**
 * FUSE's release: close the file at the client and free its handle. Returns 0.
 */
static int files_release(const char *path, struct fuse_file_info *fi)
{
    struct handle *h = (struct handle *)(uintptr_t)fi->fh;
    struct rdp_file_ask q = {.op = RDP_FILE_CLOSE, .drive = h->at.id, .handle = h->handle};
    struct open_file *f = h->file, **p;

    (void)path;
    if (h->at.kind == DRIVE)
        (void)finish_ask(start_ask(&q, NULL, 0), NULL, NULL, NULL, NULL);
    if (f) {
        pthread_mutex_lock(&lock);
        if (--f->users == 0) {
            for (p = &open_files; *p != f; p = &(*p)->next)
                ;
            *p = f->next;
            free(f->path);
            free(f);
        }
        pthread_mutex_unlock(&lock);
    }
    free(h);
    return 0;
}

/**
 * Read into `in`, or write from `out`, `size` bytes at `offset`, in pieces of
 * RDP_FILE_CHUNK. A read keeps PIECES of them on their way at once. A write
 * sends a piece only once the one before it is written whole, and waits for
 * each piece's answer through an interrupt, so that no byte past the count it
 * returns has changed when the client refuses one. Returns the bytes done,
 * fewer than `size` only at the end of the file or after a write that the
 * client refused or left unanswered, or -errno. A write whose piece went
 * unanswered, which the client may still apply, sets *lost_out, when given, and
 * returns the bytes of the pieces before it. A read that fails before the
 * file's end fails whole: FUSE takes a short read for the end and shortens
 * the file it keeps.
 */
static int transfer(const struct handle *h, uint32_t op, char *in, const char *out, size_t size,
                    uint64_t offset, int *lost_out)
{
    struct ask *a[PIECES];
    size_t want[PIECES], sent = 0, done = 0;
    int first = 0, n = 0, err = 0, ended = 0, lost = 0, most = out ? 1 : PIECES;

    while ((!ended && sent < size) || n) {
        uint64_t value = 0;
        uint8_t *data = NULL;
        size_t len = 0;
        int r, unknown = 0;

        while (!ended && sent < size && n < most) {
            struct rdp_file_ask q = {.op = op, .drive = h->at.id, .handle = h->handle};
            int i = (first + n++) % PIECES;

            want[i] = size - sent < RDP_FILE_CHUNK ? size - sent : RDP_FILE_CHUNK;
            q.offset = offset + sent;
            q.size = want[i];
            a[i] = start_ask(&q, out ? out + sent : NULL, out ? want[i] : 0);
            if (out && a[i])
                a[i]->patient = 1;
            sent += want[i];
        }
        r = finish_ask_as(a[first], &value, NULL, &data, &len, &unknown);
        if (out) {
            len = (size_t)value;
            lost |= (r && unknown) || (!r && value > want[first]);
        }
        if (!r && (lost || len > want[first]))
            r = -EIO;
        if (!ended && !r) {
            if (in)
                memcpy(in + done, data, len);
            done += len;
        } else if (!ended) {
            err = r;
        }
        ended |= r || len < want[first];
        free(data);
        first = (first + 1) % PIECES;
        n--;
    }
    if (lost_out)
        *lost_out = lost;
    if (err && !lost && (in || !done))
        return err;
    return (int)done;
}

/**
 * FUSE's read: the bytes at `offset`, fewer only at the end. Returns their
 * count or -errno.
 */
static int files_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi)
{
    const struct handle *h = (const struct handle *)(uintptr_t)fi->fh;

    (void)path;
    return transfer(h, h->at.kind == DRIVE ? RDP_FILE_READ : RDP_FILE_PASTED, buf, NULL, size,
                    (uint64_t)offset, NULL);
}

/**
 * FUSE's write: write at `offset` on the client, and let the file's length
 * here and in the cache grow to what was written. Returns the bytes written,
 * fewer when the client refused a piece, or -errno when it refused the first.
 * A write whose piece went unanswered returns -EIO, whatever the pieces
 * before it wrote, since the client may still apply that one: the file keeps
 * the length those pieces reached, and the drive refuses further writes.
 */
static int files_write(const char *path, const char *buf, size_t size, off_t offset,
                       struct fuse_file_info *fi)
{
    const struct handle *h = (const struct handle *)(uintptr_t)fi->fh;
    struct open_file *f = h->file;
    struct drive *d;
    int lost = 0, n;
    uint64_t end;

    (void)path;
    n = begin_write(h->at.id, &d);
    if (n)
        return n;
    n = transfer(h, RDP_FILE_WRITE, NULL, buf, size, (uint64_t)offset, &lost);
    end = (uint64_t)offset + (uint64_t)(n > 0 ? n : 0);
    pthread_mutex_lock(&lock);
    if (f && n > 0) {
        if (f->size < end)
            f->size = end;
        if (f->path)
            cache_grow(f->drive, f->path, end);
    }
    end_write(d, lost);
    pthread_mutex_unlock(&lock);
    return lost ? -EIO : n;
}

/**
 * FUSE's truncate: set a drive's file's length at the client and here. Returns
 * 0 or -errno.
 */
static int files_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    struct rdp_file_ask q = {.op = RDP_FILE_SIZE, .size = (uint64_t)size};
    struct open_file *f;
    struct drive *d;
    struct ask *a;
    struct place at;
    int lost = 0;
    int err = locate_drive(path, &at);

    (void)fi;
    if (err)
        return err;
    err = begin_write(at.id, &d);
    if (err)
        return err;
    q.drive = at.id;
    a = start_ask(&q, at.rest, strlen(at.rest) + 1);
    if (a)
        a->patient = 1;
    err = finish_ask_as(a, NULL, NULL, NULL, NULL, &lost);
    pthread_mutex_lock(&lock);
    if (!err) {
        f = find_open(at.id, at.rest);
        if (f)
            f->size = (uint64_t)size;
        cache_size(at.id, at.rest, (uint64_t)size);
    }
    end_write(d, lost);
    pthread_mutex_unlock(&lock);
    return lost ? -EIO : err;
}

/** A time for the client, or INT64_MIN for one that stays. */
static int64_t time_ns(const struct timespec *ts)
{
    struct timespec now;

    if (ts->tv_nsec == UTIME_OMIT)
        return INT64_MIN;
    if (ts->tv_nsec == UTIME_NOW) {
        clock_gettime(CLOCK_REALTIME, &now);
        ts = &now;
    }
    return (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec;
}

/**
 * FUSE's utimens: set the times the client keeps of a path. Returns 0 or
 * -errno.
 */
static int files_utimens(const char *path, const struct timespec ts[2], struct fuse_file_info *fi)
{
    struct rdp_file_ask q = {.op = RDP_FILE_TIMES};
    struct place at;
    int err = locate_drive(path, &at);

    (void)fi;
    if (err)
        return err;
    q.drive = at.id;
    q.atime_ns = time_ns(&ts[0]);
    q.mtime_ns = time_ns(&ts[1]);
    err = ask_path(&q, at.rest, NULL, NULL);
    if (!err && q.mtime_ns != INT64_MIN)
        cache_time(at.id, at.rest, q.mtime_ns);
    return err;
}

/** The client's files have no owner or mode here: a change of mode is let
 * pass, so that a copy that keeps modes does not fail. */
static int files_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct place at;

    (void)mode;
    (void)fi;
    return locate_drive(path, &at);
}

/** Nor can they be given away. */
static int files_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    struct place at;
    int err = locate_drive(path, &at);

    (void)fi;
    if (err)
        return err;
    return (uid == (uid_t)-1 || uid == getuid()) && (gid == (gid_t)-1 || gid == getgid()) ? 0
                                                                                          : -EPERM;
}

/**
 * FUSE's mkdir: make a directory on a drive; the mode is the client's. Returns
 * 0 or -errno.
 */
static int files_mkdir(const char *path, mode_t mode)
{
    struct rdp_file_ask q = {.op = RDP_FILE_MKDIR};
    struct place at;
    int err = locate_drive(path, &at);

    (void)mode;
    if (err)
        return err;
    q.drive = at.id;
    err = ask_path(&q, at.rest, NULL, NULL);
    if (!err)
        cache_put(at.id, at.rest, 1);
    return err;
}

/** Remove a directory, after a look that it is empty: FreeRDP's client may
 * take what is in it as well. */
static int files_rmdir(const char *path)
{
    struct rdp_file_ask q = {.op = RDP_FILE_RMDIR};
    struct place at;
    int err = locate_drive(path, &at);

    if (err)
        return err;
    if (!at.rest[0])
        return -EBUSY;
    err = cache_empty(at.id, at.rest);
    if (err)
        return err;
    q.drive = at.id;
    err = ask_path(&q, at.rest, NULL, NULL);
    cache_forget(at.id, at.rest);
    return err;
}

/**
 * FUSE's unlink: remove a file of a drive. A file still open here keeps its
 * handles but no longer has the name. Returns 0 or -errno.
 */
static int files_unlink(const char *path)
{
    struct rdp_file_ask q = {.op = RDP_FILE_UNLINK};
    struct place at;
    int err = locate_drive(path, &at);

    if (err)
        return err;
    q.drive = at.id;
    err = ask_path(&q, at.rest, NULL, NULL);
    if (!err) {
        pthread_mutex_lock(&lock);
        unname_open(at.id, at.rest);
        pthread_mutex_unlock(&lock);
    }
    cache_forget(at.id, at.rest);
    return err;
}

/**
 * FUSE's rename, within one drive, replacing what is at `to` unless
 * RENAME_NOREPLACE: the open files at `from` and under it move with it.
 * Returns 0 or -errno: -EXDEV between drives, -EBUSY for a drive's root,
 * -EINVAL for other flags.
 */
static int files_rename(const char *from, const char *to, unsigned flags)
{
    struct rdp_file_ask q = {.op = RDP_FILE_RENAME};
    struct place a, b;
    size_t n, m;
    char *both;
    int err = locate_drive(from, &a);

    if (!err)
        err = locate_drive(to, &b);
    if (err)
        return err;
    if (a.id != b.id)
        return -EXDEV;
    if (!a.rest[0] || !b.rest[0])
        return -EBUSY;
    if (flags & ~(unsigned)RENAME_NOREPLACE)
        return -EINVAL;
    n = strlen(a.rest) + 1;
    m = strlen(b.rest) + 1;
    both = malloc(n + m);
    if (!both)
        return -ENOMEM;
    memcpy(both, a.rest, n);
    memcpy(both + n, b.rest, m);
    q.drive = a.id;
    q.flags = !(flags & RENAME_NOREPLACE);
    err = finish_ask(start_ask(&q, both, n + m), NULL, NULL, NULL, NULL);
    free(both);
    if (!err)
        rename_open(a.id, a.rest, b.rest);
    cache_forget(a.id, a.rest);
    cache_forget(b.id, b.rest);
    return err;
}

/**
 * FUSE's statfs: a drive's size and free space, as the client says. Returns 0
 * or -errno.
 */
static int files_statfs(const char *path, struct statvfs *st)
{
    struct rdp_file_ask q = {.op = RDP_FILE_SPACE};
    struct place at;
    uint64_t size = 0, avail = 0;
    int err = locate(path, &at);

    if (err)
        return err;
    if (at.kind == DRIVE) {
        q.drive = at.id;
        err = ask_path(&q, "", &size, &avail);
    }
    memset(st, 0, sizeof(*st));
    st->f_bsize = st->f_frsize = 4096;
    st->f_blocks = size / 4096;
    st->f_bfree = st->f_bavail = avail / 4096;
    st->f_namemax = 255;
    return err;
}

/** Let the kernel keep what it was told of a file for a second. */
static void *files_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->entry_timeout = 1;
    cfg->attr_timeout = 1;
    cfg->negative_timeout = 0;
    cfg->nullpath_ok = 0;
    return NULL;
}

static const struct fuse_operations ops = {
    .getattr = files_getattr,
    .readdir = files_readdir,
    .open = files_open,
    .create = files_create,
    .release = files_release,
    .read = files_read,
    .write = files_write,
    .truncate = files_truncate,
    .utimens = files_utimens,
    .chmod = files_chmod,
    .chown = files_chown,
    .mkdir = files_mkdir,
    .rmdir = files_rmdir,
    .unlink = files_unlink,
    .rename = files_rename,
    .statfs = files_statfs,
    .init = files_init,
};

/** Answer the connection. */
static void reply(uint32_t id, int error, uint64_t value, const void *data, size_t len, int more)
{
    struct rdp_file_reply r = {.id = id, .error = error, .value = value};

    rdp_msg_send_head(SOCK, RDP_FILE_REPLY, more ? RDP_MSG_MORE : 0, &r, sizeof(r), data, len);
}

/** A drive came or went. */
static void handle_drive(const struct rdp_file_drive *m)
{
    struct drive *d, **p;
    char name[sizeof(m->name)], shown[sizeof(m->name)], *s;
    int n;

    memcpy(name, m->name, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    for (s = name; *s; s++)
        if (*s == '/' || (unsigned char)*s < ' ')
            *s = '_';
    if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        strcpy(name, "drive");
    cache_drop(m->id);
    pthread_mutex_lock(&lock);
    p = drive_link(m->id);
    d = *p;
    if (!m->present) {
        if (d)
            d->name[0] = '\0';
        forget_drive(p);
        pthread_cond_broadcast(&write_done);
    } else {
        if (!d && (d = calloc(1, sizeof(*d)))) {
            d->id = m->id;
            *p = d;
        }
        if (d) {
            /* Exclude this entry from the search for a unique name. */
            d->name[0] = '\0';
            snprintf(shown, sizeof(shown), "%s", name);
            for (n = 2; find_drive(shown, strlen(shown)); n++)
                snprintf(shown, sizeof(shown), "%.240s (%d)", name, n);
            snprintf(d->name, sizeof(d->name), "%s", shown);
        }
    }
    pthread_mutex_unlock(&lock);
}

/**
 * Whether a path of the client's can be shown: 1 when every name in it is one,
 * 0 when one is empty, `.`, longer than a name may be or has a control
 * character, and -1 when one is `..`, which would climb out of its list.
 */
static int good_path(const char *path)
{
    const char *end;
    int good = 1;

    for (;; path = end + 1) {
        const char *s;
        size_t len;

        end = strchrnul(path, '/');
        len = (size_t)(end - path);
        if (len == 2 && strncmp(path, "..", 2) == 0)
            return -1;
        if (!len || len > 255 || (len == 1 && *path == '.'))
            good = 0;
        for (s = path; s < end; s++)
            if ((unsigned char)*s < ' ' || *s == 0x7f)
                good = 0;
        if (!*end)
            return good;
    }
}

/** Free a list. */
static void free_paste(struct paste *p)
{
    size_t i;

    for (i = 0; i < p->n; i++)
        free(p->file[i].path);
    free(p->file);
    free(p);
}

/**
 * Add the files of a message to a list that nobody sees yet. A path with a
 * `..` refuses the whole list, a path that cannot be shown is left out.
 */
static void add_pasted(struct paste *p, const uint8_t *data, size_t len)
{
    while (len >= sizeof(struct rdp_file_entry)) {
        struct rdp_file_entry e;
        struct pasted *f;
        char *path;
        int good;

        memcpy(&e, data, sizeof(e));
        if (e.len >= RDP_FILE_PATH || RDP_FILE_ENTRY_SIZE(e.len) > len)
            return;
        path = strndup((const char *)data + sizeof(e), e.len);
        data += RDP_FILE_ENTRY_SIZE(e.len);
        len -= RDP_FILE_ENTRY_SIZE(e.len);
        p->count++;
        good = path ? good_path(path) : 0;
        if (good < 0)
            p->refused = 1;
        if (good <= 0 || p->refused) {
            free(path);
            continue;
        }
        if (p->n % 64 == 0) {
            f = realloc(p->file, (p->n + 64) * sizeof(*f));
            if (!f) {
                free(path);
                return;
            }
            p->file = f;
        }
        f = &p->file[p->n++];
        f->path = path;
        f->index = p->count - 1;
        f->dir = e.dir != 0;
        f->size = e.size;
        f->mtime_ns = e.mtime_ns;
    }
}

/** A part of a list of the client's files came, or a list is to go. */
static void handle_paste(const struct rdp_msg *m)
{
    const struct rdp_file_paste *h = (const void *)m->body;
    struct paste *p, **at;

    pthread_mutex_lock(&lock);
    for (at = &pastes; *at && (*at)->id != h->id; at = &(*at)->next)
        ;
    p = *at;
    if (h->gone) {
        if (p) {
            *at = p->next;
            free_paste(p);
        }
        pthread_mutex_unlock(&lock);
        return;
    }
    if (!p && (p = calloc(1, sizeof(*p)))) {
        p->id = h->id;
        p->next = pastes;
        pastes = p;
    }
    if (p && !p->complete) {
        add_pasted(p, m->body + sizeof(*h), m->hdr.len - sizeof(*h));
        if (!(m->hdr.flags & RDP_MSG_MORE)) {
            while (p->refused && p->n)
                free(p->file[--p->n].path);
            if (p->n)
                qsort(p->file, p->n, sizeof(p->file[0]), by_path);
            p->complete = 1;
        }
    }
    pthread_mutex_unlock(&lock);
    if (!(m->hdr.flags & RDP_MSG_MORE))
        reply(h->id, fs && p && p->n ? 0 : EOPNOTSUPP, 0, NULL, 0, 0);
}

/** A part of an answer came: add it to its question, if that still waits. */
static void handle_reply(const struct rdp_msg *m)
{
    const struct rdp_file_reply *r = (const void *)m->body;
    size_t len = m->hdr.len - sizeof(*r);
    struct ask *a;

    pthread_mutex_lock(&lock);
    for (a = asks; a && a->id != r->id; a = a->next)
        ;
    if (a && !a->done) {
        uint8_t *data = len ? realloc(a->data, a->len + len) : a->data;

        a->heard = now_s();
        if (data || !len) {
            if (len)
                memcpy(data + a->len, m->body + sizeof(*r), len);
            a->data = data;
            a->len += len;
        }
        a->error = data || !len ? r->error : ENOMEM;
        a->value = r->value;
        a->other = r->other;
        a->done = a->error || !(m->hdr.flags & RDP_MSG_MORE);
        pthread_cond_broadcast(&answered);
    }
    pthread_mutex_unlock(&lock);
}

/** Give the reader of the desktop's files something to do. */
static void add_job(const struct job *j)
{
    struct job *copy = malloc(sizeof(*copy));

    if (!copy) {
        free(j->uris);
        return;
    }
    *copy = *j;
    copy->next = NULL;
    pthread_mutex_lock(&lock);
    *last_job = copy;
    last_job = &copy->next;
    pthread_cond_signal(&job_ready);
    pthread_mutex_unlock(&lock);
}

/** A part of the URIs of a desktop's copy came; they are read when all have. */
static void handle_copy(const struct rdp_msg *m)
{
    static struct rdp_msg_buf in;
    struct job j = {.type = RDP_FILE_COPY};
    struct rdp_file_paste h;
    int r;

    in.max = sizeof(h) + RDP_CLIP_FILES_MAX;
    r = rdp_msg_gather(&in, m);
    if (r == 0)
        return;
    if (r > 0 && in.len >= sizeof(h)) {
        memcpy(&h, in.data, sizeof(h));
        j.id = h.id;
        j.gone = h.gone;
        j.len = in.len - sizeof(h);
        j.uris = strndup((const char *)in.data + sizeof(h), j.len);
        if (j.uris)
            add_job(&j);
    }
    rdp_msg_buf_reset(&in);
}

/** List what a copy names for the connection, and keep the list. */
static void make_copy(struct local_copy *copies, const struct job *j)
{
    struct local_copy *c = NULL;
    uint8_t *out;
    size_t used = 0, room = RDP_MSG_MAX_BODY - sizeof(struct rdp_file_reply), f;
    int i, err;

    for (i = 0; i < MAX_COPIES; i++)
        if (copies[i].id == (j->gone ? j->id : 0))
            c = &copies[i];
    if (j->gone) {
        if (c)
            local_copy_free(c);
        return;
    }
    out = malloc(room);
    err = c && out ? local_copy_make(c, j->id, j->uris, strlen(j->uris)) : -ENOMEM;
    for (f = 0; !err && f < c->n; f++) {
        struct rdp_file_entry e = {0};
        size_t len = strlen(c->file[f].name), all = RDP_FILE_ENTRY_SIZE(len);

        if (used + all > room) {
            reply(j->id, 0, 0, out, used, 1);
            used = 0;
        }
        e.size = c->file[f].size;
        e.mtime_ns = c->file[f].mtime_ns;
        e.dir = (uint32_t)c->file[f].dir;
        e.len = (uint32_t)len;
        memset(out + used, 0, all);
        memcpy(out + used, &e, sizeof(e));
        memcpy(out + used + sizeof(e), c->file[f].name, len);
        used += all;
    }
    reply(j->id, -err, 0, out, err ? 0 : used, 0);
    free(out);
}

/** Read a piece of a file of a copy for the connection, or give its length. */
static void read_copy(struct local_copy *copies, const struct rdp_file_ask *q)
{
    static uint8_t buf[RDP_FILE_CHUNK];
    struct local_copy *c = NULL;
    long n;
    int i;

    for (i = 0; i < MAX_COPIES; i++)
        if (copies[i].id && copies[i].id == q->drive)
            c = &copies[i];
    if (!c || q->handle >= c->n || q->size > sizeof(buf)) {
        reply(q->id, ESTALE, 0, NULL, 0, 0);
        return;
    }
    n = q->size ? local_copy_read(c, q->handle, q->offset, buf, q->size) : 0;
    reply(q->id, n < 0 ? (int)-n : 0, c->file[q->handle].size, buf, n > 0 ? (size_t)n : 0, 0);
}

/** The thread that reads the desktop's files. */
static void *reader(void *arg)
{
    static struct local_copy copies[MAX_COPIES];
    int i;

    (void)arg;
    for (i = 0; i < MAX_COPIES; i++)
        copies[i].fd = -1;
    for (;;) {
        struct job *j;

        pthread_mutex_lock(&lock);
        while (!jobs)
            pthread_cond_wait(&job_ready, &lock);
        j = jobs;
        jobs = j->next;
        if (!jobs)
            last_job = &jobs;
        pthread_mutex_unlock(&lock);
        if (j->type == RDP_FILE_COPY)
            make_copy(copies, j);
        else
            read_copy(copies, &j->ask);
        free(j->uris);
        free(j);
    }
    return NULL;
}

/**
 * The thread that receives. When the connection ends it takes the file system
 * away, whatever is open there, and the program ends with it.
 */
static void *receiver(void *arg)
{
    static struct rdp_msg m;

    (void)arg;
    while (rdp_msg_recv(SOCK, &m) > 0) {
        rdp_msg_close_fds(&m);
        if (m.hdr.type == RDP_FILE_REPLY && rdp_msg_fits(&m, sizeof(struct rdp_file_reply))) {
            handle_reply(&m);
        } else if (m.hdr.type == RDP_FILE_DRIVE &&
                   rdp_msg_fits(&m, sizeof(struct rdp_file_drive))) {
            handle_drive((const void *)m.body);
        } else if (m.hdr.type == RDP_FILE_PASTE &&
                   rdp_msg_fits(&m, sizeof(struct rdp_file_paste))) {
            handle_paste(&m);
        } else if (m.hdr.type == RDP_FILE_COPY) {
            handle_copy(&m);
        } else if (m.hdr.type == RDP_FILE_FETCH && rdp_msg_fits(&m, sizeof(struct rdp_file_ask))) {
            struct job j = {.type = RDP_FILE_FETCH};

            memcpy(&j.ask, m.body, sizeof(j.ask));
            add_job(&j);
        }
    }
    if (fs)
        fuse_unmount(fs);
    _exit(0);
}

/** A signal ends the connection's socket, and the receiver does the rest. */
static void on_signal(int sig)
{
    (void)sig;
    shutdown(SOCK, SHUT_RDWR);
}

/** Take away what an rdp-files that was killed left at `dir`. */
static void clear_mount(const char *dir)
{
    struct stat st;
    pid_t pid;

    if (stat(dir, &st) == 0 || errno != ENOTCONN)
        return;
    pid = fork();
    if (pid == 0) {
        execlp("fusermount3", "fusermount3", "-uqz", dir, (char *)NULL);
        _exit(127);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
}

/** Mount the file system at `dir`. Returns 0 or -1 with a line in the log. */
static int mount_files(char *dir)
{
    char name[] = "rdp-files", opt[] = "-o",
         opts[] = "fsname=rdp-client,subtype=rdp,default_permissions";
    char *argv[] = {name, opt, opts, NULL};
    struct fuse_args args = FUSE_ARGS_INIT(3, argv);

    clear_mount(dir);
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
        fprintf(stderr, "rdp-files: %s: %s\n", dir, strerror(errno));
        return -1;
    }
    fs = fuse_new(&args, &ops, sizeof(ops), NULL);
    fuse_opt_free_args(&args);
    if (fs && fuse_mount(fs, dir) < 0) {
        fuse_destroy(fs);
        fs = NULL;
    }
    if (!fs)
        fprintf(stderr, "rdp-files: %s: cannot be mounted; the client's files are not shown\n",
                dir);
    return fs ? 0 : -1;
}

/** rdp-files DIRECTORY, with the connection on descriptor 3. */
int main(int argc, char **argv)
{
    struct fuse_loop_config loop = {.clone_fd = 0, .max_idle_threads = 10};
    struct sigaction sa = {.sa_handler = on_signal};
    pthread_condattr_t attr;
    pthread_t thread;

    if (argc != 2 || fcntl(SOCK, F_GETFD) < 0) {
        fprintf(stderr, "rdp-files: rdp-session starts this program\n");
        return 2;
    }
    fcntl(SOCK, F_SETFD, FD_CLOEXEC);
    started = time(NULL);
    signal(SIGPIPE, SIG_IGN);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&answered, &attr);
    mount_files(argv[1]);
    if (pthread_create(&thread, NULL, reader, NULL) != 0)
        return 1;
    /* Without the file system the desktop's files still go to the client. */
    if (!fs)
        receiver(NULL);
    if (pthread_create(&thread, NULL, receiver, NULL) != 0)
        return 1;
    fuse_loop_mt(fs, &loop);
    /* Someone else unmounted it: what the client copies is no longer shown. */
    for (;;)
        pause();
}
