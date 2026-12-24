/*
 * walk-times.c: the least time of a call that walks a path, over 60 rounds of
 * 4,000 calls: an open and its close, a stat, one below a descriptor, of a
 * deep path, through a link, on a tmpfs, in /proc and of a missing name, and
 * an access. As a guest's process 1, whose root is written.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 60
#define CALLS 4000

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

#define TIME(name, call)                                                                           \
    do {                                                                                           \
        double best = 1e9, begun, took;                                                            \
        int r, i;                                                                                  \
        for (r = 0; r < ROUNDS; r++) {                                                             \
            begun = now();                                                                         \
            for (i = 0; i < CALLS; i++) {                                                          \
                call;                                                                              \
            }                                                                                      \
            took = (now() - begun) / CALLS;                                                        \
            if (took < best)                                                                       \
                best = took;                                                                       \
        }                                                                                          \
        printf("TM %-10s %.1f\n", name, best);                                                     \
    } while (0)

int main(void)
{
    struct stat st;
    int dir;

    if (getpid() != 1)
        return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mkdir("/t", 0755);
    mkdir("/e", 0755);
    mkdir("/e/d", 0755);
    mount("none", "/t", "tmpfs", 0, 0);
    mkdir("/t/d", 0755);
    mkdir("/e/a", 0755);
    mkdir("/e/a/b", 0755);
    mkdir("/e/a/b/c", 0755);
    mkdir("/e/a/b/c/d", 0755);
    mkdir("/e/a/b/c/d/e", 0755);
    close(open("/e/a/b/c/d/e/f", O_CREAT | O_RDWR, 0644));
    close(open("/t/d/f", O_CREAT | O_RDWR, 0644));
    close(open("/e/d/f", O_CREAT | O_RDWR, 0644));
    symlink("/e/d/f", "/e/l");
    dir = open("/e/d", O_RDONLY | O_DIRECTORY);

    TIME("getppid", getppid());
    TIME("open", close(open("/e/d/f", O_RDONLY)));
    TIME("stat", stat("/e/d/f", &st));
    TIME("fstatat", fstatat(dir, "f", &st, 0));
    TIME("deep", stat("/e/a/b/c/d/e/f", &st));
    TIME("link", stat("/e/l", &st));
    TIME("tmpfs", stat("/t/d/f", &st));
    TIME("proc", stat("/proc/self/status", &st));
    TIME("missing", stat("/e/d/none", &st));
    TIME("access", access("/e/d/f", R_OK));
    printf("TM end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
