/**
 * kmsgmusl: check /dev/kmsg, the kernel log a record at a time, as
 * systemd-journald reads it and systemd writes it. etude's report
 * (probe_report.h), for the case ETUDE_CASE names, has an assertion for each
 * check, and the first that fails ends the probe.
 *
 * `record`: a read gives one record, `priority,sequence,microseconds,-;text`
 * and a newline, and the next read the record of the next sequence number.
 * `short-read`: a buffer the record does not fit is EINVAL and takes
 * nothing. `seek`: SEEK_END leaves nothing to read, EAGAIN under O_NONBLOCK;
 * SEEK_SET gives the oldest record again; an offset but 0 is ESPIPE and
 * SEEK_CUR EINVAL. `write`: a written line comes back with its priority, the
 * user facility in place of the kernel's, and bytes that do not print as
 * \xNN. `write-default`: without a priority it has that of a user's warning.
 * `writev`: a vector is one record. `write-long`: 1025 bytes are EINVAL.
 * `poll`: poll waits at the end and a record written by a child ends the
 * wait. `permission`: without CAP_SYSLOG an open to read is EPERM, for user
 * 1000, or its NEW when a native run gives `ids=OLD:NEW,...`
 * (tests/native/Readme.md).
 *
 * It prints "KMSGMUSL OK" and exits 0, or prints "KMSGMUSL FAIL (check)"
 * and exits 1.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

extern char **environ;

/* A record as a read gives it. */
struct record {
    unsigned prio;
    unsigned long long seq;
    unsigned long long us;
    char text[2048];
};

/** Read the next record of `fd` into `r`. Returns 0, or -1 with errno, or
 * with EPROTO for one that has not the form. */
static int next(int fd, struct record *r)
{
    char line[8192];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    int at = 0;

    if (n < 0) {
        return -1;
    }
    line[n] = '\0';
    errno = EPROTO;
    if (sscanf(line, "%u,%llu,%llu,-;%n", &r->prio, &r->seq, &r->us, &at) != 3 || at == 0 ||
        n - at >= (ssize_t)sizeof(r->text) || strchr(line, '\n') != line + n - 1) {
        return -1;
    }
    line[n - 1] = '\0';
    strcpy(r->text, line + at);
    return 0;
}

/** Read until a record has the text `want`. Returns 0, or -1 at the end. */
static int find(int fd, const char *want, struct record *r)
{
    while (next(fd, r) == 0) {
        if (strcmp(r->text, want) == 0) {
            return 0;
        }
    }
    return -1;
}

/** Report the next check, `id`, held or failed; returns whether it held. */
static int check(const char *id, int held)
{
    if (held) {
        report_held();
        return 1;
    }
    printf("KMSGMUSL FAIL (%s: errno %d)\n", id, errno);
    report_stop(id);
    return 0;
}

/** Whether the process `pid` sleeps, by its /proc/PID/stat. */
static int asleep(int pid)
{
    char path[32], text[256];
    const char *state;
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    fd = open(path, O_RDONLY);
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    text[n > 0 ? n : 0] = '\0';
    state = strrchr(text, ')');
    return state && state[1] == ' ' && state[2] == 'S';
}

/** Whether poll waits at the end of `fd` and a child's record ends it. */
static int poll_wakes(int fd)
{
    struct pollfd p;
    struct record r;
    int held, st;
    pid_t pid;

    p.fd = fd;
    p.events = POLLIN;
    if (lseek(fd, 0, SEEK_END) != 0) {
        return 0;
    }
    pid = fork();
    if (pid == 0) {
        int out = open("/dev/kmsg", O_WRONLY);

        while (!asleep(getppid())) {
            /* interval: a process's state is looked at again every 10 ms */
            usleep(10000);
        }
        _exit(write(out, "kmsgmusl: woken", 15) == 15 ? 0 : 1);
    }
    held = pid > 0 && poll(&p, 1, -1) == 1 && p.revents == POLLIN &&
           (waitpid(pid, &st, 0) == pid && st == 0) && find(fd, "kmsgmusl: woken", &r) == 0;
    return held;
}

