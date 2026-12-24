/* leader-exec.c: a process whose second thread runs the program again and
 * again, so that each execve puts another thread in its leader's place, while
 * three threads of its parent call it by its number. It lives throughout, so
 * ESRCH is a fault. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static volatile pid_t who;
static long calls[3], gone[3], hops;

static void *again(void *arg)
{
    char n[24];

    snprintf(n, sizeof(n), "%ld", hops + 1);
    execl("/sbin/init", "init", "hop", n, (char *)0);
    _exit(1);
    return arg;
}

static void *sender(void *arg)
{
    int k = (int)(long)arg;
    struct rlimit r;
    long rc;

    while (!stop) {
        rc = k == 0 ? kill(who, SIGURG) : k == 1 ? syscall(SYS_tgkill, who, who, 0) : prlimit(who, RLIMIT_CORE, NULL, &r);
        calls[k]++;
        gone[k] += rc != 0 && errno == ESRCH;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    static const char *const name[3] = {"kill", "tgkill", "prlimit"};
    pthread_t t[3];
    int fd, i;

    if (argc == 3) {
        hops = atol(argv[2]);
        if (hops % 1000 == 0) {
            printf("races: hop: %ld programs\n", hops);
            fflush(stdout);
        }
        pthread_create(t, NULL, again, NULL);
        for (;;) {
            pause();
        }
    }
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, "");
    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 1);
    }
    who = fork();
    if (who == 0) {
        execl("/sbin/init", "init", "hop", "1", (char *)0);
        _exit(1);
    }
    for (i = 0; i < 3; i++) {
        pthread_create(&t[i], NULL, sender, (void *)(long)i);
    }
    sleep(20);
    stop = 1;
    for (i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
        printf("races: %s: %ld calls, %ld ESRCH\n", name[i], calls[i], gone[i]);
    }
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    return 0;
}
