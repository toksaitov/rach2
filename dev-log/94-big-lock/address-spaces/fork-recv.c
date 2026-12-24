/*
 * fork-recv: a manual check, run as init, that a fork of a process with
 * several threads keeps away from a page another thread's recv(2) is about to
 * store into. The kernel finds the page writable and then stores with no
 * fault expected, so the fork must not take the right to write in between
 * (`paging_fork_copy`, `vm_resident`, rach2/sys/mm/paging.c).
 *
 * A thread sends bytes over a TCP connection of the machine with itself, and
 * two threads receive them, each into one page at the end of a buffer, which
 * the fork reaches last, while the main thread forks. The bytes received and
 * their sum must be those sent, and a child must find its pages the same at
 * two looks, 2 ms apart. In the kernel under test a wait of 300 us before
 * `stream_copy` (rach2/sys/syscall_net.c) makes the two meet, and a line in
 * `user_fault_done` (rach2/sys/mm/paging.c) reports each store of the kernel
 * that faults: there must be none. A kernel whose `vm_resident` does not try
 * the regions' lock reports some. Prints the counts and "fork-recv: done",
 * and powers the machine off.
 */
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096
#define PAGES  1024
#define TIME_S 6

static unsigned char *buffer;
static volatile int stop;
static unsigned long sent, sent_sum;
static struct {
    unsigned long bytes, sum;
} got[2];
static int ends[2];

/** The two ends of a TCP connection of the machine with itself in `ends`. */
static int connect_self(void)
{
    struct sockaddr_in at;
    struct ifreq lo;
    socklen_t size = sizeof(at);
    int listener = socket(AF_INET, SOCK_STREAM, 0);

    memset(&lo, 0, sizeof(lo));
    strcpy(lo.ifr_name, "lo");
    lo.ifr_flags = IFF_UP;
    (void)ioctl(listener, SIOCSIFFLAGS, &lo);
    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ends[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(listener, (struct sockaddr *)&at, sizeof(at)) != 0 || listen(listener, 1) != 0 ||
        getsockname(listener, (struct sockaddr *)&at, &size) != 0 ||
        connect(ends[0], (struct sockaddr *)&at, sizeof(at)) != 0) {
        return -1;
    }
    ends[1] = accept(listener, NULL, NULL);
    return ends[1] < 0 ? -1 : 0;
}

/** Send pieces of a page, of one value each, until told to stop. */
static void *send_all(void *arg)
{
    unsigned char piece[PAGE];
    unsigned long i, n;

    for (n = 0; !stop; n++) {
        ssize_t put;

        memset(piece, (int)(n % 251 + 1), PAGE);
        put = send(ends[0], piece, PAGE, 0);
        for (i = 0; put > 0 && i < (unsigned long)put; i++) {
            sent_sum += piece[i];
        }
        sent += put > 0 ? (unsigned long)put : 0;
    }
    shutdown(ends[0], SHUT_WR);
    return arg;
}

/** Receive to the end of the stream, into the thread's page of the buffer's
 * last two, and add up what is found there. */
static void *receive(void *arg)
{
    size_t me = (size_t)arg;
    unsigned char *page = buffer + (PAGES - 1 - me) * PAGE;
    unsigned long i;
    ssize_t len;

    for (;;) {
        len = recv(ends[1], page, PAGE, 0);
        if (len <= 0) {
            return NULL;
        }
        got[me].bytes += (unsigned long)len;
        for (i = 0; i < (unsigned long)len; i++) {
            got[me].sum += page[i];
        }
    }
}

/** The sum of the buffer, by words. */
static unsigned long sum(void)
{
    const unsigned long *w = (const unsigned long *)buffer;
    unsigned long i, s = 0;

    for (i = 0; i < PAGES * (unsigned long)PAGE / sizeof(*w); i++) {
        s = s * 31 + w[i];
    }
    return s;
}

/** Fork, and have the child look twice: 1 when its pages changed. */
static int child_changed(void)
{
    struct timespec pause = {0, 2000000};
    unsigned long first;
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        first = sum();
        nanosleep(&pause, NULL);
        _exit(sum() != first);
    }
    waitpid(pid, &status, 0);
    return status != 0;
}

int main(void)
{
    pthread_t sender, one, two;
    time_t end = time(NULL) + TIME_S;
    unsigned long forks = 0, changed = 0;

    buffer = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(buffer, 255, PAGES * PAGE);
    if (connect_self() != 0 || pthread_create(&one, NULL, receive, (void *)0) != 0 ||
        pthread_create(&two, NULL, receive, (void *)1) != 0 ||
        pthread_create(&sender, NULL, send_all, NULL) != 0) {
        printf("fork-recv: no connection\n");
    } else {
        while (time(NULL) < end) {
            changed += (unsigned long)child_changed();
            forks++;
        }
        stop = 1;
        pthread_join(sender, NULL);
        pthread_join(one, NULL);
        pthread_join(two, NULL);
        printf("fork-recv: %lu forks, %lu children whose pages changed; %lu bytes sent, "
               "%ld more received, their sum %s\nfork-recv: done\n",
               forks, changed, sent, (long)(got[0].bytes + got[1].bytes - sent),
               got[0].sum + got[1].sum == sent_sum ? "right" : "wrong");
    }
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
