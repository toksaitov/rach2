/*
 * names-walk.c: as process 1 of a guest, unmount an ext2 volume while three
 * processes walk its names, plainly and lazily, and time each unmount and each
 * end of a last hold.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS  20
#define NAMES   40
#define WALKERS 3

static struct shared {
    volatile int stop, begun;
    volatile long walks, wrong;
    volatile double left; /* the longest end of a walker's last hold, in ms */
} *shared;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void must(int ok, const char *what)
{
    if (!ok) {
        printf("names-walk: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}

/** Walk the names below `dir` until told to stop; from inside the volume when
 * `inside`, and then leave it, timed. */
static void walk(const char *dir, int inside)
{
    char name[32], none[32];
    struct stat st;
    double began, took;
    int i = 0, fd;

    must(!inside || chdir("/v") == 0, "chdir");
    __atomic_add_fetch(&shared->begun, 1, __ATOMIC_SEQ_CST);
    while (!shared->stop) {
        sprintf(name, "%sk%d", dir, i++ % NAMES);
        sprintf(none, "%sx%d", dir, i % 500);
        if (stat(name, &st) != 0 && (inside || errno != ENOENT)) {
            __atomic_add_fetch(&shared->wrong, 1, __ATOMIC_SEQ_CST);
        }
        if (stat(none, &st) == 0 || errno != ENOENT) {
            __atomic_add_fetch(&shared->wrong, 1, __ATOMIC_SEQ_CST);
        }
        fd = open(name, O_RDONLY);
        if (fd >= 0) {
            close(fd);
        }
        __atomic_add_fetch(&shared->walks, 1, __ATOMIC_SEQ_CST);
    }
    if (inside) {
        began = now();
        must(chdir("/") == 0, "chdir /");
        took = now() - began;
        if (took > shared->left) {
            shared->left = took;
        }
    }
    _exit(0);
}

/** One round: the volume mounted, walked by three and unmounted. */
static void round_of(int lazy, double *most, int *busy)
{
    char name[32];
    double began, took;
    int i, fd, rc;

    must(mount("/dev/disk0", "/v", "ext2", 0, NULL) == 0, "mount /v");
    for (i = 0; i < NAMES; i++) {
        sprintf(name, "/v/k%d", i);
        fd = open(name, O_CREAT | O_WRONLY, 0644);
        must(fd >= 0, name);
        close(fd);
    }
    shared->stop = shared->begun = 0;
    for (i = 0; i < WALKERS; i++) {
        if (fork() == 0) {
            walk(lazy ? "" : "/v/", lazy);
        }
    }
    while (shared->begun < WALKERS) {
        usleep(1000);
    }
    usleep(5000);
    do {
        began = now();
        rc = umount2("/v", lazy ? MNT_DETACH : 0);
        took = now() - began;
        *busy += rc != 0;
        must(rc == 0 || errno == EBUSY, "umount");
        if (took > *most) {
            *most = took;
        }
    } while (rc != 0);
    usleep(5000);
    shared->stop = 1;
    while (wait(NULL) > 0) {
    }
}

int main(void)
{
    double most[2] = {0, 0};
    int busy[2] = {0, 0};
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    must(shared != MAP_FAILED, "mmap");
    for (i = 0; i < 2 * ROUNDS; i++) {
        round_of(i % 2, &most[i % 2], &busy[i % 2]);
    }
    printf("names-walk: umount: %d done, %d answered EBUSY, the longest took %.1f ms\n", ROUNDS,
           busy[0], most[0]);
    printf("names-walk: umount -l: %d done, the longest took %.1f ms, a last hold's end %.1f ms\n",
           ROUNDS, most[1], shared->left);
    printf("names-walk: done: %ld walks, wrong answers %ld\n", shared->walks, shared->wrong);
    reboot(RB_POWER_OFF);
    return 0;
}
