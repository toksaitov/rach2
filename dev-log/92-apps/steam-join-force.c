/* Force the kernel that joins the faster file calls where a descriptor's
 * number or a directory's name changes beside the calls that use it. Runs as
 * a guest's init, which it then powers off, or from a shell. Words of the
 * kernel's command line or of the program's own choose:
 *
 *     join.row=LIST    the rows to run, as 1,2,3; 1 to 4 when not given
 *     join.part=LIST   only the named parts of row 4
 *     join.times=N     every count N times
 *     join.dir=PATH    the directory to work in, /w for an init
 *
 * Row 5 is rows 1 and 4 beside a full tmpfs and a process that maps a file,
 * which together are larger than a guest of 256 MiB. Rows 4 and 5 mount, so a
 * shell runs them as `unshare -Urm`. Each row ends when its counts are
 * reached. A row says `known` for each answer that differs from Linux's and
 * that the kernel before the join, 95ec8b1176, gives too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../rach2/sys/io/uring/abi.h"

#define URING_SETUP 425
#define URING_ENTER 426
#define CLOSE_RANGE 436
#define OPENAT2     437

#define RANGE_UNSHARE 2u
#define RANGE_CLOEXEC 4u

#define TEXT      600 /* the bytes of a path, its NUL included */
#define READERS   4
#define SAID_MOST 8 /* the faults of one row, or of a part of row 4, that are printed */

/* What the processes of a run share. */
struct shared {
    volatile uint32_t wrong;          /* the faults of the row that runs */
    volatile uint32_t said;           /* those of its part that are printed */
    volatile uint32_t known;          /* the answers of row 4 that `known` counts */
    volatile uint32_t seq;            /* odd while a name changes; half of it is the state */
    volatile uint32_t stop;           /* the readers of row 4 end */
    volatile uint32_t gone;           /* D has no path any more, only holds */
    volatile uint32_t looks[READERS]; /* each reader's turns */
    volatile uint32_t beside;         /* the turns that met a change */
    volatile uint32_t busy;           /* the paths answered EBUSY beside an unmount */
    volatile uint32_t pivot_looks;    /* the readers' turns in all namespaces */
    volatile uint32_t passes;         /* the reads of row 5's whole file */
    volatile uint32_t ended;          /* those the kernel's OOM rule ended */
    volatile uint32_t hog_stop;
};

static struct shared *sh;
static const char *row = "setup";
static const char *part = "";
static char work[TEXT / 4] = "/w"; /* the directory the run works in */
static char self_path[TEXT];       /* this program, for row 3 */
static uint32_t times = 1;
static int guest; /* this run is a guest's */

/** Count a fault of the row, and print it with errno when it is one of the
 * first. */
static void wrong(const char *form, ...)
{
    char line[TEXT * 3], said[TEXT * 3 + 200];
    int e = errno, n;
    va_list ap;

    (void)__sync_fetch_and_add(&sh->wrong, 1);
    if (__sync_add_and_fetch(&sh->said, 1) > SAID_MOST) {
        return;
    }
    va_start(ap, form);
    n = vsnprintf(line, sizeof(line), form, ap);
    va_end(ap);
    if (n >= 0) {
        n = snprintf(said, sizeof(said), "steam-join: row %s: wrong: %s (%s)\n", row, line,
                     strerror(e));
        (void)!write(1, said, (size_t)n);
    }
}

/** End the run when the step `what` of its own setup failed. */
static void must(int good, const char *what)
{
    if (good) {
        return;
    }
    dprintf(1, "steam-join: row %s: %s: %s\nSTEAM JOIN FORCE FAIL\n", row, what, strerror(errno));
    if (guest) {
        sync();
        reboot(RB_POWER_OFF);
    }
    _exit(2);
}

/** Sleep `us` microseconds, between two looks at a count. */
static void nap(long us)
{
    struct timespec t = {0, us * 1000};

    nanosleep(&t, NULL);
}

/** dup2 by the call itself, since musl's begins again on EBUSY. */
static int dup_onto(int from, int to)
{
    return (int)syscall(SYS_dup2, from, to);
}

/** The inode of the open file `fd`, or 0. */
static ino_t ino_of(int fd)
{
    struct stat st;

    return fstat(fd, &st) == 0 ? st.st_ino : 0;
}

/** Make the file `path` of `size` bytes `c`, and return its inode. */
static ino_t make_file(const char *path, int c, uint32_t size)
{
    char block[4096];
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0700);
    uint32_t done;
    ino_t ino;

    must(fd >= 0, path);
    memset(block, c, sizeof(block));
    for (done = 0; done < size; done += sizeof(block)) {
        must(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block), path);
    }
    ino = ino_of(fd);
    must(ino != 0 && close(fd) == 0, path);
    return ino;
}

/** Whether the file `path`, which no program is and nobody has open, is still
 * open for writing: execve then answers ETXTBSY in place of ENOEXEC. */
static int still_open(const char *path)
{
    char *argv[2], *envp[1] = {NULL};

    argv[0] = (char *)path;
    argv[1] = NULL;
    (void)execve(path, argv, envp);
    if (errno != ENOEXEC && errno != ETXTBSY) {
        wrong("execve of %s", path);
    }
    return errno == ETXTBSY;
}

/** The open descriptors below 256, as a count, and in `sum` their sum. */
static int open_numbers(int *sum)
{
    int fd, n = 0;

    *sum = 0;
    for (fd = 0; fd < 256; fd++) {
        if (fcntl(fd, F_GETFD) >= 0) {
            n++;
            *sum += fd;
        }
    }
    return n;
}

/* Row 1. The threads of `owned` act only on numbers they were given, so each
 * number must name the thread's own file from the call that gave it to its
 * close. Those of `contested` act on PUBLIC numbers that belong to nobody. */

#define THREADS 9
#define OWN     3 /* the files of one thread */
#define PUBLIC  4
#define LETTERS 4
#define BLOCK   16384u

struct worker {
    void (*turn)(struct worker *w, uint32_t i);
    unsigned self;
    uint32_t random;
    volatile uint32_t turns;
    int pair[2]; /* a socket pair of the thread's own */
    char path[OWN][TEXT / 2];
    ino_t ino[OWN];
};

static struct worker workers[THREADS];
static volatile int stop;
static int lowest; /* the lowest number free when the row begins */
static ino_t letter_ino[LETTERS];
static char letter_path[LETTERS][TEXT / 2];
static volatile uint32_t whole, gone, refused_busy, late;

/** Check that `fd`, which `call` gave, is the file `k` of `w`. */
static void own(struct worker *w, int fd, int k, const char *call)
{
    ino_t got = fd < 0 ? 0 : ino_of(fd);

    if (got != w->ino[k]) {
        wrong("%s gave number %d with inode %lu, not %lu", call, fd, (unsigned long)got,
              (unsigned long)w->ino[k]);
    }
}

/** Close the thread's own number `fd`. */
static void give(int fd, const char *call)
{
    if (close(fd) != 0) {
        wrong("close of number %d after %s", fd, call);
    }
}

/** Open the file `k` of `w`, by its whole path or by its name. */
static int take(struct worker *w, int k, int by_name)
{
    const char *path = w->path[k];
    int fd = open(by_name ? strrchr(path, '/') + 1 : path, O_RDWR);

    own(w, fd, k, by_name ? "open of a name" : "open of a path");
    return fd;
}

/** Open a file, write the thread's mark to it and read it back. */
static void turn_open(struct worker *w, uint32_t i)
{
    int k = (int)(i % OWN), fd = take(w, k, (i / OWN) & 1);
    char mark = (char)('a' + w->self), got = 0;
    off_t at = (off_t)(i * 7 % 4096);

    if (pwrite(fd, &mark, 1, at) != 1 || pread(fd, &got, 1, at) != 1 || got != mark) {
        wrong("write and read by number %d", fd);
    }
    own(w, fd, k, "write");
    give(fd, "open");
}

/** Make a file, whose open begins without the big lock and ends under it, or
 * ask for one that is missing, which gives the number back. */
static void turn_new(struct worker *w, uint32_t i)
{
    char path[TEXT];
    struct stat st;
    int fd;

    snprintf(path, sizeof(path), "%s.%s%u", w->path[0], (i & 1) ? "new" : "none", i);
    if (!(i & 1)) {
        fd = open((i & 2) ? strrchr(path, '/') + 1 : path, O_RDONLY);
        if (fd >= 0 || errno != ENOENT) {
            wrong("open of a missing name gave %d", fd);
        }
        return;
    }
    fd = open((i & 2) ? strrchr(path, '/') + 1 : path, O_CREAT | O_RDWR, 0600);
    if (fd < 0 || stat(path, &st) != 0 || ino_of(fd) != st.st_ino || unlink(path) != 0) {
        wrong("a new file at number %d", fd);
    }
    if (ino_of(fd) != st.st_ino) {
        wrong("a removed file at number %d", fd);
    }
    give(fd, "open of a new file");
}

