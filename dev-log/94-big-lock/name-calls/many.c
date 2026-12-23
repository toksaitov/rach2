/*
 * many.c: as process 1 of a guest, the time of a call on a name when the
 * names are many, as in a start of Steam, beside the time on one name again
 * and again: from the plain root and from a container's, whose root is a
 * tmpfs with the tree bound into it in a mount namespace of its own.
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIRS  300
#define FILES 60
#define NAMES (DIRS * FILES)
#define BATCH 1000
#define ALL   4 /* the processes at once */

enum { EMPTY, OPEN, OPENAT, STAT, LINK, NOLINK, NONE, OPS };
static const char *const what[OPS] = {"the name alone", "open, close", "open below a directory", "stat",
                                      "readlink", "readlink of a file", "access, none"};

static struct shared {
    int met;
    double took[ALL];
} *shared;
static int *order;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

static void name(char *out, const char *top, const char *kind, int i)
{
    sprintf(out, "%s/store/package-%d-of-many/lib/%s%d.so", top, i / FILES, kind, i % FILES);
}

/* One call of kind `op` on the name `i`: 0, or 1 for an answer that is wrong. */
static int call(int op, const char *top, int below, int i)
{
    char path[200], text[100];
    struct stat st;
    int fd;

    name(path, top, op == LINK ? "link" : op == NONE ? "none" : "file", i);
    switch (op) {
    case EMPTY:
        return path[0] == 0;
    case OPEN:
        fd = open(path, O_RDONLY | O_CLOEXEC);
        return fd < 0 || close(fd) != 0;
    case OPENAT:
        fd = openat(below, path + strlen(top) + 1, O_RDONLY | O_CLOEXEC);
        return fd < 0 || close(fd) != 0;
    case STAT:
        return stat(path, &st) != 0;
    case LINK:
        return readlink(path, text, sizeof(text)) <= 0;
    case NOLINK:
        return readlink(path, text, sizeof(text)) != -1 || errno != EINVAL;
    default:
        return access(path, F_OK) != -1 || errno != ENOENT;
    }
}

static void meet(int n)
{
    __atomic_add_fetch(&shared->met, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&shared->met, __ATOMIC_SEQ_CST) < n) {
        sched_yield();
    }
}

/* `n` processes make 36,000 calls of kind `op` each, on `many` names; the time
 * is that of the best 1000 of each, their mean. */
static void run(const char *where, const char *top, int op, int many, int n)
{
    double most = 0, begin = 0, least;
    int p, i, wrong = 0, count = 36000, below, st;

    shared->met = 0;
    for (p = 0; p < n; p++) {
        if (fork() == 0) {
            cpu_set_t set;

            CPU_ZERO(&set);
            CPU_SET(p, &set);
            sched_setaffinity(0, sizeof(set), &set);
            below = open(top, O_RDONLY | O_DIRECTORY);
            for (i = 0; i < 200; i++) {
                wrong += call(op, top, below, order[(i + p * 4500) % many]);
            }
            meet(n);
            least = 1e9;
            for (i = 0; i < count; i++) {
                if (i % BATCH == 0) {
                    begin = now();
                }
                wrong += call(op, top, below, order[(i + p * 4500) % many]);
                if (i % BATCH == BATCH - 1) {
                    begin = (now() - begin) / BATCH;
                    least = begin < least ? begin : least;
                }
            }
            shared->took[p] = least;
            _exit(wrong != 0);
        }
    }
    wrong = 0;
    for (p = 0; p < n; p++) {
        wait(&st);
        wrong += st != 0;
        most += shared->took[p] / n;
    }
    printf("many: %-9s %-22s %5d names %d at once %6.0f ns%s\n", where, what[op], many, n, most,
           wrong ? " WRONG" : "");
}

static void all(const char *where, const char *top)
{
    int op, i;

    for (op = 0; op < OPS; op++) {
        for (i = 0; i < NAMES; i++) {
            call(op, top, open(top, O_RDONLY | O_DIRECTORY), i) ? (void)0 : (void)0;
            close(3);
        }
        run(where, top, op, 1, 1);
        run(where, top, op, NAMES, 1);
        run(where, top, op, 1, ALL);
        run(where, top, op, NAMES, ALL);
    }
}

int main(void)
{
    char path[200];
    int i, j, fd, t;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fd > 2) {
        close(fd--);
    }
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
        printf("many: on a tmpfs\n");
    }
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    order = mmap(NULL, sizeof(int) * NAMES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1,
                 0);
    mkdir("/mnt/nix", 0755);
    mkdir("/mnt/nix/store", 0755);
    for (i = 0; i < NAMES; i++) {
        if (i % FILES == 0) {
            sprintf(path, "/mnt/nix/store/package-%d-of-many", i / FILES);
            mkdir(path, 0755);
            strcat(path, "/lib");
            mkdir(path, 0755);
        }
        name(path, "/mnt/nix", "file", i);
        close(open(path, O_CREAT | O_WRONLY, 0644));
        name(path, "/mnt/nix", "link", i);
        symlink("file1.so", path);
        order[i] = i;
    }
    srand(7);
    for (i = NAMES - 1; i > 0; i--) {
        j = rand() % (i + 1);
        t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    all("plain", "/mnt/nix");
    if (unshare(CLONE_NEWNS) != 0 || mkdir("/mnt/root", 0755) != 0 ||
        mount("tmpfs", "/mnt/root", "tmpfs", 0, NULL) != 0 || mkdir("/mnt/root/nix", 0755) != 0 ||
        mkdir("/mnt/root/nix/store", 0755) != 0 ||
        mount("/mnt/nix", "/mnt/root/nix", NULL, MS_BIND, NULL) != 0 ||
        mount("/mnt/nix/store", "/mnt/root/nix/store", NULL, MS_BIND, NULL) != 0 ||
        chroot("/mnt/root") != 0 || chdir("/") != 0) {
        printf("many: container: %s\n", strerror(errno));
    }
    all("container", "/nix");
    printf("many: done\n");
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
