/**
 * cutdisk: a disk for volpeer that can lose its power, in a library that
 * LD_PRELOAD puts between volpeer and the C library.
 *
 * CUTDISK names a directory. `disk` there stands for /dev/disk0p6 and
 * `proc-disk` for /proc/disk. The disk has a cache: `undo` keeps what lay
 * under each write since the last flush. Each write and each flush is an
 * event, counted in `events`. At the event that `cut` names the power goes:
 * of the writes since the last flush, that event's own among them, each
 * sector has reached the disk or has not, as `seed` draws it; what the
 * machine had in memory, volpeer too, is gone. `rot` names an event from
 * which on the first write leaves one wrong byte, `bad` one that answers with
 * EIO. The numbers are in files, not in the environment, so that a run can
 * change them.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECTOR 512

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int disk = -1;

/** The path of `name` in the directory, in one of a few static buffers. */
static const char *in_dir(const char *name)
{
    static __thread char path[4][512];
    static __thread int turn;

    turn = (turn + 1) % 4;
    snprintf(path[turn], sizeof(path[turn]), "%s/%s", getenv("CUTDISK"), name);
    return path[turn];
}

/** The number in the file `name`, 0 without one. */
static long number(const char *name)
{
    char text[32] = "";
    int fd = openat(AT_FDCWD, in_dir(name), O_RDONLY);

    if (fd >= 0) {
        (void)!read(fd, text, sizeof(text) - 1);
        close(fd);
    }
    return strtol(text, NULL, 10);
}

/** Write `n` as the file `name`. */
static void set_number(const char *name, long n)
{
    char text[32];
    int fd = openat(AT_FDCWD, in_dir(name), O_WRONLY | O_CREAT | O_TRUNC, 0600);

    (void)!write(fd, text, (size_t)snprintf(text, sizeof(text), "%ld\n", n));
    close(fd);
}

/** The C library's pwrite. */
static ssize_t real_pwrite(int fd, const void *buf, size_t n, off_t at)
{
    static ssize_t (*next)(int, const void *, size_t, off_t);

    if (!next) {
        next = (ssize_t (*)(int, const void *, size_t, off_t))dlsym(RTLD_NEXT, "pwrite");
    }
    return next(fd, buf, n, at);
}

/** The power goes: take back what the cache still had, sector by sector as
 *  the seed says, from the newest write to the oldest, and end. */
static void power_off(void)
{
    int undo = openat(AT_FDCWD, in_dir("undo"), O_RDONLY);
    off_t end = lseek(undo, 0, SEEK_END);
    unsigned seed = (unsigned)number("seed") * 2654435761u + (unsigned)number("events");
    char old[SECTOR];
    uint64_t at;

    while (end >= (off_t)(sizeof(at) + SECTOR)) {
        end -= (off_t)(sizeof(at) + SECTOR);
        if (pread(undo, &at, sizeof(at), end) != sizeof(at) ||
            pread(undo, old, SECTOR, end + (off_t)sizeof(at)) != SECTOR) {
            abort();
        }
        if (rand_r(&seed) & 0x100) {
            (void)!real_pwrite(disk, old, SECTOR, (off_t)at);
        }
    }
    (void)unlink(in_dir("undo"));
    (void)unlink(in_dir("room/volpeer"));
    (void)unlink(in_dir("room/volpeer.lock"));
    set_number("off", number("events"));
    _exit(9);
}

/** Keep what lies under a write of `n` bytes at `at`. */
static void keep(size_t n, off_t at)
{
    int undo = openat(AT_FDCWD, in_dir("undo"), O_WRONLY | O_CREAT | O_APPEND, 0600);
    char entry[sizeof(uint64_t) + SECTOR];
    size_t done;
    uint64_t where;

    for (done = 0; done < n; done += SECTOR) {
        where = (uint64_t)at + done;
        memcpy(entry, &where, sizeof(where));
        if (pread(disk, entry + sizeof(where), SECTOR, (off_t)where) != SECTOR ||
            write(undo, entry, sizeof(entry)) != (ssize_t)sizeof(entry)) {
            abort();
        }
    }
    close(undo);
}

/** Count an event; the number it gets. */
static long event(void)
{
    long n = number("events") + 1;

    set_number("events", n);
    return n;
}

/** Write to the disk as one event: with what lay there kept, and with the
 *  fault that is due at it. Any other file's write goes to the C library. */
ssize_t pwrite(int fd, const void *buf, size_t n, off_t at)
{
    ssize_t done;
    long now;

    if (fd != disk || fd < 0) {
        return real_pwrite(fd, buf, n, at);
    }
    pthread_mutex_lock(&lock);
    now = event();
    if (now == number("bad")) {
        pthread_mutex_unlock(&lock);
        errno = EIO;
        return -1;
    }
    keep(n, at);
    done = real_pwrite(fd, buf, n, at);
    if (number("rot") != 0 && now >= number("rot")) {
        char byte = (char)(((const char *)buf)[n / 2] ^ 1);

        (void)unlink(in_dir("rot"));
        (void)!real_pwrite(openat(AT_FDCWD, in_dir("disk"), O_WRONLY), &byte, 1,
                           at + (off_t)(n / 2));
    }
    if (now == number("cut")) {
        power_off();
    }
    pthread_mutex_unlock(&lock);
    return done;
}

/** pwrite by its other name. */
ssize_t pwrite64(int fd, const void *buf, size_t n, off64_t at)
{
    return pwrite(fd, buf, n, (off_t)at);
}

/** Flush the disk as one event: what it had in its cache is there to stay. */
int fsync(int fd)
{
    long now;

    if (fd == disk && fd >= 0) {
        pthread_mutex_lock(&lock);
        now = event();
        if (now == number("cut")) {
            power_off();
        }
        if (now == number("bad")) {
            pthread_mutex_unlock(&lock);
            errno = EIO;
            return -1;
        }
        (void)unlink(in_dir("undo"));
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

/** Open a file; the partition's node is the file `disk`. */
int open(const char *path, int flags, ...)
{
    va_list ap;
    int mode, fd;

    va_start(ap, flags);
    mode = va_arg(ap, int);
    va_end(ap);
    if (strcmp(path, "/dev/disk0p6") != 0) {
        return openat(AT_FDCWD, path, flags, mode);
    }
    fd = openat(AT_FDCWD, in_dir("disk"), flags, mode);
    disk = fd;
    return fd;
}

/** open by its other name. */
int open64(const char *path, int flags, ...)
{
    va_list ap;
    int mode;

    va_start(ap, flags);
    mode = va_arg(ap, int);
    va_end(ap);
    return open(path, flags, mode);
}

/** Open a stream; /proc/disk is the file `proc-disk`. */
FILE *fopen(const char *path, const char *how)
{
    static FILE *(*next)(const char *, const char *);

    if (!next) {
        next = (FILE * (*)(const char *, const char *)) dlsym(RTLD_NEXT, "fopen");
    }
    return next(strcmp(path, "/proc/disk") == 0 ? in_dir("proc-disk") : path, how);
}

/** fopen by its other name. */
FILE *fopen64(const char *path, const char *how)
{
    return fopen(path, how);
}
