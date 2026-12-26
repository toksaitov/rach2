/*
 * Read a tree on a private KRFFS disk, then queue data on local sockets
 * while physical memory is plentiful, more than the kernel heap's region has
 * room for, and read it back. Record the cache size and read time.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../probe_report.h"

#define MOUNTPOINT "/heaproom"
#define FILES      16
#define FILE_BYTES (9u * 1024u * 1024u)
/* The heap's region of 256 MiB has room for some 460 pairs beside the least
 * that the buffer cache keeps, and the machine's memory of 1 GiB for some
 * 2000. The count takes 313 MiB, and leaves more than a quarter of the memory
 * free beside a full cache. */
#define PAIRS      1000
#define PAYLOAD    (160u * 1024u)

struct memory {
    unsigned long total, free, buffers, heap;
};

static unsigned char data[PAYLOAD], back[PAYLOAD];
static int pairs[PAIRS][2];

/** Read the counts used by the case from one snapshot of meminfo. */
static int meminfo(struct memory *m)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    struct memory got = {0};

    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemTotal: %lu", &got.total) == 1 ||
            sscanf(line, "MemFree: %lu", &got.free) == 1 ||
            sscanf(line, "Buffers: %lu", &got.buffers) == 1)
            continue;
        (void)sscanf(line, "HeapPages: %lu", &got.heap);
    }
    fclose(f);
    if (!got.total || !got.free || !got.heap)
        return 0;
    *m = got;
    return 1;
}

/** Read every byte of the tree, whose files have a fixed size. */
static int readtree(void)
{
    int i;

    for (i = 0; i < FILES; i++) {
        char name[64];
        unsigned long bytes = 0;
        ssize_t n;
        int fd;

        snprintf(name, sizeof(name), MOUNTPOINT "/d%02d/file", i);
        fd = open(name, O_RDONLY);
        if (fd < 0)
            return 0;
        while ((n = read(fd, data, sizeof(data))) > 0)
            bytes += (unsigned long)n;
        close(fd);
        if (n != 0 || bytes != FILE_BYTES)
            return 0;
    }
    return 1;
}

/** Queue a fixed payload in both directions without waiting for a reader. */
static int fillpair(int *fd)
{
    int i;

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd) != 0)
        return 0;
    for (i = 0; i < 2; i++) {
        size_t done = 0;

        while (done < sizeof(data)) {
            ssize_t n = send(fd[i], data + done, sizeof(data) - done, MSG_NOSIGNAL);

            if (n <= 0)
                return 0;
            done += (size_t)n;
        }
    }
    return 1;
}

/** Whether both ends of a filled pair give the payload back whole. */
static int readpair(const int *fd)
{
    int i;

    for (i = 0; i < 2; i++) {
        size_t done = 0;

        while (done < sizeof(back)) {
            ssize_t n = recv(fd[i], back + done, sizeof(back) - done, 0);

            if (n <= 0)
                return 0;
            done += (size_t)n;
        }
        if (memcmp(back, data, sizeof(back)) != 0)
            return 0;
    }
    return 1;
}

/** Close the ends the pair acquired, including a partly filled pair. */
static void closepair(int *fd)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (fd[i] >= 0) {
            close(fd[i]);
            fd[i] = -1;
        }
    }
}

/** Report the four checks and return an exit status for their conjunction. */
static int report_checks(int tree, int free, int sockets, int clean)
{
    if (tree)
        report_pass("tree");
    else
        report_fail("tree", "the private tree did not read whole");
    if (free)
        report_pass("free");
    else
        report_fail("free", "the required cache and free frame counts were not read");
    if (sockets)
        report_pass("sockets");
    else
        report_fail("sockets",
                    "a local socket or its send was refused, or its data came back wrong");
    if (clean)
        report_pass("cleanup");
    else
        report_fail("cleanup", "the private mount was not removed");
    report_end();
    return !(tree && free && sockets && clean);
}

/** Run the case on the private disk and close every object before reporting. */
int main(void)
{
    struct memory before = {0}, warm = {0}, after = {0};
    struct timespec start = {0}, end = {0};
    struct rlimit files = {2 * PAIRS + 64, 2 * PAIRS + 64};
    unsigned long minfree = 0;
    int mounted = 0, made = 0, tree = 0, counted = 0, complete = 0, i;
    int refused = 0, error = 0, clean = 1, whole = 0;
    size_t at;

    report_begin(report_case(environ, "guest.pools.heap-room"));
    for (i = 0; i < PAIRS; i++)
        pairs[i][0] = pairs[i][1] = -1;
    if (mkdir(MOUNTPOINT, 0700) == 0) {
        made = 1;
        mounted = mount("/dev/disk0p1", MOUNTPOINT, "krffs", MS_RDONLY, NULL) == 0;
    }
    if (mounted && meminfo(&before)) {
        clock_gettime(CLOCK_MONOTONIC, &start);
        tree = readtree();
        clock_gettime(CLOCK_MONOTONIC, &end);
        counted = meminfo(&warm);
    }
    if (tree && counted && setrlimit(RLIMIT_NOFILE, &files) == 0) {
        for (at = 0; at < sizeof(data); at++)
            data[at] = (unsigned char)(at * 7 + at / 251);
        minfree = warm.free;
        after = warm;
        for (i = 0; i < PAIRS; i++) {
            if (!fillpair(pairs[i])) {
                error = errno;
                refused++;
                closepair(pairs[i]);
            } else {
                complete++;
            }
            if ((i + 1) % 16 == 0) {
                /* interval: asynchronous heap reclaim runs between batches */
                usleep(100000);
                if (!meminfo(&after)) {
                    counted = 0;
                } else if (after.free < minfree) {
                    minfree = after.free;
                }
            }
        }
        if (!meminfo(&after))
            counted = 0;
        else if (after.free < minfree)
            minfree = after.free;
    }
    for (i = 0; i < PAIRS; i++) {
        whole += pairs[i][0] >= 0 && readpair(pairs[i]);
        closepair(pairs[i]);
    }
    if (mounted && umount(MOUNTPOINT) != 0)
        clean = 0;
    if (made && rmdir(MOUNTPOINT) != 0)
        clean = 0;
    printf(
        "heaproom: tree read %ld ms, buffers %lu -> %lu -> %lu KiB, heap pages %lu -> %lu -> %lu\n",
        (long)(end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000,
        before.buffers, warm.buffers, after.buffers, before.heap, warm.heap, after.heap);
    printf("heaproom: completed %d/%d pairs, refused %d (errno %d), read back %d, "
           "free at least %lu of %lu KiB\n",
           complete, PAIRS, refused, error, whole, minfree, warm.total);
    return report_checks(tree, counted && warm.buffers >= 96u * 1024u && minfree > warm.total / 4,
                         complete == PAIRS && whole == PAIRS, clean);
}
