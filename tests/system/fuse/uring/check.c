/* Compare both FUSE transports and exercise ring entry lifetimes in QEMU. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../core/wire.h"
#include "../../../../rach2/sys/io/uring/abi.h"

#define PLACE          "/f"
#define PAGE           4096u
#define PAYLOAD        (32u * PAGE)
#define INIT_EXT       (1u << 30)
#define OVER_RING      (1u << 9)
#define URING_SETUP    425
#define URING_ENTER    426
#define URING_REGISTER 427
#define FUSE_REGISTER  1u
#define FUSE_COMMIT    2u
#define TRIALS         128u
#define SIGNAL_OFFSET  (2u * PAYLOAD)
#define ABORT_OFFSET   (3u * PAYLOAD)
#define HELD_OFFSET    (SIGNAL_OFFSET + PAGE)

struct ring_header {
    char header[128];
    char operation[128];
    uint64_t flags, id;
    uint32_t size, pad;
    uint64_t reserved;
};

struct command {
    uint64_t flags, id;
    uint16_t qid;
};

union submission {
    char bytes[128];
    struct uring_sqe sqe;
};

struct entry {
    struct ring_header *header;
    char *payload;
};

struct daemon {
    int device, ring;
    struct uring_params params;
    void *queues;
    union submission *sq;
    struct uring_cqe *cq;
    struct entry entries[2];
    unsigned sizes[2][2]; /* request counts by transfer size, then read or write */
    unsigned cpus;
    char file[PAYLOAD];
};

struct request {
    struct fuse_in in;
    const void *arg, *data;
    uint32_t payload;
    int qid; /* -1 for a device request */
};

struct usage {
    uint64_t cpu_us, wakes;
};

static struct daemon server;
static char input[sizeof(struct fuse_in) + sizeof(struct fuse_io_in) + PAYLOAD];
static volatile sig_atomic_t signaled;

