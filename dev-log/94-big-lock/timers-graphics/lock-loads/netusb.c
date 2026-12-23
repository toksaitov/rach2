/* netusb DISK SECONDS: TCP echo over each network card and reads and writes of a
 * USB stick, busy and then with pauses of two seconds, in which the timer's
 * polls grow rare; the host takes the stick away and gives it back meanwhile. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
static volatile int stop;
static long echoed[4], failed[4], blocks, lost;
static const char *disk;
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void up(const char *name, const char *ip)
{
    struct ifreq r;
    struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, name);
    a->sin_family = AF_INET;
    if (ip) {
        inet_aton(ip, &a->sin_addr);
        if (ioctl(s, SIOCSIFADDR, &r)) printf("netusb: %s: address: %s\n", name, strerror(errno));
        inet_aton("255.255.255.0", &a->sin_addr);
        ioctl(s, SIOCSIFNETMASK, &r);
    }
    ioctl(s, SIOCGIFFLAGS, &r);
    r.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(s, SIOCSIFFLAGS, &r)) printf("netusb: %s: up: %s\n", name, strerror(errno));
    close(s);
}
static void *echo(void *arg)
{
    int n = (int)(long)arg, s, k, turn = 0;
    struct sockaddr_in a;
    char out[8192], in[8192];
    struct timeval limit = {5, 0};
    while (!stop) {
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(7);
        a.sin_addr.s_addr = htonl(0x0a000064 + ((unsigned)(n + 2) << 8)); /* 10.0.N+2.100 */
        s = socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        if (connect(s, (void *)&a, sizeof(a))) { failed[n]++; close(s); sleep(1); continue; }
        for (k = 0; k < 200 && !stop; k++) {
            long got = 0, r;
            memset(out, turn + k, sizeof(out));
            if (write(s, out, sizeof(out)) != sizeof(out)) { failed[n]++; break; }
            while (got < (long)sizeof(in) && (r = read(s, in + got, sizeof(in) - got)) > 0) got += r;
            if (got != sizeof(in) || memcmp(in, out, sizeof(in))) { failed[n]++; break; }
            echoed[n]++;
        }
        close(s);
        if (++turn % 3 == 0 && !stop) usleep(2200000);
    }
    return NULL;
}
static void *stick(void *arg)
{
    static unsigned char buf[65536] __attribute__((aligned(4096)));
    int fd, i, turn = 0;
    (void)arg;
    while (!stop) {
        fd = open(disk, O_RDWR | O_SYNC);
        if (fd < 0) { lost++; usleep(200000); continue; }
        for (i = 0; i < 64 && !stop; i++) {
            memset(buf, turn + i, sizeof(buf));
            if (pwrite(fd, buf, sizeof(buf), (long)i * 65536) != sizeof(buf)) { if (!lost++) printf("netusb: stick: write %d: %s\n", i, strerror(errno)); break; }
            blocks++;
        }
        ioctl(fd, 0x1261, 0); /* BLKFLSBUF */
        for (i = 0; i < 64 && !stop; i++)
            if (pread(fd, buf, sizeof(buf), (long)i * 65536) == sizeof(buf)) blocks++;
            else { if (!lost++) printf("netusb: stick: read %d: %s\n", i, strerror(errno)); break; }
        close(fd);
        if (++turn % 4 == 0) usleep(2200000);
    }
    return NULL;
}
int main(int argc, char **argv)
{
    pthread_t t[4];
    int i, secs = atoi(argv[2]);
    double at = now();
    (void)argc;
    disk = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    up("lo", NULL), up("eth0", "10.0.2.15"), up("eth1", "10.0.3.15"), up("eth2", "10.0.4.15");
    puts("netusb: started");
    for (i = 0; i < 3; i++) pthread_create(&t[i], NULL, echo, (void *)(long)i);
    pthread_create(&t[3], NULL, stick, NULL);
    while (now() - at < secs) {
        sleep(5);
        printf("netusb: %.0f s: echoed %ld %ld %ld failed %ld %ld %ld, stick %ld blocks, %ld lost\n", now() - at,
               echoed[0], echoed[1], echoed[2], failed[0], failed[1], failed[2], blocks, lost);
    }
    stop = 1;
    for (i = 0; i < 4; i++) pthread_join(t[i], NULL);
    puts("netusb: done");
    return 0;
}
