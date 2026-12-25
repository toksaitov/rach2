/* swapedge.c: process 1. A swap file whose runs end beside blocks of another file:
 * a process's memory goes to swap, the other file is written over, and the
 * memory must come back as it was. */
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
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE  4096L
#define USED  (10L << 20)
#define WORDS (PAGE / 4)
#define KEEP  10 /* one block of this many stays the other file's */

static void end(void)
{
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("EDGE VOID %s: %s\n", what, strerror(errno));
        end();
    }
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    need(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text), path);
    close(fd);
}

static void show(const char *path, const char *key)
{
    char line[256];
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, key, strlen(key)))
            printf("%s", line);
    if (f)
        fclose(f);
}

static uint32_t word_of(long page, long k)
{
    return (uint32_t)(page * WORDS + k) * 2654435761u + 7;
}

int main(void)
{
    static char block[4096], first[4096];
    static const uint32_t version = 1;
    char type[16] = "ext2", text[32];
    long bs, n = 0, i, k, pages = 0, wrong = 0;
    uint32_t last, *p;
    struct statvfs sv;
    int other, filler, swapfd, to[2], from[2], status;
    pid_t child;
    FILE *f;

    if (open("/dev/console", O_RDWR) == 0) {
        dup(0);
        dup(0);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/tmp", 0777);
    f = fopen("/proc/cmdline", "r");
    if (f && fgets(first, sizeof(first), f) && strstr(first, "edge.type="))
        sscanf(strstr(first, "edge.type="), "edge.type=%15s", type);
    need(mkdir("/tmp/v", 0755) == 0 && mount("/dev/disk0", "/tmp/v", type, 0, NULL) == 0, "mount");
    need(statvfs("/tmp/v", &sv) == 0, "statvfs");
    bs = (long)sv.f_bsize;
    if (access("/sys/module/zswap/parameters/enabled", F_OK) == 0)
        put("/sys/module/zswap/parameters/enabled", "N");

    /* The other file has one block of 10 as they lie, a filler the rest, which
     * goes. */
    other = open("/tmp/v/other", O_CREAT | O_RDWR, 0600);
    filler = open("/tmp/v/filler", O_CREAT | O_RDWR, 0600);
    need(other >= 0 && filler >= 0, "other");
    memset(block, 'o', sizeof(block));
    for (;; n++) {
        if (write(other, block, (size_t)bs) != bs)
            break;
        for (i = 1; i < KEEP && write(filler, block, (size_t)bs) == bs; i++)
            ;
        if (i < KEEP) {
            n++;
            break;
        }
    }
    need(fsync(other) == 0 && close(filler) == 0 && unlink("/tmp/v/filler") == 0, "the filler");
    sync();

    /* The swap file takes what is free, but for the last pages. */
    swapfd = open("/tmp/v/swap", O_CREAT | O_RDWR, 0600);
    need(swapfd >= 0, "swap");
    memset(block, 0, sizeof(block));
    while (pages < 2300 && write(swapfd, block, PAGE) == PAGE)
        pages++;
    last = (uint32_t)pages - 1;
    memcpy(block + 1024, &version, 4);
    memcpy(block + 1028, &last, 4);
    memcpy(block + PAGE - 10, "SWAPSPACE2", 10);
    need(pwrite(swapfd, block, PAGE, 0) == PAGE && fsync(swapfd) == 0 && close(swapfd) == 0, "head");
    printf("edge: blocks of %ld, %ld in the other file, a swap file of %ld pages\n", bs, n, pages);
    need(swapon("/tmp/v/swap", 0) == 0, "swapon");
    show("/proc/meminfo", "SwapTotal");

    mkdir("/tmp/cg", 0755);
    need(mount("none", "/tmp/cg", "cgroup2", 0, NULL) == 0, "cgroup2");
    put("/tmp/cg/cgroup.subtree_control", "+memory");
    mkdir("/tmp/cg/g", 0755);
    put("/tmp/cg/g/memory.high", "4194304");
    need(pipe(to) == 0 && pipe(from) == 0, "pipe");
    /* The old bytes of the other file's blocks, and of all beside them. */
    for (i = 0; i < n; i++)
        need(pread(other, block, (size_t)bs, i * bs) == bs && block[0] == 'o', "read other");
    child = fork();
    if (child == 0) {
        char c = 'r';

        snprintf(text, sizeof(text), "%ld", (long)getpid());
        put("/tmp/cg/g/cgroup.procs", text);
        p = mmap(NULL, USED, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        need(p != MAP_FAILED, "mmap");
        for (i = 0; i < USED / PAGE; i++)
            for (k = 0; k < WORDS; k++)
                p[i * WORDS + k] = word_of(i, k);
        need(write(from[1], &c, 1) == 1 && read(to[0], &c, 1) == 1, "turn");
        for (i = 0; i < USED / PAGE; i++) {
            for (k = 0; k < WORDS && p[i * WORDS + k] == word_of(i, k); k++)
                ;
            wrong += k < WORDS;
        }
        printf("edge: %ld of %ld pages came back with other bytes\n", wrong, USED / PAGE);
        fflush(stdout);
        _exit(wrong != 0);
    }
    need(read(from[0], text, 1) == 1, "the child's turn");
    sleep(1);
    show("/proc/meminfo", "SwapFree");
    show("/proc/vmstat", "pswpout");
    memset(block, 'n', sizeof(block));
    for (i = 0; i < n; i++)
        need(pwrite(other, block, (size_t)bs, i * bs) == bs, "write other");
    need(fsync(other) == 0, "fsync other again");
    sync();
    need(write(to[1], "g", 1) == 1 && waitpid(child, &status, 0) == child, "the child");
    show("/proc/vmstat", "pswpin");
    printf("edge: swapoff %d\n", swapoff("/tmp/v/swap"));
    for (i = 0, k = 0; i < n; i++)
        k += pread(other, block, (size_t)bs, i * bs) != bs || block[0] != 'n' ||
             memcmp(block, block + 1, (size_t)bs - 1) != 0;
    printf("edge: %ld blocks of the other file are wrong\n", k);
    close(other);
    printf("edge: umount %d\n", umount("/tmp/v"));
    printf("EDGE %s\n", status == 0 && k == 0 ? "OK" : "FAIL");
    end();
}