/** Put one file on another's number by dup2. */
static void turn_dup(struct worker *w, uint32_t i)
{
    int a = take(w, 0, (int)(i & 1)), b = take(w, 1, 0);

    if (dup_onto(a, b) != b) {
        wrong("dup2 of %d to %d", a, b);
    }
    own(w, b, 0, "dup2");
    give(a, "dup2");
    own(w, b, 0, "close of dup2's source");
    give(b, "dup2");
}

/** Close files by close_range, each run of numbers that follow one another. */
static void turn_range(struct worker *w, uint32_t i)
{
    int fd[OWN], k, first = 0;

    (void)i;
    for (k = 0; k < OWN; k++) {
        fd[k] = take(w, k, 0);
    }
    for (k = 1; k <= OWN; k++) {
        if (k < OWN && fd[k] == fd[k - 1] + 1) {
            continue;
        }
        if (syscall(CLOSE_RANGE, fd[first], fd[k - 1], 0) != 0) {
            wrong("close_range of %d to %d", fd[first], fd[k - 1]);
        }
        first = k;
    }
}

/** Send `fd` through the pair of `w` and return the number it comes back at,
 * or -1. */
static int pass(struct worker *w, int fd, int cloexec)
{
    char byte = 'p';
    struct iovec v = {&byte, 1};
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr m;
    struct cmsghdr *c;
    int got = -1;

    memset(&m, 0, sizeof(m));
    memset(&control, 0, sizeof(control));
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = control.data;
    m.msg_controllen = sizeof(control.data);
    c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    if (sendmsg(w->pair[0], &m, 0) != 1) {
        wrong("sendmsg of number %d", fd);
        return -1;
    }
    close(fd);
    memset(&control, 0, sizeof(control));
    m.msg_controllen = sizeof(control.data);
    if (recvmsg(w->pair[1], &m, cloexec ? MSG_CMSG_CLOEXEC : 0) != 1 ||
        (c = CMSG_FIRSTHDR(&m)) == NULL || c->cmsg_type != SCM_RIGHTS) {
        wrong("recvmsg of a descriptor");
        return -1;
    }
    memcpy(&got, CMSG_DATA(c), sizeof(got));
    return got;
}

/** Receive a file by SCM_RIGHTS whose sender has closed it. */
static void turn_pass(struct worker *w, uint32_t i)
{
    int k = (int)(i % OWN), fd = pass(w, take(w, k, 0), (int)(i & 1));

    own(w, fd, k, "recvmsg");
    if (fcntl(fd, F_GETFD) != (int)(i & 1)) {
        wrong("the close-on-exec mark of received number %d", fd);
    }
    give(fd, "recvmsg");
}

/** Read a byte of `file` by the ring `ring`, whose layout is `p`; 0 when the
 * ring did it. */
static int ring_read(int ring, const struct uring_params *p, int file, char *to)
{
    size_t sq = p->sq.extra + p->sq_entries * sizeof(uint32_t);
    size_t cq = p->cq.payload + p->cq_entries * sizeof(struct uring_cqe);
    size_t len = sq > cq ? sq : cq;
    char *q = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
    struct uring_sqe *sqe =
        mmap(NULL, sizeof(*sqe), PROT_READ | PROT_WRITE, MAP_SHARED, ring, (off_t)URING_OFF_SQES);
    const struct uring_cqe *cqe;
    int rc = -1;

    if (q != MAP_FAILED && sqe != MAP_FAILED) {
        memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = URING_OP_READ;
        sqe->fd = file;
        sqe->addr = (uintptr_t)to;
        sqe->len = 1;
        *(uint32_t *)(void *)(q + p->sq.extra) = 0;
        __atomic_store_n((uint32_t *)(void *)(q + p->sq.tail), 1, __ATOMIC_RELEASE);
        if (syscall(URING_ENTER, ring, 1, 1, URING_ENTER_GETEVENTS, NULL, 0) == 1) {
            cqe = (const struct uring_cqe *)(void *)(q + p->cq.payload);
            rc = cqe->res == 1 ? 0 : -1;
        }
    }
    if (q != MAP_FAILED) {
        munmap(q, len);
    }
    if (sqe != MAP_FAILED) {
        munmap(sqe, sizeof(*sqe));
    }
    return rc;
}

/** Take a number for an io_uring, and read the thread's file by the ring. */
static void turn_ring(struct worker *w, uint32_t i)
{
    struct uring_params p;
    int fd = take(w, 0, (int)(i & 1)), ring;
    char got = 0;

    memset(&p, 0, sizeof(p));
    ring = (int)syscall(URING_SETUP, 1, &p);
    if (ring < 0 || ring_read(ring, &p, fd, &got) != 0 || got != (char)('a' + w->self)) {
        wrong("a read of number %d by the io_uring at number %d gave %d", fd, ring, got);
    }
    give(ring, "io_uring_setup");
    own(w, fd, 0, "io_uring");
    give(fd, "io_uring");
}

/** Write a file, close it and execute it: it must be closed by then. */
static void turn_exec(struct worker *w, uint32_t i)
{
    int fd = take(w, (int)(i % OWN), 0);

    if (pwrite(fd, "a", 0, 0) != 0) {
        wrong("write by number %d", fd);
    }
    give(fd, "write");
    if (still_open(w->path[i % OWN])) {
        (void)__sync_fetch_and_add(&late, 1);
        errno = ETXTBSY;
        wrong("the file is open after its close");
    }
}

/** The next number of the thread's own sequence, below `below`. */
static uint32_t draw(struct worker *w, uint32_t below)
{
    w->random ^= w->random << 13;
    w->random ^= w->random >> 17;
    w->random ^= w->random << 5;
    return w->random % below;
}

/** Check a read by the public number `fd`: all of it one file's, or no file. */
static void see_public(int fd)
{
    static __thread char buf[BLOCK];
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    uint32_t i;

    if (n < 0) {
        if (errno != EBADF) {
            wrong("read of public number %d", fd);
        }
        (void)__sync_fetch_and_add(&gone, 1);
        return;
    }
    for (i = 1; i < (uint32_t)n && buf[i] == buf[0]; i++) {
    }
    if (n != (ssize_t)BLOCK || i != BLOCK || buf[0] < 'A' || buf[0] >= 'A' + LETTERS) {
        wrong("a read of public number %d gave %ld bytes, %u of one file", fd, (long)n, i);
    }
    (void)__sync_fetch_and_add(&whole, 1);
}

/** Leave `fd`, the letter `k`, open when its number is public; put it on a
 * public number when it is not, and close it. */
static void leave(struct worker *w, int fd, int k, const char *call)
{
    int to = lowest + (int)draw(w, PUBLIC);

    if (fd < 0) {
        wrong("%s of letter %d", call, k);
        return;
    }
    if (fd < lowest + PUBLIC) {
        return;
    }
    if (ino_of(fd) != letter_ino[k]) {
        wrong("%s gave number %d, not letter %d", call, fd, k);
    }
    if (dup_onto(fd, to) != to) {
        if (errno != EBUSY) {
            wrong("dup2 of %d to public number %d", fd, to);
        }
        (void)__sync_fetch_and_add(&refused_busy, 1);
    }
    if (ino_of(fd) != letter_ino[k]) {
        wrong("number %d after its dup2 is not letter %d", fd, k);
    }
    give(fd, call);
}

/** One step on the public numbers, by chance. */
static void turn_public(struct worker *w, uint32_t i)
{
    int at = lowest + (int)draw(w, PUBLIC), to = lowest + (int)draw(w, PUBLIC);
    int k = (int)draw(w, LETTERS), fd;

    (void)i;
    switch (draw(w, 8)) {
    case 0:
    case 1:
        leave(w, open(letter_path[k], O_RDWR), k, "open");
        break;
    case 2:
        fd = open(letter_path[k], O_RDWR);
        if (fd >= lowest + PUBLIC) {
            leave(w, pass(w, fd, 0), k, "recvmsg");
        }
        break;
    case 3:
        if (close(at) != 0 && errno != EBADF) {
            wrong("close of public number %d", at);
        }
        break;
    case 4:
        if (syscall(CLOSE_RANGE, at, lowest + PUBLIC - 1, 0) != 0) {
            wrong("close_range of public numbers");
        }
        break;
    case 5:
        if (dup_onto(at, to) != to && errno != EBADF && errno != EBUSY) {
            wrong("dup2 of public number %d to %d", at, to);
        }
        break;
    default:
        see_public(at);
        break;
    }
}

/** A thread of row 1: turns until the row ends. */
static void *work_thread(void *arg)
{
    struct worker *w = arg;
    uint32_t i;

    for (i = 0; !stop; i++) {
        w->turn(w, i);
        w->turns++;
    }
    return NULL;
}

/** Run `turns` in a thread each until every one has made `least`, then check
 * that no number was lost or left; returns the turns made. */
