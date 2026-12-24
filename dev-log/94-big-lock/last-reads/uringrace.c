/*
 * uringrace.c: the init of a guest whose threads submit to one io_uring, cancel
 * and wait on it, and register with it, at once. A row gives the rounds of a
 * family and what went wrong in them, which the completions tell: a request
 * completed twice or never, a cancellation that both did and did not find its
 * request, bytes of memory the ring no longer had. The last row is the kernel's
 * heap and free memory after a grace period, beside the first's. `rounds=N` on
 * the kernel's line changes the length and `only=NAME` runs one family.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "rach2/sys/io/uring/abi.h"

#define THREADS 4
#define TAGS    65536
struct shared {
    volatile long go, bad, at[8];
    volatile unsigned char seen[TAGS];
    volatile int res[TAGS];
};
static struct shared *sh;
static int rounds = 300;
static int full; /* the second pass, whose rounds are enough to meet each case */

struct ring {
    int fd;
    struct uring_params p;
    char *queues;
    size_t length;
    struct uring_sqe *sqes;
    struct uring_cqe *cqes;
    volatile uint32_t *sq_head, *sq_tail, *cq_head, *cq_tail, *array;
    volatile int *lock; /* over the tail of the entries and the head of the completions */
};
static struct ring ring;

static void bad(const char *what, long a, long b)
{
    if (__sync_fetch_and_add(&sh->bad, 1) < 6) {
        char line[160];
        int n = snprintf(line, sizeof(line), "uringrace: wrong: %s %ld %ld errno %d\n", what, a, b, errno);
        write(1, line, n);
    }
}
static void spin(unsigned n)
{
    while (n--) __asm__ volatile("pause");
}
static void meet(int n, long r)
{
    __sync_fetch_and_add(&sh->go, 1);
    while (sh->go < (r + 1) * n) spin(1);
}
static void *start(void *arg)
{
    void **a = arg;
    ((void (*)(int))a[0])((int)(long)a[1]);
    return NULL;
}
/* Run `fn` in THREADS threads, each with its number, and wait for all. */
static void crew(void (*fn)(int))
{
    pthread_t t[THREADS];
    void *a[THREADS][2];
    int i;
    sh->go = 0;
    for (i = 0; i < THREADS; i++) {
        a[i][0] = (void *)fn; a[i][1] = (void *)(long)i;
        pthread_create(&t[i], NULL, start, a[i]);
    }
    for (i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
}
static void take(volatile int *l) { while (__sync_lock_test_and_set(l, 1)) spin(1); }
static void give(volatile int *l) { __sync_lock_release(l); }

/* The bytes from one submission's entry to the next, twice as many with SQE128. */
static size_t stride(const struct ring *r) { return sizeof(*r->sqes) << (r->p.flags & URING_SETUP_SQE128 ? 1 : 0); }

static int ring_make(struct ring *r, unsigned n, unsigned flags)
{
    memset(r, 0, sizeof(*r));
    r->p.flags = flags;
    r->fd = syscall(425, n, &r->p);
    if (r->fd < 0) { bad("setup", n, 0); return -1; }
    r->length = r->p.sq.extra + r->p.sq_entries * 4;
    r->queues = mmap(NULL, r->length, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, URING_OFF_SQ_RING);
    r->sqes = mmap(NULL, r->p.sq_entries * stride(r), PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, URING_OFF_SQES);
    r->lock = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (r->queues == MAP_FAILED || r->sqes == MAP_FAILED || r->lock == MAP_FAILED) { bad("the ring's maps", n, 0); return -1; }
    r->sq_head = (void *)(r->queues + r->p.sq.head);
    r->sq_tail = (void *)(r->queues + r->p.sq.tail);
    r->cq_head = (void *)(r->queues + r->p.cq.head);
    r->cq_tail = (void *)(r->queues + r->p.cq.tail);
    r->array = (void *)(r->queues + r->p.sq.extra);
    r->cqes = (void *)(r->queues + r->p.cq.payload);
    return 0;
}
static int ring_open(struct ring *r, unsigned n) { return ring_make(r, n, 0); }
static void ring_unmap(struct ring *r)
{
    munmap(r->queues, r->length);
    munmap(r->sqes, r->p.sq_entries * stride(r));
    munmap((void *)r->lock, 4096);
}
static long enter(struct ring *r, unsigned n, unsigned min)
{
    return syscall(426, r->fd, n, min, min ? URING_ENTER_GETEVENTS : 0, NULL, 0);
}
/* Take the completions there are, count each tag and keep its result; return how many. */
static int reap(struct ring *r)
{
    int n = 0;
    take(r->lock);
    while (*r->cq_head != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE)) {
        struct uring_cqe c = r->cqes[*r->cq_head & (r->p.cq_entries - 1)];
        if (c.user_data >= TAGS) bad("a completion's tag", (long)c.user_data, c.res);
        else { sh->res[c.user_data] = c.res; __sync_fetch_and_add(&sh->seen[c.user_data], 1); }
        __atomic_store_n(r->cq_head, *r->cq_head + 1, __ATOMIC_RELEASE);
        n++;
    }
    give(r->lock);
    return n;
}
/* An SQE128 ring's entry is followed by the 16 bytes of its command, here a FUSE
 * command that names no request and the queue in the entry's `addr3`. */
