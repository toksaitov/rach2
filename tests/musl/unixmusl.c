/**
 * unixmusl: check AF_UNIX sockets as GNU libc and its programs use them.
 *
 * A stream pair carries bytes both ways, ends with the end of input when one
 * end closes, and gives EPIPE to a write after that; shutdown(SHUT_WR) ends the
 * peer's input only. A datagram pair and a sequenced-packet pair keep the
 * boundaries of messages, and a datagram too long for the buffer is cut with
 * MSG_TRUNC. A descriptor sent with SCM_RIGHTS reaches a child that has closed
 * its own ends of the pipe, and the child writes through it; a descriptor or
 * credentials received into a control buffer of the message's length alone,
 * without the padding to the next alignment, come with a control length no
 * longer than that. A child that becomes user and group 1000 reads the pair's
 * creator from SO_PEERCRED, and the byte it writes reaches the creator's end,
 * which has SO_PASSCRED, with the child's pid, uid and gid; an unprivileged
 * thread that is not the leader may give its process's id in SCM_CREDENTIALS. A
 * listener bound to a path makes a socket file, accepts a connection queued
 * before the accept, and both ends report the names; a second bind of the path
 * fails with EADDRINUSE, and a connect to the file after the listener is gone
 * fails with ECONNREFUSED. An abstract name works without a file. A datagram
 * sent to a name arrives with the sender's name. A nonblocking receive on an
 * empty socket fails with EAGAIN, and poll reports the socket readable once a
 * byte arrives. An accept given an address and no length pointer fails with
 * EFAULT. A listener shut down for reading gives up the connection queued
 * before, then fails an accept with EINVAL and a connect with ECONNREFUSED. A
 * connect waiting for room in a full queue finishes when listen makes the
 * backlog larger. A connect to a datagram socket connected to another fails
 * with EPERM; a datagram socket that connects elsewhere or disconnects drops
 * its queued messages, and the peer it left gets ECONNRESET. A chain of a
 * thousand datagram pairs, each queued in the pair before, closes from its
 * head. A datagram send waiting for room fails with EPIPE when the receiver
 * shuts down reading. A datagram queue whose messages each carry 253
 * descriptors fills with EAGAIN at fewer than 64 messages, since each is
 * charged its descriptors as well as its byte. A stream whose peer's queue is
 * full polls writable once it is shut down for writing, and the write then
 * fails with EPIPE. A write to a stream closed with bytes unread fails with
 * EPIPE and leaves ECONNRESET for SO_ERROR. A recvfrom given an address and
 * no length pointer fails with EFAULT and leaves the message for the next
 * receive. A descriptor of a KRFFS file in /tmp, sent before a write moves the
 * file and received after the sender's close and the unlink, has the file's
 * size and reads its bytes.
 * A receive under SO_RCVTIMEO that a signal to the process wakes ends with
 * EINTR or EAGAIN, whichever thread takes the signal, and with EAGAIN at its
 * deadline when it went back to sleep; a MSG_WAITALL receive under it ends at
 * its limit with part of its bytes when they come slowly. SO_PEERCRED of a
 * socket with no peer gives pid 0 and ids -1 inside a user namespace with no
 * maps.
 *
 * It prints "UNIXMUSL OK" and exits 0 on success, or prints "UNIXMUSL FAIL
 * (detail: errno N)" and exits 1 at the first failure. Ids 1000 and 65534 are
 * the NEW of each when a native run gives `ids=OLD:NEW,...`
 * (tests/native/Readme.md), since 65534 is the machine's `nobody`.
 *
 * It writes etude's report records (probe_report.h) for the case ETUDE_CASE
 * names, an assertion for each check, as `assertion_id` lists them; a failed
 * check fails its assertion and leaves those after it not run.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

extern char **environ;

#define SOCK_PATH  "/tmp/unixmusl.sock"
#define DGRAM_PATH "/tmp/unixmusl.dg"
#define FROM_PATH  "/tmp/unixmusl.from"

/* The unprivileged user and group of the credential rows, 1000 and 65534,
 * or their native NEW. */
#define USER_ID   ((unsigned)probe_id(1000))
#define NOBODY_ID ((unsigned)probe_id(65534))

/* The assertions, a check each, in the order the program makes them. */
static const char *const assertion_id[] = {"stream-pair",
                                           "stream-one-way",
                                           "stream-other-way",
                                           "stream-eof",
                                           "stream-epipe",
                                           "stream-shutdown",
                                           "stream-shut-eof",
                                           "stream-shut-other-way",
                                           "dgram-pair",
                                           "dgram-send",
                                           "dgram-boundary",
                                           "dgram-send-long",
                                           "dgram-msg-trunc",
                                           "seqpacket-pair",
                                           "seqpacket-boundary",
                                           "seqpacket-eof",
                                           "rights-setup",
                                           "rights-send",
                                           "rights-child-write",
                                           "rights-child-exit",
                                           "creds-pair",
                                           "creds-child-ids",
                                           "creds-peercred",
                                           "creds-child-byte",
                                           "creds-scm",
                                           "creds-values",
                                           "thread-creds",
                                           "path-listen",
                                           "path-socket-file",
                                           "path-eaddrinuse",
                                           "path-connect",
                                           "path-accept",
                                           "path-sockname",
                                           "path-peername",
                                           "path-data",
                                           "path-econnrefused",
                                           "abstract-connect",
                                           "abstract-data",
                                           "abstract-gone",
                                           "accept-listener",
                                           "accept-efault",
                                           "shut-rd-listener",
                                           "shut-rd-queued",
                                           "shut-rd-einval",
                                           "shut-rd-econnrefused",
                                           "backlog-zero",
                                           "backlog-asleep",
                                           "backlog-grows",
                                           "peer-pair",
                                           "peer-eperm",
                                           "peer-reconnect",
                                           "peer-reconnect-drops",
                                           "peer-econnreset",
                                           "peer-disconnect",
                                           "peer-disconnect-drops",
                                           "full-pair",
                                           "full-eagain",
                                           "full-asleep",
                                           "full-epipe",
                                           "fds-eagain",
                                           "fds-charged",
                                           "chain-build",
                                           "chain-closed",
                                           "names-bind",
                                           "names-sendto",
                                           "names-recvfrom",
                                           "nonblock-pair",
                                           "nonblock-eagain",
                                           "poll-empty",
                                           "poll-readable",
                                           "fill-pair",
                                           "fill-eagain",
                                           "fill-not-writable",
                                           "shut-wr-writable",
                                           "shut-wr-epipe",
                                           "unread-epipe",
                                           "unread-so-error",
                                           "unread-packet",
                                           "recvfrom-pair",
                                           "recvfrom-efault",
                                           "recvfrom-kept",
                                           "flight-setup",
                                           "flight-send",
                                           "flight-move-write",
                                           "flight-close-unlink",
                                           "flight-refill",
                                           "flight-recv",
                                           "flight-size",
                                           "flight-bytes",
                                           "short-rights-setup",
                                           "short-rights-length",
                                           "short-creds-setup",
                                           "short-creds-length",
                                           "timeo-setup",
                                           "timeo-sibling",
                                           "timeo-eagain",
                                           "waitall-setup",
                                           "waitall-partial",
                                           "nopeer-userns",
                                           "nopeer-ids"};

