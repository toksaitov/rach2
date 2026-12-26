/* Exercise the cgroup controllers in a disposable RAM boot and power off. */

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../fuse/core/wire.h"

#define CG  "/sys/fs/cgroup"
#define MIB (1024L * 1024L)

/* A FUSE mount whose daemon answers every request but READ, and its file of
 * one page, on which a reader's copy of a victim's memory waits. */
#define STALL      "/stall"
#define STALL_FILE STALL "/f"
#define STALL_NODE 2u

/* Counts the freezer's children keep in memory shared with process 1: two
 * loops' passes, the signals taken and the reads done. */
static volatile long *shared;

/* The write end of the pipe on which a child of the memory and cpu checks
 * says it is ready, or -1. */
static int ready_fd = -1;

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "LIMITS FAIL: %s: %s\n", what, strerror(error));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Wait for an event of the watch FD, which the kernel tells from a thread of
 * its own, and take it. */
static void posted(int fd, const char *what)
{
    char events[512];
    struct pollfd p;

    p.fd = fd;
    p.events = POLLIN;
    check(poll(&p, 1, -1) == 1, "poll a watch");
    check(read(fd, events, sizeof(events)) > 0, what);
}

/** Write a whole record to a control file. Return 0 or the negative errno. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    int rc = 0;

    if (fd < 0) {
        return -errno;
    }
    if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
        rc = -errno;
    }
    close(fd);
    return rc;
}

/** Read a control file into buf. */
static void get(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    check(fd >= 0, path);
    n = read(fd, buf, cap - 1);
    check(n >= 0, path);
    buf[n] = 0;
    close(fd);
}

/** The number in a control file, or after "key " in it when key is given. */
static long long number(const char *path, const char *key)
{
    char buf[1024], *at = buf;

    get(path, buf, sizeof(buf));
    if (key) {
        size_t len = strlen(key);

        for (at = buf; at && strncmp(at, key, len) != 0;
             at = strchr(at, '\n'), at = at ? at + 1 : 0) {
        }
        check(at != NULL, key);
        at += len;
    }
    return strtoll(at, NULL, 10);
}

/** Make a group below the root. */
static void group(const char *path)
{
    check(mkdir(path, 0755) == 0, path);
}

/** Move the process pid into the group at path. */
static void move(const char *path, pid_t pid)
{
    char file[256], text[32];

    snprintf(file, sizeof(file), "%s/cgroup.procs", path);
    snprintf(text, sizeof(text), "%d\n", (int)pid);
    check(put(file, text) == 0, file);
}

/** Wait for a child and return its status. */
static int reap(pid_t pid)
{
    int status;

    check(waitpid(pid, &status, 0) == pid, "reap");
    return status;
}

/** Fork a child that waits on a pipe before running fn, moved into the group
 * at path first. */
static pid_t start_in(const char *path, void (*fn)(long), long arg)
{
    int go[2];
    pid_t pid;
    char c;

    check(pipe(go) == 0, "pipe");
    pid = fork();
    check(pid >= 0, "fork");
    if (pid == 0) {
        close(go[1]);
        if (read(go[0], &c, 1) != 1) {
            _exit(90);
        }
        close(go[0]);
        fn(arg);
        _exit(0);
    }
    close(go[0]);
    move(path, pid);
    check(write(go[1], "g", 1) == 1, "start");
    close(go[1]);
    return pid;
}

/** Say on ready_fd that this process is ready, by its process ID, and close
 * it; end the process with `status` when the pipe takes no ID. */
static void say_ready(int status)
{
    pid_t self = getpid();

    if (write(ready_fd, &self, sizeof(self)) != (ssize_t)sizeof(self)) {
        _exit(status);
    }
    close(ready_fd);
}

/** Read from `fd` the IDs of `count` children that say they are ready, as
 * say_ready writes them, into `ids`, and close it. A child that ends first
 * closes its end, so the read comes short once every other writer has
 * closed its own. */
static void wait_ready(int fd, pid_t *ids, int count, const char *what)
{
    size_t want = (size_t)count * sizeof(*ids), got = 0;
    ssize_t n = 1;

    while (got < want && n > 0) {
        n = read(fd, (char *)ids + got, want - got);
        got += n > 0 ? (size_t)n : 0;
    }
    close(fd);
    check(got == want, what);
}

