/*
 * stale.c: as process 1 of a Linux guest, whether a direct read shows the old
 * bytes of blocks that a file has just got under stores into a mapped hole. The
 * disk has a volume whose free blocks hold the byte OLD. One process stores a
 * byte into each page of a file without blocks, a second has the pages written
 * back, and a third reads them past the cache, SPAN at once, until it sees the
 * stores: Linux waits for the pages of a read to be written once, before it
 * looks for their blocks. stale.sh starts it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define OLD   'O'
#define NEW   'N'
#define PAGE  4096
#define PAGES 8192
#define SPAN  256

/* What the three share: the first page of the span the reader is at. */
struct place {
    volatile int page;
};

/** Store into each page of `map`, those of a span from its end on, once the
 * reader has come to it. */
static void store(char *map, const struct place *at)
{
    int i, k;

    for (i = 0; i < PAGES; i += SPAN) {
        while (at->page < i) {
        }
        for (k = SPAN - 1; k >= 0; k--) {
            map[(long)(i + k) * PAGE] = NEW;
        }
    }
}

/** Have the span the reader is at written back, over and over. */
static void write_back(int fd, const struct place *at)
{
    for (;;) {
        sync_file_range(fd, (off_t)at->page * PAGE, SPAN * PAGE, SYNC_FILE_RANGE_WRITE);
    }
}

/** Read each span of `fd` past the cache until the stores are in it; return the
 * pages that showed an old byte. Linux answers EIO when it meets a store before
 * the page has a block. */
static int look(int fd, struct place *at)
{
    static char buf[SPAN * PAGE] __attribute__((aligned(PAGE)));
    static char seen[PAGES];
    int i, k, stale = 0, stored;

    for (i = 0; i < PAGES; i += SPAN) {
        at->page = i;
        do {
            stored = 0;
            if (pread(fd, buf, sizeof(buf), (off_t)i * PAGE) == sizeof(buf)) {
                for (k = 0; k < SPAN; k++) {
                    seen[i + k] |= memchr(buf + k * PAGE, OLD, PAGE) != NULL;
                    stored += buf[k * PAGE] == NEW;
                }
            } else if (errno != EIO) {
                printf("stale: %s\n", strerror(errno));
                return -1;
            }
        } while (stored < SPAN);
    }
    for (i = 0; i < PAGES; i++) {
        stale += seen[i];
    }
    return stale;
}

int main(void)
{
    struct place *at;
    int fd, console, direct, stale, storer, writer;
    char *map;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        dup2(console, 1);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/virtio_blk.ko", O_RDONLY);
    syscall(SYS_finit_module, fd, "", 0);
    if (mount("/dev/vda", "/mnt", "ext4", 0, NULL) != 0) {
        printf("stale: mount: %s\n", strerror(errno));
    }
    fd = open("/mnt/f", O_RDWR | O_CREAT, 0644);
    direct = open("/mnt/f", O_RDONLY | O_DIRECT);
    ftruncate(fd, (off_t)PAGES * PAGE);
    map = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    at = mmap(NULL, sizeof(*at), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    at->page = -1;
    storer = fork();
    if (storer == 0) {
        store(map, at);
        _exit(0);
    }
    writer = fork();
    if (writer == 0) {
        write_back(fd, at);
    }
    stale = look(direct, at);
    printf("stale: %d of %d pages showed old bytes\n", stale, PAGES);
    kill(writer, SIGKILL);
    umount("/mnt");
    reboot(RB_POWER_OFF);
    return 0;
}
