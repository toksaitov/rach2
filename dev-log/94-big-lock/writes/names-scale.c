/*
 * names-scale.c: as process 1 of a guest, the time of a call that makes,
 * renames, removes or lists names, for one process and for four at once.
 *
 * Each process works in directories of its own, and all of them list one
 * directory. Four processes that wait for nothing of each other need the time
 * of one for each call, on four processors. names-scale.sh starts it.
 *
 * Words on the kernel's line: `ns.rounds=N` runs each table N times and prints
 * the median of each figure, `ns.only=TYPE` takes that type of volume alone,
 * and `ns.profile=K` has our kernel sample itself during calls of kind K, from
 * 0, of four processes, and leaves the samples in the volume's file `profile`.
 */

#define _GNU_SOURCE
#include <errno.h>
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

#define PROCESSES 4
#define DIRS 8         /* the directories of one process, of each kind */
#define NAMES 2000     /* the calls of each kind in one process */
#define SUBDIRS 1000   /* and of mkdir and rmdir */
#define LISTED 40      /* the files in the directory that all of them list */
#define MODULES 32     /* at most so many modules of Linux in /m */
#define ROUNDS 99      /* the most rounds of a table */
#define SAMPLER "/sys/kernel/debug/profile"

/* What the processes share: how many have come to the start of a kind of call,
 * how many calls failed, and each one's microseconds for a call. */
struct shared {
    int met;
    int sampled; /* how many have ended the kind of call that is sampled */
    int failed;
    double took[PROCESSES][8];
};
static struct shared *shared;

/* What the kernel's line asks for. */
static int rounds = 1, profiled = -1;
static char only[16];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** Call number `i` of process `me` for each kind: 0, or -1 for a failure.
 * The path is made here too, which costs the same on every kernel. */
static int do_create(int me, int i, int list)
{
    char path[64];
    int fd;

    (void)list;
    snprintf(path, sizeof(path), "p%d/d%d/name-%d", me, i % DIRS, i);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    return fd < 0 ? -1 : close(fd);
}

static int do_link(int me, int i, int list)
{
    char from[64], to[64];

    (void)list;
    snprintf(from, sizeof(from), "p%d/d%d/name-%d", me, i % DIRS, i);
    snprintf(to, sizeof(to), "p%d/e%d/link-%d", me, i % DIRS, i);
    return link(from, to);
}

static int do_rename(int me, int i, int list)
{
    char from[64], to[64];

    (void)list;
    snprintf(from, sizeof(from), "p%d/e%d/link-%d", me, i % DIRS, i);
    snprintf(to, sizeof(to), "p%d/e%d/move-%d", me, i % DIRS, i);
    return rename(from, to);
}

static int do_unlink_one(int me, int i, int list)
{
    char path[64];

    (void)list;
    snprintf(path, sizeof(path), "p%d/e%d/move-%d", me, i % DIRS, i);
    return unlink(path);
}

static int do_unlink_last(int me, int i, int list)
{
    char path[64];

    (void)list;
    snprintf(path, sizeof(path), "p%d/d%d/name-%d", me, i % DIRS, i);
    return unlink(path);
}

static int do_mkdir(int me, int i, int list)
{
    char path[64];

    (void)list;
    snprintf(path, sizeof(path), "p%d/d%d/dir-%d", me, i % DIRS, i);
    return mkdir(path, 0755);
}

static int do_rmdir(int me, int i, int list)
{
    char path[64];

    (void)list;
    snprintf(path, sizeof(path), "p%d/d%d/dir-%d", me, i % DIRS, i);
    return rmdir(path);
}

static int do_list(int me, int i, int list)
{
    char entries[8192];

    (void)me;
    (void)i;
    lseek(list, 0, SEEK_SET);
    return syscall(SYS_getdents64, list, entries, sizeof(entries)) > 0 ? 0 : -1;
}

/* The kinds of call, in the order they run: each finds what an earlier one
 * made. */