static void push(struct ring *r, const struct uring_sqe *sqe)
{
    for (;;) {
        uint32_t tail;
        take(r->lock);
        tail = *r->sq_tail;
        if (tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE) < r->p.sq_entries) {
            {
                struct uring_sqe *to = (void *)((char *)r->sqes + (tail & (r->p.sq_entries - 1)) * stride(r));
                *to = *sqe;
                if (r->p.flags & URING_SETUP_SQE128) {
                    uint16_t queue = (uint16_t)sqe->addr3;
                    to->addr3 = 0;
                    memset(&to->addr3, 0, 80);
                    memcpy((char *)&to->addr3 + 16, &queue, 2);
                }
            }
            r->array[tail & (r->p.sq_entries - 1)] = tail & (r->p.sq_entries - 1);
            __atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
            give(r->lock);
            return;
        }
        give(r->lock);
        spin(10);
    }
}
/* Submit one entry; a queue of completions that is full is read first. */
static void one(struct ring *r, const struct uring_sqe *sqe)
{
    long n;
    push(r, sqe);
    while ((n = enter(r, 1, 0)) != 1) {
        if (n < 0 && errno != EBUSY) { bad("enter", n, 0); return; }
        if (n == 0) { bad("an entry not found", *r->sq_tail, *r->sq_head); return; }
        reap(r);
    }
}
static struct uring_sqe sqe_of(int op, int fd, uint64_t tag)
{
    struct uring_sqe s;
    memset(&s, 0, sizeof(s));
    s.opcode = op; s.fd = fd; s.user_data = tag;
    return s;
}
static void poll_add(struct ring *r, int fd, uint64_t tag)
{
    struct uring_sqe s = sqe_of(URING_OP_POLL_ADD, fd, tag);
    s.op_flags = POLLIN;
    one(r, &s);
}
/* Wait until the tag has a completion, reading the ring; the kernel's own wait is `f_wait`'s. */
static void until(struct ring *r, unsigned tag)
{
    while (!sh->seen[tag]) if (!reap(r)) sched_yield();
}
static void clear(void)
{
    memset((void *)sh->seen, 0, sizeof(sh->seen));
}

/* Each thread submits its own no-operations to one ring: each completes once. */
static void f_nop(int me)
{
    int i, n = rounds * 40 > TAGS / THREADS ? TAGS / THREADS : rounds * 40;
    for (i = 0; i < n; i++) {
        struct uring_sqe s = sqe_of(URING_OP_NOP, -1, me * (TAGS / THREADS) + i);
        one(&ring, &s);
        if (i % 8 == me) reap(&ring);
    }
}
static void r_nop(void)
{
    int i, k, n = rounds * 40 > TAGS / THREADS ? TAGS / THREADS : rounds * 40;
    clear();
    ring_open(&ring, 16);
    crew(f_nop);
    reap(&ring);
    for (k = 0; k < THREADS; k++)
        for (i = 0; i < n; i++)
            if (sh->seen[k * (TAGS / THREADS) + i] != 1) bad("a no-operation's completions", sh->seen[k * (TAGS / THREADS) + i], i);
    close(ring.fd); ring_unmap(&ring);
}