#define ASSERTIONS (sizeof(assertion_id) / sizeof(assertion_id[0]))

/* The index in `assertion_id` of the next assertion to report. */
static unsigned int assertion_at;

/** Report that the next assertion held. */
static void row_held(void)
{
    report_pass(assertion_id[assertion_at++]);
}

/**
 * Report as held the rows of a child's steps before the step `code` it
 * failed, where step `first` is the first of `rows` steps that are rows; any
 * other failure fails the first row, so none is held.
 */
static void held_before(int code, int first, int rows)
{
    int i;

    for (i = first; code >= first && code < first + rows && i < code; i++) {
        row_held();
    }
}

/** Report that the next assertion failed for `why`, that those after it
 * were not run, and the report's end. */
static void row_stop(const char *why)
{
    report_fail(assertion_id[assertion_at++], why);
    while (assertion_at < ASSERTIONS) {
        report_notrun(assertion_id[assertion_at++], "an earlier check failed");
    }
    report_end();
}

/** Report one failed check with errno, end the report at the assertion that
 * `what` fails, and return 1, the failure status. */
static int fail(const char *what)
{
    printf("UNIXMUSL FAIL (%s: errno %d)\n", what, errno);
    row_stop(what);
    return 1;
}

/** Fill `*a` with the address of the file `path`, and return its length. */
static socklen_t path_addr(struct sockaddr_un *a, const char *path)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    strcpy(a->sun_path, path);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
}

/**
 * Send the descriptor `fd` over `s` with one byte of data. Returns 0, or -1.
 */
static int send_fd(int s, int fd)
{
    union {
        struct cmsghdr h;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;
    char byte = 'F';

    memset(&msg, 0, sizeof(msg));
    memset(&ctl, 0, sizeof(ctl));
    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return sendmsg(s, &msg, 0) == 1 ? 0 : -1;
}

/**
 * Receive one byte and a descriptor sent with SCM_RIGHTS over `s`. Returns
 * the new descriptor, or -1.
 */
static int recv_fd(int s)
{
    union {
        struct cmsghdr h;
        char buf[CMSG_SPACE(sizeof(int))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;
    char byte;
    int fd;

    memset(&msg, 0, sizeof(msg));
    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    if (recvmsg(s, &msg, 0) != 1) {
        return -1;
    }
    c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
        return -1;
    }
    memcpy(&fd, CMSG_DATA(c), sizeof(int));
    return fd;
}

/**
 * Check a stream pair: bytes both ways, the end of input and EPIPE after one
 * end closes, and shutdown(SHUT_WR). Returns 0, or 1 after the failure is
 * printed.
 */
static int stream_pair(void)
{
    int sv[2];
    char buf[16];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return fail("socketpair stream");
    }
    row_held();
    if (write(sv[0], "hello", 5) != 5 || read(sv[1], buf, sizeof(buf)) != 5 ||
        memcmp(buf, "hello", 5) != 0) {
        return fail("stream one way");
    }
    row_held();
    if (write(sv[1], "back", 4) != 4 || read(sv[0], buf, sizeof(buf)) != 4 ||
        memcmp(buf, "back", 4) != 0) {
        return fail("stream the other way");
    }
    row_held();
    close(sv[1]);
    if (read(sv[0], buf, sizeof(buf)) != 0) {
        return fail("no end of input after the peer closed");
    }
    row_held();
    if (write(sv[0], "x", 1) != -1 || errno != EPIPE) {
        return fail("a write after the peer closed was not EPIPE");
    }
    row_held();
    close(sv[0]);

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || shutdown(sv[0], SHUT_WR) != 0) {
        return fail("shutdown");
    }
    row_held();
    if (read(sv[1], buf, sizeof(buf)) != 0) {
        return fail("no end of input after SHUT_WR");
    }
    row_held();
    if (write(sv[1], "r", 1) != 1 || read(sv[0], buf, sizeof(buf)) != 1) {
        return fail("the other direction after SHUT_WR");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check that a datagram pair and a sequenced-packet pair keep the boundaries
 * of messages, and that a datagram too long for the buffer is cut with
 * MSG_TRUNC. Returns 0, or 1 after the failure is printed.
 */
static int message_pairs(void)
{
    struct msghdr msg;
    struct iovec iov;
    char buf[16];
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        return fail("socketpair dgram");
    }
    row_held();
    if (send(sv[0], "one", 3, 0) != 3 || send(sv[0], "second", 6, 0) != 6) {
        return fail("dgram send");
    }
    row_held();
    if (recv(sv[1], buf, 2, 0) != 2 || recv(sv[1], buf, sizeof(buf), 0) != 6 ||
        memcmp(buf, "second", 6) != 0) {
        return fail("a datagram's boundary");
    }
    row_held();
    if (send(sv[0], "abcdef", 6, 0) != 6) {
        return fail("dgram send 2");
    }
    row_held();
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = buf;
    iov.iov_len = 3;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (recvmsg(sv[1], &msg, 0) != 3 || !(msg.msg_flags & MSG_TRUNC)) {
        return fail("MSG_TRUNC");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);

    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
        return fail("socketpair seqpacket");
    }
    row_held();
    if (send(sv[0], "ab", 2, 0) != 2 || send(sv[0], "cde", 3, 0) != 3 ||
        recv(sv[1], buf, sizeof(buf), 0) != 2 || recv(sv[1], buf, sizeof(buf), 0) != 3) {
        return fail("a packet's boundary");
    }
    row_held();
    close(sv[0]);
    if (recv(sv[1], buf, sizeof(buf), 0) != 0) {
        return fail("no end of input on a packet socket");
    }
    row_held();
    close(sv[1]);
    return 0;
}

/**
 * In a child of the pair's creator, whose effective ids are `uid` and `gid`:
 * become user and group 1000, read the creator's credentials from `mine`
 * with SO_PEERCRED, which a pair saves when it is made, and write a byte for
 * the creator to read with the child's own. Returns 0, or the number of the
 * step that failed.
 */