static uint32_t threads_run(void (*const turns[THREADS])(struct worker *, uint32_t), uint32_t least)
{
    pthread_t t[THREADS];
    uint32_t sum = 0, enough;
    int before, after, sum_before, sum_after, i;

    before = open_numbers(&sum_before);
    stop = 0;
    for (i = 0; i < THREADS; i++) {
        workers[i].turn = turns[i];
        workers[i].turns = 0;
        must(pthread_create(&t[i], NULL, work_thread, &workers[i]) == 0, "pthread_create");
    }
    do {
        nap(2000);
        for (enough = 1, i = 0; i < THREADS; i++) {
            enough &= workers[i].turns >= least;
        }
    } while (!enough);
    stop = 1;
    for (i = 0; i < THREADS; i++) {
        pthread_join(t[i], NULL);
        sum += workers[i].turns;
    }
    syscall(CLOSE_RANGE, lowest, lowest + PUBLIC - 1, 0);
    after = open_numbers(&sum_after);
    if (after != before || sum_after != sum_before) {
        errno = 0;
        wrong("%d numbers open at the end, not %d", after, before);
    }
    return sum;
}

/** Make the files and the sockets of row 1's threads. */
static void threads_make(void)
{
    int i, k;

    for (i = 0; i < THREADS; i++) {
        struct worker *w = &workers[i];

        w->self = (unsigned)i;
        w->random = 2463534242u + (uint32_t)i * 7919u;
        must(socketpair(AF_UNIX, SOCK_STREAM, 0, w->pair) == 0, "socketpair");
        for (k = 0; k < OWN; k++) {
            snprintf(w->path[k], sizeof(w->path[k]), "%s/own.%d.%d", work, i, k);
            w->ino[k] = make_file(w->path[k], 'a' + i, 4096);
        }
    }
    for (k = 0; k < LETTERS; k++) {
        snprintf(letter_path[k], sizeof(letter_path[k]), "%s/letter.%d", work, k);
        letter_ino[k] = make_file(letter_path[k], 'A' + k, BLOCK);
    }
    lowest = open(letter_path[0], O_RDONLY);
    must(lowest >= 0 && close(lowest) == 0, "the lowest number");
}

/** Check and remove the file `path`, which must hold `size` bytes `c` and be
 * open nowhere. */
static void file_end(const char *path, int c, uint32_t size)
{
    char buf[BLOCK];
    int fd;
    ssize_t n;
    uint32_t i;

    if (still_open(path)) {
        wrong("%s is open at the end", path);
    }
    fd = open(path, O_RDONLY);
    n = read(fd, buf, sizeof(buf));
    for (i = 0; i < size && (ssize_t)i < n && buf[i] == (char)c; i++) {
    }
    if (n != (ssize_t)size || i != size) {
        wrong("%s holds what its owner did not write, at byte %u of %ld", path, i, (long)n);
    }
    close(fd);
    must(unlink(path) == 0, path);
}

/** Check and remove what `threads_make` made. */
static void threads_drop(void)
{
    int i, k;

    for (i = 0; i < THREADS; i++) {
        for (k = 0; k < OWN; k++) {
            file_end(workers[i].path[k], 'a' + i, 4096);
        }
    }
    for (k = 0; k < LETTERS; k++) {
        file_end(letter_path[k], 'A' + k, BLOCK);
    }
}

/** Row 1: a number's life. */
static void numbers(void)
{
    static void (*const owned[THREADS])(struct worker *, uint32_t) = {
        turn_open, turn_new, turn_dup, turn_range, turn_pass, turn_ring, turn_exec, turn_exec,
        turn_new};
    void (*contested[THREADS])(struct worker *, uint32_t);
    uint32_t n;
    int i;

    threads_make();
    n = threads_run(owned, 2000 * times);
    dprintf(1, "steam-join: row %s: %u turns on numbers of their own, %u files open after close\n",
            row, n, late);
    for (i = 0; i < THREADS; i++) {
        contested[i] = turn_public;
    }
    n = threads_run(contested, 10000 * times);
    dprintf(1,
            "steam-join: row %s: %u turns on public numbers, %u reads whole, %u of no file, "
            "%u dup2 busy\n",
            row, n, whole, gone, refused_busy);
    threads_drop();
}

/* Row 2: an open of a FIFO that waits for its other end, ended by a signal.
 * Between the turns nothing is open past `lowest`, so the open that waits has
 * that number. */

#define TAKERS 3

/* The gate of a turn's begin and end, and the one the takers and the first
 * thread meet at while the other waits in its open. */
static pthread_barrier_t gate, taker_gate;
static volatile pid_t waiter;
static volatile int waiting, waited, wait_errno, turn_kind, reserved, handled, ended;
static char fifo[TEXT];

/** Count the signal that ends the wait. */
static void on_signal(int sig)
{
    (void)sig;
    handled++;
}

/** Wait at the gate for the other threads of the row. */
static void at_gate(void)
{
    (void)pthread_barrier_wait(&gate);
}

/** Wait at the takers' gate. */
static void at_taker_gate(void)
{
    (void)pthread_barrier_wait(&taker_gate);
}

/** Whether the turn has no other thread take numbers. */
static int quiet_turn(void)
{
    return turn_kind % 4 == 3;
}

/** How the wait of the turn ends: 0 by a signal, 1 by one after which the
 * call begins again and the FIFO's other end, 2 by both at once. */
static int turn_end(void)
{
    return (turn_kind / 4) % 3;
}

/** Whether `fd`, which the open that waited gave, is the FIFO: a byte goes
 * through it, from or to the end `end_wait` has open. */
static int is_fifo(int fd)
{
    char byte = 'q';

    if (turn_kind & 1) {
        return write(fd, &byte, 1) == 1;
    }
    byte = 0;
    return read(fd, &byte, 1) == 1 && byte == 'q';
}

/** The thread whose open waits, and which opens a file right after it. */
static void *wait_open(void *arg)
{
    struct worker *w = arg;
    int fd;

    waiter = (pid_t)syscall(SYS_gettid);
    for (;;) {
        at_gate();
        if (ended) {
            return NULL;
        }
        waiting = 1;
        fd = open(fifo, (turn_kind & 1) ? O_WRONLY : O_RDONLY);
        wait_errno = fd < 0 ? errno : 0;
        if (fd >= 0) {
            if (!is_fifo(fd)) {
                wrong("the open that waited gave number %d, not the FIFO", fd);
            }
            give(fd, "an open that waited");
        }
        fd = take(w, 0, 0);
        if (quiet_turn() && turn_end() == 0 && fd != lowest) {
            wrong("the open after the wait gave number %d, not %d", fd, lowest);
        }
        give(fd, "open after a wait");
        waited = 1;
        at_gate();
    }
}

/** A thread that takes numbers beside the wait; none may be the reserved one
 * while `reserved` says so. */
static void *take_numbers(void *arg)
{
    struct worker *w = arg;
    int a, b, held;
    uint32_t i;

    for (;;) {
        at_gate();
        at_taker_gate();
        if (ended) {
            return NULL;
        }
        for (i = 0; !quiet_turn() && (i < 8 || !waited); i++) {
            held = reserved;
            a = take(w, 0, (int)(i & 1));
            b = take(w, 1, 0);
            if (held >= 0 && reserved == held && (a == held || b == held)) {
                wrong("number %d, which an open that waits has, was given again", held);
            }
            if (dup_onto(a, b) != b) {
                wrong("dup2 of %d to %d", a, b);
            }
            own(w, b, 0, "dup2");
            give(a, "open");
            give(b, "dup2");
            w->turns++;
        }
        at_gate();
    }
}

/** Wait until the thread `waiter` sleeps in its open, by its state in the
 * open file `state`. */
static void until_asleep(int state)
{
    char text[256];
    const char *end;
    ssize_t n;

    for (;;) {
        if (waiting) {
            n = pread(state, text, sizeof(text) - 1, 0);
            must(n > 0, "the state of the thread that waits");
            text[n] = '\0';
            end = strrchr(text, ')');
            if (end && end[1] == ' ' && end[2] == 'S') {
                return;
            }
        }
        nap(100);
    }
}

/** Check what the calls of others answer for the number that an open that
 * waits has. */
static void see_reserved(int fd, int other)
{
    if (dup_onto(other, fd) != -1 || errno != EBUSY) {
        wrong("dup2 to the reserved number %d", fd);
    }
    if (close(fd) != -1 || errno != EBADF) {
        wrong("close of the reserved number %d", fd);
    }
    if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) {
        wrong("fcntl of the reserved number %d", fd);
    }
    if (syscall(CLOSE_RANGE, fd, fd, (turn_kind & 2) ? RANGE_CLOEXEC : 0) != 0) {
        wrong("close_range of the reserved number %d", fd);
    }
}