/* A poll beside the write that ends it and two that cancel it; then a timeout likewise. */
static int pipes[2];
static int timeouts;
static void f_cancel(int me)
{
    int i;
    char c = 0;
    for (i = 0; i < rounds * 4; i++) {
        unsigned tag = (i % 4096) * 4;
        meet(THREADS, i * 3);
        if (me == 0) {
            sh->seen[tag] = sh->seen[tag + 1] = sh->seen[tag + 2] = 0;
            if (timeouts) {
                int64_t ts[2] = {0, 20000 + i * 977 % 60000};
                struct uring_sqe s = sqe_of(URING_OP_TIMEOUT, -1, tag);
                s.addr = (uintptr_t)ts; s.len = 1;
                one(&ring, &s);
            } else {
                poll_add(&ring, pipes[0], tag);
            }
        }
        meet(THREADS, i * 3 + 1);
        spin(i * (me * 31 + 7) % (timeouts ? 3000 : 600));
        if (me == 0 && !timeouts) write(pipes[1], &c, 1);
        if (me == 1 || me == 2) {
            struct uring_sqe s = sqe_of(me == 1 ? URING_OP_ASYNC_CANCEL : timeouts ? URING_OP_TIMEOUT_REMOVE : URING_OP_POLL_REMOVE, -1, tag + me);
            s.addr = tag;
            one(&ring, &s);
        }
        if (me == 3) reap(&ring);
        meet(THREADS, i * 3 + 2);
        if (me == 0) {
            int got = 0, done, k;
            for (k = 0; k < 3; k++) until(&ring, tag + k);
            done = sh->res[tag] == (timeouts ? -ETIME : POLLIN);
            for (k = 1; k < 3; k++) {
                if (sh->res[tag + k] == 0) got++;
                else if (sh->res[tag + k] != -ENOENT) bad("a cancellation's result", sh->res[tag + k], i);
            }
            if (!done && sh->res[tag] != -ECANCELED) bad("the request's result", sh->res[tag], i);
            if (got != !done) bad("cancellations that found it, and its result", got, sh->res[tag]);
            for (k = 0; k < 3; k++) if (sh->seen[tag + k] != 1) bad("completions of one request", sh->seen[tag + k], k);
            if (!timeouts) read(pipes[0], &c, 1);
        }
    }
}
static void r_cancel(void)
{
    clear();
    pipe(pipes);
    ring_open(&ring, 16);
    crew(f_cancel);
    if (reap(&ring)) bad("completions after the last round", 0, 0);
    close(ring.fd); ring_unmap(&ring);
    close(pipes[0]); close(pipes[1]);
}
static void r_poll(void) { timeouts = 0; r_cancel(); }
static void r_timeout(void) { timeouts = 1; r_cancel(); }

/* A ring closed beside the writes that end its polls, a cancellation and a wait of it. */
static void f_close(int me)
{
    int i, k;
    char c = 0;
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            int64_t ts[2] = {0, 30000};
            clear();
            pipe(pipes);
            ring_open(&ring, 16);
            for (k = 0; k < 6; k++) poll_add(&ring, pipes[0], k);
            for (k = 6; k < 9; k++) {
                struct uring_sqe s = sqe_of(URING_OP_TIMEOUT, -1, k);
                s.addr = (uintptr_t)ts; s.len = 1;
                one(&ring, &s);
            }
        }
        meet(THREADS, i * 2);
        spin(i * (me * 41 + 13) % 3000);
        if (me == 0) close(ring.fd);
        if (me == 1) write(pipes[1], &c, 1);
        if (me == 2) {
            struct uring_sqe s = sqe_of(URING_OP_ASYNC_CANCEL, -1, 100);
            s.addr = i % 6;
            push(&ring, &s);
            enter(&ring, 1, 0);
        }
        if (me == 3) reap(&ring);
        meet(THREADS, i * 2 + 1);
        if (me == 0) {
            for (k = 0; k < 9; k++) if (sh->seen[k] > 1) bad("completions of a closed ring's request", sh->seen[k], k);
            ring_unmap(&ring);
            close(pipes[0]); close(pipes[1]);
        }
    }
}
static void r_close(void) { crew(f_close); }

/* A thread that ends, or a process that runs another program, with requests that
 * wait, beside the write that ends them: each completes once, and the program
 * ends only after that. */