static int peer_child(int mine, pid_t creator, uid_t uid, gid_t gid)
{
    struct ucred cr;
    socklen_t len = sizeof(cr);

    if (setresgid(USER_ID, USER_ID, USER_ID) != 0 || setresuid(USER_ID, USER_ID, USER_ID) != 0) {
        return 2;
    }
    if (getsockopt(mine, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 || len != sizeof(cr) ||
        cr.pid != creator || cr.uid != uid || cr.gid != gid) {
        return 3;
    }
    return write(mine, "c", 1) == 1 ? 0 : 4;
}

/**
 * Check the credentials a pair carries, between its creator and a child of
 * other ids: the child's SO_PEERCRED reports the creator, and the byte the
 * child writes reaches the creator's end, which has SO_PASSCRED, with the
 * child's pid, uid and gid in SCM_CREDENTIALS. Returns 0, or 1 after the
 * failure is printed.
 */
static int creds(void)
{
    struct ucred cr;
    union {
        struct cmsghdr h;
        char buf[CMSG_SPACE(sizeof(struct ucred))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;
    pid_t creator = getpid();
    pid_t pid;
    int sv[2], n, status = 0;
    int on = 1;
    char buf[8];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
        setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0) {
        return fail("the pair for credentials");
    }
    row_held();
    pid = fork();
    if (pid == 0) {
        close(sv[0]);
        _exit(peer_child(sv[1], creator, geteuid(), getegid()));
    }
    close(sv[1]);
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = buf;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    n = pid < 0 ? -1 : (int)recvmsg(sv[0], &msg, 0);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        held_before(pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 0, 2, 3);
        return fail(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 3
                        ? "the child's SO_PEERCRED did not report the pair's creator"
                        : "the child of other ids");
    }
    row_held();
    row_held();
    row_held();
    c = CMSG_FIRSTHDR(&msg);
    if (n != 1 || !c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_CREDENTIALS) {
        return fail("no SCM_CREDENTIALS with the child's byte");
    }
    row_held();
    memcpy(&cr, CMSG_DATA(c), sizeof(cr));
    if (cr.pid != pid || cr.uid != USER_ID || cr.gid != USER_ID) {
        return fail("the SCM_CREDENTIALS values are not the sender's");
    }
    row_held();
    close(sv[0]);
    return 0;
}

/**
 * Check that a descriptor sent with SCM_RIGHTS reaches a child that has closed
 * its own ends of the pipe, and that the child writes through it; then the
 * credentials of `creds`. Returns 0, or 1 after the failure is printed.
 */
static int rights_and_creds(void)
{
    int sv[2], p[2];
    char buf[8];
    int status;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || pipe(p) != 0) {
        return fail("setup for SCM_RIGHTS");
    }
    row_held();
    pid = fork();
    if (pid == 0) {
        int fd;

        close(sv[0]);
        close(p[0]);
        close(p[1]);
        fd = recv_fd(sv[1]);
        _exit(fd >= 0 && write(fd, "via", 3) == 3 ? 0 : 1);
    }
    close(sv[1]);
    if (send_fd(sv[0], p[1]) != 0) {
        return fail("sendmsg SCM_RIGHTS");
    }
    row_held();
    close(p[1]);
    if (read(p[0], buf, sizeof(buf)) != 3 || memcmp(buf, "via", 3) != 0) {
        return fail("the child did not write through the descriptor it received");
    }
    row_held();
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return fail("the receiving child");
    }
    row_held();
    close(p[0]);
    close(sv[0]);
    return creds();
}

/**
 * Run as a thread that is not the leader: send one byte over the socket at
 * `*arg` with SCM_CREDENTIALS that have the process's id. Returns null when
 * the send succeeded, or the errno of its failure.
 */
static void *send_creds(void *arg)
{
    union {
        struct cmsghdr h;
        char buf[CMSG_SPACE(sizeof(struct ucred))];
    } ctl;
    struct ucred cr;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;
    char byte = 'c';

    cr.pid = getpid();
    cr.uid = getuid();
    cr.gid = getgid();
    memset(&msg, 0, sizeof(msg));
    memset(&ctl, 0, sizeof(ctl));
    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_CREDENTIALS;
    c->cmsg_len = CMSG_LEN(sizeof(cr));
    memcpy(CMSG_DATA(c), &cr, sizeof(cr));
    return (void *)(long)(sendmsg(*(int *)arg, &msg, 0) == 1 ? 0 : errno);
}

/**
 * Check that an unprivileged thread other than the leader may give its
 * process's id, getpid's, in SCM_CREDENTIALS. Returns 0, or 1 after the failure
 * is printed.
 */
static int thread_creds(void)
{
    pid_t pid = fork();
    int status;

    if (pid == 0) {
        pthread_t t;
        void *res = &res;
        int sv[2];

        if (getuid() == 0 && (setgid(NOBODY_ID) != 0 || setuid(NOBODY_ID) != 0)) {
            _exit(2);
        }
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 ||
            pthread_create(&t, NULL, send_creds, &sv[0]) != 0 || pthread_join(t, &res) != 0) {
            _exit(3);
        }
        _exit(res == NULL ? 0 : 1);
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return fail("a thread's SCM_CREDENTIALS naming its process was refused");
    }
    row_held();
    return 0;
}

/**
 * Check a listener bound to a path and one bound to an abstract name: the
 * socket file, the names both ends report, EADDRINUSE for a second bind, and
 * ECONNREFUSED once the listener is gone. Returns 0, or 1 after the failure is
 * printed.
 */
