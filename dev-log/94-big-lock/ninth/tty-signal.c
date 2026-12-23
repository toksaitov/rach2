/*
 * tty-signal.c: a terminal's signals beside what changes the process list. As
 * process 1 of a guest of ours (guest.sh): two threads write ^C to the master
 * of a pseudo-terminal each, whose foreground group catches it, for six
 * seconds, while two more fork a child that makes a group of its own and ends,
 * and one resizes the first terminal. It prints the counts each second, and a
 * kernel whose two locks were taken in both orders stops printing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int *caught, over;
static volatile long typed[2], forks[2], sizes;
static int master[2];
static int which;

static void hand(int s)
{
    __sync_fetch_and_add(&caught[s == SIGINT ? which : 2], 1);
}

/** A pair with a session of its own at the slave, whose leader catches ^C and
 * SIGWINCH. */
static void pair(int i)
{
    int zero = 0, n, s, k;
    char name[32];

    master[i] = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (master[i] < 0 || ioctl(master[i], TIOCSPTLCK, &zero) || ioctl(master[i], TIOCGPTN, &n)) {
        printf("tty-signal: no master: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    snprintf(name, sizeof(name), "/dev/pts/%d", n);
    if (fork() == 0) {
        struct sigaction a;

        which = i;
        memset(&a, 0, sizeof(a));
        a.sa_handler = hand;
        sigaction(SIGINT, &a, NULL);
        sigaction(SIGWINCH, &a, NULL);
        setsid();
        s = open(name, O_RDWR);
        ioctl(s, TIOCSCTTY, 0);
        for (k = 0; k < 3 && fork() != 0; k++) {
        }
        for (;;) {
            pause();
        }
    }
}

static void *type(void *arg)
{
    int i = (int)(long)arg;
    char c = 3, buf[256];

    fcntl(master[i], F_SETFL, O_NONBLOCK);
    while (!over) {
        if (write(master[i], &c, 1) == 1) {
            typed[i]++;
        }
        while (read(master[i], buf, sizeof(buf)) > 0) {
        }
    }
    return NULL;
}

static void *size(void *arg)
{
    struct winsize w = {25, 80, 0, 0};

    (void)arg;
    while (!over) {
        w.ws_col ^= 1;
        ioctl(master[0], TIOCSWINSZ, &w);
        sizes++;
    }
    return NULL;
}

static void *make(void *arg)
{
    int i = (int)(long)arg;

    while (!over) {
        pid_t p = fork();

        if (p == 0) {
            setpgid(0, 0);
            _exit(0);
        }
        if (p > 0) {
            setpgid(p, p);
            waitpid(p, NULL, 0);
            forks[i]++;
        }
    }
    return NULL;
}

int main(void)
{
    pthread_t t[5];
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    caught = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pair(0);
    pair(1);
    usleep(200000);
    pthread_create(&t[0], NULL, type, (void *)0);
    pthread_create(&t[1], NULL, type, (void *)1);
    pthread_create(&t[2], NULL, make, (void *)0);
    pthread_create(&t[3], NULL, make, (void *)1);
    pthread_create(&t[4], NULL, size, NULL);
    for (i = 1; i <= 6; i++) {
        sleep(1);
        printf("tty-signal: %d s: typed %ld %ld, sizes %ld, forks %ld %ld, caught %d %d %d\n", i, typed[0],
               typed[1], sizes, forks[0], forks[1], caught[0], caught[1], caught[2]);
    }
    over = 1;
    for (i = 0; i < 5; i++) {
        pthread_join(t[i], NULL);
    }
    printf("tty-signal: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