static void *ender(void *arg)
{
    int k;
    for (k = 0; k < 4; k++) poll_add(&ring, pipes[0], k);
    sh->at[0] = 1;
    spin((long)arg);
    return NULL;
}
static int execs;
static void r_end(void)
{
    int i, k, st, hold[2];
    char c = 0;
    extern char **environ;
    pipe(pipes);
    pipe(hold);
    ring_open(&ring, 16);
    fcntl(ring.fd, F_SETFD, 0);
    for (i = 0; i < rounds * (execs ? 1 : 3); i++) {
        pthread_t t;
        pid_t p = 0;
        for (k = 0; k < 4; k++) sh->seen[k] = 0;
        sh->at[0] = 0;
        if (execs) {
            if ((p = fork()) == 0) {
                char no[12], *av[] = {"/sbin/init", "end", no, NULL};
                snprintf(no, sizeof(no), "%d", hold[0]);
                ender((void *)0);
                execve(av[0], av, environ);
                _exit(9);
            }
        } else {
            pthread_create(&t, NULL, ender, (void *)(long)(i * 37 % 900));
        }
        while (!sh->at[0]) spin(1);
        spin(i * 53 % (execs ? 40000 : 4000));
        if (i % 3) write(pipes[1], &c, 1);
        if (!execs) pthread_join(t, NULL);
        for (k = 0; k < 4; k++) {
            until(&ring, k);
            if (sh->res[k] != -ECANCELED && (sh->res[k] != POLLIN || i % 3 == 0)) bad("an ended one's request", sh->res[k], i);
        }
        if (execs) { write(hold[1], &c, 1); waitpid(p, &st, 0); if (st) bad("the program's status", st, i); }
        if (i % 3) read(pipes[0], &c, 1);
        reap(&ring);
        for (k = 0; k < 4; k++) if (sh->seen[k] != 1) bad("completions of an ended one's request", sh->seen[k], k);
    }
    close(ring.fd); ring_unmap(&ring);
    close(pipes[0]); close(pipes[1]); close(hold[0]); close(hold[1]);
}
static void r_thread(void) { execs = 0; r_end(); }
static void r_exec(void) { execs = 1; r_end(); }

/* Transfers through a registered buffer beside its registration and the unmap
 * of its memory, whose frames another mapping then takes. New pages come in
 * their place filled, so that the range never shows another byte. */
#define SPAN 32768
static char *volatile area;
static int files[2];
/* The byte at `at` of the buffer, one for each page, so that a transfer through
 * a frame that is not the page's own shows; `from` is the place `to` begins at. */