static int named(void)
{
    struct sockaddr_un a, got;
    socklen_t alen, glen;
    struct stat st;
    char buf[8];
    int l, c, s, extra;

    unlink(SOCK_PATH);
    alen = path_addr(&a, SOCK_PATH);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&a, alen) != 0 || listen(l, 4) != 0) {
        return fail("bind and listen on a path");
    }
    row_held();
    if (stat(SOCK_PATH, &st) != 0 || !S_ISSOCK(st.st_mode)) {
        return fail("bind made no socket file");
    }
    row_held();
    extra = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(extra, (struct sockaddr *)&a, alen) != -1 || errno != EADDRINUSE) {
        return fail("a second bind of the path was not EADDRINUSE");
    }
    row_held();
    close(extra);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (struct sockaddr *)&a, alen) != 0) {
        return fail("connect to the path");
    }
    row_held();
    glen = sizeof(got);
    s = accept(l, (struct sockaddr *)&got, &glen);
    if (s < 0 || glen != offsetof(struct sockaddr_un, sun_path)) {
        return fail("accept, or the unnamed client's address");
    }
    row_held();
    glen = sizeof(got);
    if (getsockname(s, (struct sockaddr *)&got, &glen) != 0 ||
        strcmp(got.sun_path, SOCK_PATH) != 0) {
        return fail("getsockname of the accepted socket");
    }
    row_held();
    glen = sizeof(got);
    if (getpeername(c, (struct sockaddr *)&got, &glen) != 0 ||
        strcmp(got.sun_path, SOCK_PATH) != 0) {
        return fail("getpeername of the client");
    }
    row_held();
    if (write(c, "ping", 4) != 4 || read(s, buf, sizeof(buf)) != 4) {
        return fail("data over the named connection");
    }
    row_held();
    close(s);
    close(c);
    close(l);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *)&a, alen) != -1 || errno != ECONNREFUSED) {
        return fail("a connect to a socket file with no listener was not ECONNREFUSED");
    }
    row_held();
    close(c);
    unlink(SOCK_PATH);

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path + 1, "unixmusl", 8);
    alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 9);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(l, (struct sockaddr *)&a, alen) != 0 || listen(l, 1) != 0 ||
        connect(c, (struct sockaddr *)&a, alen) != 0) {
        return fail("an abstract name");
    }
    row_held();
    s = accept(l, NULL, NULL);
    if (s < 0 || write(c, "a", 1) != 1 || read(s, buf, 1) != 1) {
        return fail("data over the abstract connection");
    }
    row_held();
    close(s);
    close(c);
    close(l);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *)&a, alen) != -1 || errno != ECONNREFUSED) {
        return fail("an abstract name outlived its socket");
    }
    row_held();
    close(c);
    return 0;
}

/** Fill `*a` with the address of the abstract name `name`; return its size. */
static socklen_t abstract_addr(struct sockaddr_un *a, const char *name)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    memcpy(a->sun_path + 1, name, strlen(name));
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
}

/**
 * Make a listener on the abstract name `name` into `*l`, and a client
 * connected to it into `*c`. Returns 0, or -1.
 */
static int abstract_pair(const char *name, int *l, int *c)
{
    struct sockaddr_un a;
    socklen_t alen = abstract_addr(&a, name);

    *l = socket(AF_UNIX, SOCK_STREAM, 0);
    *c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (*l < 0 || *c < 0 || bind(*l, (struct sockaddr *)&a, alen) != 0 || listen(*l, 4) != 0 ||
        connect(*c, (struct sockaddr *)&a, alen) != 0) {
        return -1;
    }
    return 0;
}

/**
 * Check an accept given an address and no length, and a listener shut down
 * for reading. Returns 0, or 1 after the failure is printed.
 */
static int listening(void)
{
    struct sockaddr_un got;
    socklen_t glen;
    int l, c, s, late;

    if (abstract_pair("unixmusl.acc", &l, &c) != 0) {
        return fail("a listener for accept");
    }
    row_held();
    if (accept(l, (struct sockaddr *)&got, NULL) != -1 || errno != EFAULT) {
        return fail("an accept with an address and no length was not EFAULT");
    }
    row_held();
    close(c);
    close(l);

    if (abstract_pair("unixmusl.shut", &l, &c) != 0 || shutdown(l, SHUT_RD) != 0) {
        return fail("a listener shut down for reading");
    }
    row_held();
    s = accept(l, NULL, NULL);
    if (s < 0) {
        return fail("the connection queued before SHUT_RD was not accepted");
    }
    row_held();
    if (accept(l, NULL, NULL) != -1 || errno != EINVAL) {
        return fail("an accept with none queued after SHUT_RD was not EINVAL");
    }
    row_held();
    glen = abstract_addr(&got, "unixmusl.shut");
    late = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(late, (struct sockaddr *)&got, glen) != -1 || errno != ECONNREFUSED) {
        return fail("a connect to a listener shut down for reading was not ECONNREFUSED");
    }
    row_held();
    close(late);
    close(s);
    close(c);
    close(l);
    return 0;
}

/** The state letter of the stat file `path`, or 0 when there is none. */
static int stat_state(const char *path)
{
    char line[256], *state;
    int fd, n;

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    n = (int)read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    line[n] = '\0';
    state = strrchr(line, ')');
    return state && state[1] == ' ' ? state[2] : 0;
}

/** The state letter /proc/<pid>/stat gives process `pid`, or 0 when it has
 * no stat file. */
static int proc_state(pid_t pid)
{
    char path[64];

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    return stat_state(path);
}

/**
 * Wait for process `pid` to be asleep, state S in /proc/<pid>/stat, looking
 * every 10 ms. Returns 1 once it is, and 0 when it ends first, as a zombie or
 * gone from /proc.
 */
static int seen_asleep(pid_t pid)
{
    int state;

    for (;;) {
        state = proc_state(pid);
        if (state == 'S') {
            return 1;
        }
        if (state == 0 || state == 'Z') {
            return 0;
        }
        /* interval: a process's state is looked at again every 10 ms */
        usleep(10000);
    }
}

/**
 * Wait for the child `pid` without sleeping, and store its status in
 * `*status`. A process that runs keeps the kernel from idling, and an idle
 * kernel looks at a sleeping wait again at every interrupt, which would let
 * the child's connect finish without its wake. Returns the child's id, or -1
 * when the wait fails.
 */
static pid_t reap_running(pid_t pid, int *status)
{
    pid_t got;

    do {
        got = waitpid(pid, status, WNOHANG);
    } while (got == 0);
    return got;
}

/**
 * Check that a connect waiting for room in a listener's queue finishes when
 * listen makes the backlog larger. The connect has no timeout, and listen
 * runs once it is seen asleep; a wake the kernel misses leaves the connect
 * asleep, and the case's watchdog ends it. Returns 0, or 1 after the failure
 * is printed.
 */
static int backlog_growth(void)
{
    struct sockaddr_un a;
    socklen_t alen = abstract_addr(&a, "unixmusl.backlog");
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    int status = 0;
    pid_t pid;

    if (bind(l, (struct sockaddr *)&a, alen) != 0 || listen(l, 0) != 0 ||
        connect(c, (struct sockaddr *)&a, alen) != 0) {
        return fail("a listener with a backlog of 0");
    }
    row_held();
    pid = fork();
    if (pid == 0) {
        int w = socket(AF_UNIX, SOCK_STREAM, 0);

        _exit(connect(w, (struct sockaddr *)&a, alen) == 0 ? 0 : 1);
    }
    if (pid < 0 || !seen_asleep(pid)) {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
        return fail("the connect waiting for room was never seen asleep");
    }
    row_held();
    if (listen(l, 10) != 0 || reap_running(pid, &status) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        return fail("a larger backlog did not let a waiting connect finish");
    }
    row_held();
    close(c);
    close(l);
    return 0;
}