/** End the wait of this turn in its way (`turn_end`). */
static void end_wait(void)
{
    struct sigaction sa;
    int how = turn_end(), fd = -1;
    char byte = 'q';

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sa.sa_flags = how == 1 ? SA_RESTART : 0;
    must(sigaction(SIGUSR1, &sa, NULL) == 0, "sigaction");
    handled = 0;
    reserved = -1;
    if (how == 1) {
        syscall(SYS_tkill, waiter, SIGUSR1);
        while (!handled) {
            nap(100);
        }
    }
    if (how != 0) {
        fd = open(fifo, O_RDWR | O_NONBLOCK);
        must(fd >= 0, "the FIFO's other end");
        must((turn_kind & 1) || write(fd, &byte, 1) == 1, "a write to the FIFO");
        byte = 0;
    }
    if (how != 1) {
        syscall(SYS_tkill, waiter, SIGUSR1);
    }
    while (!waited) {
        nap(100);
    }
    if (fd >= 0) {
        if ((turn_kind & 1) && wait_errno == 0 && (read(fd, &byte, 1) != 1 || byte != 'q')) {
            wrong("the byte written by the open that waited is not in the FIFO");
        }
        give(fd, "open of the FIFO's other end");
    }
    if (wait_errno != 0 ? wait_errno != EINTR || how == 1 : how == 0) {
        errno = wait_errno;
        wrong("the open that waited, ended the way %d", how);
    }
}

/** One turn of row 2, whose number is `turn_kind`; `state` is the waiter's
 * state and `other` a number that is open. */
static void wait_turn(int state, int other)
{
    int fd, k;

    waiting = waited = 0;
    reserved = -1;
    at_gate();
    until_asleep(state);
    see_reserved(lowest, other);
    reserved = lowest;
    at_taker_gate();
    for (k = 0; k < 4; k++) {
        see_reserved(lowest, other);
        nap(50);
    }
    end_wait();
    at_gate();
    fd = open(letter_path[0], O_RDONLY);
    if (fd != lowest) {
        wrong("the open after a turn gave number %d, not %d", fd, lowest);
    }
    close(fd);
}

/** Row 2: a signal in an open that waits. */
static void waits(void)
{
    pthread_t t[TAKERS + 1];
    uint32_t i, rounds = 600 * times, turns = 0;
    char path[64];
    int k, state;

    threads_make();
    snprintf(fifo, sizeof(fifo), "%s/fifo", work);
    must(mkfifo(fifo, 0600) == 0, "mkfifo");
    must(pthread_barrier_init(&gate, NULL, TAKERS + 2) == 0, "the gate");
    must(pthread_barrier_init(&taker_gate, NULL, TAKERS + 1) == 0, "the takers' gate");
    must(pthread_create(&t[TAKERS], NULL, wait_open, &workers[TAKERS]) == 0, "pthread_create");
    for (k = 0; k < TAKERS; k++) {
        must(pthread_create(&t[k], NULL, take_numbers, &workers[k]) == 0, "pthread_create");
    }
    while (!waiter) {
        nap(100);
    }
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)waiter);
    state = open(path, O_RDONLY);
    must(state >= 0, path);
    lowest = state + 1;
    for (i = 0; i < rounds; i++) {
        turn_kind = (int)i;
        wait_turn(state, workers[0].pair[0]);
    }
    ended = 1;
    at_gate();
    at_taker_gate();
    for (k = 0; k <= TAKERS; k++) {
        pthread_join(t[k], NULL);
        turns += workers[k].turns;
    }
    dprintf(1, "steam-join: row %s: %u waits ended beside %u turns\n", row, rounds, turns);
    must(unlink(fifo) == 0, fifo);
    threads_drop();
}

/* Row 3: execve of a process that shares its descriptor table. The process
 * `sharer` opens MARKED files, leaves two numbers among them free, and makes
 * the process that marks the numbers from FIRST to LAST and executes this
 * program again, while it opens and closes files at the two. */

#define MARKED 12
#define FIRST  2
#define LAST   9
#define HOLE_A 4
#define HOLE_B 7

/** Whether `k` is one of the two numbers left free. */
static int hole(int k)
{
    return k == HOLE_A || k == HOLE_B;
}

/** The name of row 3's file `k`, in a static buffer. */
static const char *marked_path(int k)
{
    static char path[TEXT];

    snprintf(path, sizeof(path), "%s/marked.%d", work, k);
    return path;
}

/** The inode of row 3's file `k` by its name, or 0. */
static ino_t marked_ino(int k)
{
    struct stat st;

    return stat(marked_path(k), &st) == 0 ? st.st_ino : 0;
}

/** Complain, as the program after its execve, of the number `fd`. */
static int amiss(const char *what, int fd, unsigned mode)
{
    dprintf(1, "steam-join: row 3: wrong: after execve, flags %u, number %d %s\n", mode, fd, what);
    return 1;
}

/** This program after row 3's execve: `argv` has the first number, the flags
 * of the close_range and the directory. Returns the exit status. */
static int after_exec(char **argv)
{
    int base = atoi(argv[2]), k, bad = 0;
    unsigned mode = (unsigned)atoi(argv[3]);
    ino_t got;

    snprintf(work, sizeof(work), "%s", argv[4]);
    for (k = 0; k < MARKED + 8; k++) {
        got = ino_of(base + k);
        if (k >= MARKED || hole(k)) {
            /* The sharer's own files: with a table of its own from the
             * marking on, this process has none of them in the range. */
            if (got != 0 && got != marked_ino(HOLE_A) && got != marked_ino(HOLE_B)) {
                bad |= amiss("is no file of the sharer", base + k, mode);
            }
            if (got != 0 && k <= LAST && (mode & RANGE_UNSHARE)) {
                bad |= amiss("is open past its mark", base + k, mode);
            }
        } else if (k >= FIRST && k <= LAST) {
            if (got != 0) {
                bad |= amiss("is open past its mark", base + k, mode);
            }
        } else if (got != marked_ino(k) || fcntl(base + k, F_GETFD) != 0) {
            bad |= amiss("is not the file it was", base + k, mode);
        }
    }
    return bad;
}

/** The process that marks and executes, with the flags `mode`. When the table
 * stays shared it marks and clears many times first. */
static void mark_and_exec(int base, unsigned mode, int marks)
{
    char number[16], flags[16];
    char *argv[6];
    char *envp[1] = {NULL};
    int i, k;

    for (i = 0; !(mode & RANGE_UNSHARE) && i < marks; i++) {
        if (syscall(CLOSE_RANGE, base + FIRST, base + LAST, RANGE_CLOEXEC) != 0) {
            _exit(3);
        }
        for (k = FIRST; k <= LAST; k++) {
            if (!hole(k) && (fcntl(base + k, F_GETFD) != FD_CLOEXEC ||
                             fcntl(base + k, F_SETFD, 0) != 0)) {
                _exit(4);
            }
        }
    }
    if (syscall(CLOSE_RANGE, base + FIRST, base + LAST, mode) != 0) {
        _exit(5);
    }
    snprintf(number, sizeof(number), "%d", base);
    snprintf(flags, sizeof(flags), "%u", mode);
    argv[0] = self_path;
    argv[1] = (char *)"after-exec";
    argv[2] = number;
    argv[3] = flags;
    argv[4] = work;
    argv[5] = NULL;
    execve(self_path, argv, envp);
    _exit(6);
}

/** Open and close the files of the two free numbers once, as the only thread
 * that opens anything in the table. */
static void use_holes(int base, const ino_t *ino, int cloexec)
{
    static const int at[2] = {HOLE_A, HOLE_B};
    int fd[2], k;

    for (k = 0; k < 2; k++) {
        fd[k] = open(marked_path(at[k]), O_RDWR | (cloexec ? O_CLOEXEC : 0));
        if (fd[k] < 0 || ino_of(fd[k]) != ino[at[k]]) {
            wrong("open beside the marks gave number %d", fd[k]);
        }
    }
    for (k = 0; k < 2; k++) {
        give(fd[k], "open beside the marks");
        if (fcntl(fd[k], F_GETFD) != -1 || errno != EBADF) {
            wrong("number %d, of base %d, is open after its close", fd[k], base);
        }
    }
}