static const struct {
    const char *name;
    int (*call)(int me, int i, int list);
    int calls;
} kinds[] = {
    {"create, close", do_create, NAMES},
    {"link", do_link, NAMES},
    {"rename, two names", do_rename, NAMES},
    {"unlink, one of two", do_unlink_one, NAMES},
    {"unlink, the last", do_unlink_last, NAMES},
    {"mkdir", do_mkdir, SUBDIRS},
    {"rmdir", do_rmdir, SUBDIRS},
    {"list one directory", do_list, NAMES},
};
#define KINDS (int)(sizeof(kinds) / sizeof(kinds[0]))

/** Start the kernel's samples of itself. */
static void sample_start(void)
{
    FILE *f = fopen(SAMPLER, "w");

    if (!f || fputs("kernel", f) < 0 || fclose(f) != 0) {
        printf("%s: %s\n", SAMPLER, strerror(errno));
    }
}

/** Add the samples since `sample_start` to the volume's file `profile`. */
static void sample_keep(void)
{
    FILE *from = fopen(SAMPLER, "r"), *to = fopen("/tmp/profile", "a");
    char line[256];

    while (from && to && fgets(line, sizeof(line), from)) {
        fputs(line, to);
    }
    if (from) {
        fclose(from);
    }
    if (to) {
        fclose(to);
    }
}

/** The work of process `me` of `all`: every kind begins once all are there. */
static void work(int me, int all)
{
    int list = open("list", O_RDONLY | O_DIRECTORY), k, i;

    for (k = 0; k < KINDS; k++) {
        int sampled = k == profiled && all > 1;
        double start;

        if (sampled && me == 0) {
            sample_start();
        }
        __sync_fetch_and_add(&shared->met, 1);
        while (__sync_fetch_and_add(&shared->met, 0) < all * (k + 1)) {
            sched_yield();
        }
        start = now();
        for (i = 0; i < kinds[k].calls; i++) {
            if (kinds[k].call(me, i, list) != 0) {
                __sync_fetch_and_add(&shared->failed, 1);
            }
        }
        shared->took[me][k] = (now() - start) / kinds[k].calls;
        if (sampled) {
            __sync_fetch_and_add(&shared->sampled, 1);
            while (me == 0 && __sync_fetch_and_add(&shared->sampled, 0) < all) {
                sched_yield();
            }
            if (me == 0) {
                sample_keep();
            }
        }
    }
}

/** Make or remove the directories of `all` processes. */
static void directories(int all, int make)
{
    char path[64];
    int me, i;

    for (me = 0; me < all; me++) {
        snprintf(path, sizeof(path), "p%d", me);
        if (make) {
            mkdir(path, 0755);
        }
        for (i = 0; i < 2 * DIRS; i++) {
            snprintf(path, sizeof(path), "p%d/%c%d", me, i % 2 ? 'e' : 'd', i / 2);
            if (make) {
                mkdir(path, 0755);
            } else {
                rmdir(path);
            }
        }
        if (!make) {
            snprintf(path, sizeof(path), "p%d", me);
            rmdir(path);
        }
    }
}

/** Run `all` processes and put the slowest one's time of each kind in `took`. */
static void run(int all, double *took)
{
    int me, k;

    memset(shared, 0, sizeof(*shared));
    directories(all, 1);
    sync();
    for (me = 0; me < all; me++) {
        if (fork() == 0) {
            work(me, all);
            _exit(0);
        }
    }
    while (wait(NULL) > 0) {
    }
    for (k = 0; k < KINDS; k++) {
        took[k] = 0;
        for (me = 0; me < all; me++) {
            took[k] = shared->took[me][k] > took[k] ? shared->took[me][k] : took[k];
        }
    }
    if (shared->failed) {
        printf("%d calls of %d processes failed\n", shared->failed, all);
    }
    directories(all, 0);
}

