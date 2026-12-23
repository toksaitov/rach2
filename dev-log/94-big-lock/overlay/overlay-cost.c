/*
 * overlay-cost.c: as process 1 of a guest, what a call costs on a file of an
 * overlay, and on the same file without one.
 *
 * The lower layer is on the guest's ext2 disk and the changes go to a tmpfs, as
 * in the start of Steam that task 6921 is about, or with the word up=ext2 to the
 * disk as well. Each row is the best of ROUNDS rounds, in nanoseconds a call;
 * a row that says "first" is the first pass after the mount. A program of
 * PROCESSES processes gives the time of a call while all of them make it, each
 * on files of its own. On Rach2 the last column is how often a call took the
 * big lock, from debugfs's bkl/calls. overlay-cost.sh starts it.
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
#define ROUNDS    15
#define DIRS      32 /* the directories with files, one eighth a process's own */
#define FILES     64 /* the files of one of them */
#define MANY      4000 /* the names of a large directory */
#define LARGE     2000 /* the names of each layer of a large directory that is merged */
#define PAGES     256 /* the pages of the file that is mapped */
#define DEEP      "home/player/.local/share/games/runtime/amd64" /* and the directory */

struct shared {
    volatile int met, go;
    volatile long took[PROCESSES];
};
static struct shared *shared;
static char prefix[64]; /* where the files are looked for */
static int counted;     /* bkl/calls is there */

static void must(int ok, const char *what)
{
    if (!ok) {
        printf("overlay-cost: stop: %s: %s\n", what, strerror(errno));
        sync();
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

/** Zero the counts of the big lock. */
static void count_start(void)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);

    counted = fd >= 0;
    if (fd >= 0) {
        must(write(fd, "0\n", 2) == 2, "zero the counts");
        close(fd);
    }
}

/** The holds of the big lock by system calls and page faults since then. */
static long count_end(void)
{
    char kind[32], line[256];
    long number, calls, wall, holds, sum = 0;
    FILE *f;

    if (!counted) {
        return 0;
    }
    f = fopen("/sys/kernel/debug/bkl/calls", "r");
    must(f != NULL, "read the counts");
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%31s %ld %ld %ld %ld", kind, &number, &calls, &wall, &holds) == 5 &&
            (strcmp(kind, "syscall") == 0 || (strcmp(kind, "vector") == 0 && number == 14))) {
            sum += holds;
        }
    }
    fclose(f);
    return sum;
}

static void name_of(char *path, int d, int f)
{
    sprintf(path, "%s/" DEEP "/part-%02d/library-%03d.so", prefix, d, f);
}

/* The kinds of call. Each makes its calls once over the directories from `d`
 * to `end` and returns how many it made. */
static char paths[DIRS * FILES][160], missing[DIRS * FILES][160];

static long do_stat(int d, int end)
{
    struct stat st;
    int i;

    for (i = d * FILES; i < end * FILES; i++) {
        if (stat(paths[i], &st) != 0) {
            return -1;
        }
    }
    return (long)(end - d) * FILES;
}
static long do_access(int d, int end)
{
    int i;

    for (i = d * FILES; i < end * FILES; i++) {
        if (access(paths[i], R_OK) != 0) {
            return -1;
        }
    }
    return (long)(end - d) * FILES;
}
static long do_missing(int d, int end)
{
    struct stat st;
    int i;

    for (i = d * FILES; i < end * FILES; i++) {
        if (stat(missing[i], &st) == 0 || errno != ENOENT) {
            return -1;
        }
    }
    return (long)(end - d) * FILES;
}
static long do_open(int d, int end)
{
    int i, fd;

    for (i = d * FILES; i < end * FILES; i++) {
        fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return -1;
        }
        close(fd);
    }
    return (long)(end - d) * FILES;
}
static long do_read(int d, int end)
{
    static char b[4096];
    int fd = open(paths[d * FILES], O_RDONLY), i;

    (void)end;
    for (i = 0; i < 2000; i++) {
        if (pread(fd, b, sizeof(b), 0) != sizeof(b)) {
            return -1;
        }
    }
    close(fd);
    return 2000;
}
/** Read the directory `name` once with a buffer of `size` bytes: its entries,
 * or -1. */
