/*
 * slowdisk.c: have the disk of a QEMU guest answer each request late, as an SSD
 * does, whatever the host's own takes.
 *
 * Preloaded into a QEMU whose disk has aio=threads, it takes the place of the
 * calls by which a thread of QEMU's reads, writes and flushes: each sleeps the
 * microseconds that SLOWDISK gives and then does its work, but for a flush,
 * which does none. QEMU has up to 64 such threads, so requests that the guest
 * sends together are late together.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static void late(void)
{
    static __thread int ready;
    const char *us = getenv("SLOWDISK");
    struct timespec t = {0, (us ? atol(us) : 0) * 1000};

    if (!ready) {
        ready = 1;
        prctl(PR_SET_TIMERSLACK, 1ul, 0ul, 0ul, 0ul); /* a sleep ends 50 us late without it */
    }
    if (t.tv_nsec > 0)
        nanosleep(&t, NULL);
}

#define LATE(name, buffer, size)                                                        \
    ssize_t name(int fd, buffer, size, off_t at)                                        \
    {                                                                                   \
        static ssize_t (*real)(int, buffer, size, off_t);                               \
                                                                                        \
        if (!real)                                                                      \
            real = (ssize_t(*)(int, buffer, size, off_t))dlsym(RTLD_NEXT, #name);       \
        late();                                                                         \
        return real(fd, b, n, at);                                                      \
    }

LATE(pread, void *b, size_t n)
LATE(pread64, void *b, size_t n)
LATE(pwrite, const void *b, size_t n)
LATE(pwrite64, const void *b, size_t n)
LATE(preadv, const struct iovec *b, int n)
LATE(preadv64, const struct iovec *b, int n)
LATE(pwritev, const struct iovec *b, int n)
LATE(pwritev64, const struct iovec *b, int n)

int fdatasync(int fd)
{
    (void)fd;
    late();
    return 0;
}
