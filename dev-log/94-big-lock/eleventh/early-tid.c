/* early-tid.c: a sibling signals each thread the moment its clone has stored
 * its number, before the clone has made it one of the process. A send that
 * answers 0 must arrive. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int word, sent, got, stop, gone;
int __clone(int (*)(void *), void *, int, void *, ...);
static char stack[65536] __attribute__((aligned(16)));

static void on(int s)
{
    (void)s;
    got = 1;
}

static void *sibling(void *arg)
{
    int t;

    (void)arg;
    while (!stop) {
        while ((t = word) == 0 && !stop) {
        }
        if (stop) {
            break;
        }
        errno = 0;
        t = syscall(SYS_tgkill, getpid(), t, SIGUSR1) == 0 ? 0 : errno;
        word = 0;
        sent = t;
    }
    return NULL;
}

static int child(void *arg)
{
    (void)arg;
    while (sent < 0) {
    }
    syscall(SYS_gettid);
    syscall(SYS_exit, 0);
    return 0;
}

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

int main(void)
{
    long n = 0, ok = 0, lost = 0, esrch = 0, other = 0, end, r;
    pthread_t p;
    int fd;

    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, "");
    fd = open("/dev/console", O_RDWR);

    if (fd >= 0) {
        dup2(fd, 1);
    }
    signal(SIGUSR1, on);
    pthread_create(&p, NULL, sibling, NULL);
    for (end = now() + 8; now() < end; n++) {
        got = 0;
        sent = -1;
        gone = 1;
        if ((r = __clone(child, stack + sizeof(stack),
                  CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
                      CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID,
                  NULL, &word, NULL, &gone)) < 0) {
            printf("races: clone: %ld\n", r);
            break;
        }
        while (gone) {
            sched_yield();
        }
        if (sent == 0) {
            ok++;
            lost += !got;
        } else if (sent == ESRCH) {
            esrch++;
        } else {
            other++;
        }
    }
    stop = 1;
    printf("races: early-tid: %ld threads, %ld sends taken, %ld of them lost, %ld ESRCH, %ld other\n",
           n, ok, lost, esrch, other);
    fflush(stdout);
    sleep(1);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