/** Fail the case and power off when running as init. */
static void require(int ok, const char *what)
{
    if (ok) {
        return;
    }
    dprintf(2, "FUSE RING FAIL: %s (%s)\n", what, strerror(errno));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** Return the address of a mapped queue field. */
static uint32_t *word(void *map, unsigned offset)
{
    return (void *)((char *)map + offset);
}

/** Read the caller's processor time and the scheduler's wake count. */
static struct usage usage(void)
{
    char buf[4096], *line;
    struct rusage ru;
    struct usage value;
    int fd = open("/proc/self/sched", O_RDONLY);
    ssize_t n;

    require(fd >= 0, "open scheduler counters");
    n = read(fd, buf, sizeof(buf) - 1);
    require(n > 0 && close(fd) == 0, "read scheduler counters");
    buf[n] = 0;
    line = strstr(buf, "nr_wakeups ");
    require(line && (line = strchr(line, ':')) != NULL, "scheduler wake counter");
    value.wakes = strtoull(line + 1, NULL, 10);
    require(getrusage(RUSAGE_SELF, &ru) == 0, "processor time");
    value.cpu_us = 1000000ull * (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) + ru.ru_utime.tv_usec +
                   ru.ru_stime.tv_usec;
    return value;
}

/** Return elapsed time in nanoseconds for observations only. */
static uint64_t stamp(void)
{
    struct timespec t;

    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "monotonic clock");
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/** Submit one entry or wait for one already submitted. */
static void enter(struct daemon *d, unsigned submit, unsigned wait)
{
    require(syscall(URING_ENTER, d->ring, submit, wait, wait ? URING_ENTER_GETEVENTS : 0, NULL,
                    0) == (long)submit,
            "enter ring");
}

/** Place a complete 128-byte entry before publishing the submission tail. */
static void submit(struct daemon *d, const union submission *entry)
{
    uint32_t *tail = word(d->queues, d->params.sq.tail);
    unsigned slot = *tail & (d->params.sq_entries - 1);

    d->sq[slot] = *entry;
    word(d->queues, d->params.sq.extra)[slot] = slot;
    __atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
    enter(d, 1, 0);
}

/** Consume one completion, retaining its result and tag. */
static struct uring_cqe completion(struct daemon *d)
{
    uint32_t *head = word(d->queues, d->params.cq.head);
    struct uring_cqe cqe;

    require(*head != __atomic_load_n(word(d->queues, d->params.cq.tail), __ATOMIC_ACQUIRE),
            "completion present");
    cqe = d->cq[*head & (d->params.cq_entries - 1)];
    __atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
    return cqe;
}

/** Submit either FUSE command, using the registered device slot. */
static void command(struct daemon *d, unsigned qid, unsigned op, uint64_t id, struct iovec *vec)
{
    union submission entry = {0};
    struct command cmd = {.id = id, .qid = (uint16_t)qid};

    entry.sqe.opcode = URING_OP_URING_CMD;
    entry.sqe.flags = URING_SQE_FIXED_FILE;
    entry.sqe.off = op;
    entry.sqe.user_data = qid;
    entry.sqe.addr = (uintptr_t)vec;
    entry.sqe.len = vec ? 2 : 0;
    memcpy(entry.bytes + 48, &cmd, offsetof(struct command, qid) + sizeof(cmd.qid));
    submit(d, &entry);
}

/** Register one unaligned header and one unaligned payload on a CPU. */
static void register_entry(struct daemon *d, unsigned qid)
{
    struct entry *e = &d->entries[qid];
    struct iovec vec[2] = {{e->header, sizeof(*e->header)}, {e->payload, PAYLOAD}};

    command(d, qid, FUSE_REGISTER, 0, vec);
}

/** Allocate an anonymous writable range for the daemon's entry. */
static char *memory(size_t size)
{
    void *area = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    require(area != MAP_FAILED, "allocate entry pages");
    return area;
}

/** Create a SQE128 ring and check invalid commands, cancellation and unmap. */
static void open_ring(struct daemon *d)
{
    union submission cancel = {0};
    struct uring_cqe cqe;
    unsigned i;

    d->params.flags = URING_SETUP_SQE128 | URING_SETUP_SUBMIT_ALL;
    d->ring = (int)syscall(URING_SETUP, 8, &d->params);
    require(d->ring >= 0, "set up SQE128");
    d->queues = mmap(NULL, d->params.sq.extra + d->params.sq_entries * sizeof(uint32_t),
                     PROT_READ | PROT_WRITE, MAP_SHARED, d->ring, URING_OFF_SQ_RING);
    d->sq = mmap(NULL, d->params.sq_entries * sizeof(*d->sq), PROT_READ | PROT_WRITE, MAP_SHARED,
                 d->ring, URING_OFF_SQES);
    require(d->queues != MAP_FAILED && d->sq != MAP_FAILED, "map ring queues");
    d->cq = (void *)((char *)d->queues + d->params.cq.payload);
    require(syscall(URING_REGISTER, d->ring, URING_REGISTER_FILES, &d->device, 1) == 0,
            "register device file");
    command(d, 2, FUSE_COMMIT, 1, NULL);
    require(completion(d).res == -EINVAL, "reject a queue outside the machine");
    command(d, 0, FUSE_COMMIT, 1, NULL);
    require(completion(d).res == -ENOENT, "reject an unknown commit ID");
    for (i = 0; i < 2; i++) {
        d->entries[i].header = (void *)(memory(2 * PAGE) + PAGE - 64);
        d->entries[i].payload = memory(PAYLOAD + PAGE) + 7;
        register_entry(d, i);
    }
    cancel.sqe.opcode = URING_OP_ASYNC_CANCEL;
    cancel.sqe.user_data = 9;
    submit(d, &cancel);
    cqe = completion(d);
    require(cqe.user_data == 0 && cqe.res == -ECANCELED && completion(d).res == 0,
            "cancel and re-register an idle entry");
    register_entry(d, 0);
    require(munmap(d->entries[1].payload - 7, PAYLOAD + PAGE) == 0, "revoke an idle payload");
    enter(d, 0, 1);
    cqe = completion(d);
    require(cqe.user_data == 1 && cqe.res == -EFAULT, "complete the revoked command");
    d->entries[1].payload = memory(PAYLOAD + PAGE) + 7;
    register_entry(d, 1);
    dprintf(1, "fuse ring: registrations and revocation passed\n");
}

/** Read a request from whichever channel is readable, or notice client exit. */
static struct request take(struct daemon *d, int life)
{
    struct pollfd fds[] = {{d->device, POLLIN, 0}, {d->ring, POLLIN, 0}, {life, POLLIN, 0}};
    struct request r;
    struct uring_cqe cqe;
    struct entry *e;
    ssize_t n;

    require(poll(fds, 3, -1) > 0 && !fds[2].revents, "wait for a request from a live client");
    if (fds[0].revents & POLLIN) {
        n = read(d->device, input, sizeof(input));
        require(n >= (ssize_t)sizeof(r.in), "read device header");
        memcpy(&r.in, input, sizeof(r.in));
        require(r.in.len == (size_t)n, "read device packet");
        r.qid = -1;
        r.arg = input + sizeof(r.in);
        r.data = (const char *)r.arg + sizeof(struct fuse_io_in);
        r.payload = r.in.len - sizeof(r.in);
    } else {
        require(fds[1].revents & POLLIN, "readable completion queue");
        cqe = completion(d);
        require(cqe.res == 0 && cqe.user_data < 2, "receive ring request");
        r.qid = (int)cqe.user_data;
        e = &d->entries[r.qid];
        memcpy(&r.in, e->header->header, sizeof(r.in));
        require(e->header->id == r.in.unique && e->header->flags == 0 &&
                    e->header->size <= PAYLOAD && e->header->pad == 0 && e->header->reserved == 0,
                "decode the registered header");
        r.arg = e->header->operation;
        r.data = e->payload;
        r.payload = e->header->size;
    }
    return r;
}

/** Reply through the request's transport, then fetch again on its entry. */
static void reply(struct daemon *d, const struct request *r, const void *buf, uint32_t size,
                  int error)
{
    struct fuse_out out = {sizeof(out) + size, -error, r->in.unique};
    struct iovec vec[] = {{&out, sizeof(out)}, {(void *)buf, size}};

    if (r->qid < 0) {
        require(writev(d->device, vec, 1 + (size != 0)) == (ssize_t)out.len, "reply on device");
    } else {
        struct entry *e = &d->entries[r->qid];

        out.len = size;
        memcpy(e->header->header, &out, sizeof(out));
        e->header->size = size;
        if (size) {
            memcpy(e->payload, buf, size);
        }
        command(d, (unsigned)r->qid, FUSE_COMMIT, r->in.unique, NULL);
    }
}

/** Serve a direct file and its root, checking which transport carries I/O. */
static int serve(struct daemon *d, const struct request *r, int ring)
{
    struct fuse_io_in io;
    uint32_t written[2] = {0};

    switch (r->in.opcode) {
    case FUSE_LOOKUP: {
        struct fuse_entry_out out = {.nodeid = 2, .generation = 1, .attr_valid = 60};

        require(r->payload == sizeof("item") &&
                    memcmp(r->qid < 0 ? r->arg : r->data, "item", sizeof("item")) == 0,
                "lookup receives its name");
        out.attr.ino = 2;
        out.attr.mode = S_IFREG | 0644;
        out.attr.nlink = 1;
        out.attr.size = 4 * PAYLOAD;
        reply(d, r, &out, sizeof(out), 0);
        return 0;
    }
    case FUSE_GETATTR: {
        struct fuse_attr_out out = {.valid = 60};

        out.attr.ino = r->in.nodeid;
        out.attr.mode = r->in.nodeid == 1 ? S_IFDIR | 0755 : S_IFREG | 0644;
        out.attr.nlink = 1;
        out.attr.size = r->in.nodeid == 1 ? 0 : 4 * PAYLOAD;
        reply(d, r, &out, sizeof(out), 0);
        return 0;
    }
    case FUSE_OPEN: {
        struct fuse_open_out out = {.fh = 42, .flags = FUSE_OPEN_DIRECT};

        reply(d, r, &out, sizeof(out), 0);
        return 0;
    }
    case FUSE_READ:
    case FUSE_WRITE:
        memcpy(&io, r->arg, sizeof(io));
        require(io.fh == 42 && (r->qid >= 0) == ring, "route direct I/O");
        if (r->qid >= 0) {
            d->cpus |= 1u << r->qid;
        }
        if (io.offset == SIGNAL_OFFSET || io.offset == ABORT_OFFSET || io.offset == HELD_OFFSET) {
            require(r->in.opcode == FUSE_READ && io.size == 1, "identify lifetime request");
            return io.offset == SIGNAL_OFFSET ? 1 : io.offset == ABORT_OFFSET ? 2 : 3;
        }
        require(io.offset == 0 && (io.size == PAGE || io.size == PAYLOAD), "direct I/O size");
        d->sizes[io.size == PAYLOAD][r->in.opcode == FUSE_WRITE]++;
        if (r->in.opcode == FUSE_WRITE) {
            require(r->payload == io.size + (r->qid < 0 ? sizeof(io) : 0), "write payload size");
            memcpy(d->file, r->data, io.size);
            written[0] = io.size;
            reply(d, r, written, sizeof(written), 0);
        } else {
            reply(d, r, d->file, io.size, 0);
        }
        return 0;
    case FUSE_FLUSH:
        reply(d, r, NULL, 0, 0);
        return 0;
    case FUSE_FORGET:
    case FUSE_BATCH_FORGET:
        return 0;
    default:
        require(0, "unexpected FUSE request");
        return 0;
    }
}

/** Record that the signal reached the client's wait. */
static void notice(int sig)
{
    signaled = sig;
}

/** Order elapsed times for the measured 99th percentile. */
static int compare_ns(const void *a, const void *b)
{
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;

    return (left > right) - (left < right);
}

/** Write and read the same varying bytes, once per syscall, on one CPU. */
static void workload(int file, int ring, unsigned cpu, unsigned size)
{
    static unsigned char data[PAYLOAD], actual[PAYLOAD];
    uint64_t samples[TRIALS], start, elapsed, t;
    struct usage before, after;
    cpu_set_t set;
    unsigned i, j;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    require(sched_setaffinity(0, sizeof(set), &set) == 0, "set client affinity");
    before = usage();
    start = stamp();
    for (i = 0; i < TRIALS; i++) {
        for (j = 0; j < size; j++) {
            data[j] = (unsigned char)(j ^ (j >> 8) ^ i);
        }
        t = stamp();
        require(pwrite(file, data, size, 0) == (ssize_t)size &&
                    pread(file, actual, size, 0) == (ssize_t)size,
                "direct write and read");
        samples[i] = stamp() - t;
        require(memcmp(data, actual, size) == 0, "direct I/O data matches");
    }
    elapsed = stamp() - start;
    after = usage();
    qsort(samples, TRIALS, sizeof(samples[0]), compare_ns);
    dprintf(1,
            "fuse ring: %s %u bytes: cpu_us=%" PRIu64 " wakes=%" PRIu64 " elapsed_ns=%" PRIu64
            " pair_p99_ns=%" PRIu64 " transferred=%u\n",
            ring ? "ring" : "device", size, after.cpu_us - before.cpu_us,
            after.wakes - before.wakes, elapsed, samples[(99 * TRIALS + 99) / 100 - 1],
            2 * TRIALS * size);
}

/** Read the file `name` of /proc/PID of process `pid` into `line`, of `size`
 * bytes, as a string. */
static void about(pid_t pid, const char *name, char *line, size_t size)
{
    char path[32];
    int fd;
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, name);
    fd = open(path, O_RDONLY);
    n = fd < 0 ? -1 : read(fd, line, size - 1);
    require(n >= 0 && close(fd) == 0, path);
    line[n > 0 ? n : 0] = '\0';
}