/** Touch `mib` MiB of new anonymous memory, then wait for a signal. */
static void hold(long mib)
{
    long i;

    for (i = 0; i < mib; i++) {
        char *p = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            _exit(91);
        }
        memset(p, 1, MIB);
    }
    for (;;) {
        pause();
    }
}

/** Touch new anonymous memory a MiB at a time without end. */
static void grow(long unused)
{
    (void)unused;
    hold(1L << 20);
}

/** Wait until the group at path holds no process. */
static void drain(const char *path)
{
    char file[256], buf[256];

    snprintf(file, sizeof(file), "%s/cgroup.events", path);
    for (;;) {
        get(file, buf, sizeof(buf));
        if (strstr(buf, "populated 0")) {
            return;
        }
        usleep(10000);
    }
}

/** Fork children that pause until a fork fails. Return how many were made,
 * with the failing errno in *error. */
static int fork_until_refused(int *error)
{
    int n = 0;

    for (;;) {
        pid_t pid = fork();

        if (pid < 0) {
            *error = errno;
            return n;
        }
        if (pid == 0) {
            for (;;) {
                pause();
            }
        }
        n++;
    }
}

/** A thread that waits for a signal. */
static void *idle(void *unused)
{
    (void)unused;
    for (;;) {
        pause();
    }
    return NULL;
}

/** Reap the orphans that process 1 has been given. */
static void reap_orphans(void)
{
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
}

/** A child's body for the process limit: fork until refused and report the
 * count, then a thread past the limit, in the exit status. */
static void pids_child(long unused)
{
    pthread_t t;
    int error = 0, n;

    (void)unused;
    n = fork_until_refused(&error);
    if (error != EAGAIN) {
        _exit(92);
    }
    if (pthread_create(&t, NULL, idle, NULL) != EAGAIN) {
        _exit(93);
    }
    _exit(n);
}

/** Read the events of the instance `fd` until each of the `n` files of `names`
 * was told to the watch 1, of their directory, under its name, and to its own,
 * the watch after that of the file before. */
static void told_both(int fd, const char *const *names, int n)
{
    char buf[4096] __attribute__((aligned(8)));
    unsigned int need = (1u << (2 * n)) - 1u;
    struct pollfd p = {fd, POLLIN, 0};
    int i;

    while (need != 0) {
        char *at = buf;
        ssize_t got;

        check(poll(&p, 1, -1) == 1, "poll the watches");
        got = read(fd, buf, sizeof(buf));
        check(got > 0, "read the events");
        while (at < buf + got) {
            const struct inotify_event *ev = (const struct inotify_event *)at;

            for (i = 0; i < n; i++) {
                if (ev->wd == 1 && ev->len != 0 && strcmp(ev->name, names[i]) == 0) {
                    need &= ~(1u << (2 * i));
                } else if (ev->wd == i + 2) {
                    need &= ~(2u << (2 * i));
                }
            }
            at += sizeof(*ev) + ev->len;
        }
    }
}

/** pids.max refuses a fork and a thread past it in the group below, counts the
 * refusals in the files of events of the group whose limit it is, tells them to
 * the watches of the files and of their directory, and takes a new limit at
 * once. */
static void check_pids(void)
{
    static const char *const files[] = {"pids.events", "pids.events.local"};
    const char *g = CG "/pids", *in = CG "/pids/in";
    int status, notify;
    pid_t pid;

    group(g);
    check(put(CG "/pids/cgroup.subtree_control", "+pids\n") == 0, "pids for the group below");
    group(in);
    notify = inotify_init1(IN_NONBLOCK);
    check(inotify_add_watch(notify, g, IN_MODIFY) == 1 &&
              inotify_add_watch(notify, CG "/pids/pids.events", IN_MODIFY) == 2 &&
              inotify_add_watch(notify, CG "/pids/pids.events.local", IN_MODIFY) == 3,
          "watch the files of events");
    {
        char buf[16];

        get(CG "/pids/pids.max", buf, sizeof(buf));
        check(strcmp(buf, "max\n") == 0, "pids.max starts at max");
    }
    check(put(CG "/pids/pids.max", "4\n") == 0, "set pids.max");
    pid = start_in(in, pids_child, 0);
    status = reap(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 3, "three forks under a limit of four");
    told_both(notify, files, 2);
    close(notify);
    check(number(CG "/pids/pids.current", NULL) == 3, "the paused children count");
    check(number(CG "/pids/pids.events", "max ") >= 2, "the refusals count");
    check(number(CG "/pids/pids.events.local", "max ") >= 2, "they count at the limit's group");
    check(number(CG "/pids/in/pids.events", "max ") == 0 &&
              number(CG "/pids/in/pids.events.local", "max ") == 0,
          "they do not count at the group that forks");
    check(number(CG "/pids/pids.peak", NULL) == 4, "the peak is the limit");
    check(put(CG "/pids/pids.max", "6\n") == 0, "raise pids.max");
    pid = start_in(in, pids_child, 0);
    status = reap(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 2, "two more forks under the new limit");
    check(put(CG "/pids/pids.max", "max\n") == 0, "lift pids.max");
    check(put(CG "/pids/cgroup.kill", "1\n") == 0, "kill the children");
    drain(g);
    check(number(CG "/pids/pids.current", NULL) == 0, "the count returns to 0");
    check(rmdir(in) == 0 && rmdir(g) == 0, "remove the pids groups");
}

