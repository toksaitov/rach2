/* Check FUSE requests and connection teardown in a disposable RAM boot. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "wire.h"

#define PLACE          "/f"
#define CONTROL        "/ctl"
#define ASIDE          "/aside"
#define FUSE_TEST_NODE 2u

void require(int ok, const char *name)
{
    if (!ok) {
        dprintf(2, "FUSE FAIL: %s: %s\n", name, strerror(errno));
        if (getpid() == 1) {
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}

/** Return a full reply with exactly one write. */
static void respond(int fd, const struct fuse_in *in, const void *buf, uint32_t len)
{
    union {
        struct fuse_out out;
        unsigned char wire[256];
    } reply;

    require(len <= sizeof(reply) - sizeof(reply.out), "reply fits the buffer");
    reply.out.len = sizeof(reply.out) + len;
    reply.out.error = 0;
    reply.out.unique = in->unique;
    if (len) {
        memcpy(reply.wire + sizeof(reply.out), buf, len);
    }
    require(write(fd, reply.wire, reply.out.len) == (ssize_t)reply.out.len, "reply to daemon read");
}

/** Give the test file and the root distinct types and inode numbers. */
static void attrs(struct fuse_attr *attr, uint64_t id)
{
    attr->ino = id;
    attr->nlink = id == FUSE_ROOT ? 2 : 1;
    attr->mode = id == FUSE_ROOT ? 0040755 : 0100644;
    attr->size = id == FUSE_ROOT ? 0 : 4;
}

/** Check packet validation while negotiating, including a stale INIT reply. */
static void initialize(int fd, const struct fuse_in *in)
{
    struct fuse_out bad;
    struct fuse_init_out version = {0};

    require(in->len == sizeof(*in) + sizeof(struct fuse_init_in), "extended INIT size");
    bad.len = sizeof(bad) + 1;
    bad.error = -EIO;
    bad.unique = in->unique;
    require(write(fd, &bad, sizeof(bad)) == -1 && errno == EINVAL, "reject incorrect length");
    version.major = FUSE_MAJOR;
    version.minor = 19;
    version.flags = FUSE_BIG_WRITES;
    version.max_write = 8192;
    respond(fd, in, &version, 24);
    bad.len = sizeof(bad);
    require(write(fd, &bad, sizeof(bad)) == -1 && errno == ENOENT, "reject stale identity");
    dprintf(1, "fuse: INIT and reply validation passed\n");
}

/** Abort the current connection from its control file while serving READ. */
static void control_abort(void)
{
    DIR *dir = opendir(CONTROL);
    struct dirent *ent;
    char path[40];
    int fd, found = 0;

    require(dir != NULL, "list connections");
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] >= '0' && ent->d_name[0] <= '9') {
            require(strlen(ent->d_name) < 12, "connection number");
            snprintf(path, sizeof(path), CONTROL "/%.11s/abort", ent->d_name);
            found++;
            fd = open(path, O_WRONLY);
            require(fd >= 0 && write(fd, "1", 1) == 1, "abort a waiting request");
            close(fd);
        }
    }
    closedir(dir);
    require(found == 1, "find exactly one connection");
}

int pass_descriptor(int channel, int fd, int receive)
{
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr msg = {0};
    struct iovec iov;
    struct cmsghdr *cmsg;
    char byte = 'F';

    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    if (receive) {
        require(recvmsg(channel, &msg, 0) == 1, "receive FUSE descriptor");
        cmsg = CMSG_FIRSTHDR(&msg);
        require(cmsg != NULL && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                    cmsg->cmsg_len == CMSG_LEN(sizeof(fd)),
                "receive one SCM_RIGHTS descriptor");
        memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
    } else {
        cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
        require(sendmsg(channel, &msg, 0) == 1, "send FUSE descriptor");
    }
    return fd;
}