/** Whether process `pid` sleeps for its request's answer in the state D, which
 * SIGKILL alone ends, or with `killable` 0 in any state. */
static int waits(pid_t pid, int killable)
{
    char line[256], *state;

    about(pid, "wchan", line, sizeof(line));
    if (strcmp(line, "request_wait_answer") != 0) {
        return 0;
    }
    about(pid, "stat", line, sizeof(line));
    state = strrchr(line, ')');
    return state && (!killable || state[2] == 'D');
}

/** Look up an absent name behind a read of another process that the daemon
 * holds, which has the one entry of this CPU's queue. The daemon signals this
 * process meanwhile, and the look-up still ends with the daemon's answer. */
static void look_up_behind(int file)
{
    int status;
    char byte;
    pid_t holder = fork();

    require(holder >= 0, "fork the client whose read is held");
    if (!holder) {
        require(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0, "end the held read with its parent");
        _exit(pread(file, &byte, 1, HELD_OFFSET) == 1 ? 0 : 1);
    }
    while (!waits(holder, 0)) {
        require(waitpid(holder, &status, WNOHANG) == 0, "the held read waits");
    }
    signaled = 0;
    require(access(PLACE "/absent", F_OK) == -1 && errno == ENOENT && signaled == SIGUSR1,
            "a look-up signalled before the daemon had it gets its answer");
    require(waitpid(holder, &status, 0) == holder && status == 0, "the held read succeeds");
}

