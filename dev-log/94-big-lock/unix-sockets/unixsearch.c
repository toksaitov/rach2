/*
 * unixsearch.c: process 1 of a guest: what the end of a Unix socket costs
 * while others wait on a queue, since it searches those for circles.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MOST  253 /* the descriptors of one message */
#define TIMES 1000

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* Leave MOST new sockets on the queue of `to`'s peer, and nowhere else. */
static int send_most(int to)
{
    static char room[CMSG_SPACE(MOST * sizeof(int))];
    struct iovec io = {"x", 1};
    struct msghdr m = {0};
    struct cmsghdr *c;
    int fds[MOST], i;
    long rc;

    for (i = 0; i < MOST; i++) fds[i] = socket(AF_UNIX, SOCK_STREAM, 0);
    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = room;
    m.msg_controllen = sizeof(room);
    c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(c), fds, sizeof(fds));
    rc = sendmsg(to, &m, MSG_DONTWAIT);
    for (i = 0; i < MOST; i++) close(fds[i]);
    return rc == 1;
}

int main(void)
{
    static const int steps[] = {0, 1, 4, 12}; /* messages; a queue has room for 12 */
    int p[2], have = 0, k, i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    socketpair(AF_UNIX, SOCK_STREAM, 0, p);
    for (k = 0; k < 4; k++) {
        double at, longest = 0, sum = 0;

        for (; have < steps[k]; have++) {
            if (!send_most(p[0])) {
                printf("search: FAIL: send %d: %s\n", have, strerror(errno));
                break;
            }
        }
        for (i = 0; i < TIMES; i++) {
            int s = socket(AF_UNIX, SOCK_STREAM, 0);
            double took;

            at = now();
            close(s);
            took = now() - at;
            sum += took;
            if (took > longest) longest = took;
        }
        printf("search: %5d sockets on a queue: a close of another takes %7.0f ns, the longest %7.0f\n", have * MOST,
               sum / TIMES, longest);
    }
    puts("unixsearch: done");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
