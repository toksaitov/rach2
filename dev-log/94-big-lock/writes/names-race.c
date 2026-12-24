/*
 * names-race.c: as process 1 of a guest, listings and lookups of one directory
 * while others make, link, rename and remove names in it.
 *
 * A name that stays must be in every listing once and be found by each lookup;
 * a name that never was must not be found, and one a process has just made or
 * removed must be there or gone for that process. names-race.sh starts it. The
 * directory is on the ext2 of the disk, or on a tmpfs with the word on.tmpfs=1 on
 * the kernel's line.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>

#define STAY 1500  /* the names that stay */
#define SECONDS 6
#define CHANGERS 2
#define LISTERS 2
#define FINDERS 2

struct entry {
    uint64_t ino;
    int64_t off;
    unsigned short len;
    unsigned char type;
    char name[];
};

static struct shared {
    int stop;
    long failed, calls[CHANGERS + LISTERS + FINDERS], entries;
    double longest[CHANGERS + LISTERS + FINDERS]; /* ms, a round of calls */
} *shared;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void fail(const char *what, const char *name, long got)
{
    if (__sync_fetch_and_add(&shared->failed, 1) < 10) {
        printf("names-race: %s: %s: %ld\n", what, name, got);
    }
}

/** The name that stays with number `i`, of 6 to 86 bytes. */
static char *stay(char *name, int i)
{
    int n = sprintf(name, "s%04d-", i), pad = i * 37 % 81;

    memset(name + n, 'a' + i % 26, pad);
    name[n + pad] = 0;
    return name;
}

static void make(const char *name)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);

    if (fd < 0) {
        fail("create", name, errno);
    } else {
        close(fd);
    }
}

static void is(const char *name, int want)
{
    struct stat st;
    int rc = lstat(name, &st) ? errno : 0;

    if (rc != want) {
        fail(want ? "found" : "not found", name, rc);
    }
}

/** Make, link, rename and remove names of its own, 40 at a time. */
static void change(int me, unsigned r)
{
    char a[128], b[128], c[128];
    int i;

    for (i = 0; i < 40; i++) {
        int pad = (r + i * 13) % 90;

        sprintf(a, "t%d-%d-%0*d", me, i, pad + 1, 0);
        sprintf(b, "l%d-%d-%0*d", me, i, (pad * 7) % 90 + 1, 0);
        make(a);
        is(a, 0);
        if (link(a, b)) {
            fail("link", b, errno);
        }
        is(b, 0);
    }
    for (i = 0; i < 40; i++) {
        int pad = (r + i * 13) % 90;

        sprintf(a, "t%d-%d-%0*d", me, i, pad + 1, 0);
        sprintf(b, "l%d-%d-%0*d", me, i, (pad * 7) % 90 + 1, 0);
        sprintf(c, "r%d-%d-%0*d", me, i, (pad * 3) % 90 + 1, 0);
        if (rename(a, c)) {
            fail("rename", c, errno);
        }
        is(a, ENOENT);
        is(c, 0);
        if (unlink(b) || unlink(c)) {
            fail("unlink", c, errno);
        }
        is(b, ENOENT);
        is(c, ENOENT);
    }
}

/** One listing with a buffer of `size` bytes. */
static void list(int size)
{
    static char buf[65536] __attribute__((aligned(8)));
    static unsigned char seen[STAY];
    char name[128];
    int fd = open(".", O_RDONLY | O_DIRECTORY), n, i, k;

    memset(seen, 0, sizeof(seen));
    while ((n = syscall(SYS_getdents64, fd, buf, size)) > 0) {
        for (i = 0; i < n;) {
            struct entry *e = (void *)(buf + i);

            if (e->name[0] == 's') {
                k = atoi(e->name + 1);
                if (k < 0 || k >= STAY || strcmp(stay(name, k), e->name) || e->type != DT_REG) {
                    fail("a wrong entry", e->name, e->type);
                } else {
                    seen[k]++;
                }
            } else if (!strchr("tlr.", e->name[0])) {
                fail("a strange entry", e->name, e->type);
            }
            i += e->len;
            shared->entries++;
        }
    }
    if (n < 0) {
        fail("getdents", ".", errno);
    }
    close(fd);
    for (i = 0; i < STAY; i++) {
        if (seen[i] != 1) {
            fail("times listed", stay(name, i), seen[i]);
        }
    }
}

static void run(int me)
{
    static const int sizes[] = {300, 4096, 32768, 1000, 65536};
    unsigned r = me * 7919 + 1;
    char name[128];
    int i;

    while (!shared->stop) {
        double t = now();

        r = r * 1103515245u + 12345;
        if (me < CHANGERS) {
            change(me, (r >> 8) % 1000);
        } else if (me < CHANGERS + LISTERS) {
            list(sizes[(r >> 8) % 5]);
        } else {
            for (i = 0; i < 100; i++) {
                r = r * 1103515245u + 12345;
                is(stay(name, (r >> 8) % STAY), 0);
                sprintf(name, "absent-%u", r);
                is(name, ENOENT);
            }
        }
        shared->calls[me]++;
        t = now() - t;
        shared->longest[me] = t > shared->longest[me] ? t : shared->longest[me];
    }
    _exit(0);
}

/** Whether the kernel's line asks for a tmpfs. */
static int in_memory(void)
{
    char line[1024] = "";
    int fd = open("/proc/cmdline", O_RDONLY);

    if (fd >= 0) {
        line[read(fd, line, sizeof(line) - 1)] = 0;
        close(fd);
    }
    return strstr(line, "on.tmpfs=1") != NULL;
}

int main(void)
{
    const char *dev, *type = "ext2";
    char name[128];
    int i;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mkdir("/proc", 0555);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    i = open("/dev/console", O_RDWR);
    if (i >= 0) {
        dup2(i, 1);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < 32; i++) {
        int fd;

        sprintf(name, "/m/%d.ko", i);
        fd = open(name, O_RDONLY);
        if (fd >= 0) {
            syscall(SYS_finit_module, fd, "", 0);
            close(fd);
        }
    }
    dev = access("/m", F_OK) ? "/dev/disk0" : "/dev/vda";
    if (in_memory()) {
        dev = type = "tmpfs";
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount(dev, "/mnt", type, 0, NULL) || mkdir("/mnt/d", 0755) || chdir("/mnt/d")) {
        printf("names-race: volume: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    for (i = 0; i < STAY; i++) {
        make(stay(name, i));
    }
    /* A new mount, whose directory has no summaries yet. */
    if (type != dev &&
        (chdir("/") || umount("/mnt") || mount(dev, "/mnt", type, 0, NULL) || chdir("/mnt/d"))) {
        fail("mount again", "/mnt", errno);
    }
    for (i = 0; i < CHANGERS + LISTERS + FINDERS; i++) {
        if (fork() == 0) {
            run(i);
        }
    }
    sleep(SECONDS);
    shared->stop = 1;
    while (wait(NULL) > 0) {
    }
    list(4096);
    if (chdir("/") || umount("/mnt")) {
        fail("umount", "/mnt", errno);
    }
    printf("names-race: changes %ld %ld, listings %ld %ld, lookups %ld %ld hundred, %ld entries\n",
           shared->calls[0], shared->calls[1], shared->calls[2], shared->calls[3], shared->calls[4],
           shared->calls[5], shared->entries);
    printf("names-race: longest round, ms: %.0f %.0f, %.1f %.1f, %.1f %.1f\n", shared->longest[0],
           shared->longest[1], shared->longest[2], shared->longest[3], shared->longest[4],
           shared->longest[5]);
    printf("names-race: %s: failed %ld\n", "done", shared->failed);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