static unsigned char filled(int at) { return 0x51 + (at >> 12); }
static void fill(char *to, int from, int n)
{
    int k;
    for (k = 0; k < n; k++) to[k] = filled(from + k);
}
static void f_fixed(int me)
{
    int i;
    char *own = me == 1 || me == 2 ? malloc(SPAN) : NULL;
    for (i = 0; me == 3 ? i < rounds * 4 : !sh->at[1]; i++) {
        if (me == 0) {
            struct iovec v = {area, SPAN};
            if (syscall(427, ring.fd, URING_REGISTER_BUFFERS, &v, 1) && errno != EFAULT) bad("the registration", i, 0);
            spin(i * 71 % 4000);
            if (syscall(427, ring.fd, URING_UNREGISTER_BUFFERS, NULL, 0) && errno != ENXIO) bad("its end", i, 0);
        } else if (me == 3) {
            char *other, *fresh;
            int k;
            mmap(area, SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            other = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            memset(other, 0xa5, SPAN);
            fresh = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            fill(fresh, 0, SPAN);
            if (mremap(fresh, SPAN, SPAN, MREMAP_MAYMOVE | MREMAP_FIXED, area) != area) bad("the move of fresh pages", i, 0);
            spin(i * 97 % 6000);
            for (k = 0; k < SPAN; k++) if ((unsigned char)other[k] != 0xa5) { bad("a page another mapping has", (unsigned char)other[k], k); break; }
            munmap(other, SPAN);
            if (i == rounds * 4 - 1) sh->at[1] = 1;
        } else {
            unsigned tag = me * 1000 + i % 1000;
            struct uring_sqe s = sqe_of(me == 1 ? URING_OP_WRITE_FIXED : URING_OP_READ_FIXED, files[me - 1], tag);
            int k;
            s.addr = (uintptr_t)area + 100; s.len = SPAN - 200; s.off = 0;
            sh->seen[tag] = 0;
            one(&ring, &s);
            until(&ring, tag);
            if (sh->res[tag] != SPAN - 200 && sh->res[tag] != -EFAULT) bad("a transfer's result", sh->res[tag], i);
            __sync_fetch_and_add(&sh->at[sh->res[tag] > 0 ? 2 : 3], 1);
            if (me == 1 && sh->res[tag] > 0) {
                if (pread(files[0], own, SPAN - 200, 0) != SPAN - 200) bad("the file's length", i, 0);
                for (k = 0; k < SPAN - 200; k++) if ((unsigned char)own[k] != filled(k + 100)) { bad("a byte written", (unsigned char)own[k], k); break; }
            }
        }
    }
    free(own);
}
static void r_fixed(void)
{
    char *b = malloc(SPAN);
    clear();
    files[0] = open("/tmp/w", O_RDWR | O_CREAT | O_TRUNC, 0600);
    files[1] = open("/tmp/r", O_RDWR | O_CREAT | O_TRUNC, 0600);
    fill(b, 100, SPAN);
    write(files[1], b, SPAN);
    free(b);
    area = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    fill(area, 0, SPAN);
    ring_open(&ring, 16);
    sh->at[1] = 0;
    crew(f_fixed);
    if (full && (!sh->at[2] || !sh->at[3])) bad("no transfer done, or none refused", sh->at[2], sh->at[3]);
    close(ring.fd); ring_unmap(&ring);
    munmap(area, SPAN);
    close(files[0]); close(files[1]);
    unlink("/tmp/w"); unlink("/tmp/r");
}

/* Reads through a registered file, and completions that a registered counter
 * hears of, beside the registrations of two callers. */
static int counter;
static void f_files(int me)
{
    int i;
    for (i = 0; i < rounds * 10; i++) {
        if (me < 2) {
            int fd = open(me ? "/tmp/b" : "/tmp/a", O_RDONLY), ev = eventfd(0, EFD_NONBLOCK);
            int f = syscall(427, ring.fd, URING_REGISTER_FILES, &fd, 1);
            int e = syscall(427, ring.fd, URING_REGISTER_EVENTFD, &ev, 1);
            if ((f && errno != EBUSY && e == 0) || fd < 0 || ev < 0) bad("a registration", i, fd);
            close(fd);
            spin(i * (me * 17 + 29) % 1500);
            if (!f && syscall(427, ring.fd, URING_UNREGISTER_FILES, NULL, 0)) bad("the files' end", i, 0);
            if (!e && syscall(427, ring.fd, URING_UNREGISTER_EVENTFD, NULL, 0)) bad("the counter's end", i, 0);
            close(ev);
        } else {
            unsigned tag = me * 1000 + i % 1000;
            char b[64];
            struct uring_sqe s = sqe_of(URING_OP_READ, 0, tag);
            s.flags = URING_SQE_FIXED_FILE; s.addr = (uintptr_t)b; s.len = sizeof(b);
            sh->seen[tag] = 0;
            one(&ring, &s);
            until(&ring, tag);
            if (sh->res[tag] != sizeof(b) && sh->res[tag] != -EBADF) bad("a read's result", sh->res[tag], i);
            if (sh->res[tag] > 0 && ((b[0] != 'a' && b[0] != 'b') || b[0] != b[63])) bad("a read's bytes", b[0], b[63]);
        }
    }
}
static void r_files(void)
{
    char b[64];
    int fd, k;
    clear();
    for (k = 0; k < 2; k++) {
        memset(b, 'a' + k, sizeof(b));
        fd = open(k ? "/tmp/b" : "/tmp/a", O_RDWR | O_CREAT | O_TRUNC, 0600);
        write(fd, b, sizeof(b));
        close(fd);
    }
    ring_open(&ring, 16);
    crew(f_files);
    close(ring.fd); ring_unmap(&ring);
    unlink("/tmp/a"); unlink("/tmp/b");
}

/* A caller that waits for three completions, which three others make at once,
 * and a counter that hears of each. */
static void f_wait(int me)
{
    int i;
    for (i = 0; i < rounds * 20; i++) {
        meet(THREADS, i * 2);
        if (me == 0) {
            uint64_t n = 0;
            int k;
            if (enter(&ring, 0, 3) != 0) bad("the wait", i, 0);
            if (reap(&ring) != 3) bad("completions after the wait", i, 0);
            for (k = 1; k < 4; k++) if (sh->seen[k] != 1) bad("a waited one's completions", sh->seen[k], k); else sh->seen[k] = 0;
            meet(THREADS, i * 2 + 1);
            if (read(counter, &n, 8) != 8 || n != 3) bad("the counter", (long)n, i);
        } else {
            struct uring_sqe s = sqe_of(URING_OP_NOP, -1, me);
            spin(i * (me * 23 + 5) % 700);
            one(&ring, &s);
            meet(THREADS, i * 2 + 1);
        }
    }
}
static void r_wait(void)
{
    clear();
    counter = eventfd(0, EFD_NONBLOCK);
    ring_open(&ring, 16);
    if (syscall(427, ring.fd, URING_REGISTER_EVENTFD, &counter, 1)) bad("the counter's registration", 0, 0);
    crew(f_wait);
    close(ring.fd); ring_unmap(&ring); close(counter);
}

/* One caller makes two completions in one call, and another takes both as soon
 * as the ring shows them: a poll finds nothing then, before the kernel's own
 * count of them as after it. */
static void f_taken(int me)
{
    int i;
    if (me > 1) return;
    for (i = 0; i < rounds * 40; i++) {
        meet(2, i * 2);
        if (me == 0) {
            struct uring_sqe s = sqe_of(URING_OP_NOP, -1, 1);
            push(&ring, &s);
            push(&ring, &s);
            if (enter(&ring, 2, 0) != 2) bad("two entries", i, 0);
        } else {
            struct pollfd p = {ring.fd, POLLIN, 0};
            uint32_t at = *ring.cq_head;
            while (__atomic_load_n(ring.cq_tail, __ATOMIC_ACQUIRE) - at != 2) spin(1);
            __atomic_store_n(ring.cq_head, at + 2, __ATOMIC_RELEASE);
            if (poll(&p, 1, 0) != 0) bad("a poll of a ring with nothing in it", i, p.revents);
        }
        meet(2, i * 2 + 1);
    }
}
static void r_taken(void)
{
    ring_open(&ring, 16);
    crew(f_taken);
    close(ring.fd); ring_unmap(&ring);
}

/* Mount a connection of one's own at `dir`, a directory of a mount namespace
 * of one's own, answer its INIT with the ring's flag and return its device, at
 * descriptor `at` or above, or -1. */
static int fuse_on(const char *dir, int at)
{
    static struct { uint32_t len, op; uint64_t unique, node; uint32_t who[4]; char body[8192]; } in;
    struct { uint32_t len; int32_t error; uint64_t unique; uint32_t w[16]; } out;
    char o[64];
    int low = open("/dev/fuse", O_RDWR), dev = fcntl(low, F_DUPFD, at);

    close(low);
    snprintf(o, sizeof(o), "fd=%d,rootmode=40000,user_id=0,group_id=0", dev);
    if (dev < 0 || mount("race", dir, "fuse", 0, o)) return -1;
    if (read(dev, &in, sizeof(in)) < 40 || in.op != 26) return -1;
    memset(&out, 0, sizeof(out));
    out.len = 80; out.unique = in.unique;
    out.w[0] = 7; out.w[1] = 42; out.w[2] = 65536; out.w[3] = 1u << 30;
    out.w[5] = 65536; out.w[6] = 1; out.w[8] = 1u << 9;
    return write(dev, &out, 80) == 80 ? dev : -1;
}
static void own_mounts(void)
{
    unshare(CLONE_NEWNS);
    mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL);
}

