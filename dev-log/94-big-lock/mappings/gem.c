/*
 * gem.c: threads that map, touch, mark purgeable and close i915 buffers while
 * other programs fill memory: gem SECONDS,PERCENT[k], on the kernel's fake GPU.
 *
 * Two programs fill PERCENT of the free memory between them, so that reclaim
 * purges buffers. `k` keeps most buffers marked, whose pages it then takes
 * under the threads that touch them. A page that holds another owner's bytes
 * was given back while an entry still mapped it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PAGE    4096u
#define PAGES   48u
#define RING    6
#define MAGIC   0x6e6d0000u
#define BALLAST 0xba110000u
struct gem_create {
    uint64_t size;
    uint32_t handle, pad;
};
struct gem_offset {
    uint32_t handle, pad;
    uint64_t offset, flags, extensions;
};
struct gem_madvise {
    uint32_t handle, madv, retained;
};
struct gem_close {
    uint32_t handle, pad;
};
#define CREATE  _IOWR('d', 0x5b, struct gem_create)
#define OFFSET  _IOWR('d', 0x64, struct gem_offset)
#define MADVISE _IOWR('d', 0x66, struct gem_madvise)
#define CLOSE   _IOW('d', 0x09, struct gem_close)
struct shared {
    volatile long again, taken, made, purged, touches, bus, bad, fills, killed;
    volatile int stop;
};
static struct shared *all;
static struct slot {
    volatile uint32_t *volatile map;
    uint32_t handle;
    int dead;
    volatile uint64_t offset;
} ring[RING];
static int fd, keep;
static __thread sigjmp_buf back;
static __thread volatile int armed;

/** A page the driver refused: back to the touch that met it. */
static void fault(int sig)
{
    if (armed) {
        armed = 0;
        siglongjmp(back, sig);
    }
    _exit(99);
}

/** Count a page with another owner's bytes, and print the first few. */
static void bad(const char *who, unsigned page, uint32_t v)
{
    if (__sync_fetch_and_add(&all->bad, 1) < 6)
        printf("gem: %s: page %u holds %#x\n", who, page, v);
}

/** Read and store words of the buffers that are mapped. */
static void *toucher(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg * 7919u + getpid();
    long n = 0;
    while (!all->stop) {
        volatile uint32_t *m = ring[rand_r(&seed) % RING].map;
        unsigned p = rand_r(&seed) % PAGES, w = rand_r(&seed) % 1024u;
        uint32_t v;
        if (!m)
            continue;
        if (sigsetjmp(back, 1)) {
            __sync_fetch_and_add(&all->bus, 1);
            continue;
        }
        armed = 1;
        v = m[p * 1024u + w];
        if (v != 0 && (v & 0xffff0000u) != MAGIC)
            bad("a buffer", p, v);
        if (n & 1)
            m[p * 1024u + w] = MAGIC | (rand_r(&seed) & 0xffffu);
        armed = 0;
        n++;
    }
    __sync_fetch_and_add(&all->touches, n);
    return NULL;
}

/* Maps a buffer again, so that each touch is a fault, and stores into the page for a while. */
static void *remapper(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg * 104729u + getpid();
    long n = 0;
    while (!all->stop) {
        uint64_t at = ring[rand_r(&seed) % RING].offset;
        volatile uint32_t *m;
        unsigned p = rand_r(&seed) % PAGES, i;
        if (!at || (m = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                             (off_t)at)) == MAP_FAILED)
            continue;
        if (sigsetjmp(back, 1)) {
            __sync_fetch_and_add(&all->bus, 1);
            munmap((void *)m, PAGES * PAGE);
            continue;
        }
        armed = 1;
        for (i = 0; i < 64; i++) {
            uint32_t v = m[p * 1024u + i * 16u];
            if (v != 0 && (v & 0xffff0000u) != MAGIC)
                bad("a buffer mapped again", p, v);
            m[p * 1024u + i * 16u] = MAGIC | i;
        }
        armed = 0;
        munmap((void *)m, PAGES * PAGE);
        n++;
    }
    __sync_fetch_and_add(&all->again, n);
    return NULL;
}

/** Close the buffer of a slot and unmap it, in one order or the other. */
static void drop(struct slot *s)
{
    struct gem_close c = {s->handle, 0};
    volatile uint32_t *m = s->map;
    if (!m)
        return;
    s->map = NULL;
    if (s->handle & 1)
        munmap((void *)m, PAGES * PAGE);
    ioctl(fd, CLOSE, &c);
    if (!(s->handle & 1))
        munmap((void *)m, PAGES * PAGE);
}

/** Make, map, mark purgeable and close buffers, with four threads that touch
 * them. */
