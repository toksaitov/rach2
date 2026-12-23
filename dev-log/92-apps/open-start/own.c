/*
 * own.c: the calls a program's threads make by the hundred as they start, as
 * /sbin/init of a guest: getrandom, eventfd, getcwd and prctl beside threads
 * that make the same calls and beside holders of the big lock; binds made
 * read-only beside thousands of open files; the list of a process's threads
 * beside a process with many; and the signals and priorities of one thread
 * among several.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 4
#define DRAWS   40000
#define FILES   6000
#define BINDS   100

struct attr {
    uint64_t set, clear, propagation, userns;
};

static int failures;
static volatile int stop;

static void check(int ok, const char *what)
{
    if (!ok) {
        failures++;
        printf("FAIL %s (errno %d)\n", what, errno);
    }
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* Hold the big lock most of the time: the text of a /proc file. */
static void *holder(void *arg)
{
    char b[8192];

    (void)arg;
    while (!stop) {
        int fd = open("/proc/interrupts", O_RDONLY);

        while (read(fd, b, sizeof(b)) > 0) {
        }
        close(fd);
    }
    return NULL;
}

static uint64_t (*drawn)[2];

/* Draw DRAWS numbers of 16 bytes by getrandom or, every fourth, by a read
 * of /dev/urandom, into this thread's part of `drawn`. */
static void *drawer(void *arg)
{
    uint64_t (*mine)[2] = drawn + (uintptr_t)arg * DRAWS;
    int fd = open("/dev/urandom", O_RDONLY), i;

    for (i = 0; i < DRAWS; i++) {
        ssize_t n = i % 4 == 3 ? read(fd, mine[i], 16) : getrandom(mine[i], 16, 0);

        if (n != 16) {
            check(0, "a draw of 16 bytes");
            break;
        }
    }
    close(fd);
    return NULL;
}

static int by_value(const void *a, const void *b)
{
    return memcmp(a, b, 16);
}