/** Fork once with the memory held, so that both share its pages; each says
 * it is ready and waits. */
static void share(long mib)
{
    long i;

    for (i = 0; i < mib; i++) {
        char *p = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            _exit(94);
        }
        memset(p, 1, MIB);
    }
    if (fork() < 0) {
        _exit(95);
    }
    say_ready(98);
    for (;;) {
        pause();
    }
}

/** Pages shared by a fork count once: both sharers say they are ready, the
 * charge is then between the 8 MiB they share and 12 MiB, and both live
 * until cgroup.kill ends them. */
static void check_shared_charge(const char *g)
{
    long long current;
    pid_t pid, ids[2], other;
    int ready[2], status;

    check(pipe(ready) == 0, "a pipe for the sharers");
    ready_fd = ready[1];
    pid = start_in(g, share, 8);
    close(ready[1]);
    ready_fd = -1;
    wait_ready(ready[0], ids, 2, "both sharers say they are ready");
    check((ids[0] == pid) != (ids[1] == pid), "the sharers are the child and its own");
    other = ids[0] == pid ? ids[1] : ids[0];
    current = number(CG "/mem/memory.current", NULL);
    check(current >= 8 * MIB && current < 12 * MIB, "pages shared by a fork count once");
    check(put(CG "/mem/cgroup.kill", "1\n") == 0, "end the sharers");
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the first sharer lives to the kill");
    status = reap(other);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the second sharer lives to the kill");
    drain(g);
}

/** The memory controller charges a group its frames once, ends a victim
 * inside the group at memory.max, and takes a lower limit at once. */
static void check_memory(void)
{
    const char *g = CG "/mem";
    long long current, before;
    pid_t pid, other;
    int status, notify, watch;

    group(g);
    before = number(CG "/mem/memory.current", NULL);
    pid = start_in(g, hold, 8);
    for (current = 0; current < 8 * MIB;) {
        usleep(10000);
        current = number(CG "/mem/memory.current", NULL);
    }
    kill(pid, SIGKILL);
    reap(pid);
    check(number(CG "/mem/memory.current", NULL) <= before, "the charge goes with the process");

    check_shared_charge(g);

    notify = inotify_init1(IN_NONBLOCK);
    check(notify >= 0, "inotify");
    watch = inotify_add_watch(notify, CG "/mem/memory.events", IN_MODIFY);
    check(watch >= 0, "watch memory.events");
    check(put(CG "/mem/memory.max", "16M\n") == 0, "set memory.max");
    check(number(CG "/mem/memory.max", NULL) == 16 * MIB, "read memory.max");
    other = start_in(CG, hold, 4);
    pid = start_in(g, grow, 0);
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the group's process is killed");
    check(number(CG "/mem/memory.events", "oom_kill ") == 1, "memory.events counts the kill");
    check(number(CG "/mem/memory.events", "max ") >= 1, "memory.events counts the limit");
    check(number(CG "/mem/memory.peak", NULL) <= 16 * MIB, "the peak stays under the limit");
    posted(notify, "memory.events posts a change");
    check(waitpid(other, &status, WNOHANG) == 0, "a process outside the group lives");
    kill(other, SIGKILL);
    reap(other);

    pid = start_in(g, hold, 8);
    for (current = 0; current < 8 * MIB;) {
        usleep(10000);
        current = number(CG "/mem/memory.current", NULL);
    }
    check(put(CG "/mem/memory.max", "4M\n") == 0, "lower memory.max under the charge");
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "a lower limit kills");
    check(number(CG "/mem/memory.events", "oom_kill ") == 2, "the second kill counts");

    check(put(CG "/mem/memory.max", "16M\n") == 0, "restore memory.max");
    check(put(CG "/mem/memory.oom.group", "1\n") == 0, "set memory.oom.group");
    other = start_in(g, hold, 1);
    pid = start_in(g, grow, 0);
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the growing process is killed");
    status = reap(other);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "memory.oom.group kills the rest");
    check(number(CG "/mem/memory.events", "oom_group_kill ") == 1, "the group kill counts");
    close(notify);
    drain(g);
    check(rmdir(g) == 0, "remove the memory group");
}