/** Use the mount, take an interrupt, and check both sides of teardown. */
static void client(int gate, int ring)
{
    struct sigaction action = {.sa_handler = notice};
    int file = open(PLACE "/item", O_RDWR);
    char byte;

    require(file >= 0 && sigaction(SIGUSR1, &action, NULL) == 0, "open client file");
    workload(file, ring, 0, PAGE);
    workload(file, ring, 1, PAYLOAD);
    require(pread(file, &byte, 1, SIGNAL_OFFSET) == -1 && errno == EINTR && signaled == SIGUSR1,
            "signal interrupts delivered read");
    look_up_behind(file);
    require(pread(file, &byte, 1, ABORT_OFFSET) == -1 && errno == ECONNABORTED,
            "teardown wakes an in-flight read");
    require(read(gate, &byte, 1) == 0, "wait for device close");
    require(pread(file, &byte, 1, ABORT_OFFSET) == -1 && errno == ENOTCONN,
            "closed connection refuses new reads");
    close(file);
    _exit(0);
}

/** Close the ring with a delivered request and drop the test's mappings. */
static void close_ring(struct daemon *d)
{
    unsigned int i;

    require(close(d->ring) == 0, "close ring with a delivered request");
    require(munmap(d->queues, d->params.sq.extra + d->params.sq_entries * sizeof(uint32_t)) == 0 &&
                munmap(d->sq, d->params.sq_entries * sizeof(*d->sq)) == 0,
            "unmap rings");
    for (i = 0; i < 2; i++) {
        require(munmap((char *)d->entries[i].header - PAGE + 64, 2 * PAGE) == 0 &&
                    munmap(d->entries[i].payload - 7, PAYLOAD + PAGE) == 0,
                "unmap released buffers");
    }
}