/** End the connection while a client waits for our answer. */
static void end_connection(int fd, int abort_control)
{
    if (abort_control) {
        struct pollfd p = {fd, POLLIN, 0};

        control_abort();
        require(poll(&p, 1, 0) == 1 && (p.revents & POLLERR), "poll after control abort");
    }
    require(close(fd) == 0, "close last daemon descriptor");
    _exit(0);
}

/** Serve the root and one file. Give up the device during the second read. */
static void serve(int fd, int abort_control)
{
    union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX];
    } request;
    unsigned int reads = 0;

    for (;;) {
        const struct fuse_in *in = &request.in;
        ssize_t bytes = read(fd, request.wire, sizeof(request));

        require(bytes >= (ssize_t)sizeof(*in) && in->len == (size_t)bytes && in->unique,
                "read a whole request");
        switch (in->opcode) {
        case FUSE_INIT:
            initialize(fd, in);
            break;
        case FUSE_GETATTR: {
            struct fuse_attr_out out = {0};

            attrs(&out.attr, in->nodeid);
            respond(fd, in, &out, sizeof(out));
            break;
        }
        case FUSE_LOOKUP: {
            struct fuse_entry_out out = {0};

            require(in->nodeid == FUSE_ROOT && (size_t)bytes == sizeof(*in) + sizeof("item") &&
                        memcmp(in + 1, "item", sizeof("item")) == 0,
                    "lookup name and parent");
            out.nodeid = FUSE_TEST_NODE;
            out.generation = 1;
            attrs(&out.attr, out.nodeid);
            respond(fd, in, &out, sizeof(out));
            break;
        }
        case FUSE_OPEN: {
            struct fuse_open_out out = {0};

            require(in->nodeid == FUSE_TEST_NODE, "open looked-up node");
            out.fh = 42;
            out.flags = FUSE_OPEN_DIRECT;
            respond(fd, in, &out, sizeof(out));
            break;
        }
        case FUSE_READ: {
            struct fuse_io_in body;

            require((size_t)bytes == sizeof(*in) + sizeof(body), "read request size");
            memcpy(&body, in + 1, sizeof(body));
            require(in->nodeid == FUSE_TEST_NODE && body.fh == 42, "read open handle");
            if (reads++ == 0) {
                respond(fd, in, "fuse", 4);
                break;
            }
            end_connection(fd, abort_control);
            break;
        }
        case FUSE_WRITE: {
            struct fuse_io_in body;
            uint32_t out[2] = {4, 0};

            require((size_t)bytes == sizeof(*in) + sizeof(body) + 4, "write request size");
            memcpy(&body, in + 1, sizeof(body));
            require(body.fh == 42 && body.size == 4 &&
                        memcmp(request.wire + sizeof(*in) + sizeof(body), "copy", 4) == 0,
                    "write client bytes");
            respond(fd, in, out, sizeof(out));
            break;
        }
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
            break;
        default:
            errno = EPROTO;
            require(0, "unexpected request");
        }
    }
}

/** The control mount reports the empty queue and accepts a lower limit. */
static void check_control(void)
{
    char path[80], buf[16];
    struct stat st;
    int fd;

    require(stat(PLACE, &st) == 0, "device number of FUSE mount");
    snprintf(path, sizeof(path), CONTROL "/%u/waiting", minor(st.st_dev));
    fd = open(path, O_RDONLY);
    require(fd >= 0 && read(fd, buf, sizeof(buf)) == 2 && !memcmp(buf, "0\n", 2),
            "control waiting count");
    close(fd);
    snprintf(path, sizeof(path), CONTROL "/%u/max_background", minor(st.st_dev));
    fd = open(path, O_RDWR);
    require(fd >= 0 && write(fd, "3\n", 2) == 2, "control admission limit");
    close(fd);
}

/** Refuse a different UID even though the daemon's file has read bits. */
static void check_owner(void)
{
    int status;
    pid_t child = fork();

    require(child >= 0, "fork different UID");
    if (child == 0) {
        require(setgid(1000) == 0 && setuid(1000) == 0, "change UID and GID");
        require(open(PLACE "/item", O_RDONLY) == -1 && errno == EACCES, "mount owner gate");
        _exit(0);
    }
    require(waitpid(child, &status, 0) == child && status == 0, "reap different UID");
}

