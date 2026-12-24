/*
 * ssd.c: make the images of a QEMU guest answer reads like one SATA SSD, and
 * keep a record of every request.
 *
 * Preloaded into QEMU, whose raw and qcow2 images are read by the threads of
 * its pool (aio=threads), it takes the place of preadv, pread, pwritev and
 * pwrite. A read is done from the host's memory at once and answered when the
 * modelled drive would have: SSD_LAT microseconds for the flash, which up to
 * SSD_DEPTH reads wait at the same time, then the link, which one read after
 * another takes for SSD_CMD microseconds and its bytes at SSD_RATE MB/s. A
 * write and a flush cost nothing, since only reads are compared, and a flush
 * does not reach the host's disk.
 *
 * SSD_CTL names a file of a page. While its first byte is '1' the drive is
 * modelled, and otherwise it answers at once, so that a guest starts quickly.
 * SSD_LOG names the record, `struct entry` for each request after a page
 * whose first eight bytes count them; reads.py prints it. SSD_IMAGES names the
 * images by a part of their paths, with commas between; the record gives the
 * place in that list.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define ENTRIES (1u << 20)
#define FILES   256
#define SPIN_NS 60000u /* the last of a wait is spun, which a sleep would overrun */

/* One request. */
struct entry {
    uint64_t begun, ended; /* ns of the host's CLOCK_MONOTONIC */
    uint64_t at;           /* byte of the image */
    uint32_t bytes;
    uint8_t image;    /* its place in SSD_IMAGES */
    uint8_t op;       /* 'R' or 'W', or 'r' for a read while the model is off */
    uint16_t beside;  /* requests of the model in progress as it came */
};

static struct {
    ssize_t (*preadv)(int, const struct iovec *, int, off64_t);
    ssize_t (*pread)(int, void *, size_t, off64_t);
    ssize_t (*pwritev)(int, const struct iovec *, int, off64_t);
    ssize_t (*pwrite)(int, const void *, size_t, off64_t);
} real;

static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static const volatile char *ctl;
static uint64_t *count;
static struct entry *entries;
static char *names[16];
static int nnames;
static uint64_t lat_ns, cmd_ns, rate_mb, link_free; /* `link_free` under `lock` */
static uint32_t depth, busy;                        /* `busy` under `lock` */
static uint64_t slot_end[64];                       /* when each of the drive's places is free */
static struct {
    ino_t ino;
    dev_t dev;
    signed char image; /* -1 for a file that is no image */
} files[FILES];

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t number(const char *name, uint64_t otherwise)
{
    const char *s = getenv(name);

    return s ? strtoull(s, NULL, 10) : otherwise;
}

static void start(void)
{
    const char *s = getenv("SSD_CTL");
    char *list = strdup(getenv("SSD_IMAGES") ? getenv("SSD_IMAGES") : ""), *p;
    int fd;

    real.preadv = dlsym(RTLD_NEXT, "preadv64");
    real.pread = dlsym(RTLD_NEXT, "pread64");
    real.pwritev = dlsym(RTLD_NEXT, "pwritev64");
    real.pwrite = dlsym(RTLD_NEXT, "pwrite64");
    for (p = strtok(list, ","); p && nnames < 16; p = strtok(NULL, ",")) {
        names[nnames++] = p;
    }
    lat_ns = number("SSD_LAT", 70) * 1000u;
    cmd_ns = number("SSD_CMD", 3) * 1000u;
    rate_mb = number("SSD_RATE", 540);
    depth = (uint32_t)number("SSD_DEPTH", 32);
    fd = s ? open(s, O_RDONLY | O_CLOEXEC) : -1;
    if (fd >= 0) {
        ctl = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        ctl = ctl == MAP_FAILED ? NULL : ctl;
        close(fd);
    }
    s = getenv("SSD_LOG");
    fd = s ? open(s, O_RDWR | O_CREAT | O_CLOEXEC, 0644) : -1;
    if (fd >= 0 && ftruncate(fd, 4096 + (off_t)ENTRIES * sizeof(struct entry)) == 0) {
        void *m = mmap(NULL, 4096 + ENTRIES * sizeof(struct entry), PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);

        if (m != MAP_FAILED) {
            count = m;
            entries = (struct entry *)((char *)m + 4096);
        }
    }
    if (fd >= 0) {
        close(fd);
    }
}