/** Copy the file `from` to `to`: 0, or -1. */
static int copy(const char *from, const char *to)
{
    char bytes[65536];
    int in = open(from, O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    ssize_t n;

    while ((n = read(in, bytes, sizeof(bytes))) > 0) {
        if (write(out, bytes, n) != n) {
            n = -1;
            break;
        }
    }
    close(in);
    return close(out) == 0 && n == 0 ? 0 : -1;
}

static int larger(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x > y ? 1 : x < y ? -1 : 0;
}

/** The median of kind `k` in the `rounds` rows of `took`. */
static double median(double took[][KINDS], int k)
{
    double sorted[ROUNDS];
    int i;

    for (i = 0; i < rounds; i++) {
        sorted[i] = took[i][k];
    }
    qsort(sorted, rounds, sizeof(sorted[0]), larger);
    return sorted[rounds / 2];
}

/** Mount `dev` as `type`, measure there and print the table. */
static void volume(const char *dev, const char *type)
{
    static double one[ROUNDS][KINDS], four[ROUNDS][KINDS];
    char path[64];
    int i;

    if (only[0] && strcmp(only, type) != 0) {
        return;
    }
    if (mount(dev, "/mnt", type, 0, NULL) != 0 || chdir("/mnt") != 0) {
        printf("%s: %s\n", type, strerror(errno));
        return;
    }
    mkdir("list", 0755);
    for (i = 0; i < LISTED; i++) {
        snprintf(path, sizeof(path), "list/file-%d", i);
        close(open(path, O_CREAT | O_WRONLY, 0644));
    }
    for (i = 0; i < rounds; i++) {
        run(1, one[i]);
        run(PROCESSES, four[i]);
    }
    printf("%s, microseconds a call: 1 process, %d processes\n", type, PROCESSES);
    for (i = 0; i < KINDS; i++) {
        printf("  %-20s %8.2f %8.2f\n", kinds[i].name, median(one, i), median(four, i));
    }
    if (profiled >= 0 && copy("/tmp/profile", "profile") != 0) {
        printf("profile: %s\n", strerror(errno));
    }
    if (chdir("/") != 0 || umount("/mnt") != 0) {
        printf("%s: umount: %s\n", type, strerror(errno));
    }
}

/** Take the words `ns.` of the kernel's line. */
static void words(void)
{
    char line[1024] = "", *word;
    int fd;

    mkdir("/proc", 0755);
    mount("none", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0 || read(fd, line, sizeof(line) - 1) < 0) {
        printf("/proc/cmdline: %s\n", strerror(errno));
    }
    for (word = strtok(line, " \n"); word; word = strtok(NULL, " \n")) {
        sscanf(word, "ns.rounds=%d", &rounds);
        sscanf(word, "ns.profile=%d", &profiled);
        sscanf(word, "ns.only=%15s", only);
    }
    rounds = rounds < 1 ? 1 : rounds > ROUNDS ? ROUNDS : rounds;
    if (profiled >= 0) {
        mkdir("/tmp", 0777);
        mkdir("/sys", 0755);
        mount("none", "/tmp", "tmpfs", 0, NULL);
        mount("none", "/sys", "sysfs", 0, NULL);
        if (mount("none", "/sys/kernel/debug", "debugfs", 0, NULL) != 0) {
            printf("debugfs: %s\n", strerror(errno));
        }
    }
}

/** Load Linux's modules /m/0.ko, /m/1.ko and so on; whether there is a /m. */
static int modules(void)
{
    char path[32];
    int i, fd;

    for (i = 0; i < MODULES; i++) {
        snprintf(path, sizeof(path), "/m/%d.ko", i);
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        if (syscall(SYS_finit_module, fd, "", 0) != 0 && errno != EEXIST) {
            printf("%s: %s\n", path, strerror(errno));
        }
        close(fd);
    }
    return access("/m", F_OK) == 0;
}

int main(void)
{
    int console;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        dup2(console, 1);
        dup2(console, 2);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    words();
    if (modules()) {
        volume("/dev/vda", "ext2");
        volume("/dev/vdb", "ext4");
    } else {
        volume("/dev/disk0", "ext2");
        volume("/dev/disk1", "ext4");
    }
    volume("none", "tmpfs");
    printf("names-scale: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