/* A FUSE server that ends with an entry on its ring: its address space goes
 * first, which has the worker drop the entry beside the close of the ring. The
 * ring's descriptor lies below the device's, whose close would drop the entry,
 * and above `ahead` others, whose close gives the worker its time. */
#define ROOM 262144
static void server(int ahead)
{
    static char header[4096], payload[ROOM];
    struct iovec v[2] = {{header, 288}, {payload, sizeof(payload)}};
    struct uring_sqe s;
    struct ring r;
    int dev, fd;

    own_mounts();
    dev = fuse_on("/tmp/f", 1000);
    if (dev < 0) _exit(11);
    if (ring_make(&r, 8, URING_SETUP_SQE128)) _exit(14);
    fd = fcntl(r.fd, F_DUPFD, 900);
    close(r.fd);
    r.fd = fd;
    while (ahead--) eventfd(0, 0);
    s = sqe_of(URING_OP_URING_CMD, dev, 5);
    s.off = 1; s.addr = (uintptr_t)v; s.len = 2;
    push(&r, &s);
    if (enter(&r, 1, 0) != 1) _exit(15);
    if (*r.cq_tail != 0) _exit(r.cqes[0].res < 0 && r.cqes[0].res > -200 ? -r.cqes[0].res : 16);
    __sync_fetch_and_add(&sh->at[4], 1);
    raise(SIGKILL);
}
static void r_server(void)
{
    int i, st;
    mkdir("/tmp/f", 0755);
    for (i = 0; i < rounds; i++) {
        pid_t p = fork();
        if (p == 0) server(i * 37 % 800);
        if (waitpid(p, &st, 0) != p || !WIFSIGNALED(st)) { bad("the server's end", st >> 8, i); break; }
    }
}

/* Servers, each with a connection and rings of its own, whose entries leave the
 * list of all rings' entries at once and in each way there is: a cancellation,
 * two of them beside an unmap of the buffers, the end of the connection beside a
 * cancellation, an unmap alone and the close of the ring. Each command that was
 * accepted completes once, with -ECANCELED once for each cancellation that found
 * it, unless the ring has gone. */