static long list(const char *name, unsigned size)
{
    static char b[32768];
    char dir[160];
    int fd;
    long n, at, entries = 0;

    sprintf(dir, "%s/" DEEP "/%s", prefix, name);
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        return -1;
    }
    while ((n = syscall(SYS_getdents64, fd, b, size)) > 0) {
        for (at = 0; at < n; at += *(unsigned short *)(b + at + 16)) {
            entries++;
        }
    }
    close(fd);
    return n < 0 ? -1 : entries;
}
static long do_list(int d, int end)
{
    char dir[32];
    int i;

    for (i = d; i < end; i++) {
        sprintf(dir, "part-%02d", i);
        if (list(dir, 8192) != FILES + 2) {
            return -1;
        }
    }
    return end - d;
}
static long do_list_merged(int d, int end)
{
    int i;

    for (i = d; i < end; i++) {
        if (list("both", 8192) != (strcmp(prefix, "/tmp/merged") ? FILES : 2 * FILES) + 2) {
            return -1;
        }
    }
    return end - d;
}
static long do_list_many(int d, int end)
{
    (void)d;
    (void)end;
    return list("many", 32768) == MANY + 2 ? MANY : -1;
}
static long do_list_large(int d, int end)
{
    int names = strcmp(prefix, "/tmp/merged") ? LARGE : 2 * LARGE;

    (void)d;
    (void)end;
    return list("large", 32768) == names + 2 ? names : -1;
}
static long do_list_same(int d, int end)
{
    (void)d;
    (void)end;
    return list("same", 32768) == LARGE + 2 ? LARGE : -1;
}
static long do_map(int d, int end)
{
    char path[160];
    volatile char *p;
    int fd, i, k, sum = 0;

    (void)end;
    sprintf(path, "%s/" DEEP "/big-%d", prefix, d / (DIRS / PROCESSES));
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    for (k = 0; k < 4; k++) {
        p = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            return -1;
        }
        for (i = 0; i < PAGES; i++) {
            sum += p[i * 4096];
        }
        munmap((void *)p, PAGES * 4096);
    }
    close(fd);
    return sum == 4 * PAGES ? 4 * PAGES : -1;
}
static long do_program(int d, int end)
{
    char path[160];
    int i, st;
    pid_t pid;

    (void)d;
    (void)end;
    sprintf(path, "%s/" DEEP "/program", prefix);
    for (i = 0; i < 20; i++) {
        pid = vfork();
        if (pid == 0) {
            execl(path, "program", "end", (char *)NULL);
            _exit(1);
        }
        if (waitpid(pid, &st, 0) != pid || st != 0) {
            return -1;
        }
    }
    return 20;
}

static const struct {
    const char *name;
    long (*call)(int d, int end);
    int first; /* the first pass after the mount, once */
    int many;  /* with PROCESSES processes too */
} kinds[] = {
    {"stat, first", do_stat, 1, 0},
    {"stat", do_stat, 0, 1},
    {"access", do_access, 0, 0},
    {"open, close", do_open, 0, 1},
    {"stat of no file, first", do_missing, 1, 0},
    {"stat of no file", do_missing, 0, 1},
    {"read 4096 bytes", do_read, 0, 1},
    {"list 64 names", do_list, 0, 0},
    {"list 64 names of each layer", do_list_merged, 0, 0},
    {"list 4000 names, a name", do_list_many, 0, 0},
    {"list 2000 names of each layer, a name", do_list_large, 0, 0},
    {"list 2000 names, the same in each layer, a name", do_list_same, 0, 0},
    {"map 1 MiB, a page", do_map, 0, 1},
    {"program", do_program, 0, 1},
};