static void maker(unsigned seed)
{
    pthread_t t[4];
    int i;
    fd = open("/dev/dri/renderD128", O_RDWR);
    if (fd < 0) {
        printf("gem: open: %s\n", strerror(errno));
        _exit(3);
    }
    signal(SIGBUS, fault);
    signal(SIGSEGV, fault);
    for (i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, i < 1 ? toucher : remapper, (void *)(uintptr_t)(i + 1));
    while (!all->stop) {
        struct slot *s = &ring[rand_r(&seed) % RING];
        if (s->map && (keep ? rand_r(&seed) % 512 != 0 : rand_r(&seed) % 4 != 0)) {
            struct gem_madvise a = {s->handle, keep ? 1 : rand_r(&seed) % 2, 1};
            ioctl(fd, MADVISE, &a);
            if (!a.retained) {
                __sync_fetch_and_add(&all->purged, 1);
                if (s->dead)
                    __sync_fetch_and_add(&all->taken, 1);
                drop(s);
            } else
                s->dead = 1; /* it had pages when it was marked */
            if (keep)
                usleep(100);
            continue;
        }
        drop(s);
        {
            struct gem_create c = {PAGES * PAGE, 0, 0};
            struct gem_offset o = {0, 0, 0, 0, 0};
            void *m;
            if (ioctl(fd, CREATE, &c) != 0) {
                usleep(1000);
                continue;
            }
            o.handle = c.handle;
            o.flags = rand_r(&seed) % 4;
            if (ioctl(fd, OFFSET, &o) != 0 ||
                (m = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                          (off_t)o.offset)) == MAP_FAILED) {
                struct gem_close k = {c.handle, 0};
                static int said;
                if (!said++)
                    printf("gem: map: %s\n", strerror(errno));
                ioctl(fd, CLOSE, &k);
                continue;
            }
            s->handle = c.handle;
            s->dead = 0;
            s->offset = o.offset;
            s->map = m;
            __sync_fetch_and_add(&all->made, 1);
        }
    }
    for (i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    for (i = 0; i < RING; i++)
        drop(&ring[i]);
    _exit(0);
}

/** Fill `bytes` of memory again and again and look that no page changed owner.
 * */
static void filler(int me, size_t bytes)
{
    int f = open("/proc/self/oom_score_adj", O_WRONLY);
    unsigned i, n = bytes / PAGE;
    if (f >= 0) {
        if (write(f, "1000", 4) != 4) {
        }
        close(f);
    }
    while (!all->stop) {
        uint32_t *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            usleep(1000);
            continue;
        }
        for (i = 0; i < n && !all->stop; i++) {
            m[i * 1024u] = BALLAST | me;
            m[i * 1024u + 1023u] = BALLAST | me;
        }
        while (i-- > 0)
            if (m[i * 1024u] != (BALLAST | me) || m[i * 1024u + 1023u] != (BALLAST | me))
                bad("a program", i, m[i * 1024u]);
        munmap(m, bytes);
        __sync_fetch_and_add(&all->fills, 1);
    }
    _exit(0);
}

/** Print the lines of the file `path` that hold one of `want`. */
static void show(const char *path, const char *const *want, int n)
{
    char line[256];
    FILE *f = fopen(path, "r");
    int i;
    while (f && fgets(line, sizeof(line), f))
        for (i = 0; i < n; i++)
            if (strstr(line, want[i])) {
                printf("holds: %s", line);
                break;
            }
    if (f)
        fclose(f);
}

/** Three makers beside two fillers for the seconds given. */
int main(int argc, char **argv)
{
    static const char *const calls[] = {sizeof(long) == 8 ? "syscall 9 " : "syscall 192 ",
                                        sizeof(long) == 8 ? "syscall 11 " : "syscall 91 ",
                                        "vector 14 ", "kind"};
    static const char *const stats[] = {"reports", "checking"};
    int secs = argc > 1 ? atoi(argv[1]) : 10, i, st, crashed = 0;
    int press = argc > 1 && strchr(argv[1], ',') ? atoi(strchr(argv[1], ',') + 1) : 85;
    struct sysinfo si;
    keep = argc > 1 && strchr(argv[1], 'k');
    pid_t pid[8], f[2], p;
    time_t end;
    size_t bytes;
    mount("none", "/sys/kernel/debug", "debugfs", 0, NULL);
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    sysinfo(&si);
    bytes =
        (size_t)((unsigned long long)si.freeram * si.mem_unit * press / 200u) & ~(size_t)(PAGE - 1);
    printf("gem: free %lu KiB, each filler %lu KiB\n",
           (unsigned long)(si.freeram / 1024 * si.mem_unit), (unsigned long)(bytes / 1024));
    fflush(stdout);
    for (i = 0; i < 3; i++)
        if ((pid[i] = fork()) == 0)
            maker(i * 131u + 7u);
    for (i = 0; i < 2; i++)
        if ((f[i] = fork()) == 0)
            filler(i, bytes);
    end = time(NULL) + secs;
    while (time(NULL) < end) {
        usleep(20000);
        while ((p = waitpid(-1, &st, WNOHANG)) > 0) {
            for (i = 0; i < 2; i++)
                if (p == f[i]) {
                    all->killed++;
                    if ((f[i] = fork()) == 0)
                        filler(i, bytes);
                    break;
                }
            if (i == 2) {
                crashed++;
                printf("gem: a maker ended with %#x\n", st);
            }
        }
    }
    all->stop = 1;
    while ((p = wait(&st)) > 0)
        if (st != 0 && p != f[0] && p != f[1]) {
            crashed++;
            printf("gem: a maker ended with %#x\n", st);
        }
    show("/sys/kernel/debug/bkl/calls", calls, 4);
    show("/proc/lockdep_stats", stats, 2);
    printf("gem: made %ld, purged %ld (%ld with pages), touches %ld, mapped again %ld, "
           "signals %ld, fills %ld, killed %ld, crashed %d, bad %ld: %s\n",
           all->made, all->purged, all->taken, all->touches, all->again, all->bus, all->fills,
           all->killed, crashed, all->bad, all->bad || crashed ? "FAIL" : "OK");
    return all->bad || crashed;
}
