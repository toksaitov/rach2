/*
 * local.c: what the user copied on the desktop, walked when the client asks
 * for the list of files and read when it asks for their bytes.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "local.h"

/* Windows' list of files has room for paths of 259 UTF-16 units. */
#define NAME_UNITS 259

/** The UTF-16 units a UTF-8 string takes. */
static size_t units(const char *s)
{
    size_t n = 0;

    for (; *s; s++)
        if (((unsigned char)*s & 0xc0) != 0x80)
            n += (unsigned char)*s >= 0xf0 ? 2 : 1;
    return n;
}

/** Undo a URI's percent signs in place. Returns 0, or -1 for a NUL in it. */
static int unescape(char *s)
{
    char *out = s;

    for (; *s; s++) {
        unsigned v;

        if (*s == '%' && sscanf(s + 1, "%2x", &v) == 1 && s[1] && s[2]) {
            if (!v)
                return -1;
            *out++ = (char)v;
            s += 2;
        } else {
            *out++ = *s;
        }
    }
    *out = '\0';
    return 0;
}

/** Add one file or directory. Returns 0 or -errno. */
static int add(struct local_copy *c, const char *path, const char *name, const struct stat *st)
{
    struct local_file *f;

    if (c->n >= RDP_COPY_MAX)
        return -E2BIG;
    if (c->n % 64 == 0) {
        f = realloc(c->file, (c->n + 64) * sizeof(*f));
        if (!f)
            return -ENOMEM;
        c->file = f;
    }
    f = &c->file[c->n];
    f->path = strdup(path);
    f->name = strdup(name);
    f->size = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
    f->mtime_ns = (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
    f->dir = S_ISDIR(st->st_mode);
    if (!f->path || !f->name) {
        free(f->path);
        free(f->name);
        return -ENOMEM;
    }
    c->n++;
    return 0;
}

/** Add what is at `path`, and under it, to the copy as `name`. */
static int walk(struct local_copy *c, const char *path, const char *name, int top)
{
    struct stat st;
    struct dirent *e;
    DIR *d;
    int err;

    if ((top ? stat(path, &st) : lstat(path, &st)) < 0) {
        fprintf(stderr, "rdp-files: copy: %s\n", strerror(errno));
        return 0;
    }
    if ((!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || units(name) > NAME_UNITS ||
        strchr(name, '\\')) {
        fprintf(stderr, "rdp-files: copy: a file that cannot be sent is left out\n");
        return 0;
    }
    err = add(c, path, name, &st);
    if (err || !S_ISDIR(st.st_mode))
        return err;
    d = opendir(path);
    if (!d) {
        fprintf(stderr, "rdp-files: copy: %s\n", strerror(errno));
        return 0;
    }
    while (!err && (e = readdir(d))) {
        char *p = NULL, *n = NULL;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (asprintf(&p, "%s/%s", path, e->d_name) < 0)
            p = NULL;
        if (asprintf(&n, "%s/%s", name, e->d_name) < 0)
            n = NULL;
        err = p && n ? walk(c, p, n, 0) : -ENOMEM;
        free(p);
        free(n);
    }
    closedir(d);
    return err;
}

int local_copy_make(struct local_copy *c, uint32_t id, const char *uris, size_t len)
{
    char *text = strndup(uris, len), *save = NULL, *line;
    int err = 0;

    memset(c, 0, sizeof(*c));
    c->id = id;
    c->fd = -1;
    if (!text)
        return -ENOMEM;
    for (line = strtok_r(text, "\r\n", &save); line && !err; line = strtok_r(NULL, "\r\n", &save)) {
        char *path, *name;
        size_t n;

        if (strncmp(line, "file://", 7) != 0)
            continue; /* a comment, or a word such as GNOME's "copy" */
        path = strchr(line + 7, '/');
        if (!path || (path != line + 7 && strncmp(line + 7, "localhost/", 10) != 0) ||
            unescape(path) < 0)
            continue;
        for (n = strlen(path); n > 1 && path[n - 1] == '/'; n--)
            path[n - 1] = '\0';
        name = strrchr(path, '/') + 1;
        if (*name)
            err = walk(c, path, name, 1);
    }
    free(text);
    if (err)
        local_copy_free(c);
    return err;
}

long local_copy_read(struct local_copy *c, size_t i, uint64_t offset, void *buf, size_t len)
{
    size_t got = 0;

    if (i >= c->n || c->file[i].dir || offset > INT64_MAX)
        return -EINVAL;
    if (c->fd < 0 || c->open != i) {
        if (c->fd >= 0)
            close(c->fd);
        c->open = i;
        c->fd = open(c->file[i].path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (c->fd < 0)
            return -errno;
    }
    while (got < len) {
        ssize_t n = pread(c->fd, (char *)buf + got, len - got, (off_t)(offset + got));

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -errno;
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return (long)got;
}

void local_copy_free(struct local_copy *c)
{
    size_t i;

    for (i = 0; i < c->n; i++) {
        free(c->file[i].path);
        free(c->file[i].name);
    }
    free(c->file);
    if (c->fd >= 0)
        close(c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}