/** Check readiness, descriptor passing, I/O and an abort with a waiter. */
static void exercise(int abort_control)
{
    int fd, file, status, pair[2];
    pid_t child;
    char options[80], buf[4];
    struct pollfd p;

    fd = open("/dev/fuse", O_RDWR | O_NONBLOCK);
    require(fd >= 0, "open transport");
    p.fd = fd;
    p.events = POLLIN;
    require(poll(&p, 1, 0) == 1 && (p.revents & POLLERR), "poll unattached transport");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    require(mount("probe", PLACE, "fuse", 0, options) == 0, "mount and queue INIT");
    require(poll(&p, 1, 0) == 1 && (p.revents & POLLIN), "poll queued INIT");
    require(fcntl(fd, F_SETFL, 0) == 0, "make the daemon descriptor blocking");
    require(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0, "transport handoff socket");
    child = fork();
    require(child >= 0, "fork daemon");
    if (!child) {
        close(pair[0]);
        close(fd);
        fd = pass_descriptor(pair[1], -1, 1);
        close(pair[1]);
        serve(fd, abort_control);
    }
    close(pair[1]);
    pass_descriptor(pair[0], fd, 0);
    close(pair[0]);
    require(close(fd) == 0, "leave transport open in daemon");
    check_control();
    check_owner();
    file = open(PLACE "/item", O_RDWR);
    require(file >= 0, "open test file");
    require(pwrite(file, "copy", 4, 0) == 4, "write daemon data");
    require(read(file, buf, sizeof(buf)) == 4 && memcmp(buf, "fuse", 4) == 0, "read reply data");
    dprintf(1, "fuse: descriptor passing, owner gate and interprocess I/O passed\n");
    require(read(file, buf, sizeof(buf)) == -1 && errno == ECONNABORTED,
            "wake client when the connection ends");
    require(read(file, buf, sizeof(buf)) == -1 && errno == ENOTCONN,
            "refuse a request after the connection ended");
    require(waitpid(child, &status, 0) == child && status == 0, "reap daemon");
    close(file);
    require(umount2(PLACE, MNT_DETACH) == 0, "detach dead filesystem");
}

static volatile sig_atomic_t signals;

/** Count a signal. */
static void on_signal(int number)
{
    (void)number;
    signals++;
}

/** Fork a client that calls statfs, which sends one request on either
 * architecture, and return it once it sleeps in the wait `name`. It takes
 * SIGUSR1 by a handler and exits with the errno of its call, 0 for one that
 * succeeded, or with 255 when it had not one signal by then; SIGTERM kills
 * it. */
static pid_t asker(const char *name)
{
    struct sigaction act = {0};
    struct statfs st;
    int error, status;
    pid_t pid = fork();

    require(pid >= 0, "fork a client");
    if (pid == 0) {
        act.sa_handler = on_signal;
        require(sigaction(SIGUSR1, &act, NULL) == 0, "take a signal");
        error = statfs(PLACE, &st) == 0 ? 0 : errno;
        _exit(signals == 1 ? error : 255);
    }
    while (!sleeps_in(pid, name)) {
        require(waitpid(pid, &status, WNOHANG) == 0, name);
    }
    return pid;
}

/** Send SIGUSR1 to the client `pid`, which sleeps in the wait `name`, and check
 * that it goes on waiting there, now in the state D, which SIGKILL alone
 * ends. */
static void signal_waiter(pid_t pid, const char *name)
{
    char path[32], line[256], *state;
    int fd, status;
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    require(kill(pid, SIGUSR1) == 0, "signal a client that waits");
    do {
        fd = open(path, O_RDONLY);
        n = fd < 0 ? -1 : read(fd, line, sizeof(line) - 1);
        require(n > 0 && close(fd) == 0, "the state of a client");
        line[n > 0 ? n : 0] = '\0';
        state = strrchr(line, ')');
        require(state != NULL, "the state of a client after its name");
        require(waitpid(pid, &status, WNOHANG) == 0, "a signal with a handler ends no wait");
    } while (state[2] != 'D' || !sleeps_in(pid, name));
}