/* Where the victim of check_held_victim keeps its memory, which its reader
 * inherits from process 1 as it is forked. */
static char *held_at;

/** Touch `mib` MiB of new memory, half of it anonymous in one mapping and
 * half a memfd's, mapped shared and its descriptor closed, so that only the
 * mapping keeps the memfd; write the anonymous mapping's address to
 * ready_fd, and wait for a signal. */
static void hold_one(long mib)
{
    size_t half = (size_t)mib * MIB / 2;
    char *p = mmap(NULL, half, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *m = MAP_FAILED;
    int fd = memfd_create("held", 0);

    if (fd >= 0 && ftruncate(fd, (off_t)half) == 0) {
        m = mmap(NULL, half, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (p == MAP_FAILED || m == MAP_FAILED || close(fd) != 0) {
        _exit(91);
    }
    memset(p, 1, half);
    memset(m, 1, half);
    if (write(ready_fd, &p, sizeof(p)) != (ssize_t)sizeof(p)) {
        _exit(92);
    }
    close(ready_fd);
    for (;;) {
        pause();
    }
}

/** Copy a page of process `pid`'s memory at held_at into a private mapping
 * of STALL_FILE, as process_vm_readv's reader of a FUSE mount does: the copy
 * holds the process's address space while the fault on the mapping waits
 * for a READ that the daemon never answers. Write 'f' to ready_fd if the
 * copy ever returns. */
static void read_into_stall(long pid)
{
    struct iovec local, remote;
    int fd = open(STALL_FILE, O_RDWR);
    char *p;

    p = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
        local.iov_base = p;
        local.iov_len = 4096;
        remote.iov_base = held_at;
        remote.iov_len = 4096;
        process_vm_readv((pid_t)pid, &local, 1, &remote, 1, 0);
    }
    if (write(ready_fd, "f", 1) != 1) {
        _exit(93);
    }
    _exit(0);
}

/** Answer request `in` on the FUSE descriptor `fd` with `len` bytes of
 * `body`, or with the error `error` when it is not 0. */
static void stall_reply(int fd, const struct fuse_in *in, int error, const void *body, uint32_t len)
{
    union {
        struct fuse_out out;
        unsigned char wire[256];
    } reply;

    reply.out.len = (uint32_t)sizeof(reply.out) + len;
    reply.out.error = error;
    reply.out.unique = in->unique;
    if (len != 0) {
        memcpy(reply.wire + sizeof(reply.out), body, len);
    }
    if (write(fd, reply.wire, reply.out.len) != (ssize_t)reply.out.len) {
        _exit(94);
    }
}

/** Serve STALL on `fd`: the root, and the file of one page as STALL_NODE.
 * Answer no READ, and write 'r' to ready_fd at the first. */
static void stall_serve(int fd)
{
    union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX];
    } request;
    int told = 0;

    for (;;) {
        const struct fuse_in *in = &request.in;
        struct fuse_entry_out entry = {0};
        struct fuse_attr_out attr = {0};
        struct fuse_open_out open_out = {0};
        struct fuse_init_out init = {0};
        struct fuse_attr *a;
        uint64_t node;

        if (read(fd, request.wire, sizeof(request)) < (ssize_t)sizeof(*in)) {
            _exit(0);
        }
        a = in->opcode == FUSE_LOOKUP ? &entry.attr : &attr.attr;
        node = in->opcode == FUSE_LOOKUP ? STALL_NODE : in->nodeid;
        a->ino = node;
        a->nlink = node == FUSE_ROOT ? 2 : 1;
        a->mode = node == FUSE_ROOT ? 0040755 : 0100644;
        a->size = node == FUSE_ROOT ? 0 : 4096;
        switch (in->opcode) {
        case FUSE_INIT:
            init.major = FUSE_MAJOR;
            init.minor = 19;
            init.max_write = 4096;
            stall_reply(fd, in, 0, &init, 24);
            break;
        case FUSE_LOOKUP:
            entry.nodeid = STALL_NODE;
            entry.generation = 1;
            entry.entry_valid = entry.attr_valid = 3600;
            stall_reply(fd, in, 0, &entry, sizeof(entry));
            break;
        case FUSE_GETATTR:
            attr.valid = 3600;
            stall_reply(fd, in, 0, &attr, sizeof(attr));
            break;
        case FUSE_OPEN:
            open_out.fh = 1;
            stall_reply(fd, in, 0, &open_out, sizeof(open_out));
            break;
        case FUSE_READ:
            if (!told && write(ready_fd, "r", 1) != 1) {
                _exit(95);
            }
            told = 1;
            break;
        case FUSE_FLUSH:
        case FUSE_RELEASE:
            stall_reply(fd, in, 0, NULL, 0);
            break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
        case FUSE_INTERRUPT:
            break;
        default:
            stall_reply(fd, in, -ENOSYS, NULL, 0);
        }
    }
}