/** The sharer: one turn of row 3 with the flags `mode`. Exits. */
static void sharer(unsigned mode, uint32_t turn)
{
    ino_t ino[MARKED];
    int fd, k, base = -1, status = -1, want;
    pid_t pid;
    uint32_t i;

    for (k = 0; k < MARKED; k++) {
        ino[k] = marked_ino(k);
        fd = open(marked_path(k), O_RDWR);
        base = k == 0 ? fd : base;
        must(fd == base + k, "the marked files");
    }
    close(base + HOLE_A);
    close(base + HOLE_B);
    pid = (pid_t)syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
    must(pid >= 0, "clone");
    if (pid == 0) {
        mark_and_exec(base, mode, (int)(turn % 64));
    }
    for (i = 0; waitpid(pid, &status, WNOHANG) == 0; i++) {
        use_holes(base, ino, (int)(i & 1));
        (void)__sync_fetch_and_add(&sh->beside, 1);
    }
    if (status != 0) {
        wrong("the program ended with status %#x, flags %u", (unsigned)status, mode);
    }
    for (k = 0; k < MARKED + 8; k++) {
        want = !(mode & RANGE_UNSHARE) && k >= FIRST && k <= LAST ? FD_CLOEXEC : 0;
        if (k >= MARKED || hole(k)) {
            if (fcntl(base + k, F_GETFD) >= 0) {
                wrong("the sharer's number %d is left open, flags %u", base + k, mode);
            }
        } else if (ino_of(base + k) != ino[k] || fcntl(base + k, F_GETFD) != want) {
            wrong("the sharer's number %d after the execve, flags %u", base + k, mode);
        }
    }
    if (still_open(marked_path(HOLE_A)) || still_open(marked_path(HOLE_B))) {
        wrong("a file closed beside the execve is open");
    }
    _exit(0);
}

/** Row 3: execve with the marks close_range set. */
static void execs(void)
{
    static const unsigned mode[3] = {RANGE_CLOEXEC, RANGE_CLOEXEC | RANGE_UNSHARE, RANGE_UNSHARE};
    uint32_t i, rounds = 900 * times;
    int k, status;
    pid_t pid;

    for (k = 0; k < MARKED; k++) {
        (void)make_file(marked_path(k), 'm', 4096);
    }
    for (i = 0; i < rounds; i++) {
        pid = fork();
        must(pid >= 0, "fork");
        if (pid == 0) {
            sharer(mode[i % 3], i);
        }
        if (waitpid(pid, &status, 0) != pid || status != 0) {
            wrong("the sharer ended with status %#x", (unsigned)status);
        }
    }
    dprintf(1, "steam-join: row %s: %u execs beside %u turns of the sharer\n", row, rounds,
            sh->beside);
    for (k = 0; k < MARKED; k++) {
        unlink(marked_path(k));
    }
}

/* Row 4: names beside mounts. In each part a directory D, which holds e/f, is
 * at one of two places, and one process moves it between them. READERS
 * processes hold D with O_PATH, stand in D/e and compare what the held
 * directory answers with a walk of its path. `sh->seq` is odd during a move,
 * so an answer between two equal even reads of it has one right value.
 *
 * Three answers of Rach2 that Linux does not give are older than the kernel
 * this program was written for, and are counted apart (`known`), so that a
 * part fails by others alone:
 *
 *     getcwd gives the path of the last chdir after a rename above it
 *     while a directory above a bind's source has another name than when the
 *         bind was made, no name is found by a directory held through the
 *         bind (ENOENT), and a path in /proc is the source's
 *     what is held from before a pivot_root has its old path in /proc, and
 *         getcwd there is ENOENT, though the old root is mounted in the new */

struct part {
    const char *name;
    void (*make)(void);
    void (*move)(int to); /* from the place 1 - `to` */
    void (*drop)(void);   /* from the place 0, with plain unmounts */
    const char *at[2];    /* D's places, below the directory of the run */
};

static char place[2][TEXT]; /* D's places, whole */
static ino_t ino_d, ino_e, ino_f;
static int self_number; /* a reader's */

/** The path `name` below the run's directory, in one of four static
 * buffers. */
static const char *at(const char *name)
{
    static char path[4][TEXT];
    static int next;

    next = (next + 1) % 4;
    snprintf(path[next], sizeof(path[next]), "%s/%s", work, name);
    return path[next];
}

/** Make the directory `name` below the run's. */
static void dir_make(const char *name)
{
    must(mkdir(at(name), 0755) == 0, at(name));
}

/** Remove the directory `name` below the run's. */
static void dir_drop(const char *name)
{
    must(rmdir(at(name)) == 0, at(name));
}

/** Make D as the directory `name`. */
static void d_make(const char *name)
{
    char path[TEXT / 2];

    dir_make(name);
    snprintf(path, sizeof(path), "%s/e", name);
    dir_make(path);
    snprintf(path, sizeof(path), "%s/e/f", name);
    (void)make_file(at(path), 'f', 4096);
}

/** Remove D, the directory `name`. */
static void d_drop(const char *name)
{
    char path[TEXT / 2];

    snprintf(path, sizeof(path), "%s/e/f", name);
    must(unlink(at(path)) == 0, at(path));
    snprintf(path, sizeof(path), "%s/e", name);
    dir_drop(path);
    dir_drop(name);
}

/** Mount a tmpfs on the directory `name`. */
static void tmpfs_on(const char *name)
{
    must(mount("tmpfs", at(name), "tmpfs", 0, "mode=755") == 0, at(name));
}

/** Bind the directory `from` on `to`. */
static void bind_on(const char *from, const char *to)
{
    must(mount(at(from), at(to), NULL, MS_BIND, NULL) == 0, at(to));
}

/** Unmount `name`, which nothing may use any more. */
static void unmount(const char *name)
{
    must(umount(at(name)) == 0, at(name));
}

/** Rename `from` to `to`, both below the run's directory. */
static void renamed(const char *from, const char *to)
{
    must(rename(at(from), at(to)) == 0, "rename");
}

/* moved: a tmpfs goes from one directory to another by MS_MOVE. */
static void moved_make(void)
{
    dir_make("a");
    dir_make("a/m");
    dir_make("b");
    dir_make("b/m");
    tmpfs_on("a/m");
    d_make("a/m/d");
}
static void moved_move(int to)
{
    must(mount(at(to ? "a/m" : "b/m"), at(to ? "b/m" : "a/m"), NULL, MS_MOVE, NULL) == 0,
         "a move of the mount");
}
static void moved_drop(void)
{
    d_drop("a/m/d");
    unmount("a/m");
    dir_drop("a/m");
    dir_drop("a");
    dir_drop("b/m");
    dir_drop("b");
}

/* renamed: a directory two levels above D is renamed on the disk. */
static void renamed_make(void)
{
    dir_make("x");
    dir_make("x/p");
    d_make("x/p/d");
}
static void renamed_move(int to)
{
    renamed(to ? "x" : "y", to ? "y" : "x");
}
static void renamed_drop(void)
{
    d_drop("x/p/d");
    dir_drop("x/p");
    dir_drop("x");
}

/* memory: the same in a tmpfs. */
static void memory_make(void)
{
    dir_make("t");
    tmpfs_on("t");
    dir_make("t/x");
    dir_make("t/x/p");
    d_make("t/x/p/d");
}
static void memory_move(int to)
{
    renamed(to ? "t/x" : "t/y", to ? "t/y" : "t/x");
}
static void memory_drop(void)
{
    d_drop("t/x/p/d");
    unmount("t");
    dir_drop("t");
}

/* below: D is in a tmpfs whose place is below the renamed directory. */
static void below_make(void)
{
    dir_make("x");
    dir_make("x/m");
    tmpfs_on("x/m");
    d_make("x/m/d");
}
static void below_drop(void)
{
    d_drop("x/m/d");
    unmount("x/m");
    dir_drop("x/m");
    dir_drop("x");
}

/* source: D is seen through a bind, and a directory above the bind's source
 * is renamed, which changes no path of the bind. */
static void source_make(void)
{
    dir_make("t");
    dir_make("x");
    dir_make("x/s");
    d_make("x/s/d");
    bind_on("x/s", "t");
}
static void source_drop(void)
{
    d_drop("t/d");
    unmount("t");
    dir_drop("x/s");
    dir_drop("x");
    dir_drop("t");
}

static const struct part parts[] = {
    {"moved", moved_make, moved_move, moved_drop, {"a/m/d", "b/m/d"}},
    {"renamed", renamed_make, renamed_move, renamed_drop, {"x/p/d", "y/p/d"}},
    {"memory", memory_make, memory_move, memory_drop, {"t/x/p/d", "t/y/p/d"}},
    {"below", below_make, renamed_move, below_drop, {"x/m/d", "y/m/d"}},
    {"source", source_make, renamed_move, source_drop, {"t/d", "t/d"}},
};
#define PARTS ((int)(sizeof(parts) / sizeof(parts[0])))

/** Read into `to` the path /proc gives the descriptor `fd`. */
static void path_of(int fd, char *to)
{
    char link[64];
    ssize_t n;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, to, TEXT - 1);
    if (n < 0) {
        snprintf(to, TEXT, "error %d", errno);
        return;
    }
    to[n] = '\0';
}

/** Read into `to` the working directory, as the kernel gives it. */
static void path_here(char *to)
{
    long n = syscall(SYS_getcwd, to, TEXT);

    if (n < 0) {
        snprintf(to, TEXT, "error %d", errno);
    }
}