/** Read the next request of `fd`, which must be `opcode`, with its body's first
 * eight bytes in `*body` when that is not NULL. */
static struct fuse_in next(int fd, uint32_t opcode, uint64_t *body)
{
    static union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX];
    } request;
    ssize_t n = read(fd, request.wire, sizeof(request));

    require(n >= (ssize_t)sizeof(request.in) && request.in.opcode == opcode,
            "the next request of a signalled client");
    if (body) {
        require(n == (ssize_t)(sizeof(request.in) + sizeof(*body)), "a body of eight bytes");
        memcpy(body, request.wire + sizeof(request.in), sizeof(*body));
    }
    return request.in;
}

/** Take a client's STATFS and then its INTERRUPT, which names it, and answer
 * with `error`, or with the figures for 0. */
static void answer_signalled(int fd, int error)
{
    struct fuse_in in = next(fd, FUSE_STATFS, NULL);
    struct fuse_statfs_out out = {0};
    struct fuse_out refusal;
    uint64_t named;

    next(fd, FUSE_INTERRUPT, &named);
    require(named == in.unique, "INTERRUPT names the request the daemon has");
    if (error) {
        refusal.len = sizeof(refusal);
        refusal.error = -error;
        refusal.unique = in.unique;
        require(write(fd, &refusal, sizeof(refusal)) == sizeof(refusal), "answer EINTR");
        return;
    }
    out.bsize = 4096;
    out.namelen = 255;
    respond(fd, &in, &out, sizeof(out));
}

/** Check that the client `pid` exits with `code`. */
static void ended(pid_t pid, int code, const char *name)
{
    int status;

    require(waitpid(pid, &status, 0) == pid, "reap a signalled client");
    errno = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
    require(WIFEXITED(status) && WEXITSTATUS(status) == code, name);
}

/** Answer INIT on `fd` as a daemon that takes one request at a time. */
static void negotiate(int fd)
{
    struct fuse_init_out version = {0};
    struct fuse_in in = next(fd, FUSE_INIT, NULL);

    version.major = FUSE_MAJOR;
    version.minor = 19;
    version.max_background = 1;
    version.congestion_threshold = 1;
    version.max_write = 4096;
    respond(fd, &in, &version, 24);
}

/** With this process the daemon, which reads nothing until its clients wait,
 * signal one that waits for INIT, one for room in a queue of one request, and
 * one for an answer: each goes on, the daemon gets the INTERRUPT after the
 * request, and its answer is the call's, EINTR too. A signal that kills takes
 * the request back. */
static void signals_exercise(void)
{
    struct pollfd p;
    char options[80];
    int status, fd = open("/dev/fuse", O_RDWR);
    pid_t first, second;

    require(fd >= 0, "device for the signalled clients");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    require(mount("signals", PLACE, "fuse", 0, options) == 0, "the signalled clients' mount");
    first = asker("fuse_wait_init");
    signal_waiter(first, "fuse_wait_init");
    negotiate(fd);
    while (!sleeps_in(first, "request_wait_answer")) {
        require(waitpid(first, &status, WNOHANG) == 0, "a signal before INIT ends no call");
    }
    second = asker("fuse_wait_room");
    signal_waiter(second, "fuse_wait_room");
    answer_signalled(fd, 0);
    ended(first, 0, "a call signalled before its request was read succeeds");
    answer_signalled(fd, EINTR);
    ended(second, EINTR, "the daemon's EINTR is the call's");

    first = asker("request_wait_answer");
    signal_waiter(first, "request_wait_answer");
    answer_signalled(fd, 0);
    ended(first, 0, "a call signalled while it waits for its answer succeeds");

    first = asker("request_wait_answer");
    require(kill(first, SIGTERM) == 0 && waitpid(first, &status, 0) == first &&
                WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM,
            "a signal that kills ends the wait");
    p.fd = fd;
    p.events = POLLIN;
    require(poll(&p, 1, 0) == 0, "the killed client's request is taken back");
    require(close(fd) == 0 && umount2(PLACE, MNT_DETACH) == 0, "end the signalled clients' mount");
    dprintf(1, "fuse: signals to clients that wait passed\n");
}