/** A victim's pages come back while a reader still holds its address space:
 * a victim of 8 MiB, half of it a memfd that only its mapping keeps, ended
 * when memory.max drops to 6M under the group's charge, is the only process
 * ended, though a reader of its memory, whose copy waits on STALL, keeps its
 * space past its end, and a smaller process of the group lives. As Linux's
 * OOM reaper frees a victim's private pages whatever holds the space, and
 * the reap here also unmaps the memfd, whose last reference goes with it,
 * the group's charge then fits the limit. */
static void check_held_victim(void)
{
    const char *g = CG "/held";
    char options[80], c;
    int ready[2], fd, status;
    pid_t victim, small, server, reader;
    long long current = 0;

    group(g);
    check(pipe(ready) == 0, "a pipe for the victim");
    ready_fd = ready[1];
    victim = start_in(g, hold_one, 8);
    close(ready[1]);
    ready_fd = -1;
    check(read(ready[0], &held_at, sizeof(held_at)) == (ssize_t)sizeof(held_at),
          "the victim says where its memory is");
    close(ready[0]);
    small = start_in(g, hold, 2);
    while (current < 10 * MIB) {
        usleep(10000);
        current = number(CG "/held/memory.current", NULL);
    }

    check(mkdir(STALL, 0755) == 0, "the FUSE mount point");
    fd = open("/dev/fuse", O_RDWR);
    check(fd >= 0, "open /dev/fuse");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    check(mount("stall", STALL, "fuse", 0, options) == 0, "mount the FUSE file system");
    check(pipe(ready) == 0, "a pipe for the reader and the daemon");
    ready_fd = ready[1];
    server = fork();
    check(server >= 0, "fork the daemon");
    if (server == 0) {
        close(ready[0]);
        stall_serve(fd);
    }
    close(fd);
    reader = start_in(g, read_into_stall, victim);
    close(ready[1]);
    ready_fd = -1;
    check(read(ready[0], &c, 1) == 1 && c == 'r', "the reader's copy waits for a READ");

    check(put(CG "/held/memory.max", "6M\n") == 0, "lower memory.max under the victim");
    status = reap(victim);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the largest process is ended");
    check(number(CG "/held/memory.events", "oom_kill ") == 1,
          "one victim is ended while a reader holds its memory");
    check(waitpid(small, &status, WNOHANG) == 0, "the smaller process lives");
    check(waitpid(reader, &status, WNOHANG) == 0, "the reader still waits");
    check(number(CG "/held/memory.current", NULL) <= 6 * MIB,
          "the victim's pages come back while the reader holds its space");

    kill(reader, SIGKILL);
    status = reap(reader);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL ends the reader's wait");
    kill(server, SIGKILL);
    reap(server);
    kill(small, SIGKILL);
    reap(small);
    close(ready[0]);
    check(umount2(STALL, MNT_DETACH) == 0, "detach the FUSE file system");
    drain(g);
    check(rmdir(g) == 0, "remove the group of the held victim");
}

/** The number after "usage_usec " in the group's cpu.stat. */
static long long usage(const char *path)
{
    char file[256];

    snprintf(file, sizeof(file), "%s/cpu.stat", path);
    return number(file, "usage_usec ");
}

/** Spin without end, on processor `cpu` alone when it is not negative,
 * once placed there and said so on ready_fd. */
static void burn(long cpu)
{
    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET((int)cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            _exit(96);
        }
    }
    say_ready(99);
    for (;;) {
    }
}

