/*
 * writes.c: a library to preload, which records each write and flush that a
 * program makes to the file WRITES_OF in the file WRITES_TO: the place and the
 * length in 64 bits each, then the bytes. A length of 0 is a flush.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int record = -1; /* WRITES_TO, or -1 when nothing is recorded */
static struct stat target;

/** Find the file whose writes are recorded, before the program starts. */
__attribute__((constructor)) static void start(void)
{
    const char *of = getenv("WRITES_OF"), *to = getenv("WRITES_TO");

    if (of != NULL && to != NULL && stat(of, &target) == 0)
        record = open(to, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
}

/** Say whether `fd` is the file whose writes are recorded. */
static int ours(int fd)
{
    struct stat st;

    return record >= 0 && fstat(fd, &st) == 0 && st.st_dev == target.st_dev &&
           st.st_ino == target.st_ino;
}

/** Call the C library's write. */
static ssize_t real_write(int fd, const void *bytes, size_t n)
{
    static ssize_t (*next)(int, const void *, size_t);

    if (next == NULL)
        next = (ssize_t (*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
    return next(fd, bytes, n);
}

/** Record `n` bytes written at `at`, or a flush. */
static void note(uint64_t at, uint64_t n, const void *bytes)
{
    uint64_t head[2] = {at, n};

    if (real_write(record, head, sizeof(head)) != sizeof(head) ||
        (n != 0 && real_write(record, bytes, n) != (ssize_t)n))
        abort();
}

ssize_t write(int fd, const void *bytes, size_t n)
{
    off_t at = ours(fd) ? lseek(fd, 0, SEEK_CUR) : -1;
    ssize_t wrote = real_write(fd, bytes, n);

    if (at >= 0 && wrote > 0)
        note((uint64_t)at, (uint64_t)wrote, bytes);
    return wrote;
}

ssize_t pwrite64(int fd, const void *bytes, size_t n, off64_t at)
{
    static ssize_t (*next)(int, const void *, size_t, off64_t);
    ssize_t wrote;

    if (next == NULL)
        next = (ssize_t (*)(int, const void *, size_t, off64_t))dlsym(RTLD_NEXT, "pwrite64");
    wrote = next(fd, bytes, n, at);
    if (wrote > 0 && ours(fd))
        note((uint64_t)at, (uint64_t)wrote, bytes);
    return wrote;
}

ssize_t pwrite(int fd, const void *bytes, size_t n, off_t at)
{
    return pwrite64(fd, bytes, n, at);
}

int fsync(int fd)
{
    static int (*next)(int);

    if (next == NULL)
        next = (int (*)(int))dlsym(RTLD_NEXT, "fsync");
    if (ours(fd))
        note(0, 0, NULL);
    return next(fd);
}

/** Refuse, so that the program writes its zeros and they are recorded. */
int fallocate64(int fd, int mode, off64_t at, off64_t n)
{
    (void)fd;
    (void)mode;
    (void)at;
    (void)n;
    errno = EOPNOTSUPP;
    return -1;
}

int fallocate(int fd, int mode, off_t at, off_t n)
{
    return fallocate64(fd, mode, at, n);
}