/** The place in SSD_IMAGES of the file open as `fd`, or -1. */
static int image_of(int fd)
{
    char link[64], path[512];
    struct stat st;
    ssize_t n;
    int i, found = -1;

    if (fd < 0 || fd >= FILES || fstat(fd, &st) != 0) {
        return -1;
    }
    if (files[fd].ino == st.st_ino && files[fd].dev == st.st_dev) {
        return files[fd].image;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    path[n > 0 ? n : 0] = '\0';
    for (i = 0; i < nnames && found < 0; i++) {
        found = strstr(path, names[i]) ? i : -1;
    }
    files[fd].image = (signed char)found;
    files[fd].dev = st.st_dev;
    files[fd].ino = st.st_ino;
    return found;
}

/** Wait until `end`, asleep for most of it. */
static void wait_until(uint64_t end)
{
    static __thread int precise;
    struct timespec t;

    if (!precise) {
        prctl(PR_SET_TIMERSLACK, 1UL);
        precise = 1;
    }
    if (end > now() + SPIN_NS) {
        t.tv_sec = (time_t)((end - SPIN_NS) / 1000000000u);
        t.tv_nsec = (long)((end - SPIN_NS) % 1000000000u);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    while (now() < end) {
        __builtin_ia32_pause();
    }
}

/** Record a request of `image` that came at `begun`, and hold a read back
 * until the drive would answer it. */
static void answer(int image, int op, uint64_t begun, uint64_t at, uint32_t bytes)
{
    int model = op == 'R' && ctl && ctl[0] == '1';
    uint64_t end = begun, from = begun, n;
    uint32_t i, slot = 0, beside;

    pthread_mutex_lock(&lock);
    beside = busy;
    if (model) {
        for (i = 1; i < depth && i < 64; i++) {
            slot = slot_end[i] < slot_end[slot] ? i : slot;
        }
        from = slot_end[slot] > from ? slot_end[slot] : from;
        from += lat_ns;
        from = link_free > from ? link_free : from;
        end = from + cmd_ns + (uint64_t)bytes * 1000u / rate_mb;
        link_free = end;
        slot_end[slot] = end;
        busy++;
    }
    n = count ? (*count)++ : ENTRIES;
    pthread_mutex_unlock(&lock);
    if (model) {
        wait_until(end);
        end = now();
        pthread_mutex_lock(&lock);
        busy--;
        pthread_mutex_unlock(&lock);
    }
    if (n < ENTRIES) {
        entries[n].begun = begun;
        entries[n].ended = end;
        entries[n].at = at;
        entries[n].bytes = bytes;
        entries[n].image = (uint8_t)image;
        entries[n].beside = (uint16_t)beside;
        entries[n].op = (uint8_t)(op == 'R' && !model ? 'r' : op);
    }
}

static uint32_t length(const struct iovec *iov, int n)
{
    uint64_t sum = 0;
    int i;

    for (i = 0; i < n; i++) {
        sum += iov[i].iov_len;
    }
    return (uint32_t)sum;
}

ssize_t preadv64(int fd, const struct iovec *iov, int n, off64_t at)
{
    uint64_t begun = now();
    ssize_t got;
    int image;

    pthread_once(&once, start);
    image = image_of(fd);
    got = real.preadv(fd, iov, n, at);
    if (image >= 0) {
        answer(image, 'R', begun, (uint64_t)at, length(iov, n));
    }
    return got;
}

ssize_t pread64(int fd, void *buf, size_t bytes, off64_t at)
{
    uint64_t begun = now();
    ssize_t got;
    int image;

    pthread_once(&once, start);
    image = image_of(fd);
    got = real.pread(fd, buf, bytes, at);
    if (image >= 0) {
        answer(image, 'R', begun, (uint64_t)at, (uint32_t)bytes);
    }
    return got;
}

ssize_t pwritev64(int fd, const struct iovec *iov, int n, off64_t at)
{
    int image;

    pthread_once(&once, start);
    image = image_of(fd);
    if (image >= 0) {
        answer(image, 'W', now(), (uint64_t)at, length(iov, n));
    }
    return real.pwritev(fd, iov, n, at);
}

ssize_t pwrite64(int fd, const void *buf, size_t bytes, off64_t at)
{
    int image;

    pthread_once(&once, start);
    image = image_of(fd);
    if (image >= 0) {
        answer(image, 'W', now(), (uint64_t)at, (uint32_t)bytes);
    }
    return real.pwrite(fd, buf, bytes, at);
}

int fdatasync(int fd)
{
    (void)fd;
    return 0;
}