/**
 * Check a connect to a datagram socket connected to another, which fails
 * with EPERM, and a datagram socket that connects elsewhere or disconnects,
 * which drops its queued messages and leaves its old peer ECONNRESET.
 * Returns 0, or 1 after the failure is printed.
 */
static int datagram_peers(void)
{
    struct sockaddr_un a;
    socklen_t alen = abstract_addr(&a, "unixmusl.pair");
    char buf[8];
    int sv[2];
    int other;

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 ||
        bind(sv[0], (struct sockaddr *)&a, alen) != 0) {
        return fail("a named datagram pair");
    }
    row_held();
    other = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (connect(other, (struct sockaddr *)&a, alen) != -1 || errno != EPERM) {
        return fail("a connect to a datagram socket connected elsewhere was not EPERM");
    }
    row_held();
    alen = abstract_addr(&a, "unixmusl.other");
    if (bind(other, (struct sockaddr *)&a, alen) != 0 || send(sv[0], "old", 3, 0) != 3 ||
        connect(sv[1], (struct sockaddr *)&a, alen) != 0) {
        return fail("a datagram socket connected to another peer");
    }
    row_held();
    if (recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) != -1 || errno != EAGAIN) {
        return fail("a reconnected datagram socket kept its old peer's message");
    }
    row_held();
    if (recv(sv[0], buf, sizeof(buf), MSG_DONTWAIT) != -1 || errno != ECONNRESET) {
        return fail("the peer left with a message lost was not ECONNRESET");
    }
    row_held();
    close(other);
    close(sv[0]);
    close(sv[1]);

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNSPEC;
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 || send(sv[0], "old", 3, 0) != 3 ||
        connect(sv[1], (struct sockaddr *)&a, sizeof(a.sun_family)) != 0) {
        return fail("a datagram socket disconnected with AF_UNSPEC");
    }
    row_held();
    if (recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) != -1 || errno != EAGAIN) {
        return fail("a disconnected datagram socket kept its old peer's message");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check that a datagram queue holds at least 512 messages, as on a Linux
 * system under systemd, and that a send waiting for room in a full one
 * fails with EPIPE when the receiver shuts down reading. The send has no
 * timeout, and the shutdown comes once it is seen asleep; a wake the kernel
 * misses leaves the send asleep, and the case's watchdog ends it. Returns 0,
 * or 1 after the failure is printed.
 */
static int full_receiver_shut(void)
{
    int sv[2];
    int status = 0;
    int queued = 0;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        return fail("a datagram pair to fill");
    }
    row_held();
    while (send(sv[0], "f", 1, MSG_DONTWAIT) == 1) {
        queued++;
    }
    if (errno != EAGAIN) {
        return fail("a full datagram queue was not EAGAIN");
    }
    if (queued < 512) {
        return fail("a datagram queue held fewer messages than a Linux system's 512");
    }
    row_held();
    pid = fork();
    if (pid == 0) {
        _exit(send(sv[0], "w", 1, 0) == -1 && errno == EPIPE ? 0 : 1);
    }
    if (pid < 0 || !seen_asleep(pid)) {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
        return fail("the send waiting for room was never seen asleep");
    }
    row_held();
    if (shutdown(sv[1], SHUT_RD) != 0 || reap_running(pid, &status) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        return fail("a send waiting on a receiver shut down for reading was not EPIPE");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check that a datagram queue charges a message its descriptors: messages of
 * one byte, each with 253 copies of a pipe's end, Linux's SCM_MAX_FD, fill
 * the queue with EAGAIN at fewer than 64, where a count of messages alone
 * would take 512 of them and some 130000 descriptors. Returns 0, or 1 after
 * the failure is printed.
 */
static int full_with_fds(void)
{
    enum { FDS = 253 };
    union {
        struct cmsghdr h;
        char buf[CMSG_SPACE(FDS * sizeof(int))];
    } ctl;
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *c;
    int sv[2], p[2], fds[FDS];
    int i, queued = 0;
    char byte = 'D';

    if (pipe(p) != 0 || socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        return fail("a datagram pair and a pipe to fill it with");
    }
    for (i = 0; i < FDS; i++) {
        fds[i] = p[0];
    }
    memset(&msg, 0, sizeof(msg));
    memset(&ctl, 0, sizeof(ctl));
    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(c), fds, sizeof(fds));
    while (queued < 1024 && sendmsg(sv[0], &msg, MSG_DONTWAIT) == 1) {
        queued++;
    }
    if (queued == 1024 || errno != EAGAIN) {
        return fail("a datagram queue of messages with descriptors was not EAGAIN when full");
    }
    row_held();
    if (queued == 0 || queued >= 64) {
        printf("unixmusl: %d messages of %d descriptors were queued\n", queued, FDS);
        return fail("a datagram queue did not charge its messages' descriptors");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    close(p[0]);
    close(p[1]);
    return 0;
}

/**
 * Check that a chain of a thousand datagram pairs, each pair's two sockets
 * queued in the pair before and closed in the caller, closes from its head;
 * a kernel that nested a close for each pair would run off its stack.
 * Returns 0, or 1 after the failure is printed.
 */
static int chain_close(void)
{
    int next[2] = {-1, -1};
    int sv[2];
    int i;

    for (i = 0; i < 1000; i++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
            return fail("a pair for the chain");
        }
        if (next[0] >= 0) {
            if (send_fd(sv[0], next[0]) != 0 || send_fd(sv[0], next[1]) != 0) {
                return fail("a pair sent down the chain");
            }
            close(next[0]);
            close(next[1]);
        }
        next[0] = sv[0];
        next[1] = sv[1];
    }
    row_held();
    close(next[0]);
    close(next[1]);
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
        return fail("a pair after the chain closed");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check that a datagram sent to a name arrives with the sender's name.
 * Returns 0, or 1 after the failure is printed.
 */
static int datagram_names(void)
{
    struct sockaddr_un to, from, got;
    socklen_t tolen, fromlen, glen;
    char buf[8];
    int r, s;

    unlink(DGRAM_PATH);
    unlink(FROM_PATH);
    tolen = path_addr(&to, DGRAM_PATH);
    fromlen = path_addr(&from, FROM_PATH);
    r = socket(AF_UNIX, SOCK_DGRAM, 0);
    s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (bind(r, (struct sockaddr *)&to, tolen) != 0 ||
        bind(s, (struct sockaddr *)&from, fromlen) != 0) {
        return fail("bind the datagram sockets");
    }
    row_held();
    if (sendto(s, "dg", 2, 0, (struct sockaddr *)&to, tolen) != 2) {
        return fail("sendto a name");
    }
    row_held();
    glen = sizeof(got);
    if (recvfrom(r, buf, sizeof(buf), 0, (struct sockaddr *)&got, &glen) != 2 ||
        strcmp(got.sun_path, FROM_PATH) != 0) {
        return fail("recvfrom did not report the sender's name");
    }
    row_held();
    close(r);
    close(s);
    unlink(DGRAM_PATH);
    unlink(FROM_PATH);
    return 0;
}

/**
 * Check that a nonblocking receive on an empty socket fails with EAGAIN, and
 * that poll reports the socket readable once a byte arrives. Returns 0, or 1
 * after the failure is printed.
 */
static int waiting(void)
{
    struct pollfd pfd;
    char buf[4];
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) != 0) {
        return fail("socketpair with SOCK_NONBLOCK");
    }
    row_held();
    if (recv(sv[0], buf, 1, 0) != -1 || errno != EAGAIN) {
        return fail("a nonblocking receive on an empty socket was not EAGAIN");
    }
    row_held();
    pfd.fd = sv[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) != 0) {
        return fail("an empty socket polled readable");
    }
    row_held();
    if (write(sv[1], "p", 1) != 1 || poll(&pfd, 1, -1) != 1 || !(pfd.revents & POLLIN)) {
        return fail("poll did not report the byte");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check that a stream socket whose peer's queue is full polls writable once
 * it is shut down for writing, so the caller can learn of the EPIPE.
 * Returns 0, or 1 after the failure is printed.
 */
static int shut_writable(void)
{
    static char block[65536];
    struct pollfd pfd;
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) != 0) {
        return fail("a stream pair to fill");
    }
    row_held();
    while (write(sv[0], block, sizeof(block)) > 0) {
    }
    if (errno != EAGAIN) {
        return fail("a full stream was not EAGAIN");
    }
    row_held();
    pfd.fd = sv[0];
    pfd.events = POLLOUT;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) != 0) {
        return fail("a full stream polled writable");
    }
    row_held();
    if (shutdown(sv[0], SHUT_WR) != 0 || poll(&pfd, 1, -1) != 1 || !(pfd.revents & POLLOUT)) {
        return fail("a stream shut down for writing did not poll writable");
    }
    row_held();
    if (write(sv[0], "x", 1) != -1 || errno != EPIPE) {
        return fail("a write after SHUT_WR was not EPIPE");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/**
 * Check what the writer hears once its peer closed with bytes unread. A
 * stream's write fails with EPIPE and leaves the ECONNRESET for SO_ERROR; a
 * packet's fails with ECONNRESET, and the next with EPIPE. Returns 0, or 1
 * after the failure is printed.
 */
static int closed_unread(void)
{
    int err = 0;
    socklen_t len = sizeof(err);
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || write(sv[0], "x", 1) != 1 ||
        close(sv[1]) != 0 || write(sv[0], "x", 1) != -1 || errno != EPIPE) {
        return fail("a write to a stream closed with a byte unread was not EPIPE");
    }
    row_held();
    if (getsockopt(sv[0], SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != ECONNRESET) {
        return fail("SO_ERROR of a stream closed with a byte unread was not ECONNRESET");
    }
    row_held();
    close(sv[0]);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 || write(sv[0], "x", 1) != 1 ||
        close(sv[1]) != 0 || write(sv[0], "x", 1) != -1 || errno != ECONNRESET ||
        write(sv[0], "x", 1) != -1 || errno != EPIPE) {
        return fail("the writes to a packet socket closed with one unread");
    }
    row_held();
    close(sv[0]);
    return 0;
}