/** One round of `kind` by `all` processes: the nanoseconds of a call. */
static long round_of(int kind, int all)
{
    long start, n, worst = 0;
    int i;

    if (all == 1) {
        start = now();
        n = kinds[kind].call(0, DIRS / PROCESSES);
        start = now() - start;
        must(n > 0, kinds[kind].name);
        return start / n;
    }
    shared->met = shared->go = 0;
    for (i = 0; i < all; i++) {
        if (fork() == 0) {
            __sync_fetch_and_add(&shared->met, 1);
            while (!shared->go) {
            }
            start = now();
            n = kinds[kind].call(i * (DIRS / PROCESSES), (i + 1) * (DIRS / PROCESSES));
            shared->took[i] = n > 0 ? (now() - start) / n : -1;
            _exit(0);
        }
    }
    while (shared->met != all) {
        sched_yield();
    }
    shared->go = 1;
    for (i = 0; i < all; i++) {
        must(wait(NULL) > 0, "wait");
    }
    for (i = 0; i < all; i++) {
        must(shared->took[i] > 0, kinds[kind].name);
        worst = shared->took[i] > worst ? shared->took[i] : worst;
    }
    return worst;
}

static void measure(const char *place, const char *at)
{
    long best, one, holds, calls;
    int k, r, all, i;

    strcpy(prefix, at);
    for (i = 0; i < DIRS * FILES; i++) {
        name_of(paths[i], i / FILES, i % FILES);
        sprintf(missing[i], "%s/" DEEP "/part-%02d/nothing-%03d.so", prefix, i / FILES, i % FILES);
    }
    for (k = 0; k < (int)(sizeof(kinds) / sizeof(kinds[0])); k++) {
        for (all = 1; all <= (kinds[k].many ? PROCESSES : 1); all += PROCESSES - 1) {
            best = 0;
            for (r = 0; r < (kinds[k].first ? 1 : ROUNDS); r++) {
                one = round_of(k, all);
                best = r == 0 || one < best ? one : best;
            }
            holds = calls = 0;
            if (all == 1 && !kinds[k].first) {
                count_start();
                calls = kinds[k].call(0, DIRS / PROCESSES);
                holds = count_end();
            }
            printf("COST|%s|%d|%s|%ld|", place, all, kinds[k].name, best);
            if (calls > 0 && counted) {
                printf("%.2f\n", (double)holds / (double)calls);
            } else {
                printf("\n");
            }
        }
    }
}

