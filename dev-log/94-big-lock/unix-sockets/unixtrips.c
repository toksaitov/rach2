/* unixtrips.c: the time of a request and its answer over a Unix stream pair,
 * the server at an edge-triggered epoll as a bus broker or in a receive, the
 * client asleep in a receive, and how often each thread slept for one trip. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** Microseconds of the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** Keep the caller on processor `cpu`. */
static void pin(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

/** Answer `n` requests on `fd`, asleep in an epoll when `ep_way` and otherwise
 * in the receive, and exit. */
static void server(int fd, int ep_way, int n)
{
    struct epoll_event ev;
    char b[256];
    int ep = epoll_create1(0), done = 0;

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    while (done < n) {
        if (ep_way) {
            epoll_wait(ep, &ev, 1, -1);
        }
        while (recv(fd, b, sizeof(b), ep_way ? MSG_DONTWAIT : 0) > 0) {
            (void)!write(fd, b, 100);
            if (++done == n) {
                break;
            }
        }
    }
    _exit(0);
}

/** Print the time of one of `n` requests with its answer, the server as
 * `server` says. */
static void trip(int ep_way, int n)
{
    struct rusage a, b;
    char m[256] = {0};
    double t;
    int sv[2], i;
    pid_t pid;

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid = fork();
    if (pid == 0) {
        pin(1);
        close(sv[0]);
        server(sv[1], ep_way, n);
    }
    pin(0);
    close(sv[1]);
    getrusage(RUSAGE_SELF, &a);
    t = now();
    for (i = 0; i < n; i++) {
        (void)!write(sv[0], m, 100);
        (void)!read(sv[0], m, sizeof(m));
    }
    t = now() - t;
    getrusage(RUSAGE_SELF, &b);
    printf("unixtrips: %s: %.2f us a trip, client sleeps %.2f a trip\n",
           ep_way ? "epoll " : "receive", t / n, (double)(b.ru_nvcsw - a.ru_nvcsw) / n);
    waitpid(pid, NULL, 0);
    close(sv[0]);
}

int main(void)
{
    int r;

    for (r = 0; r < 4; r++) {
        trip(1, 60000);
        trip(0, 60000);
    }
    printf("UNIXTRIPS OK\n");
    fflush(stdout);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