/**
 * Check that a recvfrom given an address and no length pointer fails with
 * EFAULT before it takes the message, which the next receive gets.
 * Returns 0, or 1 after the failure is printed.
 */
static int recvfrom_no_length(void)
{
    struct sockaddr_un got;
    char buf[8];
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 || send(sv[0], "nl", 2, 0) != 2) {
        return fail("a datagram pair for a recvfrom with no length");
    }
    row_held();
    if (recvfrom(sv[1], buf, sizeof(buf), 0, (struct sockaddr *)&got, NULL) != -1 ||
        errno != EFAULT) {
        return fail("a recvfrom with an address and no length was not EFAULT");
    }
    row_held();
    if (recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) != 2 || memcmp(buf, "nl", 2) != 0) {
        return fail("a recvfrom refused with EFAULT took the message");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

#define GROW_PATH   "/tmp/unixmusl.grow"
#define WALL_PATH   "/tmp/unixmusl.wall"
#define REFILL_PATH "/tmp/unixmusl.refill"

/* The write that moves the file: past the room a new KRFFS file has, which
 * is under one 357-byte node header. The file written after it is smaller,
 * to fit where the moved file was, and of a size of its own, so that a
 * size read through its node tells it apart. */
#define GROW_BYTES   1024
#define REFILL_BYTES 1000

/**
 * Check a descriptor of a KRFFS file in flight while a write moves the file.
 * The holder count must find the descriptor by the node the file has after the
 * move, so that the file outlives its name and its last descriptor, and the
 * descriptor received must be installed with that node. The file made just
 * behind it leaves it no room to grow where it is, so the write moves it; the
 * file written after the name goes takes the place of a file freed there, so a
 * freed file does not read back as it was. Returns 0, or 1 after the failure is
 * printed.
 */
static int moved_in_flight(void)
{
    static char bytes[GROW_BYTES], other[REFILL_BYTES], back[GROW_BYTES];
    struct stat st;
    int sv[2], fd, wall, refill, got, i;

    for (i = 0; i < GROW_BYTES; i++) {
        bytes[i] = (char)('a' + i % 26);
    }
    memset(other, 'Z', sizeof(other));
    unlink(GROW_PATH);
    unlink(WALL_PATH);
    unlink(REFILL_PATH);
    fd = open(GROW_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600);
    wall = open(WALL_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || wall < 0 || close(wall) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return fail("setup for a file moved while in flight");
    }
    row_held();
    if (send_fd(sv[0], fd) != 0) {
        return fail("sendmsg of a file's descriptor");
    }
    row_held();
    if (write(fd, bytes, sizeof(bytes)) != (ssize_t)sizeof(bytes)) {
        return fail("the write that moves a file in flight");
    }
    row_held();
    if (close(fd) != 0 || unlink(GROW_PATH) != 0) {
        return fail("the close and unlink of a file in flight");
    }
    row_held();
    refill = open(REFILL_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (refill < 0 || write(refill, other, sizeof(other)) != (ssize_t)sizeof(other) ||
        close(refill) != 0) {
        return fail("a file written after the unlink of a file in flight");
    }
    row_held();
    got = recv_fd(sv[1]);
    if (got < 0) {
        return fail("recvmsg of a file's descriptor after a move");
    }
    row_held();
    if (fstat(got, &st) != 0 || st.st_size != GROW_BYTES) {
        return fail("a received descriptor of a moved, unlinked file has another size");
    }
    row_held();
    if (pread(got, back, sizeof(back), 0) != (ssize_t)sizeof(back) ||
        memcmp(back, bytes, sizeof(back)) != 0) {
        return fail("a received descriptor of a moved, unlinked file reads other bytes");
    }
    row_held();
    close(got);
    close(sv[0]);
    close(sv[1]);
    unlink(WALL_PATH);
    unlink(REFILL_PATH);
    return 0;
}

/**
 * Check SCM_RIGHTS, and then SCM_CREDENTIALS, each received into a control
 * buffer of CMSG_LEN, short of CMSG_SPACE on x86-64: the length the receive
 * reports stays inside the buffer. Returns 0, or 1 after the failure is
 * printed.
 */
static int short_control(void)
{
    union {
        struct cmsghdr h;
        char buf[CMSG_LEN(sizeof(int))];
    } ctl;
    union {
        struct cmsghdr h;
        char buf[CMSG_LEN(sizeof(struct ucred))];
    } cred;
    struct msghdr msg;
    struct iovec iov;
    char byte = 'c';
    int sv[2], fd, on = 1;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || send_fd(sv[0], 1) != 0) {
        return fail("setup for a short control buffer");
    }
    row_held();
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = &byte;
    iov.iov_len = 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl.buf;
    msg.msg_controllen = sizeof(ctl.buf);
    if (recvmsg(sv[1], &msg, 0) != 1 || msg.msg_controllen > sizeof(ctl.buf)) {
        return fail("a control length past the buffer it came in");
    }
    row_held();
    memcpy(&fd, CMSG_DATA(&ctl.h), sizeof(int));
    close(fd);
    if (setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0 ||
        write(sv[0], &byte, 1) != 1) {
        return fail("setup for a short credentials buffer");
    }
    row_held();
    msg.msg_control = cred.buf;
    msg.msg_controllen = sizeof(cred.buf);
    if (recvmsg(sv[1], &msg, 0) != 1 || cred.h.cmsg_type != SCM_CREDENTIALS ||
        msg.msg_controllen > sizeof(cred.buf)) {
        return fail("a credentials length past the buffer it came in");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/* The rounds `timed_after_signals` tries for one whose receive the
 * sibling's signal leaves asleep, and the time limit in microseconds of each
 * receive. */
#define SIBLING_ROUNDS 50
#define SIBLING_TIMEO  100000

/* The leader of `timed_after_signals`, the SIGUSR1s that other threads
 * took, the round whose receive has begun, the round whose signal the
 * sibling has sent or passed over, whether the sibling took that signal, the
 * round whose receive has ended, and whether the rounds are over. */
static pthread_t sibling_leader;
static volatile sig_atomic_t sibling_took;
static volatile int round_begun;
static volatile int round_sent;
static volatile int round_took;
static volatile int round_ended;
static volatile int rounds_over;

/** Count a SIGUSR1 that a thread other than the leader takes. */
static void took_usr1(int signo)
{
    (void)signo;
    if (!pthread_equal(pthread_self(), sibling_leader)) {
        sibling_took++;
    }
}

/**
 * The sibling of `timed_after_signals`: in each round, once the leader,
 * `*arg`, is asleep in the round's receive, send SIGUSR1 to the process
 * while this thread blocks it, so that its wake goes to the leader, and at
 * once unblock it, so that this thread may take it before the leader looks.
 * Which thread takes it is a race, on Linux as here; under QEMU on the Mac
 * the leader took it in all 50 rounds. This thread then sends nothing and
 * stays runnable, yielding, until the receive ends, so a signal it took is
 * that receive's only wake, and no idle processor stands in for a lost
 * deadline.
 *
 * A round counts as taken only when, after this thread took the signal,
 * the leader is found asleep again before its receive has ended: only the
 * receive sleeps in the leader, so it was in its wait when the signal came
 * and went back to it. A receive that ended on its own while this thread was
 * between its look and its kill, or that ended at the wake, leaves the round
 * not taken.
 */
static void *sibling_signals(void *arg)
{
    pid_t leader = *(pid_t *)arg;
    sig_atomic_t before;
    char path[64];
    sigset_t usr1;
    int round, j;

    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)leader);
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    for (round = 1; round <= SIBLING_ROUNDS; round++) {
        while (round_begun != round && !rounds_over) {
            sched_yield();
        }
        if (rounds_over) {
            break;
        }
        while (stat_state(path) != 'S' && round_ended != round) {
            sched_yield();
        }
        round_took = 0;
        if (round_ended != round) {
            before = sibling_took;
            pthread_sigmask(SIG_BLOCK, &usr1, NULL);
            kill(leader, SIGUSR1);
            for (j = 0; j < 64; j++) {
                pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
            }
            if (sibling_took != before) {
                while (stat_state(path) != 'S' && round_ended != round) {
                    sched_yield();
                }
                round_took = round_ended != round;
            }
        }
        round_sent = round;
        while (round_ended != round) {
            sched_yield();
        }
    }
    return NULL;
}

/**
 * Check that a receive under SO_RCVTIMEO that a signal to the process wakes
 * ends with EINTR or EAGAIN whichever thread takes the signal, and with
 * EAGAIN when its wait went back to sleep.
 * The sibling blocks the signal when it sends it, so the leader is the
 * thread woken, as Linux 6.12's complete_signal chooses it
 * (kernel/signal.c:1003-1029). A leader that takes the signal ends with
 * EINTR. When the sibling takes it first, Linux's leader keeps the
 * TIF_SIGPENDING its wake set, which only the thread itself clears
 * (recalc_sigpending, kernel/signal.c:157-178), and ends with EINTR too;
 * Rach2's leader finds no signal and sleeps again, and that wait must keep
 * its deadline, as a wait of Linux's unix_stream_data_wait that a wake
 * leaves asleep keeps the time left (net/unix/af_unix.c:2558-2590).
 * Each round is one receive and one signal, and the rounds end at the
 * first whose receive was found asleep again after the sibling took the
 * signal. Nothing else wakes that receive, so a wait that lost its
 * deadline sleeps for ever, and the case's watchdog ends it. No round need
 * be one, since the race may go to the leader in all of them.
 * Returns 0, or 1 after the failure is printed.
 */
static int timed_after_signals(void)
{
    struct sigaction sa, old;
    struct timeval tv;
    pthread_t sibling;
    pid_t self = getpid();
    int sv[2], round, took = 0, err = 0;
    ssize_t n = 0;
    char byte;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = took_usr1;
    sigemptyset(&sa.sa_mask);
    tv.tv_sec = 0;
    tv.tv_usec = SIBLING_TIMEO;
    sibling_leader = pthread_self();
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
        setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
        sigaction(SIGUSR1, &sa, &old) != 0 ||
        pthread_create(&sibling, NULL, sibling_signals, &self) != 0) {
        return fail("setup for a timed receive under a sibling's signals");
    }
    row_held();
    for (round = 1; round <= SIBLING_ROUNDS && !took; round++) {
        round_begun = round;
        n = recv(sv[0], &byte, 1, 0);
        err = errno;
        round_ended = round;
        while (round_sent != round) {
            sched_yield();
        }
        if (n != -1 || (err != EINTR && err != EAGAIN)) {
            break;
        }
        took = round_took;
    }
    rounds_over = 1;
    pthread_join(sibling, NULL);
    sigaction(SIGUSR1, &old, NULL);
    errno = err;
    if (n != -1 || (err != EINTR && err != EAGAIN)) {
        return fail("a timed receive under signals ended other than EINTR or EAGAIN");
    }
    row_held();
    if (took && err != EAGAIN) {
        return fail("a timed receive that slept again after the sibling took its signal did not "
                    "end with EAGAIN");
    }
    row_held();
    close(sv[0]);
    close(sv[1]);
    return 0;
}