/** Whether `got` is D's place `k` with `more` after it. */
static int is_at(const char *got, int k, const char *more)
{
    size_t n = strlen(place[k]);

    return strncmp(got, place[k], n) == 0 && strcmp(got + n, more) == 0;
}

/** Whether `got` is an answer for what no path leads to, once the old root
 * is detached. Linux gives the path from that root, which is place 0, after
 * "(unreachable)" in getcwd, and Rach2 answers getcwd by ENOENT. */
static int is_cut_off(const char *got, const char *more)
{
    return sh->gone && (strcmp(got, "error 2") == 0 ||
                        (strncmp(got, "(unreachable)", 13) == 0 && is_at(got + 13, 0, more)));
}

/** Count an answer that is one of the three above. */
static int known(void)
{
    (void)__sync_fetch_and_add(&sh->known, 1);
    return 1;
}

/** Whether `got`, the path of what is at `more` below D with D at `state`, or
 * beside a move when not `still`, is a known difference; `cwd` when getcwd
 * gave it. */
static int is_known(const char *got, const char *more, int state, int still, int cwd)
{
    if (strcmp(part, "pivot") == 0) {
        return (state == 1 && is_at(got, 0, more)) || (cwd && strcmp(got, "error 2") == 0);
    }
    if (strcmp(part, "source") == 0) {
        return !cwd && (state == 1 || !still);
    }
    return cwd && is_at(got, 1 - state, more);
}

/** Check the path `got` of what is at `more` below D, read between the reads
 * `s1` and `s2` of the sequence. An empty one is that of a failed open, which
 * `step` has judged. */
static void see_path(const char *what, const char *got, const char *more, uint32_t s1, uint32_t s2)
{
    int still = s1 == s2 && !(s1 & 1), state = (int)(s1 / 2) & 1;

    if (got[0] == '\0') {
        return;
    }
    if (still ? !is_at(got, state, more)
              : !is_at(got, 0, more) && !is_at(got, 1, more) && !is_cut_off(got, more)) {
        if (is_known(got, more, state, still, strcmp(what, "getcwd") == 0)) {
            (void)known();
            return;
        }
        errno = 0;
        wrong("%s: %s is \"%s\", place %d, sequence %u to %u", part, what, got, state, s1, s2);
    }
}

/** Open `name` from `dir` with `flags`, which must always give the inode
 * `ino`, and put its path in `to`. */
static void step(int dir, const char *name, int flags, ino_t ino, char *to)
{
    int fd = openat(dir, name, flags | O_CLOEXEC);

    to[0] = '\0';
    if (fd < 0 && errno == ENOENT && strcmp(part, "source") == 0) {
        (void)known();
        return;
    }
    if (fd < 0 || ino_of(fd) != ino) {
        wrong("%s: openat of %s gave %d", part, name, fd);
    }
    if (fd >= 0) {
        path_of(fd, to);
        close(fd);
    }
}

/** Compare what the held directory `d` and the working directory answer. */
static void see_held(int d)
{
    char got[7][TEXT];
    uint32_t s1 = sh->seq, s2;

    path_of(d, got[0]);
    path_here(got[1]);
    step(d, "e", O_PATH | O_DIRECTORY, ino_e, got[2]);
    step(d, "e/f", O_RDONLY, ino_f, got[3]);
    step(AT_FDCWD, "f", O_PATH, ino_f, got[4]);
    step(AT_FDCWD, "../e/../e/f", O_PATH | O_NOFOLLOW, ino_f, got[5]);
    step(AT_FDCWD, "..", O_RDONLY | O_DIRECTORY, ino_d, got[6]);
    s2 = sh->seq;
    if (s1 != s2 || (s1 & 1)) {
        (void)__sync_fetch_and_add(&sh->beside, 1);
    }
    see_path("the held directory", got[0], "", s1, s2);
    see_path("getcwd", got[1], "/e", s1, s2);
    see_path("O_PATH of e by the held directory", got[2], "/e", s1, s2);
    see_path("e/f by the held directory", got[3], "/e/f", s1, s2);
    see_path("f by the working directory", got[4], "/e/f", s1, s2);
    see_path("f by ..", got[5], "/e/f", s1, s2);
    see_path("..", got[6], "", s1, s2);
}

/** Open the whole path `path` one of three ways: 0 reads, 1 is O_PATH, and 2
 * is openat2, which walks under the big lock. */
static int open_way(const char *path, int way, int dir)
{
    struct {
        uint64_t flags, mode, resolve;
    } how;
    int flags = O_CLOEXEC | (dir ? O_DIRECTORY : 0);

    if (way < 2) {
        return open(path, flags | (way ? O_PATH : O_RDONLY));
    }
    memset(&how, 0, sizeof(how));
    how.flags = (uint64_t)(flags | O_PATH);
    return (int)syscall(OPENAT2, AT_FDCWD, path, &how, sizeof(how));
}

/** Check a walk of the place `k` to `more`, whose inode is `ino`: it finds it
 * when D is there and ENOENT when it is not, and one of the two beside a
 * move. */
static void see_place(int k, const char *more, ino_t ino, int way)
{
    char path[TEXT + 8];
    uint32_t s1 = sh->seq, s2;
    int fd, e, always = strcmp(place[0], place[1]) == 0, state = (int)(s1 / 2) & 1;
    ino_t got = 0;

    snprintf(path, sizeof(path), "%s%s", place[k], more);
    fd = open_way(path, way, ino != ino_f);
    e = errno;
    s2 = sh->seq;
    if (fd >= 0) {
        got = ino_of(fd);
        close(fd);
    }
    if (fd < 0 && e == EBUSY && (s1 != s2 || (s1 & 1))) {
        (void)__sync_fetch_and_add(&sh->busy, 1);
        return;
    }
    errno = fd < 0 ? e : 0;
    if (fd >= 0 && got != ino) {
        wrong("%s: %s names another file, way %d", part, path, way);
    } else if (fd < 0 && (e != ENOENT || always)) {
        wrong("%s: open of %s, way %d", part, path, way);
    } else if (!always && s1 == s2 && !(s1 & 1) && (fd >= 0) != (k == state)) {
        wrong("%s: open of %s, way %d, gave %d with D at place %d", part, path, way, fd, state);
    }
}

/** Stand in D/e by its path, which the part of the bind's source has at any
 * time. */
static void stand_by_path(void)
{
    char path[TEXT + 8];

    snprintf(path, sizeof(path), "%s/e", place[0]);
    must(chdir(path) == 0, path);
}

/** Take a new hold of D by one of its places, and stand in D/e; or keep the
 * hold `d` when no place leads there. */