/** With the held read `held`, signal the client `pid` once its look-up waits
 * behind that one, answer the held read, and find both the look-up and its
 * INTERRUPT there, in either order, since the ring and the device have none
 * between them, and beside the FLUSH of the held read's process. */
static void signal_behind(struct daemon *d, const struct request *held, pid_t pid, int life)
{
    struct request r, behind = {0};
    uint64_t target = 0;
    int status;

    while (!waits(pid, 0)) {
        require(waitpid(pid, &status, WNOHANG) == 0, "a look-up waits behind the held read");
    }
    require(kill(pid, SIGUSR1) == 0, "signal the client whose look-up waits");
    while (!waits(pid, 1)) {
        require(waitpid(pid, &status, WNOHANG) == 0, "the signalled client waits on");
    }
    reply(d, held, "h", 1, 0);
    while (!target || !behind.in.unique) {
        r = take(d, life);
        if (r.in.opcode == FUSE_INTERRUPT) {
            require(r.qid < 0 && r.payload == sizeof(target), "a late interrupt's path");
            memcpy(&target, r.arg, sizeof(target));
        } else if (r.in.opcode == FUSE_LOOKUP) {
            require(r.qid == held->qid, "the look-up behind the held read takes its entry");
            behind = r;
        } else {
            serve(d, &r, held->qid >= 0);
        }
    }
    require(target == behind.in.unique, "a late interrupt names the look-up");
    reply(d, &behind, NULL, 0, ENOENT);
}