/* The bytes a MSG_WAITALL receive asks for, the time limit in microseconds
 * of that receive, the interval in microseconds at which the writer sends
 * them a byte at a time, and the rounds `timed_waitall` tries for one in
 * which a byte reaches the receive. */
#define WAITALL_BYTES  8
#define WAITALL_TIMEO  200000
#define WAITALL_GAP    50000
#define WAITALL_ROUNDS 5

/* The receiving thread of `timed_waitall`, the process's leader, and
 * whether its receive ended. */
static pid_t waitall_reader;
static volatile int waitall_ended;

/**
 * The writer of `timed_waitall`: once the reader is asleep in its receive,
 * send WAITALL_BYTES bytes to the socket `*arg`, one each WAITALL_GAP, each
 * well before the receive's time limit after the one before.
 */
static void *waitall_writer(void *arg)
{
    int fd = *(int *)arg;
    char path[64];
    int i;

    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)waitall_reader);
    while (stat_state(path) != 'S' && !waitall_ended) {
        sched_yield();
    }
    for (i = 0; i < WAITALL_BYTES; i++) {
        if (send(fd, "w", 1, 0) != 1) {
            break;
        }
        /* interval: the bytes are paced, a quarter of the time limit apart */
        usleep(WAITALL_GAP);
    }
    return NULL;
}

