/*
 * check.c: exercise the io_uring ABI from process 1 of a disposable guest, a
 * line as each part passes (tests/cases/machine.uring.json).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../rach2/sys/io/uring/abi.h"

#define URING_SETUP    425
#define URING_ENTER    426
#define URING_REGISTER 427

struct ring {
    int fd;
    struct uring_params p;
    void *queues;
    size_t length;
    struct uring_sqe *sqes;
    struct uring_cqe *cqes;
    uint32_t *sq_head, *sq_tail, *cq_head, *cq_tail, *array, *dropped;
};

/** Stop the boot on a failed assertion, or exit if this is a child. */
static void require(int ok, const char *what)
{
    if (ok) {
        return;
    }
    dprintf(2, "uring: fail: %s (%s)\n", what, strerror(errno));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** Address one word in a ring mapping at a returned offset. */
static uint32_t *word(void *base, unsigned offset)
{
    return (void *)((char *)base + offset);
}

/** Create a ring with the setup `flags` and map the queues and entries
 * using the published ABI. */
static void open_ring_with(struct ring *r, unsigned count, unsigned flags)
{
    memset(r, 0, sizeof(*r));
    r->p.flags = flags;
    r->fd = (int)syscall(URING_SETUP, count, &r->p);
    require(r->fd >= 0, "setup");
    require(fcntl(r->fd, F_GETFD) == FD_CLOEXEC, "close on exec");
    r->length = r->p.sq.extra + r->p.sq_entries * sizeof(*r->array);
    r->queues = mmap(NULL, r->length, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, URING_OFF_SQ_RING);
    r->sqes = mmap(NULL, r->p.sq_entries * sizeof(*r->sqes), PROT_READ | PROT_WRITE, MAP_SHARED,
                   r->fd, URING_OFF_SQES);
    require(r->queues != MAP_FAILED && r->sqes != MAP_FAILED, "map ring");
    r->sq_head = word(r->queues, r->p.sq.head);
    r->sq_tail = word(r->queues, r->p.sq.tail);
    r->cq_head = word(r->queues, r->p.cq.head);
    r->cq_tail = word(r->queues, r->p.cq.tail);
    r->array = word(r->queues, r->p.sq.extra);
    r->dropped = word(r->queues, r->p.sq.payload);
    r->cqes = (void *)((char *)r->queues + r->p.cq.payload);
}

/** Create a ring with no setup flags (`open_ring_with`). */
static void open_ring(struct ring *r, unsigned count)
{
    open_ring_with(r, count, 0);
}

/** Submit and optionally wait for a minimum number of CQEs. */
static long enter(const struct ring *r, unsigned count, unsigned min)
{
    return syscall(URING_ENTER, r->fd, count, min, min ? URING_ENTER_GETEVENTS : 0, NULL, 0);
}

/** Append an initialized SQE, or an invalid array entry when requested. */
static void push(struct ring *r, const struct uring_sqe *sqe, int invalid)
{
    uint32_t tail = *r->sq_tail;
    uint32_t i = tail & (r->p.sq_entries - 1);

    r->sqes[i] = *sqe;
    r->array[i] = invalid ? r->p.sq_entries : i;
    __atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
}

/** Append a minimal SQE with the given opcode and tag. */
static void put(struct ring *r, int opcode, uint64_t tag)
{
    struct uring_sqe sqe = {.opcode = (uint8_t)opcode, .user_data = tag};

    push(r, &sqe, opcode < 0);
}

/** Check and consume the next completion. */
static void get(struct ring *r, uint64_t tag, int result)
{
    uint32_t head = *r->cq_head;
    const struct uring_cqe *cqe = &r->cqes[head & (r->p.cq_entries - 1)];

    require(head != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE), "completion available");
    require(cqe->user_data == tag && cqe->res == result && cqe->flags == 0, "completion");
    __atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
}

