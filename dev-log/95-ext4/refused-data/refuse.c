/*
 * refuse.c: have the disks of a QEMU guest refuse the writes that the guest
 * marks, whichever blocks its file system chose for them.
 *
 * Preloaded into a QEMU whose disks have aio=threads, it takes the place of the
 * calls by which a thread of QEMU's writes and flushes. What a disk refuses is
 * the end of its file's name:
 *
 *   -data     a write with a sector that begins with REFUSED_DATA, or on KRFFS
 *             one that holds it, as often as it comes;
 *   -log      a write into the journal's blocks that holds REFUSED_NAME, or its
 *             first letters in UTF-16, as FAT and exFAT keep a name;
 *   -place    a write anywhere else that holds it;
 *   -flush    the first flush after a write with a sector that begins with
 *             ARM_THE_FLUSH.
 *
 * REFUSE_LOG names the first byte of the journal of each such disk and the byte
 * after its last, as `ext4-log=4096-8192,`. A refused call is EIO and changes
 * nothing. The bytes that a disk refused are kept in no other way, so a guest
 * killed at any moment leaves what the disk took.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define SECTOR 512

static int armed; /* a flush of the disk that is named -flush is to fail */

/** The name of the file behind `fd` after its last slash, into `name`. */
static const char *name_of(int fd, char *name, size_t len)
{
    char link[40];
    const char *slash;
    ssize_t n;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, name, len - 1);
    name[n > 0 ? n : 0] = 0;
    slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

/** Where the `len` bytes at `b` have the name that no disk takes, or NULL. */
static const char *name_in(const char *b, size_t len)
{
    const char *p = memmem(b, len, "REFUSED_NAME", 12);

    return p ? p : memmem(b, len, "R\0E\0F\0U\0S\0", 10);
}

static int ends(const char *name, const char *with)
{
    size_t n = strlen(name), w = strlen(with);

    return n >= w && strcmp(name + n - w, with) == 0;
}

/** Whether byte `at` of the disk `name` is in its journal. */
static int in_log(const char *name, off_t at)
{
    const char *all = getenv("REFUSE_LOG"), *p = all ? strstr(all, name) : NULL;
    long long from, to;

    return p && sscanf(p + strlen(name), "=%lld-%lld", &from, &to) == 2 && at >= from && at < to;
}

/** Whether one of the `len` bytes at `b` is the first of `word`: of a sector's,
 * or on KRFFS, whose files begin anywhere in one, of any. */
static int marked(const char *name, const char *b, size_t len, const char *word)
{
    size_t n = strlen(word), k;

    if (strncmp(name, "krffs", 5) == 0)
        return memmem(b, len, word, n) != NULL;
    for (k = 0; k + SECTOR <= len; k += SECTOR) {
        if (memcmp(b + k, word, n) == 0)
            return 1;
    }
    return 0;
}

/** Whether the disk behind `fd` refuses the bytes of `iov`, for its byte `at`. */
static int refuses(int fd, const struct iovec *iov, int count, off_t at)
{
    char path[512];
    const char *name = name_of(fd, path, sizeof(path));
    int data = ends(name, "-data"), flush = ends(name, "-flush");
    int log = ends(name, "-log"), place = ends(name, "-place");
    int i;

    if (!data && !flush && !log && !place)
        return 0;
    for (i = 0; i < count; at += iov[i++].iov_len) {
        const char *b = iov[i].iov_base;

        if (log || place) {
            const char *p = name_in(b, iov[i].iov_len);

            if (p && in_log(name, at + (p - b)) == log)
                return 1;
            continue;
        }
        if (data && marked(name, b, iov[i].iov_len, "REFUSED_DATA"))
            return 1;
        if (flush && marked(name, b, iov[i].iov_len, "ARM_THE_FLUSH"))
            __atomic_store_n(&armed, 1, __ATOMIC_SEQ_CST);
    }
    return 0;
}

#define WRITE(name, buffer, size, vector, vectors)                                      \
    ssize_t name(int fd, buffer, size, off_t at)                                        \
    {                                                                                   \
        static ssize_t (*real)(int, buffer, size, off_t);                               \
        struct iovec one = {(void *)b, (size_t)n};                                      \
                                                                                        \
        (void)one;                                                                      \
        if (!real)                                                                      \
            real = (ssize_t(*)(int, buffer, size, off_t))dlsym(RTLD_NEXT, #name);       \
        if (refuses(fd, vector, vectors, at)) {                                         \
            errno = EIO;                                                                \
            return -1;                                                                  \
        }                                                                               \
        return real(fd, b, n, at);                                                      \
    }

WRITE(pwrite, const void *b, size_t n, &one, 1)
WRITE(pwrite64, const void *b, size_t n, &one, 1)
WRITE(pwritev, const struct iovec *b, int n, b, n)
WRITE(pwritev64, const struct iovec *b, int n, b, n)

int fdatasync(int fd)
{
    char path[512];

    if (ends(name_of(fd, path, sizeof(path)), "-flush") &&
        __atomic_exchange_n(&armed, 0, __ATOMIC_SEQ_CST)) {
        errno = EIO;
        return -1;
    }
    return 0;
}