/** Whether an ordinary user's open to read is EPERM. */
static int refused(void)
{
    int st = -1;
    pid_t pid = fork();

    if (pid == 0) {
        if (setgid((gid_t)probe_id(1000)) != 0 || setuid((uid_t)probe_id(1000)) != 0) {
            _exit(2);
        }
        _exit(open("/dev/kmsg", O_RDONLY) == -1 && errno == EPERM ? 0 : 1);
    }
    return pid > 0 && waitpid(pid, &st, 0) == pid && st == 0;
}

/** Run the checks of reading on `fd`, open for reading and writing without
 * waiting. Returns whether all held. */
static int read_checks(int fd)
{
    struct record a, b;
    char small[4];

    if (!check("record", next(fd, &a) == 0 && next(fd, &b) == 0 && b.seq == a.seq + 1 &&
                             b.us >= a.us && a.prio < 8 && a.text[0] != '\0')) {
        return 0;
    }
    if (!check("short-read", read(fd, small, sizeof(small)) == -1 && errno == EINVAL &&
                                 next(fd, &a) == 0 && a.seq == b.seq + 1)) {
        return 0;
    }
    return check("seek", lseek(fd, 0, SEEK_END) == 0 && next(fd, &a) == -1 && errno == EAGAIN &&
                             lseek(fd, 0, SEEK_SET) == 0 && next(fd, &a) == 0 && a.seq < b.seq &&
                             lseek(fd, 1, SEEK_SET) == -1 && errno == ESPIPE &&
                             lseek(fd, 0, SEEK_CUR) == -1 && errno == EINVAL);
}

/** Run the checks of writing on `fd`. Returns whether all held. */
static int write_checks(int fd)
{
    static char lead[] = "<29>", name[] = "kmsgmusl[1]: ", text[] = "whole\n";
    struct record a, b;
    struct iovec iov[3];
    char big[1025];

    if (!check("write", lseek(fd, 0, SEEK_END) == 0 && write(fd, "<30>one\\\ttwo\n", 13) == 13 &&
                            write(fd, "<3>three", 8) == 8 &&
                            find(fd, "one\\x5c\\x09two", &a) == 0 && a.prio == 30 &&
                            find(fd, "three", &b) == 0 && b.prio == 11 && b.seq > a.seq)) {
        return 0;
    }
    if (!check("write-default",
               write(fd, "four", 4) == 4 && find(fd, "four", &a) == 0 && a.prio == 12)) {
        return 0;
    }
    iov[0].iov_base = lead;
    iov[0].iov_len = sizeof(lead) - 1;
    iov[1].iov_base = name;
    iov[1].iov_len = sizeof(name) - 1;
    iov[2].iov_base = text;
    iov[2].iov_len = sizeof(text) - 1;
    if (!check("writev", writev(fd, iov, 3) == 23 && find(fd, "kmsgmusl[1]: whole", &a) == 0 &&
                             a.prio == 29)) {
        return 0;
    }
    memset(big, 'x', sizeof(big));
    return check("write-long", write(fd, big, sizeof(big)) == -1 && errno == EINVAL);
}

int main(int argc, char **argv)
{
    static const char *const ids[] = {"record", "short-read", "seek", "write",     "write-default",
                                      "writev", "write-long", "poll", "permission"};
    unsigned i;
    int fd;

    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.kmsgmusl"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        report_plan(ids[i]);
    }
    fd = open("/dev/kmsg", O_RDWR | O_NONBLOCK);
    if (!read_checks(fd) || !write_checks(fd) || !check("poll", poll_wakes(fd)) ||
        !check("permission", refused())) {
        return 1;
    }
    close(fd);
    report_end();
    printf("KMSGMUSL OK\n");
    return 0;
}