/** Close the ring and discard both remaining mappings. */
static void close_ring(struct ring *r)
{
    require(close(r->fd) == 0, "close ring");
    require(munmap(r->queues, r->length) == 0, "unmap queues");
    require(munmap(r->sqes, r->p.sq_entries * sizeof(*r->sqes)) == 0, "unmap entries");
}

/** Check that an entry refused before it runs ends its batch, counted, on
 * a ring without IORING_SETUP_SUBMIT_ALL, and ends none on a ring with it:
 * an unknown operation, and a sync and a poll of an open file each with a
 * field its operation does not take. */
static void refused_entries(void)
{
    static const struct {
        const char *what;
        uint8_t opcode;
        uint64_t addr;
        uint32_t len, op_flags;
        int result;
    } bad[] = {
        {"unknown operation", 255, 0, 0, 0, -EOPNOTSUPP},
        {"sync with an address", URING_OP_FSYNC, 1, 0, 0, -EINVAL},
        {"poll with a length", URING_OP_POLL_ADD, 0, 1, POLLIN, -EINVAL},
    };
    struct uring_sqe sqe;
    struct ring r;
    char what[96];
    unsigned i;
    int file = open("/refused", O_CREAT | O_TRUNC | O_RDWR, 0600);

    require(file >= 0, "open a file for refused entries");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = bad[i].opcode;
        sqe.fd = file;
        sqe.addr = bad[i].addr;
        sqe.len = bad[i].len;
        sqe.op_flags = bad[i].op_flags;
        sqe.user_data = 18;
        open_ring(&r, 4);
        push(&r, &sqe, 0);
        put(&r, 0, 19);
        snprintf(what, sizeof(what), "%s ends the batch", bad[i].what);
        require(enter(&r, 2, 0) == 1 && *r.sq_head == 1, what);
        get(&r, 18, bad[i].result);
        require(enter(&r, 1, 0) == 1 && *r.sq_head == 2, "submit after a refused entry");
        get(&r, 19, 0);
        close_ring(&r);
        open_ring_with(&r, 4, URING_SETUP_SUBMIT_ALL);
        sqe.user_data = 20;
        push(&r, &sqe, 0);
        put(&r, 0, 21);
        snprintf(what, sizeof(what), "%s ends no batch with SUBMIT_ALL", bad[i].what);
        require(enter(&r, 2, 0) == 2 && *r.sq_head == 2, what);
        get(&r, 20, bad[i].result);
        get(&r, 21, 0);
        close_ring(&r);
    }
    require(close(file) == 0 && unlink("/refused") == 0, "remove the file of refused entries");
}

/** Check ABI layout, validation, back pressure and ring wraparound. */
static void queues(void)
{
    struct uring_params bad = {0};
    struct ring r;
    struct pollfd f;
    void *alias;
    unsigned i;

    require(sizeof(struct uring_params) == 120 && sizeof(struct uring_sqe) == 64 &&
                sizeof(struct uring_cqe) == 16,
            "ABI layout");
    require(syscall(URING_SETUP, 0, &bad) == -1 && errno == EINVAL, "zero depth");
    bad.reserved[1] = 1;
    require(syscall(URING_SETUP, 1, &bad) == -1 && errno == EINVAL, "reserved word");
    require(syscall(URING_SETUP, 1, NULL) == -1 && errno == EFAULT, "null parameters");

    open_ring(&r, 3);
    require(r.p.sq_entries == 4 && r.p.cq_entries == 8, "rounded depths");
    alias = mmap(NULL, r.length, PROT_READ, MAP_SHARED, r.fd, URING_OFF_CQ_RING);
    require(alias != MAP_FAILED, "completion alias");
    require(mmap(NULL, r.length, PROT_READ, MAP_PRIVATE, r.fd, URING_OFF_SQ_RING) == MAP_FAILED &&
                errno == EINVAL,
            "private ring mapping");
    require(mmap(NULL, 4096, PROT_READ, MAP_SHARED, r.fd, 4096) == MAP_FAILED && errno == EINVAL,
            "invalid ring offset");
    put(&r, -1, 0);
    put(&r, 255, 17);
    require(enter(&r, 2, 1) == 2 && *r.dropped == 1 && *r.sq_head == 2, "invalid submissions");
    get(&r, 17, -EOPNOTSUPP);
    refused_entries();
    for (i = 0; i < r.p.cq_entries; i++) {
        put(&r, 0, i);
        require(enter(&r, 1, 0) == 1, "fill completion queue");
    }
    f.fd = r.fd;
    f.events = POLLIN;
    require(poll(&f, 1, 0) == 1 && f.revents == POLLIN, "poll completions");
    require(*word(alias, r.p.cq.tail) == *r.cq_tail, "shared completion map");
    put(&r, 0, i);
    require(enter(&r, 1, 0) == -1 && errno == EBUSY, "full completion queue");
    get(&r, 0, 0);
    require(enter(&r, 1, 0) == 1, "resume after consuming");
    for (i = 1; i <= r.p.cq_entries; i++) {
        get(&r, i, 0);
    }
    require(poll(&f, 1, 0) == 0, "poll empty");
    require(munmap(alias, r.length) == 0, "unmap completion alias");
    close(r.fd);
    require(*r.cq_head == *r.cq_tail, "mapping after close");
    munmap(r.queues, r.length);
    munmap(r.sqes, r.p.sq_entries * sizeof(*r.sqes));
}