/** Make a group with the control file `file` set to `value`. */
static void group_with(const char *path, const char *file, const char *value)
{
    char name[256];

    group(path);
    if (file) {
        snprintf(name, sizeof(name), "%s/%s", path, file);
        check(put(name, value) == 0, name);
    }
}

/** End the processes of the group at path and remove it. */
static void retire(const char *path)
{
    char file[256];

    snprintf(file, sizeof(file), "%s/cgroup.kill", path);
    check(put(file, "1\n") == 0, file);
    drain(path);
    reap_orphans();
    check(rmdir(path) == 0, path);
}

/** The number of periods in which the group ran its whole cpu.max. */
static long long throttles(const char *path)
{
    char file[256];

    snprintf(file, sizeof(file), "%s/cpu.stat", path);
    return number(file, "nr_throttled ");
}

/** Run a spinner in each of two groups, once both say they are placed,
 * until the second has run `usec` by the kernel's count and, when `capped`
 * is set, the first has been throttled, and return the first's run time
 * then; both must spin until the SIGKILL that ends them. */
static long long race(const char *a, long cpu_a, const char *b, long cpu_b, long long usec,
                      int capped)
{
    pid_t pa, pb, ids[2];
    long long ua;
    int ready[2], status;

    check(pipe(ready) == 0, "a pipe for the spinners");
    ready_fd = ready[1];
    pa = start_in(a, burn, cpu_a);
    pb = start_in(b, burn, cpu_b);
    close(ready[1]);
    ready_fd = -1;
    wait_ready(ready[0], ids, 2, "both spinners say they are placed");
    while (usage(b) < usec || (capped && throttles(a) == 0)) {
        usleep(20000);
    }
    ua = usage(a);
    kill(pa, SIGKILL);
    kill(pb, SIGKILL);
    status = reap(pa);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the first spinner lives to the kill");
    status = reap(pb);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the second spinner lives to the kill");
    return ua;
}

/** The CPU controller takes its settings, shares a processor by
 * cpu.weight and cpu.idle, and caps a group's time by cpu.max. The cap is
 * judged by the periods the kernel counted and not by the time of the group
 * beside it, which a busy host takes from that group alone: what the host
 * takes of a capped group's processor, the group makes up from its quota. */
