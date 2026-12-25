/* main-loop.c: a preloaded library that notes what wakes QEMU's main loop.
 *
 * It keeps the last events of every thread in memory: the main thread's sleeps
 * in ppoll, each submission to an io_uring ring, each write to an eventfd and
 * each entry of a processor's thread into the guest, with the entries that wait
 * in each ring at that moment. A thread of its own looks every 100 ms. When the
 * main thread sleeps while a ring holds entries that nobody has submitted, it
 * writes the last events and the kernel's own account of the rings to TRACE,
 * once for each sleep.
 *
 * QEMU's main thread has two rings. The first is that of the file handlers, the
 * monitor's among them; the second is the main context's, which the disks, the
 * bottom halves and a request to power off use.
 *
 * TRACE   the file it writes to
 * LAST    how many events to write at the end, from around the last time that a
 *         processor's thread went into the guest with entries left in the ring
 * RESCUE  wake the main thread through its other ring once a stop is written, as
 *         the opening of the monitor does
 * FDS     hold the window open: so many descriptors that are never ready go
 *         before the rings in the main thread's ppoll, which then takes longer
 *         from its wake to its look at the main ring, and a processor's thread
 *         that woke it goes on only when the wake is in that ring
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <liburing.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define KVM_RUN 0xAE80
#define EVENTS 262144

struct event {
    long long ns;
    int tid, sq[2], cq[2];
    const char *what;
    long a, b;
};

static struct event events[EVENTS];
static atomic_uint next, last_left;
static struct io_uring *rings[2];
static atomic_int nrings, asleep, neventfds;
static int eventfds[2], held;
static atomic_uint sleeps;
static atomic_llong slept;
atomic_ulong left_behind, seen_stuck;

#define REAL(name) ({ static typeof(name) *f; if (!f) f = dlsym(RTLD_NEXT, #name); f; })

static long long now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int tid(void) {
    static __thread int id;
    return id ? id : (id = syscall(SYS_gettid));
}

static void note(const char *what, long a, long b) {
    struct event *e = &events[atomic_fetch_add(&next, 1) % EVENTS];
    int i, n = atomic_load(&nrings);
    e->ns = now(); e->tid = tid(); e->what = what; e->a = a; e->b = b;
    for (i = 0; i < 2; i++) {
        e->sq[i] = i < n ? (int)io_uring_sq_ready(rings[i]) : -1;
        e->cq[i] = i < n ? (int)io_uring_cq_ready(rings[i]) : -1;
    }
}

static void copy(FILE *out, int fd) {
    char path[64], line[256];
    FILE *f;
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    if ((f = fopen(path, "r"))) {
        while (fgets(line, sizeof(line), f)) fprintf(out, "    %s", line);
        fclose(f);
    }
}

/* The last `count` events, their times counted back from the last one. */
static void dump(FILE *out, unsigned n, unsigned count) {
    unsigned i;
    for (i = n > count ? n - count : 0; i < n; i++) {
        struct event *e = &events[i % EVENTS];
        fprintf(out, "%12.1f us %s %-34s %6ld %6ld  main ring: to submit %d, to take %d; files: %d, %d\n",
                (e->ns - events[(n - 1) % EVENTS].ns) / 1000.0, e->tid == getpid() ? "main " : "other", e->what, e->a, e->b,
                e->sq[1], e->cq[1], e->sq[0], e->cq[0]);
    }
}

static void *look(void *unused) {
    unsigned told = 0;
    const char *path = getenv("TRACE");
    (void)unused;
    for (;;) {
        unsigned s = atomic_load(&sleeps), i;
        usleep(100000);
        if (!atomic_load(&asleep) || s != atomic_load(&sleeps) || s == told || atomic_load(&nrings) < 2) continue;
        if (!io_uring_sq_ready(rings[1])) continue;
        told = s; atomic_fetch_add(&seen_stuck, 1);
        FILE *out = fopen(path ? path : "/dev/stderr", "a");
        if (!out) continue;
        fprintf(out, "== the main thread has slept for %lld ms with %u entries not submitted\n",
                (now() - atomic_load(&slept)) / 1000000, io_uring_sq_ready(rings[1]));
        dump(out, atomic_load(&next), 60);
        for (i = 0; i < (unsigned)atomic_load(&nrings); i++) {
            fprintf(out, "  ring %u, descriptor %d:\n", i, rings[i]->ring_fd);
            copy(out, rings[i]->ring_fd);
            fprintf(out, "  its notifier, descriptor %d:\n", eventfds[i]);
            copy(out, eventfds[i]);
        }
        fclose(out);
        if (getenv("RESCUE")) REAL(eventfd_write)(eventfds[0], 1);
    }
    return NULL;
}