/** Have the child submit to the inherited ring after the parent closes its
 * copy. */
static void inherited(void)
{
    struct ring r;
    unsigned char token = 1;
    int ready[2], status;
    pid_t child;

    open_ring(&r, 2);
    require(pipe(ready) == 0, "make synchronization pipe");
    child = fork();
    require(child >= 0, "fork ring holder");
    if (child == 0) {
        close(ready[1]);
        require(read(ready[0], &token, 1) == 1, "wait for parent close");
        put(&r, 0, 71);
        require(enter(&r, 1, 1) == 1, "submit through inherited descriptor");
        _exit(0);
    }
    close(ready[0]);
    close(r.fd);
    require(write(ready[1], &token, 1) == 1, "release child");
    close(ready[1]);
    require(waitpid(child, &status, 0) == child && status == 0, "reap ring holder");
    get(&r, 71, 0);
    munmap(r.queues, r.length);
    munmap(r.sqes, r.p.sq_entries * sizeof(*r.sqes));
}

/** Register or unregister one kind of ring resource. */
static long registration(const struct ring *r, unsigned op, const void *arg, unsigned count)
{
    return syscall(URING_REGISTER, r->fd, op, arg, count);
}

/** Write, sync and read real file contents using ordinary and fixed SQEs. */
static void file_io(void)
{
    struct ring r;
    struct uring_sqe sqe = {0};
    char first[] = "abcdef", second[] = "12";
    const struct iovec vec[2] = {{first, 3}, {second, 2}};
    struct iovec fixed[2];
    char *mem;
    int file, files[2];
    uint64_t notifications = 0;
    int event;

    open_ring(&r, 4);
    event = eventfd(0, EFD_NONBLOCK);
    require(event >= 0 && registration(&r, URING_REGISTER_EVENTFD, &event, 1) == 0,
            "register completion eventfd");
    file = open("/file", O_CREAT | O_TRUNC | O_RDWR, 0600);
    require(file >= 0, "open file");
    sqe.opcode = URING_OP_WRITEV;
    sqe.fd = file;
    sqe.addr = (uintptr_t)vec;
    sqe.len = 2;
    sqe.user_data = 40;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "submit vectored write");
    get(&r, 40, 5);
    sqe.opcode = URING_OP_FSYNC;
    sqe.addr = 0;
    sqe.len = 0;
    sqe.user_data = 41;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "submit sync");
    get(&r, 41, 0);
    require(read(event, &notifications, sizeof(notifications)) == sizeof(notifications) &&
                notifications == 2,
            "completion notifications");

    files[0] = file;
    files[1] = -1;
    require(registration(&r, URING_REGISTER_FILES, files, 2) == 0, "register file");
    require(unlink("/file") == 0 && close(file) == 0, "drop the registered file's name and fd");
    mem = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(mem != MAP_FAILED, "allocate fixed buffer");
    fixed[0].iov_base = mem + 4094;
    fixed[0].iov_len = 5;
    fixed[1].iov_base = NULL;
    fixed[1].iov_len = 8;
    require(registration(&r, URING_REGISTER_BUFFERS, fixed, 2) == -1 && errno == EFAULT,
            "rollback partial pin table");
    require(registration(&r, URING_REGISTER_BUFFERS, fixed, 1) == 0, "register fixed buffer");
    sqe.opcode = URING_OP_READ_FIXED;
    sqe.fd = 0;
    sqe.flags = URING_SQE_FIXED_FILE;
    sqe.addr = (uintptr_t)fixed[0].iov_base;
    sqe.len = 5;
    sqe.user_data = 42;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "submit fixed read");
    get(&r, 42, 5);
    require(memcmp(fixed[0].iov_base, "abc12", 5) == 0, "fixed read spans pages");
    memcpy(fixed[0].iov_base, "98765", 5);
    sqe.opcode = URING_OP_WRITE_FIXED;
    sqe.user_data = 43;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "submit fixed write");
    get(&r, 43, 5);
    memset(first, 0, sizeof(first));
    sqe.opcode = URING_OP_READ;
    sqe.addr = (uintptr_t)first;
    sqe.user_data = 44;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "read back fixed write");
    get(&r, 44, 5);
    require(strcmp(first, "98765") == 0, "written data");
    require(munmap(mem, 8192) == 0, "revoke registered mapping");
    sqe.opcode = URING_OP_READ_FIXED;
    sqe.addr = (uintptr_t)fixed[0].iov_base;
    sqe.user_data = 45;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "submit to revoked buffer");
    get(&r, 45, -EFAULT);

    require(registration(&r, URING_UNREGISTER_BUFFERS, NULL, 0) == 0, "unregister buffers");
    require(registration(&r, URING_UNREGISTER_FILES, NULL, 0) == 0, "unregister files");
    require(registration(&r, URING_UNREGISTER_EVENTFD, NULL, 0) == 0, "unregister eventfd");
    close(event);
    close_ring(&r);
}

