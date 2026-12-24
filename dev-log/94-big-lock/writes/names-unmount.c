/*
 * names-unmount.c: as process 1 of a guest, unmount an ext2 volume while the
 * name cache gives up an old entry of it for a lookup on another volume.
 *
 * /dev/disk0 is mounted on /v and has some names in the cache; lookups of names
 * on /dev/disk1, on /w, fill the cache until those go. The kernel under test
 * keeps a small cache and holds the lookup that took the first out, before it
 * puts it (names-holds.py), so the other process sees the lookups stand still and
 * unmounts /v, while a third looks more names up, which gives up the rest of
 * /v's names. With LAZY defined, /v is unmounted lazily with a file open in it,
 * and the close of that file is what ends the volume.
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

#define NAMES 2000 /* a process looks up on /w */
#define KEPT  40   /* on /v */

static struct shared {
    volatile int looked, ended, unmounted;
} *shared;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** Print what the lock checker's kernel reported, if this is one. */
static void checker(void)
{
    char line[128];
    FILE *f = fopen("/proc/lockdep_stats", "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "reports:")) {
            printf("names-unmount: lock checker:%s", line);
        }
    }
}

static void must(int ok, const char *what)
{
    if (!ok) {
        printf("names-unmount: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}

static void look(void)
{
    char name[32];
    struct stat st;
    int i;

    for (i = 1; i <= NAMES; i++) {
        sprintf(name, "/w/n%d", i);
        shared->looked = i;
        must(stat(name, &st) != 0 && errno == ENOENT, name);
    }
    shared->ended = 1;
    _exit(0);
}

/** Look names up once the unmount waits, and say whether it still did. */
static void look_more(void)
{
    char name[32];
    struct stat st;
    int i;

    usleep(100000);
    for (i = 1; i <= NAMES; i++) {
        sprintf(name, "/w/m%d", i);
        must(stat(name, &st) != 0 && errno == ENOENT, name);
    }
    printf("names-unmount: %d more lookups ended, the unmount %s\n", NAMES,
           shared->unmounted ? "too" : "still waiting");
    _exit(0);
}

int main(void)
{
    double began;
    char name[32];
    int i, fd, rc, was, still = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    must(shared != MAP_FAILED, "mmap");
    must(mount("/dev/disk0", "/v", "ext2", 0, NULL) == 0, "mount /v");
    must(mount("/dev/disk1", "/w", "ext2", 0, NULL) == 0, "mount /w");
    for (i = 0; i < KEPT; i++) {
        sprintf(name, "/v/k%d", i);
        fd = open(name, O_CREAT | O_WRONLY, 0644);
        must(fd >= 0, name);
        close(fd);
    }
    if (fork() == 0) {
        look();
    }
    while (!shared->ended && still < 5) {
        was = shared->looked;
        usleep(10000);
        still = was != 0 && was == shared->looked ? still + 1 : 0;
    }
    if (fork() == 0) {
        look_more();
    }
#ifdef LAZY
    fd = open("/v/k0", O_RDONLY);
    must(fd >= 0 && umount2("/v", MNT_DETACH) == 0, "lazy unmount");
    began = now();
    rc = close(fd) != 0 ? errno : 0;
#else
    began = now();
    rc = umount("/v") != 0 ? errno : 0;
#endif
    shared->unmounted = 1;
    printf("names-unmount: %s name %d: the volume's end: %d after %.0f ms\n",
           shared->ended ? "no lookup held, at" : "a lookup held at", shared->looked, rc,
           now() - began);
    while (wait(NULL) > 0) {
    }
    checker();
    printf("names-unmount: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