static void put(const char *path, int bytes, int mode)
{
    static char b[4096];
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);

    must(fd >= 0, path);
    memset(b, 1, sizeof(b));
    for (; bytes > 0; bytes -= 4096) {
        must(write(fd, b, sizeof(b)) == sizeof(b), path);
    }
    close(fd);
}
static void copy(const char *from, const char *to)
{
    static char b[65536];
    int in = open(from, O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    long n;

    must(in >= 0 && out >= 0, to);
    while ((n = read(in, b, sizeof(b))) > 0) {
        must(write(out, b, (size_t)n) == n, to);
    }
    close(in);
    close(out);
}
static void make_dirs(const char *root)
{
    char path[200];
    char *p;

    sprintf(path, "%s/" DEEP "/", root);
    for (p = path + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = 0;
        must(mkdir(path, 0755) == 0 || errno == EEXIST, path);
        *p = '/';
    }
}

/** The large directories of the layer `root`: one with names of its own, which
 * begin with `own`, and one whose names every layer has. */
static void make_large(const char *root, const char *own)
{
    char path[256];
    int f;

    sprintf(path, "%s/" DEEP "/large", root);
    must(mkdir(path, 0755) == 0, path);
    sprintf(path, "%s/" DEEP "/same", root);
    must(mkdir(path, 0755) == 0, path);
    for (f = 0; f < LARGE; f++) {
        sprintf(path, "%s/" DEEP "/large/%s-%05d", root, own, f);
        put(path, 0, 0644);
        sprintf(path, "%s/" DEEP "/same/name-%05d", root, f);
        put(path, 0, 0644);
    }
}

int main(int argc, char **argv)
{
    char line[1024] = "", path[256], options[256];
    const char *up = "/mem", *disk = "/dev/disk0";
    int fd, d, f;

    if (argc > 1 && strcmp(argv[1], "end") == 0) {
        return 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (access("/dev/disk0", F_OK) != 0) {
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        disk = "/dev/vda";
    }
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    must(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "command line");
    close(fd);
    mkdir("/tmp", 0755);
    must(mount("tmpfs", "/tmp", "tmpfs", 0, "size=128m") == 0, "tmpfs");
    must(mkdir("/tmp/back", 0755) == 0 && mkdir("/tmp/mem", 0755) == 0 &&
             mkdir("/tmp/merged", 0755) == 0, "directories");
    must(chdir("/tmp") == 0, "chdir");
    if (strstr(line, "up=ext2")) {
        up = "/back";
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    must(shared != MAP_FAILED, "mmap");
    must(mount(disk, "/tmp/back", "ext2", 0, NULL) == 0, "mount the disk");
    make_dirs("/tmp/back/low");
    for (d = 0; d < DIRS; d++) {
        sprintf(path, "/tmp/back/low/" DEEP "/part-%02d", d);
        must(mkdir(path, 0755) == 0, path);
        for (f = 0; f < FILES; f++) {
            sprintf(path, "/tmp/back/low/" DEEP "/part-%02d/library-%03d.so", d, f);
            put(path, 4096, 0755);
        }
    }
    for (d = 0; d < PROCESSES; d++) {
        sprintf(path, "/tmp/back/low/" DEEP "/big-%d", d);
        put(path, PAGES * 4096, 0755);
    }
    copy("/proc/self/exe", "/tmp/back/low/" DEEP "/program");
    must(mkdir("/tmp/back/low/" DEEP "/many", 0755) == 0, "many");
    for (f = 0; f < MANY; f++) {
        sprintf(path, "/tmp/back/low/" DEEP "/many/name-%05d", f);
        put(path, 0, 0644);
    }
    must(mkdir("/tmp/back/low/" DEEP "/both", 0755) == 0, "both");
    for (f = 0; f < FILES; f++) {
        sprintf(path, "/tmp/back/low/" DEEP "/both/low-%03d", f);
        put(path, 0, 0644);
    }
    make_large("/tmp/back/low", "low");
    must(umount("/tmp/back") == 0 && mount(disk, "/tmp/back", "ext2", 0, NULL) == 0, "mount again");
    must(mount("tmpfs", "/tmp/mem", "tmpfs", 0, NULL) == 0, "tmpfs");
    sprintf(path, "/tmp%s/up", up);
    must(mkdir(path, 0755) == 0, path);
    /* The directories down to the files are in both layers, as those a
     * program has written to are. */
    make_dirs(path);
    sprintf(path, "/tmp%s/up/" DEEP "/both", up);
    must(mkdir(path, 0755) == 0, path);
    for (f = 0; f < FILES; f++) {
        sprintf(path, "/tmp%s/up/" DEEP "/both/up-%03d", up, f);
        put(path, 0, 0644);
    }
    sprintf(path, "/tmp%s/up", up);
    make_large(path, "up");
    sprintf(path, "/tmp%s/work", up);
    must(mkdir(path, 0755) == 0, path);
    sprintf(options, "lowerdir=/tmp/back/low,upperdir=/tmp%s/up,workdir=/tmp%s/work", up, up);

    measure("none", "/tmp/back/low");
    must(mount("overlay", "/tmp/merged", "overlay", 0, options) == 0, "mount the overlay");
    measure("overlay", "/tmp/merged");
    must(umount("/tmp/merged") == 0, "unmount the overlay");
    printf("overlay-cost: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