/** Probe supported requests and refuse a nonzero reserved field. */
static void probe(void)
{
    struct ring r;
    unsigned char bytes[16 + 32 * 8] = {0};

    open_ring(&r, 1);
    bytes[2] = 1;
    require(registration(&r, URING_REGISTER_PROBE, bytes, 32) == -1 && errno == EINVAL,
            "invalid probe");
    bytes[2] = 0;
    require(registration(&r, URING_REGISTER_PROBE, bytes, 32) == 0, "probe opcodes");
    require(bytes[0] >= URING_OP_WRITE && bytes[1] > URING_OP_WRITE &&
                bytes[16 + 8 * URING_OP_WRITE + 2] == URING_PROBE_SUPPORTED &&
                bytes[16 + 8 * 8 + 2] == 0,
            "supported and unsupported opcodes");
    close_ring(&r);
}

/** Exercise poll wakeups after enter returns, cancellation, and timeout
 * delivery. */
static void asynchronous(void)
{
    struct ring r;
    struct uring_sqe sqe = {0};
    const int64_t immediate[2] = {0};
    int pipefd[2], sync[2], status;
    pid_t child;

    open_ring(&r, 4);
    require(pipe(pipefd) == 0 && pipe(sync) == 0, "poll pipes");
    child = fork();
    require(child >= 0, "fork writer");
    if (child == 0) {
        char byte;

        close(sync[1]);
        require(read(sync[0], &byte, 1) == 1, "wait to make descriptor readable");
        require(write(pipefd[1], "x", 1) == 1, "wake poll request");
        _exit(0);
    }
    close(sync[0]);
    sqe.opcode = URING_OP_POLL_ADD;
    sqe.fd = pipefd[0];
    sqe.op_flags = POLLIN;
    sqe.user_data = 60;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 0) == 1 && *r.cq_head == *r.cq_tail, "poll pending after enter");
    require(write(sync[1], "x", 1) == 1, "release writer");
    close(sync[1]);
    require(enter(&r, 0, 1) == 0, "wait for readiness");
    get(&r, 60, POLLIN);
    close(pipefd[1]);
    require(waitpid(child, &status, 0) == child && status == 0, "reap writer");
    close(pipefd[0]);

    require(pipe(pipefd) == 0, "cancel pipe");
    sqe.fd = pipefd[0];
    sqe.user_data = 61;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 0) == 1 && *r.cq_head == *r.cq_tail, "poll before cancel");
    close(pipefd[0]);
    sqe.opcode = URING_OP_ASYNC_CANCEL;
    sqe.op_flags = 0;
    sqe.addr = 61;
    sqe.user_data = 62;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 2) == 1, "submit cancel");
    get(&r, 61, -ECANCELED);
    get(&r, 62, 0);
    close(pipefd[1]);

    sqe.opcode = URING_OP_TIMEOUT;
    sqe.fd = -1;
    sqe.addr = (uintptr_t)immediate;
    sqe.len = 1;
    sqe.user_data = 63;
    push(&r, &sqe, 0);
    require(enter(&r, 1, 1) == 1, "wait for timeout");
    get(&r, 63, -ETIME);
    close_ring(&r);
}