/** Run one lifetime with a single daemon and measure its I/O. */
static void exercise(int ring)
{
    struct daemon *d = &server;
    struct fuse_init_reply init = {
        .major = 7, .minor = 42, .flags = INIT_EXT | FUSE_BIG_WRITES, .max_write = PAYLOAD};
    struct fuse_init_in offer;
    struct usage before, after;
    struct request r, interrupt;
    char options[96];
    int life[2], gate[2], status, op;
    uint64_t target;
    pid_t pid;

    memset(d, 0, sizeof(*d));
    d->ring = -1;
    d->device = open("/dev/fuse", O_RDWR | O_NONBLOCK);
    require(d->device >= 0 && pipe(life) == 0 && pipe(gate) == 0, "open transport and channels");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", d->device);
    require(mount("probe", PLACE, "fuse", 0, options) == 0, "mount and queue INIT");
    r = take(d, life[0]);
    require(r.in.opcode == FUSE_INIT && r.payload == sizeof(offer), "INIT uses the device");
    memcpy(&offer, r.arg, sizeof(offer));
    require(offer.minor >= 42 && (offer.flags2 & OVER_RING), "kernel offers the ring transport");
    init.flags2 = ring ? OVER_RING : 0;
    reply(d, &r, &init, sizeof(init), 0);
    if (ring) {
        open_ring(d);
    }
    before = usage();
    pid = fork();
    require(pid >= 0, "fork client");
    if (!pid) {
        close(life[0]);
        close(gate[1]);
        close(d->device);
        if (ring) {
            close(d->ring);
        }
        client(gate[0], ring);
    }
    close(life[1]);
    close(gate[0]);
    do {
        r = take(d, life[0]);
        op = serve(d, &r, ring);
        if (op == 1) {
            require(kill(pid, SIGUSR1) == 0, "signal the client with a delivered read");
            interrupt = take(d, life[0]);
            require(interrupt.qid < 0 && interrupt.in.opcode == FUSE_INTERRUPT &&
                        interrupt.payload == sizeof(target),
                    "interrupt takes the device path");
            memcpy(&target, interrupt.arg, sizeof(target));
            require(target == r.in.unique, "interrupt names the outstanding request");
            reply(d, &r, NULL, 0, EINTR);
        } else if (op == 3) {
            signal_behind(d, &r, pid, life[0]);
        }
    } while (op != 2);
    after = usage();
    require(d->sizes[0][0] == TRIALS && d->sizes[0][1] == TRIALS && d->sizes[1][0] == TRIALS &&
                d->sizes[1][1] == TRIALS,
            "identical request counts");
    require(!ring || d->cpus == 3, "both CPU queues carry direct I/O");
    if (ring) {
        close_ring(d);
    }
    require(close(d->device) == 0 && close(gate[1]) == 0, "end the connection");
    require(waitpid(pid, &status, 0) == pid && status == 0, "client passed");
    require(close(life[0]) == 0 && umount2(PLACE, MNT_DETACH) == 0, "detach the mount");
    dprintf(1, "fuse ring: %s daemon: cpu_us=%" PRIu64 " wakes=%" PRIu64 "\n",
            ring ? "ring" : "device", after.cpu_us - before.cpu_us, after.wakes - before.wakes);
    dprintf(1, "fuse ring: %s integrity and lifetime passed\n", ring ? "ring" : "device");
}

/** Initialize the test machine, run the case and power off. */
int main(void)
{
    int stats;

    require(mkdir(PLACE, 0755) == 0, "FUSE mount point");
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    stats = open("/proc/sys/kernel/sched_schedstats", O_WRONLY);
    require(stats >= 0 && write(stats, "1\n", 2) == 2 && close(stats) == 0, "enable schedstats");
    exercise(0);
    exercise(1);
    dprintf(1, "FUSE RING OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