static void check_cpu(void)
{
    char buf[64];
    long long a, b, periods, throttled;
    struct timespec t0, t1;

    group(CG "/c1");
    get(CG "/c1/cpu.weight", buf, sizeof(buf));
    check(strcmp(buf, "100\n") == 0, "cpu.weight starts at 100");
    get(CG "/c1/cpu.max", buf, sizeof(buf));
    check(strcmp(buf, "max 100000\n") == 0, "cpu.max starts at max 100000");
    get(CG "/c1/cpu.weight.nice", buf, sizeof(buf));
    check(strcmp(buf, "0\n") == 0, "cpu.weight.nice starts at 0");
    check(put(CG "/c1/cpu.weight", "0\n") == -EINVAL, "cpu.weight refuses 0");
    check(put(CG "/c1/cpu.weight", "10001\n") == -EINVAL, "cpu.weight refuses 10001");
    check(put(CG "/c1/cpu.max", "500 100000\n") == -EINVAL, "cpu.max refuses a short quota");
    check(put(CG "/c1/cpu.max", "max 2000000\n") == -EINVAL, "cpu.max refuses a long period");
    check(put(CG "/c1/cpu.weight.nice", "-5\n") == 0, "set cpu.weight.nice");
    check(number(CG "/c1/cpu.weight", NULL) == 305, "nice -5 is weight 305");
    check(put(CG "/c1/cpu.max", "50000\n") == 0, "set cpu.max without a period");
    get(CG "/c1/cpu.max", buf, sizeof(buf));
    check(strcmp(buf, "50000 100000\n") == 0, "cpu.max keeps its period");
    check(rmdir(CG "/c1") == 0, "remove the first cpu group");

    group_with(CG "/w1", "cpu.weight", "100\n");
    group_with(CG "/w3", "cpu.weight", "300\n");
    a = race(CG "/w1", 0, CG "/w3", 0, 1500000, 0);
    b = usage(CG "/w3");
    check(a * 2 < b && a * 9 > b * 2, "weight 300 runs three times as long as weight 100");
    retire(CG "/w1");
    retire(CG "/w3");
    dprintf(1, "limits: cpu.weight %lld:%lld\n", a, b);

    group_with(CG "/idle", "cpu.idle", "1\n");
    group(CG "/busy");
    a = race(CG "/idle", 0, CG "/busy", 0, 1000000, 0);
    b = usage(CG "/busy");
    check(a * 10 < b, "an idle group yields the processor");
    retire(CG "/idle");
    retire(CG "/busy");
    dprintf(1, "limits: cpu.idle %lld:%lld\n", a, b);

    group_with(CG "/cap", "cpu.max", "20000 100000\n");
    group(CG "/free");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    race(CG "/cap", -1, CG "/free", -1, 1000000, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    a = usage(CG "/cap");
    b = usage(CG "/free");
    periods = number(CG "/cap/cpu.stat", "nr_periods ");
    throttled = throttles(CG "/cap");
    dprintf(1, "limits: cpu.max %lld:%lld, %lld periods, %lld throttled\n", a, b, periods,
            throttled);
    check(a * 10 > b && a >= throttled * 20000, "a capped group gets its quota");
    /* One more period is under way, and a tick overruns its quota. */
    check(a <= (periods + 2) * 20000, "cpu.max holds a group to its quota in each period");
    check((periods - 2) * 100000 <=
              (t1.tv_sec - t0.tv_sec) * 1000000LL + (t1.tv_nsec - t0.tv_nsec) / 1000,
          "a period of cpu.max is as long as it was set");
    retire(CG "/cap");
    retire(CG "/free");
}

/** Take a signal: count it. */
static void on_usr1(int signo)
{
    (void)signo;
    shared[2]++;
}

/** Count passes of a loop in shared slot `slot`, taking SIGUSR1. */
static void count_loop(long slot)
{
    signal(SIGUSR1, on_usr1);
    for (;;) {
        shared[slot]++;
    }
}

/** Block in a read of the descriptor `fd`, then mark the read done. */
static void reader(long fd)
{
    char c;

    if (read((int)fd, &c, 1) != 1) {
        _exit(97);
    }
    shared[3] = 1;
    for (;;) {
        pause();
    }
}

/** Wait until the control file at path holds `text`. */
static void wait_for(const char *path, const char *text)
{
    char buf[256];

    for (;;) {
        get(path, buf, sizeof(buf));
        if (strstr(buf, text)) {
            return;
        }
        usleep(10000);
    }
}

/** Wait until shared slot `slot` passes `than`. */
static void wait_past(int slot, long than)
{
    while (shared[slot] <= than) {
        usleep(10000);
    }
}

/** The times process `pid` has been switched onto a processor, by
 * /proc/PID/schedstat. */
static long long switches_onto(pid_t pid)
{
    char path[64], buf[128];
    long long switches;

    snprintf(path, sizeof(path), "/proc/%d/schedstat", (int)pid);
    get(path, buf, sizeof(buf));
    check(sscanf(buf, "%*d %*d %lld", &switches) == 1, path);
    return switches;
}

/** Whether process `pid` sleeps in the wait `name`, by /proc/PID/wchan. */
static int sleeps_in(pid_t pid, const char *name)
{
    char path[64], buf[64];

    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    get(path, buf, sizeof(buf));
    return strcmp(buf, name) == 0;
}

/** Wait until the child `pid` sleeps in the wait `name`; fail as `what`
 * when it ends first, with its exit status as the error. */
static void wait_asleep(pid_t pid, const char *name, const char *what)
{
    int status;
    pid_t got;

    while (!sleeps_in(pid, name)) {
        got = waitpid(pid, &status, WNOHANG);
        if (got != 0) {
            errno = got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : errno;
            fail(what);
        }
        usleep(1000);
    }
}

/** Check that the processes `pids` stay parked by the freezer over 50 ms,
 * judged by what the scheduler counts: each sleeps in do_freezer_trap at
 * both ends, and it is not switched onto a processor between them. Its run
 * time says nothing, since a process that sleeps there by its wait may still
 * be on its way off the processor. A process that is ready but has not yet run
 * sleeps in no wait. A signal may wake a parked process once to park again, so
 * the interval starts once each sleeps there. */
static void stays_frozen(const pid_t *pids, int n, const char *what)
{
    long long switches[3];
    int i;

    for (i = 0; i < n; i++) {
        wait_asleep(pids[i], "do_freezer_trap", what);
        switches[i] = switches_onto(pids[i]);
    }
    usleep(50000);
    for (i = 0; i < n; i++) {
        check(sleeps_in(pids[i], "do_freezer_trap") && switches_onto(pids[i]) == switches[i], what);
    }
}

/** cgroup.freeze keeps a group's threads out of user mode, a running one
 * and one asleep in a read, holds their signals and reads until the thaw,
 * takes a process moved in, lets SIGKILL end one, and reports the frozen
 * state in cgroup.events, with an inotify change. */
static void check_freezer(void)
{
    const char *g = CG "/frz", *ev = CG "/frz/cgroup.events";
    pid_t loop, rd, late, pids[3];
    int pipefd[2], notify, status, queued;
    long c;

    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED, "shared memory");
    group(g);
    wait_for(ev, "frozen 0");
    check(pipe(pipefd) == 0, "pipe");
    loop = start_in(g, count_loop, 0);
    rd = start_in(g, reader, pipefd[0]);
    wait_past(0, 0);
    wait_asleep(rd, "pipe_read", "the reader sleeps in its read before the freeze");
    notify = inotify_init1(IN_NONBLOCK);
    check(notify >= 0, "inotify");
    check(inotify_add_watch(notify, ev, IN_MODIFY) >= 0, "watch cgroup.events");

    check(put(CG "/frz/cgroup.freeze", "1\n") == 0, "freeze");
    wait_for(ev, "frozen 1");
    posted(notify, "cgroup.events posts the freeze");
    pids[0] = loop;
    pids[1] = rd;
    c = shared[0];
    stays_frozen(pids, 2, "a frozen process does not run");
    check(shared[0] == c, "a frozen process counts no pass");
    check(kill(loop, SIGUSR1) == 0, "signal the frozen process");
    check(write(pipefd[1], "x", 1) == 1, "feed the frozen reader");
    stays_frozen(pids, 2, "a frozen process stays parked with a signal and data");
    check(shared[2] == 0, "a frozen process takes no signal");
    check(shared[3] == 0 && ioctl(pipefd[0], FIONREAD, &queued) == 0 && queued == 1,
          "a frozen read does not return or take its data");
    check(waitpid(loop, &status, WNOHANG) == 0, "a frozen process is no event to wait for");
    late = start_in(CG, count_loop, 1);
    wait_past(1, 0);
    move(g, late);
    wait_for(ev, "frozen 1");
    pids[2] = late;
    c = shared[1];
    stays_frozen(pids, 3, "a process moved in freezes");
    check(shared[1] == c, "a process moved in counts no pass");

    check(put(CG "/frz/cgroup.freeze", "0\n") == 0, "thaw");
    wait_for(ev, "frozen 0");
    wait_past(2, 0);
    wait_past(3, 0);
    wait_past(0, shared[0]);
    wait_past(1, shared[1]);

    check(put(CG "/frz/cgroup.freeze", "1\n") == 0, "freeze again");
    wait_for(ev, "frozen 1");
    check(kill(loop, SIGKILL) == 0, "kill a frozen process");
    status = reap(loop);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL ends a frozen process");
    wait_for(ev, "frozen 1");
    group(CG "/frz/sub");
    wait_for(CG "/frz/sub/cgroup.events", "frozen 1");
    kill(rd, SIGKILL);
    kill(late, SIGKILL);
    reap(rd);
    reap(late);
    drain(g);
    wait_for(ev, "frozen 1");
    check(put(CG "/frz/cgroup.freeze", "0\n") == 0, "thaw the empty group");
    wait_for(CG "/frz/sub/cgroup.events", "frozen 0");
    check(rmdir(CG "/frz/sub") == 0, "remove the frozen subgroup");
    check(rmdir(g) == 0, "remove the freezer group");
    close(notify);
    close(pipefd[0]);
    close(pipefd[1]);
}

/** Exercise the cgroup controllers, report to the console and power off.
 * Exits with failure when a check or the power-off fails. */
int main(void)
{
    int fd = open("/dev/console", O_RDWR);

    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    check(put(CG "/cgroup.subtree_control", "+cpu +memory +pids\n") == 0, "enable the controllers");
    check_pids();
    dprintf(1, "limits: pids passed\n");
    check_memory();
    dprintf(1, "limits: memory passed\n");
    check_held_victim();
    dprintf(1, "limits: held victim passed\n");
    check_cpu();
    dprintf(1, "limits: cpu passed\n");
    check_freezer();
    dprintf(1, "limits: freezer passed\n");
    dprintf(1, "LIMITS OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
