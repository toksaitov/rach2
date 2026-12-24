/* four: as process 1 of a guest, open with close and stat by one, two and four
 * processes at once, each on a processor of its own, on files in directories
 * of their own and in one directory: the least and the middle of 60 rounds,
 * in ns for one call. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 60
#define CALLS  1000

static struct shared {
    volatile int in[ROUNDS + 1];
    float took[4][ROUNDS];
} *sh;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

static int less(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return x < y ? -1 : x > y;
}

static void meet(int r, int n)
{
    __sync_fetch_and_add(&sh->in[r], 1);
    while (sh->in[r] < n) {
    }
}

static void run(const char *what, int op, int same, int n)
{
    float all[ROUNDS];
    int p, r, i;

    memset(sh, 0, sizeof(*sh));
    for (p = 0; p < n; p++) {
        if (fork() == 0) {
            char path[64];
            struct stat st;
            cpu_set_t set;
            int dir;

            CPU_ZERO(&set);
            CPU_SET(p, &set);
            sched_setaffinity(0, sizeof(set), &set);
            snprintf(path, sizeof(path), "/w/dir%d/some-file%d", same ? 0 : p, p);
            dir = open("/w", O_PATH | O_DIRECTORY);
            for (r = 0; r < ROUNDS; r++) {
                double t;

                meet(r, n);
                t = now();
                for (i = 0; i < CALLS; i++) {
                    switch (op) {
                    case 0:
                        syscall(SYS_close, syscall(SYS_open, path, O_RDONLY));
                        break;
                    case 1:
                        syscall(SYS_close, syscall(SYS_openat, dir, path + 3, O_RDONLY));
                        break;
                    case 2:
                        syscall(SYS_close, syscall(SYS_open, path, O_PATH));
                        break;
                    default:
                        stat(path, &st);
                    }
                }
                sh->took[p][r] = (float)((now() - t) / CALLS);
            }
            _exit(0);
        }
    }
    while (wait(NULL) > 0) {
    }
    for (r = 0; r < ROUNDS; r++) {
        all[r] = 0;
        for (p = 0; p < n; p++) {
            all[r] += sh->took[p][r] / n;
        }
    }
    qsort(all, ROUNDS, sizeof(all[0]), less);
    printf("four: %-7s %-9s %d at once %5.0f %5.0f\n", what, same ? "one dir" : "own dirs", n, all[0], all[ROUNDS / 2]);
}

int main(void)
{
    static const char *const what[] = {"open", "openat", "O_PATH", "stat"};
    int fd, i, op, same, n;
    char path[64];

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 && mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
    }
    if (chroot("/mnt") != 0 || chdir("/") != 0) {
        printf("four: no chroot\n");
    }
    mkdir("/w", 0755);
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "/w/dir%d", i);
        mkdir(path, 0755);
        snprintf(path, sizeof(path), "/w/dir%d/some-file%d", i, i);
        close(open(path, O_CREAT | O_WRONLY, 0644));
        snprintf(path, sizeof(path), "/w/dir0/some-file%d", i);
        close(open(path, O_CREAT | O_WRONLY, 0644));
    }
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (op = 0; op < 4; op++) {
        for (same = 0; same < 2; same++) {
            for (n = same ? 4 : 1; n <= 4; n *= 2) {
                run(what[op], op, same, n);
            }
        }
    }
    printf("four: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
