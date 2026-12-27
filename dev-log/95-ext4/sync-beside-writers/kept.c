/* kept.c: the init of a guest that makes known changes in rounds, asks for them
 * to be on the disk, and marks the disk when the call has returned, for kept.py
 * to look at what a cut of the power there would leave. The kernel's line says
 * how:
 *
 *   k.fs=TYPE    the type of the volume, ext4 unless given
 *   k.over=HOW   where the caller works: `plain`, in the volume; `overlay`, in an
 *                overlay with its upper layer there, whose syncfs it calls;
 *                `upper`, in that overlay with the syncfs of the volume; `loop`,
 *                in a volume in a file of the volume, on a loop device
 *   k.call=CALL  `syncfs`, or `msync` of the mapped file with an fsync of the
 *                directory and of each other file
 *   k.time=N     tenths of a second, 60 unless given
 *   k.refuse     the last write is one that the disk refuses (refuse.c)
 *
 * Two programs rewrite a file, two make, rename and remove files, and two store
 * in the caller's own mapped pages meanwhile. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define PAGES 1024 /* of the mapped file */
#define OWN   64   /* pages of it the caller stores in, every sixteenth */

static char line[1024];
static uint32_t page[1024] __attribute__((aligned(4096)));

static void bad(const char *what)
{
    printf("KEPT BAD %s: %s\n", what, strerror(errno));
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Write `count` pages of the number `n` to `path`; the descriptor. */
static int put(const char *path, uint32_t n, uint32_t count)
{
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    uint32_t i;

    for (i = 0; i < 1024; i++) {
        page[i] = n;
    }
    for (i = 0; i < count; i++) {
        if (pwrite(fd, page, 4096, (off_t)i * 4096) != 4096) {
            bad(path);
        }
    }
    return fd;
}

static void stream(int me)
{
    static char data[1 << 17];
    char path[64];
    uint32_t i;
    int fd;

    snprintf(path, sizeof(path), "/a/stream-%d", me);
    fd = open(path, O_RDWR | O_CREAT, 0644);
    for (i = 0;; i++) {
        data[i % sizeof(data)]++;
        if (pwrite(fd, data, sizeof(data), (off_t)(i % 64) << 17) != sizeof(data)) {
            bad(path);
        }
    }
}

static void files(int me)
{
    char a[64], b[64];
    uint32_t i;

    for (i = 0;; i++) {
        snprintf(a, sizeof(a), "/a/new-%d", me);
        snprintf(b, sizeof(b), "/a/file-%d-%u", me, i % 20);
        close(put(a, i, 5));
        if (rename(a, b) != 0 || (i % 3 == 0 && unlink(b) != 0)) {
            bad(b);
        }
    }
}

/* Store in the second half of every page of the caller's file. */
static void stores(uint32_t *map, int me)
{
    uint32_t i;

    for (i = 0;; i = (i + 1) % PAGES) {
        map[i * 1024 + 512 + (uint32_t)me]++;
    }
}

/* The changes of round `n` in the directory `dir`, all of which kept.py knows. */
static void change(const char *dir, uint32_t *map, uint32_t n)
{
    char a[96], b[96];
    uint32_t i;

    snprintf(a, sizeof(a), "%s/again", dir);
    close(put(a, n, 16));
    if (chmod(a, 0600 | (n & 077)) != 0 || setxattr(a, "user.n", &n, sizeof(n), 0) != 0) {
        bad(a);
    }
    snprintf(a, sizeof(a), "%s/fresh", dir);
    snprintf(b, sizeof(b), "%s/name-%u", dir, n % 4);
    close(put(a, n, 1 + n % 5));
    if (rename(a, b) != 0) {
        bad(b);
    }
    snprintf(a, sizeof(a), "%s/dir-%u", dir, n);
    if (mkdir(a, 0755) != 0) {
        bad(a);
    }
    snprintf(a, sizeof(a), "%s/dir-%u", dir, n - 2);
    if (n > 2 && rmdir(a) != 0) {
        bad(a);
    }
    for (i = 0; i < OWN; i++) {
        *(volatile uint32_t *)&map[i * 16 * 1024] = n;
    }
}

/* Ask for all of it. */
static void ask(const char *dir, const char *of, uint32_t *map, int msyncs, uint32_t n)
{
    char path[96];
    int fd = open(of, O_RDONLY | O_DIRECTORY);

    if (!msyncs) {
        if (syncfs(fd) != 0) {
            bad("syncfs");
        }
        close(fd);
        return;
    }
    close(fd);
    if (msync(map, PAGES * 4096, MS_SYNC) != 0) {
        bad("msync");
    }
    snprintf(path, sizeof(path), "%s/again", dir);
    fd = open(path, O_RDONLY);
    if (fsync(fd) != 0) {
        bad("fsync");
    }
    close(fd);
    snprintf(path, sizeof(path), "%s/name-%u", dir, n % 4);
    fd = open(path, O_RDONLY);
    if (fsync(fd) != 0) {
        bad("fsync");
    }
    close(fd);
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fsync(fd) != 0) {
        bad("fsync of the directory");
    }
    close(fd);
}

