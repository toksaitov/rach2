/*
 * swaps.c: the step `swap` of the load `trees`: two swap files in one directory
 * of the volume, past block 2^32 on one that has as many (`claim_low`), and a
 * process whose memory goes through both and comes back.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

#define PAGE  4096
#define PAGES 4096L       /* of each file */
#define MOST  (6L << 20)  /* the memory the process's group may hold */
#define TOOK  (28L << 20) /* and what it uses, more than one file has beside it */
#define WORDS (PAGE / (long)sizeof(uint32_t))
#define GROUP "/cg/small"
#define ZSWAP "/sys/module/zswap/parameters/enabled"

/** Make a swap file at `path`, written, or with blocks that fallocate(2)
 * claimed and nobody wrote, as mkswap(8) makes its first page. */
static void make_swap(const char *path, int claimed)
{
    static unsigned char page[PAGE];
    static const uint32_t head[3] = {1, (uint32_t)PAGES - 1, 0}; /* version, last page, bad ones */
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    long k;

    require(fd >= 0, path);
    memset(page, 0, sizeof(page));
    if (claimed)
        require(fallocate(fd, 0, 0, PAGES * PAGE) == 0, "claim a swap file");
    for (k = 0; !claimed && k < PAGES; k++)
        require(write(fd, page, PAGE) == PAGE, "write a swap file");
    memcpy(page + 1024, head, sizeof(head));
    memcpy(page + PAGE - 10, "SWAPSPACE2", 10);
    require(pwrite(fd, page, PAGE, 0) == PAGE && fsync(fd) == 0 && close(fd) == 0,
            "the head of a swap file");
}

/** The word `k` of page `page` of the process's memory in round `round`. */
static uint32_t word_of(long page, long k, uint32_t round)
{
    return (uint32_t)(page * WORDS + k) * 2654435761u + round;
}

/** Write TOOK bytes of memory twice and read each back, in the small group. */
static void use(void)
{
    char own[32];
    uint32_t *p, round;
    long page, k;

    snprintf(own, sizeof(own), "%ld", (long)getpid());
    sysctl(GROUP "/cgroup.procs", own);
    p = mmap(NULL, TOOK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(p != MAP_FAILED, "memory to swap");
    for (round = 0; round < 2; round++) {
        for (page = 0; page < TOOK / PAGE; page++)
            for (k = 0; k < WORDS; k++)
                p[page * WORDS + k] = word_of(page, k, round);
        for (page = 0; page < TOOK / PAGE; page++)
            for (k = 0; k < WORDS; k++)
                if (p[page * WORDS + k] != word_of(page, k, round))
                    fail("page %ld came back from swap with another word %ld", page, k);
    }
}

/** The count behind `key` in /proc/vmstat. */
static long counted(const char *key)
{
    char line[128];
    long n = -1;
    FILE *f = fopen("/proc/vmstat", "r");

    if (f == NULL)
        fail("/proc/vmstat does not open");
    while (fgets(line, sizeof(line), f) != NULL)
        if (strncmp(line, key, strlen(key)) == 0)
            n = atol(line + strlen(key));
    fclose(f);
    return n;
}

/** Do the step in the directory of the volume that `cut.dir=` names. */
void swaps(void)
{
    static const char *const names[] = {"swap.written", "swap.claimed"};
    char path[2][PATH_MAX], dir[64], most[32];
    struct statvfs sv;
    long before;
    int i, status, wide;
    pid_t child;

    argument("cut.dir=", ".", dir, sizeof(dir));
    if (access("/sys/module", F_OK) != 0)
        require((mkdir("/sys", 0555) == 0 || access("/sys", F_OK) == 0) &&
                    mount("sysfs", "/sys", "sysfs", 0, NULL) == 0,
                "mount sysfs");
    if (access(ZSWAP, F_OK) == 0)
        sysctl(ZSWAP, "N");
    require(mkdir("/cg", 0755) == 0 && mount("none", "/cg", "cgroup2", 0, NULL) == 0,
            "mount cgroup2");
    sysctl("/cg/cgroup.subtree_control", "+memory");
    require(mkdir(GROUP, 0755) == 0, "make a group");
    snprintf(most, sizeof(most), "%ld", MOST);
    sysctl(GROUP "/memory.high", most);
    wide = statvfs(VOLUME, &sv) == 0 && (unsigned long long)sv.f_blocks >> 32 != 0;
    if (wide)
        claim_low();
    for (i = 0; i < 2; i++) {
        snprintf(path[i], sizeof(path[i]), VOLUME "/%s/%s", dir, names[i]);
        make_swap(path[i], i);
        require(swapon(path[i], 0) == 0, path[i]);
    }
    if (wide)
        free_low();
    before = counted("pswpout ");
    child = fork();
    require(child >= 0, "fork");
    if (child == 0) {
        use();
        _exit(0);
    }
    require(waitpid(child, &status, 0) == child && status == 0, "the process that swaps");
    before = counted("pswpout ") - before;
    say("ext2cut: %ld pages went to swap\n", before);
    require(before > PAGES, "more pages than one file has go to swap");
    for (i = 0; i < 2; i++)
        require(swapoff(path[i]) == 0, path[i]);
    require(rmdir(GROUP) == 0 && umount("/cg") == 0, "end the group");
}