#define HELD 4
static struct ring ering;
static int ebase, edev, efound[2];
static void drop_all(int who)
{
    int j;
    for (j = 0; j < HELD; j++) {
        struct uring_sqe s = sqe_of(URING_OP_ASYNC_CANCEL, -1, ebase + 10 + who * 10 + j);
        s.addr = ebase + j;
        one(&ering, &s);
        until(&ering, ebase + 10 + who * 10 + j);
        if (sh->res[ebase + 10 + who * 10 + j] == 0) efound[who]++;
        else if (sh->res[ebase + 10 + who * 10 + j] != -ENOENT) bad("a cancellation", sh->res[ebase + 10 + who * 10 + j], who);
    }
}
static void *dropper(void *arg) { drop_all((int)(long)arg); return NULL; }
static void entries(int me)
{
    static char header[HELD][4096];
    char dir[32], *room[HELD];
    int i, j, canceled, cpus = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t t[2];

    ebase = me * 100 + 1;
    snprintf(dir, sizeof(dir), "/tmp/e%d", me);
    mkdir(dir, 0755);
    own_mounts();
    edev = -1;
    for (i = 0; i < rounds; i++) {
        int kind = (i + me) % 5;
        if (edev < 0 && (edev = fuse_on(dir, 0)) < 0) { bad("a connection", i, me); return; }
        if (ring_make(&ering, 32, URING_SETUP_SQE128)) return;
        for (j = 0; j < 100; j++) sh->seen[ebase + j] = 0;
        efound[0] = efound[1] = canceled = 0;
        for (j = 0; j < HELD; j++) {
            struct uring_sqe s = sqe_of(URING_OP_URING_CMD, edev, ebase + j);
            struct iovec v[2];
            room[j] = mmap(NULL, ROOM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            v[0].iov_base = header[j]; v[0].iov_len = 288;
            v[1].iov_base = room[j]; v[1].iov_len = ROOM;
            s.off = 1; s.addr = (uintptr_t)v; s.len = 2; s.addr3 = j % cpus;
            one(&ering, &s);
        }
        reap(&ering);
        for (j = 0; j < HELD; j++) if (sh->seen[ebase + j]) bad("an entry refused", sh->res[ebase + j], i);
        if (kind == 0) drop_all(0);
        if (kind == 1 || kind == 2) pthread_create(&t[0], NULL, dropper, (void *)0);
        if (kind == 1) pthread_create(&t[1], NULL, dropper, (void *)1);
        if (kind == 2) { umount2(dir, MNT_DETACH); close(edev); edev = -1; }
        if (kind == 1 || kind == 3) { spin(i * 53 % 3000); for (j = 0; j < HELD; j++) munmap(room[j], ROOM); }
        if (kind == 1 || kind == 2) pthread_join(t[0], NULL);
        if (kind == 1) pthread_join(t[1], NULL);
        for (j = 0; j < HELD && kind != 4; j++) {
            until(&ering, ebase + j);
            if (sh->res[ebase + j] == -ECANCELED) canceled++;
            else if (sh->res[ebase + j] != (kind == 2 ? -ENOTCONN : -EFAULT)) bad("a command's end", sh->res[ebase + j], kind);
        }
        for (j = 0; j < HELD && kind != 4; j++) if (sh->seen[ebase + j] != 1) bad("a command's ends", sh->seen[ebase + j], kind);
        if (canceled != efound[0] + efound[1]) bad("ends by a cancellation and those that found one", canceled, efound[0] + efound[1]);
        if (kind == 1 || kind == 2) __sync_fetch_and_add(&sh->at[5], canceled);
        if (kind == 1 || kind == 2) __sync_fetch_and_add(&sh->at[6], HELD - canceled);
        close(ering.fd);
        ring_unmap(&ering);
        for (j = 0; j < HELD; j++) munmap(room[j], ROOM);
    }
    if (edev >= 0) { umount2(dir, MNT_DETACH); close(edev); }
}
/* Run `fn` in THREADS processes, each with its number. */
static void herd(void (*fn)(int))
{
    int i, st;
    for (i = 0; i < THREADS; i++) if (fork() == 0) { fn(i); _exit(0); }
    for (i = 0; i < THREADS; i++) if (wait(&st) < 0 || st) bad("a process's end", st, i);
}
static void r_entries(void)
{
    herd(entries);
    if (full && (!sh->at[5] || !sh->at[6])) bad("no cancellation won, or none lost", sh->at[5], sh->at[6]);
}

/* A command to a device that a clone gives another connection meanwhile: the
 * reference it takes is the one it lets go. While the command has it, a clone is
 * refused with EINVAL, since the device's connection is in use. */
static int cdev;
static void *cloner(void *arg)
{
    int i;
    for (i = 0; i < rounds; i++) {
        meet(2, i * 2);
        spin(i * 31 % 2000);
        if (ioctl(cdev, 0x8004e500, arg) == 0) sh->at[7]++;
        else if (errno != EINVAL) bad("a clone", i, 0);
        meet(2, i * 2 + 1);
    }
    return NULL;
}
static void clones(int me)
{
    static int dev;
    pthread_t t;
    int i;
    own_mounts();
    dev = fuse_on("/tmp/f", 0);
    if (dev < 0 || ring_make(&ering, 32, URING_SETUP_SQE128)) { bad("a connection", me, 0); return; }
    sh->go = 0;
    pthread_create(&t, NULL, cloner, &dev);
    for (i = 0; i < rounds; i++) {
        struct uring_sqe s;
        cdev = open("/dev/fuse", O_RDWR);
        s = sqe_of(URING_OP_URING_CMD, cdev, 7);
        s.off = 9;
        meet(2, i * 2);
        spin(1000);
        one(&ering, &s);
        meet(2, i * 2 + 1);
        close(cdev);
        reap(&ering);
    }
    pthread_join(t, NULL);
    usleep(200000);
    if (umount2("/tmp/f", MNT_DETACH)) bad("the unmount", 0, 0);
    close(dev);
    close(ering.fd);
}
static void r_clone(void)
{
    int st;
    mkdir("/tmp/f", 0755);
    if (fork() == 0) { clones(0); _exit(0); }
    if (wait(&st) < 0 || st) bad("the process's end", st, 0);
    if (full && !sh->at[7]) bad("no clone done", 0, 0);
}

static const struct { const char *name; void (*run)(void); } rows[] = {
    {"nop", r_nop}, {"poll", r_poll}, {"timeout", r_timeout}, {"close", r_close}, {"thread", r_thread},
    {"exec", r_exec}, {"fixed", r_fixed}, {"files", r_files}, {"wait", r_wait},
    {"taken", r_taken}, {"server", r_server}, {"entries", r_entries}, {"clone", r_clone},
};
static unsigned long meminfo(const char *key)
{
    char b[4096], *w;
    int fd = open("/proc/meminfo", O_RDONLY), n = read(fd, b, sizeof(b) - 1);
    close(fd);
    b[n > 0 ? n : 0] = 0;
    return (w = strstr(b, key)) ? strtoul(strchr(w, ':') + 1, NULL, 10) : 0;
}

int main(int argc, char **argv)
{
    char cmd[512] = "", *w;
    unsigned i, pass;
    unsigned long h0 = 0, h1 = 0, m0 = 0, m1 = 0;
    long all = 0;
    int fd;
    if (argc > 2 && !strcmp(argv[1], "end")) { char c; _exit(read(atoi(argv[2]), &c, 1) != 1); }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755); mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, cmd, sizeof(cmd) - 1); close(fd);
    if ((w = strstr(cmd, "rounds="))) rounds = atoi(w + 7);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (pass = 0; pass < 2; pass++) {
        int n = rounds;
        full = pass;
        if (pass == 0) rounds = n / 10;
        for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            struct timespec a, b;
            if ((w = strstr(cmd, "only=")) && strncmp(w + 5, rows[i].name, strlen(rows[i].name))) continue;
            sh->bad = 0;
            printf("begun %s %u\n", rows[i].name, pass);
            clock_gettime(CLOCK_MONOTONIC, &a);
            rows[i].run();
            clock_gettime(CLOCK_MONOTONIC, &b);
            all += sh->bad;
            if (pass) printf("row %s: %d rounds, %ld wrong, %ld ms\n", rows[i].name, rounds, sh->bad,
                             (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
        }
        rounds = n;
        for (i = 0; i < 30; i++) { usleep(100000); h1 = meminfo("HeapUsed"); m1 = meminfo("MemFree"); if (pass && h1 <= h0) break; }
        if (!pass) { h0 = h1; m0 = m1; }
    }
    if (sh->at[5]) printf("row entries: %ld ended by a cancellation in a race, %ld by the other\n", sh->at[5], sh->at[6]);
    if (sh->at[7]) printf("row clone: %ld clones done beside a command\n", sh->at[7]);
    if (sh->at[2]) printf("row fixed: %ld transfers done, %ld refused\n", sh->at[2], sh->at[3]);
    printf("row heap %lu then %lu, free %lu then %lu kB\n", h0, h1, m0, m1);
    printf("uringrace: %ld wrong in all\n", all);
    fflush(stdout); sync(); reboot(RB_POWER_OFF);
    return 0;
}
