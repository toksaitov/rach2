/* dgedge.c: when an edge-triggered epoll tells the sender of a Unix datagram
 * of room, by who sent what is on the receiver's queue. The lines are the same
 * on Linux and Rach2: diff them. As process 1 it powers the machine off. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int ep;
static struct sockaddr_un at;

/** A datagram socket that does not block. */
static int dgram(void)
{
    return socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
}

/** The edges for room since the last look. */
static int edges(void)
{
    struct epoll_event ev;
    int n = 0;

    while (n < 5 && epoll_wait(ep, &ev, 1, 20) == 1) {
        n += (ev.events & EPOLLOUT) != 0;
    }
    return n;
}

/** Watch `fd` alone and take the edge of its present state. */
static void watch(int fd)
{
    struct epoll_event ev;

    if (ep > 0) {
        close(ep);
    }
    ep = epoll_create1(0);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    (void)edges();
}

/** Send a byte from `s`, by the name when `named`: whether it was queued. */
static int put(int s, int named)
{
    return named ? sendto(s, "a", 1, 0, (struct sockaddr *)&at, sizeof(at)) == 1
                 : send(s, "a", 1, 0) == 1;
}

/** Take one message off `r`. */
static void take(int r)
{
    char b[8];

    (void)!recv(r, b, sizeof(b), 0);
}

static void say(const char *how, const char *what)
{
    int n = edges();

    printf("A %s: %-44s %s\n", how, what, n ? "OUT" : "no edge");
    fflush(stdout);
}

/** The questions of a sender by the name, or of a connected one. */
static void ask(int named)
{
    const char *how = named ? "by name" : "connected";
    int r = dgram(), s = dgram(), t = dgram(), i, j, more[4];

    memset(&at, 0, sizeof(at));
    at.sun_family = AF_UNIX;
    strcpy(at.sun_path + 1, named ? "dgedge-n" : "dgedge-c");
    bind(r, (struct sockaddr *)&at, sizeof(at));
    if (!named) {
        connect(s, (struct sockaddr *)&at, sizeof(at));
    }
    watch(s);
    put(s, named);
    say(how, "a send");
    take(r);
    say(how, "its message is received");
    put(t, 1);
    (void)edges();
    take(r);
    say(how, "another's message is received");
    put(s, named);
    put(s, named);
    (void)edges();
    take(r);
    say(how, "the first of two is received");
    take(r);
    say(how, "the second of two is received");
    for (i = 0; i < 4096 && put(s, named); i++) {
    }
    say(how, "the queue is sent full, to EAGAIN");
    take(r);
    say(how, "one of the full queue is received");
    while (i-- > 0) {
        take(r);
    }
    (void)edges();
    for (j = 0; j < 4; j++) {
        more[j] = dgram();
        while (put(more[j], 1)) {
        }
    }
    say(how, "others fill the queue");
    say(how, put(s, named) ? "a send to that queue is taken" : "a send to that queue is refused");
    take(r);
    say(how, "one of the others' is received");
    say(how, put(s, named) ? "a send is taken again" : "a send is refused again");
    (void)edges();
    close(r);
    say(how, "the receiver closes with all on its queue");
    r = dgram();
    at.sun_path[1] = 'e';
    bind(r, (struct sockaddr *)&at, sizeof(at));
    put(s, 1);
    (void)edges();
    close(r);
    say(how, "a receiver closes with the sender's message");
    close(s);
    close(t);
    for (j = 0; j < 4; j++) {
        close(more[j]);
    }
}

/** A sender that closes before its message is received, and one that sends to
 * itself: what matters is that nothing ends badly. */
static void ends(void)
{
    int r, s, i;

    for (i = 0; i < 2000; i++) {
        r = dgram();
        s = dgram();
        memset(&at, 0, sizeof(at));
        at.sun_family = AF_UNIX;
        strcpy(at.sun_path + 1, "dgedge-x");
        bind(r, (struct sockaddr *)&at, sizeof(at));
        put(s, 1);
        put(r, 1);
        close(s);
        if (i & 1) {
            take(r);
            take(r);
        }
        close(r);
    }
    printf("A senders gone before their messages: %d rounds\n", i);
}

int main(void)
{
    ask(0);
    ask(1);
    ends();
    puts("DGEDGE DONE");
    fflush(stdout);
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