/**
 * Check that a MSG_WAITALL receive under SO_RCVTIMEO ends at its one time
 * limit with the bytes it has, as Linux carries the remaining timeout
 * through each wait for more (net/unix/af_unix.c:2785, 2841 in Linux 6.12):
 * bytes that come a quarter of the limit apart do not stretch the receive
 * until it has them all, which takes nearly twice the limit. A round in
 * which no byte came before the limit, a writer held off past it, ends with
 * EAGAIN and never waited again with what was left; it is not judged, and
 * another round is tried. Returns 0, or 1 after the failure is printed.
 */
static int timed_waitall(void)
{
    char buf[WAITALL_BYTES];
    struct timeval tv;
    pthread_t writer;
    ssize_t n = -1;
    int sv[2], round, err = EAGAIN;

    tv.tv_sec = 0;
    tv.tv_usec = WAITALL_TIMEO;
    waitall_reader = getpid();
    for (round = 0; round < WAITALL_ROUNDS && n == -1 && err == EAGAIN; round++) {
        waitall_ended = 0;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 ||
            setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
            pthread_create(&writer, NULL, waitall_writer, &sv[1]) != 0) {
            return fail("setup for a timed MSG_WAITALL receive");
        }
        if (round == 0) {
            row_held();
        }
        n = recv(sv[0], buf, sizeof(buf), MSG_WAITALL);
        err = errno;
        waitall_ended = 1;
        pthread_join(writer, NULL);
        close(sv[0]);
        close(sv[1]);
    }
    errno = err;
    if (n == -1 && err == EAGAIN) {
        return fail("in no round did a byte reach the timed MSG_WAITALL receive before its limit");
    }
    if (n >= WAITALL_BYTES || n <= 0) {
        return fail("a MSG_WAITALL receive did not end at its time limit with part of its bytes");
    }
    row_held();
    return 0;
}

/**
 * Check that SO_PEERCRED of a socket with no peer gives pid 0 and ids -1
 * inside a user namespace with no maps, untranslated, as Linux does
 * (net/core/sock.c:1666); translated, -1 would be the overflow id 65534.
 * Returns 0, or 1 after the failure is printed.
 */
static int no_peer_userns(void)
{
    pid_t pid = fork();
    int status, code;

    if (pid == 0) {
        struct ucred cr;
        socklen_t len = sizeof(cr);
        int s;

        if (unshare(CLONE_NEWUSER) != 0 || (s = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
            getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 || len != sizeof(cr)) {
            _exit(2);
        }
        _exit(cr.pid == 0 && cr.uid == (uid_t)-1 && cr.gid == (gid_t)-1 ? 0 : 3);
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return fail("the user namespace child did not exit");
    }
    code = WEXITSTATUS(status);
    held_before(code, 2, 2);
    if (code == 3) {
        return fail("SO_PEERCRED with no peer was not pid 0 and ids -1 in a user namespace");
    }
    if (code != 0) {
        return fail("unshare of a user namespace or SO_PEERCRED of a lone socket failed");
    }
    row_held();
    row_held();
    return 0;
}

int main(int argc, char **argv)
{
    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.unixmusl"));
    signal(SIGPIPE, SIG_IGN);
    if (stream_pair() || message_pairs() || rights_and_creds() || thread_creds() || named() ||
        listening() || backlog_growth() || datagram_peers() || full_receiver_shut() ||
        full_with_fds() || chain_close() || datagram_names() || waiting() || shut_writable() ||
        closed_unread() || recvfrom_no_length() || moved_in_flight() || short_control() ||
        timed_after_signals() || timed_waitall() || no_peer_userns()) {
        return 1;
    }
    report_end();
    printf("UNIXMUSL OK\n");
    return 0;
}