/* No two of the threads' draws are alike, nor do two share eight bytes. */
static void random_part(void)
{
    pthread_t th[THREADS];
    uint8_t big[70000];
    uintptr_t i;
    int same = 0, ones = 0;

    drawn = calloc((size_t)THREADS * DRAWS, 16);
    for (i = 0; i < THREADS; i++) {
        pthread_create(&th[i], NULL, drawer, (void *)i);
    }
    for (i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    qsort(drawn, (size_t)THREADS * DRAWS, 16, by_value);
    for (i = 1; i < (size_t)THREADS * DRAWS; i++) {
        same += drawn[i][0] == drawn[i - 1][0];
    }
    for (i = 0; i < (size_t)THREADS * DRAWS; i++) {
        ones += __builtin_popcountll(drawn[i][0]) + __builtin_popcountll(drawn[i][1]);
    }
    check(same == 0, "no number is drawn twice");
    check(getrandom(big, sizeof(big), 0) == (ssize_t)sizeof(big), "a large draw");
    check(getrandom(big, 16, 0x80) == -1 && errno == EINVAL, "an unknown flag");
    check(getrandom((void *)8, 16, 0) == -1 && errno == EFAULT, "a bad buffer");
    printf("random: %d draws by %d threads, %d alike, %.4f of the bits set\n", THREADS * DRAWS,
           THREADS, same, ones / (128.0 * THREADS * DRAWS));
    free(drawn);
}

static char deep[2048];

/* Move the process between a short directory and one whose path is long. */
static void *mover(void *arg)
{
    (void)arg;
    while (!stop) {
        check(chdir(deep) == 0, "chdir to the long path");
        check(chdir("/mnt") == 0, "chdir to the short path");
    }
    return NULL;
}

/* Every getcwd beside the mover answers one of the two paths whole; each
 * eventfd counts for itself; and a thread's name is its own. */
static void words_part(void)
{
    pthread_t th;
    char b[4096], name[17];
    int i, longs = 0, shorts = 0, bad = 0;

    strcpy(deep, "/mnt");
    for (i = 0; i < 6; i++) {
        size_t n = strlen(deep);

        deep[n] = '/';
        memset(deep + n + 1, 'a' + i, 200);
        deep[n + 201] = '\0';
        mkdir(deep, 0755);
    }
    check(chdir("/mnt") == 0, "chdir to the disk");
    stop = 0;
    pthread_create(&th, NULL, mover, NULL);
    for (i = 0; i < 200000; i++) {
        long n = syscall(SYS_getcwd, b, sizeof(b));

        if (n == (long)strlen(deep) + 1 && strcmp(b, deep) == 0) {
            longs++;
        } else if (n == 5 && strcmp(b, "/mnt") == 0) {
            shorts++;
        } else {
            bad++;
        }
    }
    stop = 1;
    pthread_join(th, NULL);
    check(bad == 0 && longs > 0 && shorts > 0, "getcwd answers a whole path");
    printf("getcwd: %d long, %d short, %d neither\n", longs, shorts, bad);
    check(syscall(SYS_getcwd, b, 3) == -1 && errno == ERANGE, "a small buffer");
    check(syscall(SYS_getcwd, (void *)8, 4096) == -1 && errno == EFAULT, "a bad buffer");
    for (i = 0; i < 2000; i++) {
        uint64_t v = 0;
        int fd = eventfd(i + 1, i & 1 ? EFD_CLOEXEC | EFD_NONBLOCK : 0);

        check(read(fd, &v, 8) == 8 && v == (uint64_t)i + 1, "an eventfd's count");
        check(fcntl(fd, F_GETFD) == (i & 1), "its close-on-exec");
        close(fd);
    }
    memset(name, 'x', sizeof(name));
    check(prctl(PR_SET_NAME, "a name of more than fifteen") == 0, "PR_SET_NAME");
    check(prctl(PR_GET_NAME, name) == 0 && strcmp(name, "a name of more ") == 0, "PR_GET_NAME");
    check(prctl(0x53564d41, 0, 0, 4096, 0) == -1 && errno == EINVAL, "PR_SET_VMA");
    check(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0 && prctl(PR_GET_CHILD_SUBREAPER, &i) == 0 && i == 1,
          "the subreaper mark");
    check(prctl(PR_SET_TIMERSLACK, 77777) == 0 && prctl(PR_GET_TIMERSLACK) == 77777, "the slack");
    check(prctl(PR_SET_PDEATHSIG, 65) == -1 && errno == EINVAL, "a signal past 64");
}

static int attr_set(const char *path, uint64_t set, uint64_t clear)
{
    struct attr a = { set, clear, 0, 0 };

    return (int)syscall(442, AT_FDCWD, path, 0, &a, sizeof(a));
}

/* Make BINDS binds read-only beside FILES open files, and refuse it for the
 * one with a writer through it alone. */
static void mounts_part(void)
{
    static int fds[FILES];
    struct rlimit big = { 20000, 20000 };
    char p[64], f[96];
    double t;
    int i, w, w2, r;

    setrlimit(RLIMIT_NOFILE, &big);
    check(mount("tmpfs", "/mnt/t", "tmpfs", 0, NULL) == 0, "a tmpfs");
    close(open("/mnt/t/file", O_CREAT | O_RDWR, 0644));
    for (i = 0; i < FILES; i++) {
        fds[i] = open("/mnt/t/file", i % 2 ? O_RDONLY : O_RDWR);
        check(fds[i] >= 0, "an open file");
    }
    for (i = 0; i < BINDS; i++) {
        sprintf(p, "/mnt/b%d", i);
        mkdir(p, 0755);
        check(mount("/mnt/t", p, NULL, MS_BIND, NULL) == 0, "a bind");
    }
    t = now();
    for (i = 0; i < BINDS; i++) {
        sprintf(p, "/mnt/b%d", i);
        check(attr_set(p, 1, 0) == 0, "a bind made read-only");
    }
    printf("read-only: %.1f us a bind beside %d open files\n", (now() - t) / BINDS, FILES);
    check(open("/mnt/b7/file", O_RDWR) == -1 && errno == EROFS, "a write through one is refused");
    r = open("/mnt/b7/file", O_RDONLY);
    check(r >= 0, "a read through it is not");
    check(attr_set("/mnt/b7", 0, 1) == 0 && attr_set("/mnt/b8", 0, 1) == 0, "writable again");
    w = open("/mnt/b7/file", O_WRONLY);
    w2 = dup(w);
    close(w);
    check(w >= 0 && attr_set("/mnt/b7", 1, 0) == -1 && errno == EBUSY, "refused beside a writer");
    check(mount(NULL, "/mnt/b7", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == -1 &&
              errno == EBUSY, "and by a remount");
    check(attr_set("/mnt/b8", 1, 0) == 0, "not beside a writer through another bind");
    sprintf(f, "/proc/self/fd/%d", w2);
    w = open(f, O_WRONLY);
    close(w2);
    check(attr_set("/mnt/b7", 1, 0) == -1 && errno == EBUSY, "refused beside the file opened again");
    close(w);
    check(attr_set("/mnt/b7", 1, 0) == 0, "read-only once the last writer closed");
    check(mount(NULL, "/mnt/t", NULL, MS_REMOUNT | MS_RDONLY, NULL) == -1 && errno == EBUSY,
          "the file system is refused beside its writers");
    close(r);
    for (i = 0; i < FILES; i++) {
        close(fds[i]);
    }
    check(mount(NULL, "/mnt/t", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0, "and not after them");
    for (i = 0; i < BINDS; i++) {
        sprintf(p, "/mnt/b%d", i);
        check(umount(p) == 0, "a bind unmounted");
    }
    check(umount("/mnt/t") == 0, "the tmpfs unmounted");
}

static void *sleeper(void *arg)
{
    (void)arg;
    while (!stop) {
        usleep(100000);
    }
    return NULL;
}

/* The entries of /proc/self/task, which must be this process's threads. */
static int tasks(int want)
{
    DIR *d = opendir("/proc/self/task");
    struct dirent *e;
    int n = 0, first = 0;

    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.') {
            first = n == 0 ? atoi(e->d_name) : first;
            n++;
        }
    }
    closedir(d);
    check(n == want && first == getpid(), "the threads of /proc/self/task");
    return n;
}

static void tasks_part(void)
{
    pthread_attr_t small;
    pthread_t th[100];
    double t;
    pid_t c;
    int i;

    stop = 0;
    pthread_attr_init(&small);
    pthread_attr_setstacksize(&small, 32768);
    c = fork();
    if (c == 0) {
        for (i = 0; i < 1000; i++) {
            pthread_create(&th[0], &small, sleeper, NULL);
        }
        for (;;) {
            pause();
        }
    }
    usleep(300000);
    for (i = 0; i < 100; i++) {
        pthread_create(&th[i], &small, sleeper, NULL);
    }
    t = now();
    for (i = 0; i < 100; i++) {
        tasks(101);
    }
    printf("tasks: %.1f us a list of 101 threads beside 1000 of another's\n", (now() - t) / 100);
    t = now();
    for (i = 0; i < 2000; i++) {
        signal(SIGWINCH, i & 1 ? SIG_IGN : SIG_DFL);
    }
    printf("ignored: %.2f us a call\n", (now() - t) / 2000);
    t = now();
    for (i = 0; i < 2000; i++) {
        check(setpriority(PRIO_PROCESS, 0, 5) == 0 && getpriority(PRIO_PROCESS, 0) == 5, "nice");
    }
    printf("priority: %.2f us a pair\n", (now() - t) / 2000);
    check(setpriority(PRIO_PROCESS, c, 7) == 0 && getpriority(PRIO_PROCESS, c) == 7, "a child's");
    check(getpriority(PRIO_PROCESS, 999999) == -1 && errno == ESRCH, "no process's");
    check(getpriority(PRIO_PGRP, 0) == 0 && getpriority(PRIO_USER, 0) <= 0,
          "a group's and a user's, the best of their threads");
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    stop = 1;
    for (i = 0; i < 100; i++) {
        pthread_join(th[i], NULL);
    }
    tasks(1);
}

static volatile int took, taker;

static void on_signal(int s)
{
    (void)s;
    took++;
    taker = (int)syscall(SYS_gettid);
}

static volatile int open_tid;

static void *open_thread(void *arg)
{
    sigset_t s;

    (void)arg;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    open_tid = (int)syscall(SYS_gettid);
    while (!stop) {
        usleep(1000);
    }
    return NULL;
}

/* A signal of the process goes to the thread that does not block it; one
 * pending when its action becomes SIG_IGN is dropped, for each thread. */
static void signals_part(void)
{
    pthread_t th;
    sigset_t s, p;
    int i;

    stop = took = 0;
    signal(SIGUSR1, on_signal);
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
    pthread_create(&th, NULL, open_thread, NULL);
    while (open_tid == 0) {
        usleep(1000);
    }
    for (i = 0; i < 200; i++) {
        int before = took;

        kill(getpid(), SIGUSR1);
        while (took == before) {
            usleep(10);
        }
        check(taker == open_tid, "the open thread takes it");
    }
    stop = 1;
    pthread_join(th, NULL);
    kill(getpid(), SIGUSR1);
    syscall(SYS_tgkill, getpid(), getpid(), SIGUSR1);
    sigpending(&p);
    check(sigismember(&p, SIGUSR1) == 1 && took == 200, "it waits while every thread blocks it");
    signal(SIGUSR1, SIG_IGN);
    sigpending(&p);
    check(sigismember(&p, SIGUSR1) == 0, "SIG_IGN drops it");
    signal(SIGUSR1, on_signal);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    check(took == 200, "and it is not taken later");
    printf("signals: %d taken\n", took);
}

/* Microseconds a call of each. */
static void times(const char *when)
{
    uint8_t b[256];
    double t[5];
    int i;

    t[0] = now();
    for (i = 0; i < 5000; i++) {
        getrandom(b, 16, 0);
    }
    t[1] = now();
    for (i = 0; i < 5000; i++) {
        syscall(SYS_getcwd, b, sizeof(b));
    }
    t[2] = now();
    for (i = 0; i < 5000; i++) {
        prctl(PR_SET_NAME, "own");
    }
    t[3] = now();
    for (i = 0; i < 2000; i++) {
        close(eventfd(0, 0));
    }
    t[4] = now();
    printf("%s: getrandom %.2f, getcwd %.2f, prctl %.2f, eventfd and close %.2f us\n", when,
           (t[1] - t[0]) / 5000, (t[2] - t[1]) / 5000, (t[3] - t[2]) / 5000, (t[4] - t[3]) / 2000);
}

int main(void)
{
    pthread_t th[2];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    check(mount("/dev/disk1", "/mnt", "ext2", 0, NULL) == 0, "the second disk");
    mkdir("/mnt/t", 0755);
    times("alone");
    stop = 0;
    for (i = 0; i < 2; i++) {
        pthread_create(&th[i], NULL, holder, NULL);
    }
    times("beside two holders");
    stop = 1;
    for (i = 0; i < 2; i++) {
        pthread_join(th[i], NULL);
    }
    random_part();
    words_part();
    check(chdir("/") == 0, "chdir to the root");
    mounts_part();
    tasks_part();
    signals_part();
    umount("/mnt");
    printf("own: %d failures\nDONE\n", failures);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
