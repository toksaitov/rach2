/*
 * cgpark ROUNDS: the parks of a frozen control group and a throttled one,
 * which a thread takes at its return to user mode.
 *
 * freeze: four threads that count stop while their group is frozen, go on once
 * it thaws, and end by a SIGKILL while it is frozen.
 * move: four threads under cpu.max are moved between two groups, one of which
 * is removed and made again each round, while they are throttled. They must run
 * on, and the groups' time stays near the cap.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROOT "/tmp/cg"
static volatile unsigned *count;

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), rc = 0;
    if (fd < 0 || write(fd, text, strlen(text)) < 0) {
        printf("cgpark: %s < %s: %s\n", path, text, strerror(errno));
        rc = -1;
    }
    close(fd);
    return rc;
}

static int has(const char *path, const char *text)
{
    char buf[512];
    int fd = open(path, O_RDONLY);
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    return strstr(buf, text) != NULL;
}

static void nap(int ms)
{
    struct timespec t = {ms / 1000, ms % 1000 * 1000000l};
    nanosleep(&t, NULL);
}

static void *work(void *arg)
{
    for (;;) {
        count[(long)arg]++;
    }
    return NULL;
}

static pid_t start(const char *group)
{
    char path[64], pid[16];
    pid_t c = fork();
    if (c == 0) {
        pthread_t t;
        long i;
        for (i = 1; i < 4; i++) {
            pthread_create(&t, NULL, work, (void *)i);
        }
        work(NULL);
    }
    snprintf(path, sizeof(path), "%s/cgroup.procs", group);
    snprintf(pid, sizeof(pid), "%d", (int)c);
    put(path, pid);
    return c;
}

static unsigned sum(void)
{
    return count[0] + count[1] + count[2] + count[3];
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 100, i, k, bad = 0, st, thr = 0;
    struct timespec a, b;
    unsigned was;
    char pid[16];
    pid_t c;

    count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir(ROOT, 0755);
    if (mount("cg", ROOT, "cgroup2", 0, NULL) != 0) {
        printf("cgpark: mount: %s\n", strerror(errno));
        return 1;
    }
    put(ROOT "/cgroup.subtree_control", "+cpu");
    mkdir(ROOT "/a", 0755);
    mkdir(ROOT "/b", 0755);
    c = start(ROOT "/a");
    nap(20);
    for (i = 0; i < rounds; i++) {
        put(ROOT "/a/cgroup.freeze", "1");
        for (k = 0; k < 1000 && !has(ROOT "/a/cgroup.events", "frozen 1"); k++) {
            nap(1);
        }
        was = sum();
        nap(2);
        if (k == 1000 || sum() != was) {
            bad++;
        }
        put(ROOT "/a/cgroup.freeze", "0");
        for (k = 0; k < 1000 && sum() == was; k++) {
            nap(1);
        }
        bad += k == 1000;
    }
    put(ROOT "/a/cgroup.freeze", "1");
    nap(10);
    kill(c, SIGKILL);
    bad += waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL;
    put(ROOT "/a/cgroup.freeze", "0");
    printf("cgpark: freeze: %d rounds, %d bad\n", rounds, bad);

    put(ROOT "/a/cpu.max", "2000 10000");
    put(ROOT "/b/cpu.max", "2000 10000");
    c = start(ROOT "/a");
    snprintf(pid, sizeof(pid), "%d", (int)c);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < rounds; i++) {
        put(i & 1 ? ROOT "/a/cgroup.procs" : ROOT "/b/cgroup.procs", pid);
        thr += !has(i & 1 ? ROOT "/b/cpu.stat" : ROOT "/a/cpu.stat", "nr_throttled 0\n");
        if (i & 1) {
            if (rmdir(ROOT "/b") != 0 || mkdir(ROOT "/b", 0755) != 0) {
                printf("cgpark: b: %s\n", strerror(errno));
                bad++;
            }
            put(ROOT "/b/cpu.max", "2000 10000");
        }
        was = sum();
        for (k = 0; k < 1000 && sum() == was; k++) {
            nap(1);
        }
        if (k == 1000) {
            bad++;
        }
        nap(i % 7);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    kill(c, SIGKILL);
    {
        clockid_t id;
        struct timespec u;
        long wall = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000, ran = -1;
        if (clock_getcpuclockid(c, &id) == 0 && clock_gettime(id, &u) == 0) {
            ran = u.tv_sec * 1000 + u.tv_nsec / 1000000;
        }
        waitpid(c, &st, 0);
        printf("cgpark: move: %d rounds, %d throttled, %ld ms run of %ld ms, %d bad\n", rounds, thr,
               ran, wall, bad);
    }
    rmdir(ROOT "/a");
    rmdir(ROOT "/b");
    return bad != 0 || thr == 0;
}
