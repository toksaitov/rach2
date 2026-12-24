/*
 * closes.c: closes of watched devices on four processors at once. Three threads
 * open and close a device of their own, whose node one inotify instance watches,
 * while a fourth adds and removes a watch on /dev; each open and each close must
 * be read once. As the init of a guest; it powers the guest off.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLOSERS 3
#define TIMES   20000
static const char *const names[CLOSERS] = {"/dev/null", "/dev/zero", "/dev/rtc0"};
static volatile int ended;
static int came;

static void *closer(void *at)
{
    int i;
    for (i = 0; i < TIMES; i++) close(open(at, O_RDONLY));
    __sync_fetch_and_add(&ended, 1);
    return NULL;
}
static void *comer(void *at)
{
    int in = inotify_init1(IN_NONBLOCK);
    char b[4096];
    while (ended < CLOSERS) {
        int wd = inotify_add_watch(in, "/dev", IN_ALL_EVENTS);
        while (read(in, b, sizeof(b)) > 0) { }
        inotify_rm_watch(in, wd);
        came++;
    }
    return at;
}
int main(void)
{
    static unsigned opens[CLOSERS + 1], closes[CLOSERS + 1], odd;
    static char b[65536] __attribute__((aligned(8)));
    pthread_t t[CLOSERS + 1];
    int in = inotify_init1(IN_NONBLOCK), i, last = 0;
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, "");
    for (i = 0; i < CLOSERS; i++) inotify_add_watch(in, names[i], IN_OPEN | IN_CLOSE);
    for (i = 0; i < CLOSERS; i++) pthread_create(&t[i], NULL, closer, (void *)names[i]);
    pthread_create(&t[CLOSERS], NULL, comer, NULL);
    while (!last) {
        ssize_t n, at;
        last = ended == CLOSERS;
        while ((n = read(in, b, sizeof(b))) > 0)
            for (at = 0; at < n;) {
                struct inotify_event *e = (void *)(b + at);
                if (e->wd < 1 || e->wd > CLOSERS) odd++;
                else if (e->mask & IN_OPEN) opens[e->wd]++;
                else if (e->mask & IN_CLOSE) closes[e->wd]++;
                at += sizeof(*e) + e->len;
            }
    }
    for (i = 0; i <= CLOSERS; i++) pthread_join(t[i], NULL);
    for (i = 1; i <= CLOSERS; i++)
        printf("closes: %-9s %u times: %u opens and %u closes read%s\n", names[i - 1], TIMES, opens[i],
               closes[i], opens[i] == TIMES && closes[i] == TIMES ? "" : ", wrong");
    printf("closes: %u odd events, %d watches came and went\ncloses: end\n", odd, came);
    reboot(RB_POWER_OFF);
    return 0;
}