int eventfd(unsigned v, int flags) {
    int fd = REAL(eventfd)(v, flags), n = atomic_load(&neventfds);
    if (n < 2) { eventfds[n] = fd; atomic_store(&neventfds, n + 1); }
    return fd;
}

int io_uring_queue_init(unsigned entries, struct io_uring *ring, unsigned flags) {
    int r = REAL(io_uring_queue_init)(entries, ring, flags), n = atomic_load(&nrings);
    if (!r && n < 2) {
        pthread_t t;
        rings[n] = ring; atomic_store(&nrings, n + 1);
        if (!n) pthread_create(&t, NULL, look, NULL);
    }
    return r;
}

int io_uring_submit(struct io_uring *ring) {
    int r;
    note(ring == rings[1] ? "submit, main ring" : "submit, files' ring", 0, 0);
    r = REAL(io_uring_submit)(ring);
    note("  submitted", r, 0);
    return r;
}

int io_uring_submit_and_wait(struct io_uring *ring, unsigned n) {
    int r;
    note(ring == rings[1] ? "submit and wait, main ring" : "submit and wait, files' ring", n, 0);
    r = REAL(io_uring_submit_and_wait)(ring, n);
    note("  submitted and waited", r, 0);
    return r;
}

int ppoll(struct pollfd *fds, nfds_t n, const struct timespec *t, const sigset_t *mask) {
    static struct pollfd many[4096];
    static int idle = -1;
    int r, first;
    if (tid() != getpid()) return REAL(ppoll)(fds, n, t, mask);
    note("ppoll", (long)n, t ? t->tv_sec * 1000 + t->tv_nsec / 1000000 : -1);
    atomic_store(&slept, now());
    atomic_fetch_add(&sleeps, 1);
    if (!t || t->tv_sec || t->tv_nsec) atomic_store(&asleep, 1);
    if (idle < 0) {
        const char *v = getenv("FDS");
        held = idle = v ? atoi(v) : 0;
        if (idle > 4000) idle = 4000;
        for (r = 0, first = idle ? REAL(eventfd)(0, 0) : -1; r < idle; r++) {
            many[r].fd = first;
            many[r].events = POLLIN;
        }
    }
    if (idle && n <= 64) {
        memcpy(many + idle, fds, n * sizeof(*fds));
        r = REAL(ppoll)(many, idle + n, t, mask);
        memcpy(fds, many + idle, n * sizeof(*fds));
    } else
        r = REAL(ppoll)(fds, n, t, mask);
    atomic_store(&asleep, 0);
    note("  ppoll woke", r, 0);
    return r;
}

int eventfd_write(int fd, eventfd_t v) {
    note("eventfd_write", fd, atomic_load(&asleep));
    return REAL(eventfd_write)(fd, v);
}

ssize_t write(int fd, const void *p, size_t n) {
    ssize_t r;
    if (n == 8 && tid() != getpid()) note("write of 8 bytes", fd, atomic_load(&asleep));
    r = REAL(write)(fd, p, n);
    if (held && n == 8 && atomic_load(&nrings) == 2 && fd == eventfds[1] && tid() != getpid() && atomic_load(&asleep)) {
        long long end = now() + 2000000;
        while (!io_uring_cq_ready(rings[1]) && atomic_load(&asleep) && now() < end) ;
        note("  held until the ring had it", 0, 0);
    }
    return r;
}

int ioctl(int fd, unsigned long what, ...) {
    va_list ap; void *arg;
    va_start(ap, what); arg = va_arg(ap, void *); va_end(ap);
    if (what == KVM_RUN && atomic_load(&nrings) > 1 && io_uring_sq_ready(rings[1]) && atomic_load(&asleep)) {
        static atomic_uint told;
        unsigned s = atomic_load(&sleeps);
        if (atomic_exchange(&told, s) == s) goto run;
        atomic_fetch_add(&left_behind, 1);
        atomic_store(&last_left, atomic_load(&next));
        note("into the guest, entries left", 0, 0);
    }
run:
    return ((int (*)(int, unsigned long, void *))REAL(ioctl))(fd, what, arg);
}

__attribute__((destructor)) static void end(void) {
    const char *path = getenv("TRACE"), *last = getenv("LAST");
    FILE *out = fopen(path ? path : "/dev/stderr", "a");
    if (!out) return;
    if (last) dump(out, atomic_load(&last_left) && atomic_load(&last_left) + 25 < atomic_load(&next) ? atomic_load(&last_left) + 25
                                                                                        : atomic_load(&next), atoi(last));
    fprintf(out, "end: %lu sleeps of the main thread left without its notifier armed, %lu of them stops of over 100 ms\n",
            atomic_load(&left_behind), atomic_load(&seen_stuck));
    fclose(out);
}