/** Serve the root alone, write a byte to `told` for each look-up, which gets no
 * answer, and exit when the connection has ended. */
static void serve_silent(int fd, int told)
{
    union {
        struct fuse_in in;
        char wire[FUSE_MESSAGE_MAX];
    } request;
    struct fuse_attr_out out = {0};

    negotiate(fd);
    while (read(fd, request.wire, sizeof(request)) > 0) {
        if (request.in.opcode == FUSE_GETATTR) {
            attrs(&out.attr, request.in.nodeid);
            respond(fd, &request.in, &out, sizeof(out));
        } else if (request.in.opcode == FUSE_LOOKUP) {
            require(write(told, "L", 1) == 1, "tell of a look-up");
        }
    }
    require(errno == ENODEV, "the silent daemon saw the end");
    _exit(0);
}

/** End the look-up of an open by a forced unmount of a bind of the mount, once
 * the mount itself has left the open's path, which then leads to a file of the
 * same name below it: the open is ECONNABORTED and does not walk again to that
 * file. */
static void aborted_exercise(void)
{
    char options[80], byte;
    int below, told[2], fd = open("/dev/fuse", O_RDWR);
    pid_t server, opener;

    below = open(PLACE "/late", O_WRONLY | O_CREAT, 0644);
    require(fd >= 0 && below >= 0 && close(below) == 0, "a file below the mount");
    require(pipe(told) == 0 && mkdir(ASIDE, 0755) == 0, "a pipe and a place for a bind");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    require(mount("aborted", PLACE, "fuse", 0, options) == 0, "the aborted open's mount");
    server = fork();
    require(server >= 0, "fork a silent daemon");
    if (server == 0) {
        serve_silent(fd, told[1]);
    }
    require(close(fd) == 0 && mount(PLACE, ASIDE, NULL, MS_BIND, NULL) == 0, "bind the mount");
    opener = fork();
    require(opener >= 0, "fork an opener");
    if (opener == 0) {
        _exit(open(PLACE "/late", O_RDONLY) < 0 ? errno : 0);
    }
    require(read(told[0], &byte, 1) == 1, "the opener's look-up");
    require(umount2(PLACE, MNT_DETACH) == 0, "take the mount from the opener's path");
    require(umount2(ASIDE, MNT_FORCE) == 0 || errno == EBUSY, "a forced unmount of the bind");
    ended(opener, ECONNABORTED, "an open whose look-up a forced unmount ends");
    ended(server, 0, "the silent daemon ends");
    require(umount(ASIDE) == 0 || errno == EINVAL, "unmount the bind");
    require(close(told[0]) == 0 && close(told[1]) == 0 && unlink(PLACE "/late") == 0 &&
                rmdir(ASIDE) == 0,
            "end the aborted open's mount");
    dprintf(1, "fuse: an open whose look-up a forced unmount ends passed\n");
}

/** Boot the test as init and power off when both teardown paths and both
 * policies of an ordinary user's mount pass. */
int main(void)
{
    require(mkdir(PLACE, 0755) == 0, "mount point");
    require(mkdir(CONTROL, 0755) == 0 && mount("fusectl", CONTROL, "fusectl", 0, NULL) == 0,
            "mount fusectl");
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    exercise(0);
    exercise(1);
    signals_exercise();
    aborted_exercise();
    blk_exercise();
    blk_outlast();
    user_exercise(1);
    user_exercise(0);
    writers_exercise();
    require(umount(CONTROL) == 0, "unmount control");
    dprintf(1, "FUSE OK\n");
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}