/** Submit a poll of `fd` for input with the tag `tag` and check that it
 * waits. */
static void poll_waits(struct ring *r, int fd, uint64_t tag, const char *what)
{
    struct uring_sqe sqe = {.opcode = URING_OP_POLL_ADD, .op_flags = POLLIN};

    sqe.fd = fd;
    sqe.user_data = tag;
    push(r, &sqe, 0);
    require(enter(r, 1, 0) == 1 && *r->cq_head == *r->cq_tail, what);
}

/** Take the completion of `tag`, readable, and the signal of `sfd` behind
 * it. */
static void signal_comes(struct ring *r, int sfd, uint64_t tag)
{
    struct signalfd_siginfo info;

    require(enter(r, 0, 1) == 0, "wait for the signal");
    get(r, tag, POLLIN);
    require(read(sfd, &info, sizeof(info)) == (ssize_t)sizeof(info) && info.ssi_signo == SIGUSR1,
            "read the signal");
}

/** Poll a signalfd, whose readiness is its submitter's: a signal of another
 * process that has the same descriptor completes nothing, and one of the
 * process, of its thread, or behind an epoll set does. A timerfd is polled
 * too, a descriptor of the common kind. */
static void signals(void)
{
    const struct itimerspec soon = {{0, 0}, {0, 1}};
    struct epoll_event ev = {.events = EPOLLIN};
    struct ring r;
    sigset_t set;
    int sfd, tfd, set_fd, status;
    pid_t child;

    open_ring(&r, 4);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    require(sigprocmask(SIG_BLOCK, &set, NULL) == 0, "block the signal");
    sfd = signalfd(-1, &set, SFD_NONBLOCK);
    require(sfd >= 0, "signalfd");
    poll_waits(&r, sfd, 70, "poll of a signalfd waits");
    child = fork();
    require(child >= 0, "fork a signalled child");
    if (child == 0) {
        struct pollfd own = {.fd = sfd, .events = POLLIN};

        require(kill(getpid(), SIGUSR1) == 0 && poll(&own, 1, 0) == 1, "signal of the child");
        _exit(0);
    }
    require(waitpid(child, &status, 0) == child && status == 0, "reap the signalled child");
    require(*r.cq_head == *r.cq_tail, "another process's signal completes no poll");
    require(kill(getpid(), SIGUSR1) == 0, "signal the process");
    signal_comes(&r, sfd, 70);
    poll_waits(&r, sfd, 71, "poll of a read signalfd waits");
    require(raise(SIGUSR1) == 0, "signal the thread");
    signal_comes(&r, sfd, 71);

    set_fd = epoll_create1(0);
    require(set_fd >= 0 && epoll_ctl(set_fd, EPOLL_CTL_ADD, sfd, &ev) == 0, "epoll set");
    poll_waits(&r, set_fd, 72, "poll of an epoll set waits");
    require(raise(SIGUSR1) == 0, "signal behind the set");
    signal_comes(&r, sfd, 72);
    close(set_fd);

    tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    require(tfd >= 0, "timerfd");
    poll_waits(&r, tfd, 73, "poll of a timerfd waits");
    require(timerfd_settime(tfd, 0, &soon, NULL) == 0, "arm the timer");
    require(enter(&r, 0, 1) == 0, "wait for the timer");
    get(&r, 73, POLLIN);
    close(tfd);
    close(sfd);
    close_ring(&r);
}