/* Write the mark of round `n` over the one block of a file in the second
 * partition's volume, past the cache and with no flush. */
static void mark(uint32_t n)
{
    static int fd = -1;

    if (fd < 0) {
        fd = open("/k/mark", O_RDWR | O_DIRECT);
    }
    memset(page, 0, sizeof(page));
    snprintf((char *)page, 64, "KEPT MARK %u", n);
    if (pwrite(fd, page, sizeof(page), 0) != sizeof(page)) {
        bad("the mark");
    }
}

static int word(const char *what)
{
    return strstr(line, what) != NULL;
}

int main(void)
{
    const char *dir = "/a/mine", *of = "/a";
    char type[16] = "ext4", *p;
    double end, t, worst = 0;
    uint32_t n, *map;
    pid_t pid[6];
    int i, fd, loop, first, second;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    p = strstr(line, "k.fs=");
    sscanf(p ? p + 5 : "ext4", "%15s", type);
    p = strstr(line, "k.time=");
    end = p ? atoi(p + 7) / 10.0 : 6;
    if (mount("/dev/disk0p1", "/a", type, 0, NULL) != 0) {
        bad("mount");
    }
    if (mount("/dev/disk0p2", "/k", "ext2", 0, NULL) != 0) {
        bad("mount of the marks");
    }
    if (word("k.over=overlay") || word("k.over=upper")) {
        if (mount("o", "/m", "overlay", 0, "lowerdir=/a/lower,upperdir=/a/upper,workdir=/a/work") != 0) {
            bad("mount of the overlay");
        }
        dir = "/m/mine";
        of = word("k.over=upper") ? "/a" : "/m";
    } else if (word("k.over=loop")) {
        fd = open("/a/inner", O_RDWR);
        loop = open("/dev/loop0", O_RDWR);
        if (ioctl(loop, LOOP_SET_FD, fd) != 0 || mount("/dev/loop0", "/m", type, 0, NULL) != 0) {
            bad("mount of the inner volume");
        }
        dir = "/m/mine";
        of = "/m";
    }
    mkdir(dir, 0755);
    first = open(of, O_RDONLY | O_DIRECTORY);
    second = open(of, O_RDONLY | O_DIRECTORY);
    snprintf((char *)page, 96, "%s/map", dir);
    p = strdup((char *)page);
    fd = put(p, 0, PAGES);
    map = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (i = 0; i < 6; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            i < 2 ? stream(i) : i < 4 ? files(i) : stores(map, i);
        }
    }
    for (n = 1, end += now(); now() < end; n++) {
        change(dir, map, n);
        t = now();
        ask(dir, of, map, word("k.call=msync"), n);
        t = now() - t;
        worst = t > worst ? t : worst;
        mark(n);
    }
    for (i = 0; i < 6; i++) {
        kill(pid[i], SIGKILL);
        waitpid(pid[i], NULL, 0);
    }
    printf("KEPT %u rounds, %.0f ms at most\n", n - 1, worst * 1000);
    if (word("k.refuse")) {
        for (i = 0; i < 1024; i++) {
            memcpy(&page[i], "REFUSED_DATA" + i % 3 * 4, 4);
        }
        snprintf(line, sizeof(line), "%s/refused", dir);
        fd = open(line, O_RDWR | O_CREAT, 0644);
        if (fd < 0 || pwrite(fd, page, 4080, 0) != 4080) {
            bad(line);
        }
        close(fd);
        i = syncfs(first) == 0 ? 0 : errno;
        printf("KEPT a refused write: the first syncfs %s", i ? strerror(i) : "0");
        i = syncfs(first) == 0 ? 0 : errno;
        printf(", again %s", i ? strerror(i) : "0");
        i = syncfs(second) == 0 ? 0 : errno;
        printf(", of a second description %s\n", i ? strerror(i) : "0");
    }
    printf("KEPT end\n");
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
