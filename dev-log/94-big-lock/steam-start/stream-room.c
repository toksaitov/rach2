/*
 * stream-room.c: as process 1 of a guest, or on Linux: two threads that send on
 * one end of a stream or sequenced-packet pair, one asleep in the send and one
 * by a poll for room, to a reader that takes pieces of changing size, so that
 * the queue is full most of the time. No wake may be lost: a poll or a send
 * that waits over a second is counted.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <unistd.h>

#define BYTES (300u << 20)
static int s[2];
static volatile unsigned long long sent[2];
static volatile int late;
static char out[16384], in[70000];

static void *sleeps(void *a)
{
    unsigned int k = 1;

    (void)a;
    while (sent[0] < BYTES) {
        ssize_t n = send(s[0], out, 1 + (k = k * 1103515245u + 12345u) % 9000, 0);

        if (n < 0) {
            if (errno == EAGAIN) {
                late++;
                continue;
            }
            break;
        }
        sent[0] += (unsigned long long)n;
    }
    return NULL;
}

static void *polls(void *a)
{
    unsigned int k = 7;

    (void)a;
    while (sent[1] < BYTES) {
        ssize_t n = send(s[0], out, 1 + (k = k * 1103515245u + 12345u) % 9000, MSG_DONTWAIT);
        struct pollfd p = {0, POLLOUT, 0};

        if (n > 0) {
            sent[1] += (unsigned long long)n;
            continue;
        }
        p.fd = s[0];
        if (poll(&p, 1, 1000) == 0) {
            late++;
        }
    }
    return NULL;
}

int main(void)
{
    static const int types[] = {SOCK_STREAM, SOCK_SEQPACKET};
    int guest = getpid() == 1, i;

    if (guest) {
        mount("dev", "/dev", "devtmpfs", 0, NULL);
        dup2(open("/dev/console", O_RDWR), 1);
    }
    for (i = 0; i < 2; i++) {
        struct timeval tv = {1, 0};
        unsigned long long got = 0;
        unsigned int k = 3;
        pthread_t t[2];

        socketpair(AF_UNIX, types[i], 0, s);
        setsockopt(s[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(s[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sent[0] = sent[1] = 0;
        late = 0;
        pthread_create(&t[0], NULL, sleeps, NULL);
        pthread_create(&t[1], NULL, polls, NULL);
        while (sent[0] < BYTES || sent[1] < BYTES || got < sent[0] + sent[1]) {
            ssize_t n = recv(s[1], in, i ? sizeof(in) : 1 + (k = k * 1103515245u + 12345u) % 60000, 0);

            if (n <= 0) {
                break;
            }
            got += (unsigned long long)n;
        }
        pthread_join(t[0], NULL);
        pthread_join(t[1], NULL);
        printf("room: %s: %s: %llu of %llu bytes came, %d waits over a second\n",
               i ? "seqpacket" : "stream", !late && got == sent[0] + sent[1] ? "ok" : "FAIL", got,
               sent[0] + sent[1], late);
        close(s[0]);
        close(s[1]);
    }
    if (guest) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