static int stand(int d)
{
    int fd = -1, e;
    uint32_t i;

    for (i = 0; fd < 0; i++) {
        if (sh->gone && d >= 0) {
            return d;
        }
        fd = open(place[i & 1], O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0 && errno != ENOENT && errno != EBUSY) {
            wrong("%s: open of %s", part, place[i & 1]);
        }
    }
    if (ino_of(fd) != ino_d) {
        wrong("%s: a place of D names another directory", part);
    }
    e = openat(fd, "e", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (e < 0 || fchdir(e) != 0) {
        if (errno != ENOENT || strcmp(part, "source") != 0) {
            wrong("%s: fchdir to e", part);
        }
        (void)known();
        stand_by_path();
    }
    if (e >= 0) {
        close(e);
    }
    if (d >= 0) {
        close(d);
    }
    return fd;
}

/** A reader of the parts with two places, until the part ends. */
static void read_places(void)
{
    uint32_t i;
    int d = -1;

    for (i = 0; !sh->stop; i++) {
        if (i % 8 == 0) {
            d = stand(d);
        }
        see_held(d);
        see_place((int)(i & 1), "/e/f", ino_f, (int)(i / 2 % 3));
        see_place((int)(~i & 1), "/e", ino_e, (int)(i / 2 % 3));
        sh->looks[self_number]++;
    }
}

/** Whether `got` is the path `more` below the detached bind of D: at its old
 * place, as Rach2 keeps it, or from the mount's own root, as Linux gives it;
 * getcwd of the latter is "(unreachable)" and the path. */
static int is_detached(const char *got, const char *more)
{
    const char *from = strncmp(got, "(unreachable)", 13) == 0 ? got + 13 : got;

    return is_at(got, 0, more) || (strncmp(from, "/d", 2) == 0 && strcmp(from + 2, more) == 0) ||
           strcmp(got, "error 2") == 0;
}

/** A reader of the bind that is mounted and detached: D is at place 0 or
 * nowhere, and a held D stays whole after its mount has gone. */
static void read_detached(void)
{
    char got[4][TEXT];
    uint32_t s1, s2;
    int d, i;

    while (!sh->stop) {
        sh->looks[self_number]++;
        s1 = sh->seq;
        d = open(place[0], O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (d < 0) {
            if (errno == EBUSY) {
                (void)__sync_fetch_and_add(&sh->busy, 1);
            } else if (errno != ENOENT || (sh->seq == s1 && !(s1 & 1) && (s1 / 2 & 1))) {
                wrong("%s: open of %s", part, place[0]);
            }
            continue;
        }
        if (ino_of(d) != ino_d || fchdir(d) != 0) {
            wrong("%s: the bind's directory", part);
        }
        for (i = 0; i < 6; i++) {
            path_of(d, got[0]);
            path_here(got[1]);
            step(d, "e", O_PATH | O_DIRECTORY, ino_e, got[2]);
            step(AT_FDCWD, "e/../e/f", O_RDONLY, ino_f, got[3]);
            s2 = sh->seq;
            if (s1 == s2 && !(s1 & 1)
                    ? !is_at(got[0], 0, "") || !is_at(got[1], 0, "") || !is_at(got[2], 0, "/e") ||
                          !is_at(got[3], 0, "/e/f")
                    : !is_detached(got[0], "") || !is_detached(got[1], "") ||
                          !is_detached(got[2], "/e") || !is_detached(got[3], "/e/f")) {
                errno = 0;
                wrong("%s: paths \"%s\", \"%s\", \"%s\", \"%s\", sequence %u to %u", part, got[0],
                      got[1], got[2], got[3], s1, s2);
            }
            (void)__sync_fetch_and_add(&sh->beside, s1 != s2);
        }
        must(chdir("/") == 0 && close(d) == 0, "the end of a hold");
    }
}

/** Wait until each reader has made two more turns, so one whole turn. */
static void looked(void)
{
    uint32_t from[READERS];
    int k;

    for (k = 0; k < READERS; k++) {
        from[k] = sh->looks[k];
    }
    for (k = 0; k < READERS; k++) {
        while (sh->looks[k] - from[k] < 2) {
            nap(50);
        }
    }
}

/** Start the READERS processes of `reader`, whose numbers go to `pid`. */
static void readers_start(void (*reader)(void), pid_t *pid)
{
    int k;

    sh->seq = sh->stop = sh->gone = 0;
    for (k = 0; k < READERS; k++) {
        sh->looks[k] = 0;
        pid[k] = fork();
        must(pid[k] >= 0, "fork");
        if (pid[k] == 0) {
            self_number = k;
            reader();
            _exit(0);
        }
    }
}

/** End the readers `pid`, and return the looks they made. */
static uint32_t readers_end(const pid_t *pid)
{
    uint32_t looks = 0;
    int k, status;

    sh->stop = 1;
    for (k = 0; k < READERS; k++) {
        if (waitpid(pid[k], &status, 0) != pid[k] || status != 0) {
            wrong("%s: a reader ended with status %#x", part, (unsigned)status);
        }
        looks += sh->looks[k];
    }
    return looks;
}

/** Clear the counts of a part. */
static void counts_clear(void)
{
    sh->beside = sh->busy = sh->said = sh->known = 0;
}

/** Run the readers beside `moves` calls of `move`, seven of eight with a whole
 * look of every reader before the next one. */
static void beside(void (*reader)(void), void (*move)(int to), uint32_t moves)
{
    pid_t pid[READERS];
    uint32_t i, looks;

    counts_clear();
    readers_start(reader, pid);
    for (i = 0; i < moves; i++) {
        __sync_fetch_and_add(&sh->seq, 1);
        move((int)(~i & 1));
        __sync_fetch_and_add(&sh->seq, 1);
        if (i % 16 > 1) {
            looked();
        }
    }
    looks = readers_end(pid);
    dprintf(1,
            "steam-join: row %s: %s: %u moves, %u looks, %u beside a move, %u EBUSY, "
            "%u known\n",
            row, part, moves, looks, sh->beside, sh->busy, sh->known);
}

/** Mount and detach the bind of the source of D. */
static void detached_move(int to)
{
    if (to) {
        bind_on("s", "t");
    } else {
        must(umount2(at("t"), MNT_DETACH) == 0, "a lazy unmount");
    }
}

/** Set the inodes of D, which is the directory `name`. */
static void d_inodes(const char *name)
{
    struct stat d, e, f;
    char path[TEXT];

    snprintf(path, sizeof(path), "%s/e", name);
    must(stat(name, &d) == 0 && stat(path, &e) == 0, path);
    snprintf(path, sizeof(path), "%s/e/f", name);
    must(stat(path, &f) == 0, path);
    ino_d = d.st_ino;
    ino_e = e.st_ino;
    ino_f = f.st_ino;
}

/** The inodes free on the disk the run works on. */
static unsigned long inodes_free(void)
{
    struct statfs s;

    sync();
    must(statfs(work, &s) == 0, "statfs");
    return (unsigned long)s.f_ffree;
}

/** Row 4's part `p`. */
static void part_run(const struct part *p)
{
    int k;

    part = p->name;
    for (k = 0; k < 2; k++) {
        snprintf(place[k], sizeof(place[k]), "%s", at(p->at[k]));
    }
    p->make();
    d_inodes(place[0]);
    beside(read_places, p->move, 1000 * times);
    p->drop();
}

/** Row 4's part of the bind that is detached. */
static void detached_run(void)
{
    part = "detached";
    snprintf(place[0], sizeof(place[0]), "%s", at("t/d"));
    snprintf(place[1], sizeof(place[1]), "%s", at("t/d"));
    dir_make("t");
    dir_make("s");
    d_make("s/d");
    d_inodes(at("s/d"));
    beside(read_detached, detached_move, 1000 * times);
    d_drop("s/d");
    dir_drop("s");
    dir_drop("t");
}

/** One process's pivot_root in a mount namespace of its own: the root goes
 * below a tmpfs, as bubblewrap does it, and is detached there, while the
 * readers hold D. Returns the looks the readers made. */
static uint32_t pivot_once(void)
{
    pid_t pid[READERS];

    must(unshare(CLONE_NEWNS) == 0, "unshare");
    must(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0, "private mounts");
    tmpfs_on("nr");
    dir_make("nr/old");
    dir_make("nr/proc");
    must(mount("/proc", at("nr/proc"), NULL, MS_BIND | MS_REC, NULL) == 0, "bind of /proc");
    readers_start(read_places, pid);
    looked();
    __sync_fetch_and_add(&sh->seq, 1);
    must(syscall(SYS_pivot_root, at("nr"), at("nr/old")) == 0, "pivot_root");
    __sync_fetch_and_add(&sh->seq, 1);
    looked();
    sh->gone = 1;
    __sync_fetch_and_add(&sh->seq, 1);
    must(chdir("/") == 0 && umount2("/old", MNT_DETACH) == 0, "a lazy unmount of the old root");
    looked();
    return readers_end(pid);
}

/** Row 4's part of pivot_root. */
static void pivot_run(void)
{
    uint32_t i, rounds = 150 * times;
    int status;
    pid_t pid;

    part = "pivot";
    snprintf(place[0], sizeof(place[0]), "%s", at("d"));
    snprintf(place[1], sizeof(place[1]), "/old%s", at("d"));
    d_make("d");
    dir_make("nr");
    d_inodes(place[0]);
    counts_clear();
    sh->pivot_looks = 0;
    for (i = 0; i < rounds; i++) {
        pid = fork();
        must(pid >= 0, "fork");
        if (pid == 0) {
            sh->pivot_looks += pivot_once();
            _exit(0);
        }
        must(waitpid(pid, &status, 0) == pid && status == 0, "the process of a pivot_root");
    }
    dprintf(1,
            "steam-join: row %s: pivot: %u pivots, %u looks, %u beside one or after the unmount, "
            "%u EBUSY, %u known\n",
            row, rounds, sh->pivot_looks, sh->beside, sh->busy, sh->known);
    d_drop("d");
    dir_drop("nr");
}

static char only_part[64]; /* join.part, or "" */

/** Row 4: names beside mounts, in a mount namespace of its own. */
static void names(void)
{
    unsigned long before, after;
    int k;

    must(unshare(CLONE_NEWNS) == 0, "unshare");
    must(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0, "private mounts");
    must(chdir("/") == 0, "chdir");
    before = inodes_free();
    for (k = 0; k < PARTS; k++) {
        if (!only_part[0] || strstr(only_part, parts[k].name)) {
            part_run(&parts[k]);
        }
    }
    if (!only_part[0] || strstr(only_part, "detached")) {
        detached_run();
    }
    if (!only_part[0] || strstr(only_part, "pivot")) {
        pivot_run();
    }
    after = inodes_free();
    if (guest && after != before) {
        errno = 0;
        wrong("%lu inodes free after the row, not %lu", after, before);
    }
}

/* Row 5: a tmpfs of HELD bytes that stays full, a file of READ bytes read
 * again and again, and MANY names, which a guest of 256 MiB cannot all
 * keep. */

#define HELD (100u << 20)
#define READ (200u << 20)
#define MANY 6000

/** Fill `buf` with the words that stand at the byte `off` of file `which`. */
static void words_at(uint32_t *buf, uint32_t n, uint32_t off, uint32_t which)
{
    uint32_t i;

    for (i = 0; i < n / 4; i++) {
        buf[i] = (off + i * 4) * 2654435761u + which;
    }
}

/** Write, or with `check` read and compare, the file `path` of `size` bytes
 * whose words are those of `which`. */
static void big_file(const char *path, uint32_t size, uint32_t which, int check)
{
    static uint32_t want[16384], got[16384];
    int fd = open(path, check ? O_RDONLY : O_CREAT | O_RDWR, 0600);
    uint32_t off;
    ssize_t n;

    must(fd >= 0, path);
    for (off = 0; off < size && !(check && sh->hog_stop); off += sizeof(want)) {
        words_at(want, sizeof(want), off, which);
        n = check ? read(fd, got, sizeof(got)) : write(fd, want, sizeof(want));
        must(n == (ssize_t)sizeof(want), path);
        if (check && memcmp(want, got, sizeof(want)) != 0) {
            errno = 0;
            wrong("%s holds other words after byte %u", path, off);
        }
    }
    close(fd);
}

/** Compare the file `path` of READ bytes, whose words are those of 1, through
 * a mapping. Its pages stay in memory until reclaim takes them, where a read
 * on Rach2 goes through the buffer cache, which has a limit of its own. */
static void big_mapped(const char *path)
{
    static uint32_t want[16384];
    int fd = open(path, O_RDONLY);
    uint32_t off;
    char *at;

    must(fd >= 0, path);
    at = mmap(NULL, READ, PROT_READ, MAP_SHARED, fd, 0);
    must(at != MAP_FAILED, "mmap");
    for (off = 0; off < READ && !sh->hog_stop; off += sizeof(want)) {
        words_at(want, sizeof(want), off, 1);
        if (memcmp(want, at + off, sizeof(want)) != 0) {
            errno = 0;
            wrong("%s, mapped, holds other words after byte %u", path, off);
        }
    }
    munmap(at, READ);
    close(fd);
}

/** Make, look at or remove the MANY empty files, for `how` 0, 1 and 2. */
static void many(int how)
{
    char path[TEXT];
    struct stat st;
    int i, fd;

    for (i = 0; i < MANY; i++) {
        snprintf(path, sizeof(path), "%s/many/%d", work, i);
        if (how == 0) {
            fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
            must(fd >= 0 && close(fd) == 0, path);
        } else if (how == 1 ? stat(path, &st) != 0 : unlink(path) != 0) {
            wrong("%s", path);
        }
    }
}

/** Print the lines of `path` that begin with one of the `n` names. */
static void lines_of(const char *path, const char *const *name, int n)
{
    char line[256];
    FILE *f = fopen(path, "r");
    int i;

    while (f && fgets(line, sizeof(line), f)) {
        for (i = 0; i < n; i++) {
            if (strncmp(line, name[i], strlen(name[i])) == 0) {
                dprintf(1, "steam-join: %s: %s", path, line);
            }
        }
    }
    if (f) {
        fclose(f);
    }
}

/** Print what memory is left and what reclaim has given back. */
static void memory_say(void)
{
    static const char *const mem[] = {"MemTotal", "MemFree", "MemAvailable", "Shmem:"};
    static const char *const vm[] = {"pgsteal_", "pageoutrun ", "oom_kill "};

    lines_of("/proc/meminfo", mem, 4);
    lines_of("/proc/vmstat", vm, 3);
}

/** Run the row `body` in a process of its own and wait for it. */
static void row_run(void (*body)(void))
{
    pid_t pid = fork();
    int status;

    must(pid >= 0, "fork");
    if (pid == 0) {
        must(chdir(work) == 0, "chdir");
        body();
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid || status != 0) {
        wrong("the row's process ended with status %#x", (unsigned)status);
    }
}

/** The process that keeps memory short until the rows beside it end. Each
 * pass is a child's, since Rach2 ends the largest process of a machine that
 * has stalled on memory for 20 seconds, which is the one that maps the file. */
static void hog(void)
{
    pid_t pid;
    int status;

    while (!sh->hog_stop) {
        pid = fork();
        must(pid >= 0, "fork");
        if (pid == 0) {
            big_mapped(at("big"));
            many(1);
            _exit(0);
        }
        must(waitpid(pid, &status, 0) == pid, "waitpid");
        if (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) {
            sh->ended++;
        } else if (status != 0) {
            wrong("a pass over the file ended with status %#x", (unsigned)status);
        } else if (!sh->hog_stop) {
            sh->passes++;
        }
    }
}

/** Row 5: rows 1 and 4 with memory short. */
static void short_of_memory(void)
{
    pid_t pid;
    int status;

    must(unshare(CLONE_NEWNS) == 0, "unshare");
    must(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0, "private mounts");
    dir_make("held");
    dir_make("many");
    must(mount("tmpfs", at("held"), "tmpfs", 0, "size=128m") == 0, "the held tmpfs");
    big_file(at("held/pages"), HELD, 2, 0);
    big_file(at("big"), READ, 1, 0);
    many(0);
    memory_say();
    pid = fork();
    must(pid >= 0, "fork");
    if (pid == 0) {
        hog();
        _exit(0);
    }
    do {
        row_run(numbers);
        row_run(names);
    } while (sh->passes + sh->ended < 1);
    sh->hog_stop = 1;
    if (waitpid(pid, &status, 0) != pid || status != 0) {
        wrong("the process that keeps memory short ended with status %#x", (unsigned)status);
    }
    sh->hog_stop = 0;
    big_file(at("held/pages"), HELD, 2, 1);
    memory_say();
    dprintf(1,
            "steam-join: row %s: %u whole passes over the file and the names, %u ended by the "
            "kernel\n",
            row, sh->passes, sh->ended);
    many(2);
    must(unlink(at("held/pages")) == 0 && unlink(at("big")) == 0, "the end of the row");
    unmount("held");
    dir_drop("held");
    dir_drop("many");
}

/** The value of the word `name=` of `words`, in `to`, or "" when it is not
 * there. */
static void word(const char *words, const char *name, char *to, size_t size)
{
    const char *from = strstr(words, name);
    size_t n = from ? strcspn(from + strlen(name), " \n") : 0;

    snprintf(to, size, "%.*s", (int)n, from ? from + strlen(name) : "");
}

/** Read the words of the command line, the kernel's for an init, and set up
 * the run's directory; `rows` gets the rows to run. */
static void settle(int argc, char **argv, char *rows, size_t size)
{
    char words[2048] = "", value[TEXT / 4];
    size_t n = 0;
    FILE *f;
    int i;

    if (guest) {
        mkdir("/proc", 0755);
        must(mount("proc", "/proc", "proc", 0, NULL) == 0, "/proc");
        f = fopen("/proc/cmdline", "r");
        must(f && fgets(words, sizeof(words), f) && fclose(f) == 0, "/proc/cmdline");
    }
    for (i = 1; !guest && i < argc && n < sizeof(words); i++) {
        n += (size_t)snprintf(words + n, sizeof(words) - n, "%s ", argv[i]);
    }
    word(words, "join.row=", rows, size);
    word(words, "join.part=", only_part, sizeof(only_part));
    word(words, "join.times=", value, sizeof(value));
    times = atoi(value) > 0 ? (uint32_t)atoi(value) : 1;
    word(words, "join.dir=", value, sizeof(value));
    if (value[0]) {
        snprintf(work, sizeof(work), "%s", value);
    }
    must(work[0] == '/' && (mkdir(work, 0755) == 0 || errno == EEXIST), work);
    n = (size_t)readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    must(n < sizeof(self_path), "/proc/self/exe");
    self_path[n] = '\0';
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*body)(void);
    } rows[] = {{"1", numbers}, {"2", waits}, {"3", execs}, {"4", names}, {"5", short_of_memory}};
    static const char *const checked[] = {""};
    char chosen[32];
    uint32_t k, all = 0;

    if (argc == 5 && strcmp(argv[1], "after-exec") == 0) {
        return after_exec(argv);
    }
    guest = getpid() == 1;
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    must(sh != MAP_FAILED, "mmap");
    settle(argc, argv, chosen, sizeof(chosen));
    for (k = 0; k < sizeof(rows) / sizeof(rows[0]); k++) {
        if (chosen[0] ? !strstr(chosen, rows[k].name) : k == 4) {
            continue;
        }
        row = rows[k].name;
        memset(sh, 0, sizeof(*sh));
        row_run(rows[k].body);
        dprintf(1, "steam-join: row %s: %s: %u wrong\n", row, sh->wrong ? "FAIL" : "pass",
                sh->wrong);
        all += sh->wrong;
    }
    lines_of("/proc/lockdep_stats", checked, 1);
    dprintf(1, "STEAM JOIN FORCE %s\n", all ? "FAIL" : "OK");
    if (guest) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return all != 0;
}