/** Cancel the submitter's pending work when a different process keeps the
 * ring. */
static void exit_pending(void)
{
    struct uring_sqe sqe = {.opcode = URING_OP_POLL_ADD, .op_flags = POLLIN, .user_data = 81};
    struct ring r;
    int pipefd[2], status;
    pid_t child;

    open_ring(&r, 2);
    require(pipe(pipefd) == 0, "exit poll pipe");
    child = fork();
    require(child >= 0, "fork submitter");
    if (child == 0) {
        sqe.fd = pipefd[0];
        push(&r, &sqe, 0);
        require(enter(&r, 1, 0) == 1, "submit before exit");
        _exit(0);
    }
    require(waitpid(child, &status, 0) == child && status == 0, "reap submitter");
    require(enter(&r, 0, 1) == 0, "wait for exit cancellation");
    get(&r, 81, -ECANCELED);
    close(pipefd[0]);
    close(pipefd[1]);
    close_ring(&r);
}

/** Expire an extended wait independently of requests on the ring. */
static void enter_timeout(void)
{
    const int64_t immediate[2] = {0};
    struct uring_getevents arg = {.ts = (uintptr_t)immediate};
    struct ring r;

    open_ring(&r, 1);
    require(syscall(URING_ENTER, r.fd, 0, 1, URING_ENTER_GETEVENTS | URING_ENTER_EXT_ARG, &arg,
                    sizeof(arg)) == -1 &&
                errno == ETIME,
            "extended wait timeout");
    require(*r.cq_head == *r.cq_tail, "wait timeout leaves CQ empty");
    close_ring(&r);
}

/** Exhaust the bounded queue allocation and check close gives the pages
 * back. */
static void pressure(void)
{
    struct uring_params p;
    int fds[32], fd;
    unsigned int n;

    for (n = 0; n < sizeof(fds) / sizeof(fds[0]); n++) {
        memset(&p, 0, sizeof(p));
        fd = (int)syscall(URING_SETUP, 32768, &p);
        if (fd < 0) {
            require(errno == ENOMEM, "bounded ring memory");
            break;
        }
        fds[n] = fd;
    }
    require(n > 0 && n < sizeof(fds) / sizeof(fds[0]), "reach ring memory limit");
    while (n) {
        require(close(fds[--n]) == 0, "give back ring allocation");
    }
    memset(&p, 0, sizeof(p));
    fd = (int)syscall(URING_SETUP, 32768, &p);
    require(fd >= 0 && close(fd) == 0, "allocate again after pressure");
}

/** Run the parts and power off the guest. */
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    queues();
    puts("uring: queues passed");
    inherited();
    puts("uring: inherited ring passed");
    file_io();
    puts("uring: files and registration passed");
    probe();
    puts("uring: probe passed");
    asynchronous();
    puts("uring: poll, cancel and timeout passed");
    signals();
    puts("uring: polls of signals and a timer passed");
    exit_pending();
    puts("uring: submitter's exit passed");
    enter_timeout();
    puts("uring: wait with a timeout passed");
    pressure();
    puts("uring: result: pass");
    reboot(RB_POWER_OFF);
    return 1;
}
