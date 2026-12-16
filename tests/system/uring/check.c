/* Exercise the shared io_uring ABI from a disposable guest's process 1. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../rach2/sys/io/uring/abi.h"

#define URING_SETUP 425
#define URING_ENTER 426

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

/** Create a ring and map the queues and entries using the published ABI. */
static void open_ring(struct ring *r, unsigned count)
{
    memset(r, 0, sizeof(*r));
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

/** Submit and optionally wait for a minimum number of CQEs. */
static long enter(const struct ring *r, unsigned count, unsigned min)
{
    return syscall(URING_ENTER, r->fd, count, min, min ? URING_ENTER_GETEVENTS : 0, NULL, 0);
}

/** Append an SQE with the given opcode and tag, or an invalid array entry. */
static void put(struct ring *r, int opcode, uint64_t tag)
{
    uint32_t tail = *r->sq_tail;
    uint32_t i = tail & (r->p.sq_entries - 1);

    memset(&r->sqes[i], 0, sizeof(r->sqes[i]));
    r->sqes[i].opcode = (uint8_t)opcode;
    r->sqes[i].user_data = tag;
    r->array[i] = opcode < 0 ? r->p.sq_entries : i;
    __atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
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

/** Run the rows and power off the guest. */
int main(void)
{
    queues();
    inherited();
    puts("uring: result: pass");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
