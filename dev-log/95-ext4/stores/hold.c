/*
 * hold.c: process 1 of the runs of run.sh, on a file that has a writable
 * shared mapping. On a disk that answers each read after 10 ms a reader goes
 * through the file in order, by the mapping or by read(2), and a second process
 * changes pages up to 60 in front of it, which the reader's window has under
 * way, by write(2) or by stores. Each change must show at once in the other
 * way, to the reader and at the end, and be on the disk for a new mount. With
 * `way=N` a store of which the disk refuses the write, and what each call
 * then answers. With `over` the file is on an overlay whose upper directory is
 * on the disk.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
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

#define PAGES 384
#define PG    4096
#define F     "/data/f"

static struct {
    int at, go;
    unsigned done[PAGES]; /* the generation a finished change gave the page */
    unsigned next[PAGES]; /* the one a change under way gives it */
} *b;

static void say(const char *f, ...)
{
    char s[256];
    va_list a;
    int n;

    va_start(a, f);
    n = vsnprintf(s, sizeof(s), f, a);
    va_end(a);
    if (write(1, s, (size_t)n) != n)
        _exit(9);
}

static void need(int ok, const char *what)
{
    if (!ok) {
        say("hold: FAIL %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

static void fill(uint32_t *p, int page, unsigned g)
{
    int i;

    for (i = 0; i < PG / 4; i++)
        ((volatile uint32_t *)p)[i] = (uint32_t)page << 16 | g;
}

/* The generation of a whole page, or -1 for words of another page. */
static int gen(const volatile uint32_t *p, int page, unsigned *lo, unsigned *hi)
{
    int i;

    *lo = ~0u;
    *hi = 0;
    for (i = 0; i < PG / 4; i++) {
        uint32_t w = p[i], g = w & 0xffff;

        if (w >> 16 != (uint32_t)page)
            return -1;
        *lo = g < *lo ? g : *lo;
        *hi = g > *hi ? g : *hi;
    }
    return 0;
}

static uint32_t *map(int fd)
{
    uint32_t *p = mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    need(p != MAP_FAILED, "mmap");
    return p;
}

static void look(const uint32_t *p, int page, unsigned least, const char *who)
{
    unsigned lo, hi;
    int rc = gen(p, page, &lo, &hi);

    if (rc != 0 || lo < least) {
        say("hold: FAIL %s: page %d has %u to %u of %s, not %u\n", who, page, lo, hi,
            rc ? "another" : "itself", least);
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

static char fs[8] = "ext2";
static int over; /* the word `over`: /data is an overlay whose upper is the disk */

/* Mount the disk, and the overlay over it, or take both away. */
static void mounts(int on)
{
    const char *at = over ? "/m" : "/data";

    if (!on) {
        need(umount("/data") == 0 && (!over || umount("/m") == 0), "umount");
        return;
    }
    need(mount("/dev/disk0", at, fs, 0, NULL) == 0, "mount");
    if (over) {
        (void)mkdir("/m/l", 0755);
        (void)mkdir("/m/u", 0755);
        (void)mkdir("/m/w", 0755);
        need(mount("overlay", "/data", "overlay", 0, "lowerdir=/m/l,upperdir=/m/u,workdir=/m/w") == 0,
             "mount the overlay");
    }
}

/* Empty every cache of the file: a new mount of its volume. */
static int anew(int fd)
{
    if (fd >= 0) {
        need(close(fd) == 0, "close");
        mounts(0);
    }
    mounts(1);
    fd = open(F, O_RDWR | O_CREAT, 0600);
    need(fd >= 0, F);
    return fd;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Round `g`: the reader, by read(2) when `calls`, and this process, which
 * changes pages in front of it, by stores or by write(2). */
static void round_of(int fd, int stores, int calls, unsigned g)
{
    static uint32_t buf[PG / 4];
    uint32_t *mine;
    int i, st, met = 0;
    pid_t kid;

    b->at = -1;
    b->go = 0;
    kid = fork();
    need(kid >= 0, "fork");
    if (kid == 0) {
        uint32_t *p = map(fd);

        for (i = 0; i < PAGES; i++) {
            unsigned least = __atomic_load_n(&b->done[i], __ATOMIC_SEQ_CST);

            __atomic_store_n(&b->at, i, __ATOMIC_SEQ_CST);
            if (calls)
                need(pread(fd, buf, PG, (off_t)i * PG) == PG, "pread");
            look(calls ? buf : p + (size_t)i * PG / 4, i, least,
                 calls ? "the reader by read(2)" : "the reader");
        }
        _exit(0);
    }
    mine = map(fd);
    i = 0;
    while (i < PAGES) {
        int at = __atomic_load_n(&b->at, __ATOMIC_SEQ_CST);

        /* Behind the reader: skip to what its window has under way. */
        if (i <= at + 2)
            i = at + 3;
        if (i > at + 60 || i >= PAGES) {
            if (at >= PAGES - 1)
                break;
            continue;
        }
        if (stores) {
            fill(mine + (size_t)i * PG / 4, i, g);
        } else {
            fill(buf, i, g);
            need(pwrite(fd, buf, PG, (off_t)i * PG) == PG, "pwrite");
        }
        __atomic_store_n(&b->done[i], g, __ATOMIC_SEQ_CST);
        met++;
        /* The other way sees it at once. */
        if (stores) {
            need(pread(fd, buf, PG, (off_t)i * PG) == PG, "pread");
            look(buf, i, g, "read(2) after a store");
        } else {
            look(mine + (size_t)i * PG / 4, i, g, "the mapping after a write(2)");
        }
        i += 7;
    }
    need(waitpid(kid, &st, 0) == kid && st == 0, "the reader's end");
    for (i = 0; i < PAGES; i++) {
        need(pread(fd, buf, PG, (off_t)i * PG) == PG, "pread");
        look(buf, i, b->done[i], "read(2) at the end");
        look(mine + (size_t)i * PG / 4, i, b->done[i], "the mapping at the end");
    }
    need(munmap(mine, PAGES * PG) == 0, "munmap");
    b->go += met;
}

/* Every page is on the disk as it was last changed. */
static int on_disk(int fd, const char *who)
{
    static uint32_t buf[PG / 4];
    int i;

    fd = anew(fd);
    for (i = 0; i < PAGES; i++) {
        need(pread(fd, buf, PG, (off_t)i * PG) == PG, "pread");
        look(buf, i, b->done[i], who);
    }
    return anew(fd);
}

static int answer(int rc)
{
    return rc == 0 ? 0 : errno;
}

/* A mapping stores page 5, or the last page, a hole, with the words 0x50777,
 * whose block the disk refuses. Print what each call answers: way 0 is fsync,
 * 1 msync, 2 sync and then fsync, 3 munmap, sync and fsync. Then store another
 * page, and look at both and at a second file after a new mount; and then store
 * the page again with words the disk takes. */
static void refused(int way, int hole)
{
    static uint32_t buf[PG / 4];
    static const char *const ways[] = {"fsync", "msync", "sync", "munmap"};
    int page = hole ? PAGES - 1 : 5;
    int fd = open(F, O_RDWR), other = open("/data/o", O_RDWR | O_CREAT, 0600), first = -1, second,
        third, o, again, w;
    unsigned lo, hi;
    uint32_t *p;

    need(fd >= 0 && other >= 0, "open");
    if (hole)
        need(ftruncate(fd, (PAGES - 1) * PG) == 0 && ftruncate(fd, PAGES * PG) == 0 && fsync(fd) == 0, "a hole");
    fill(buf, 1, 9);
    need(pwrite(other, buf, PG, 0) == PG, "pwrite");
    p = map(fd);
    fill(p + page * PG / 4, 5, 0x777);
    if (way == 0)
        first = answer(fsync(fd));
    else if (way == 1)
        first = answer(msync(p, PAGES * PG, MS_SYNC));
    else {
        if (way == 3)
            need(munmap(p, PAGES * PG) == 0, "munmap");
        sync();
    }
    second = answer(fsync(fd));
    third = answer(fsync(fd));
    o = answer(fsync(other));
    need(pread(fd, buf, PG, page * PG) == PG, "pread");
    w = buf[0] & 0xffff;
    if (way == 3)
        p = map(fd);
    say("hold: refused %s%s: it %d, fsync %d, fsync %d, another file %d, read(2) %x, the mapping %x\n",
        ways[way], hole ? " in a hole" : "", first, second, third, o, w, p[page * PG / 4] & 0xffff);
    fill(p + 9 * PG / 4, 9, 0x778);
    again = answer(fsync(fd));
    munmap(p, PAGES * PG);
    close(other);
    fd = anew(fd);
    need(pread(fd, buf, PG, page * PG) == PG, "pread");
    say("hold: then a store and fsync %d; a new mount has %x:%x and ", again, buf[0] >> 16, buf[0] & 0xffff);
    need(pread(fd, buf, PG, 9 * PG) == PG, "pread");
    say("%x, ", buf[0] & 0xffff);
    other = open("/data/o", O_RDWR);
    need(pread(other, buf, PG, 0) == PG && gen(buf, 1, &lo, &hi) == 0, "the other file");
    say("the other file %u\n", lo);
    p = map(fd);
    fill(p + page * PG / 4, page, 0x779);
    again = answer(fsync(fd));
    munmap(p, PAGES * PG);
    close(other);
    fd = anew(fd);
    need(pread(fd, buf, PG, page * PG) == PG, "pread");
    say("hold: the page stored again: fsync %d, a new mount has %x\n", again, buf[0] & 0xffff);
    close(fd);
}

int main(void)
{
    static uint32_t buf[PG / 4];
    char line[1024];
    int fd = open("/dev/console", O_RDWR), i, r, way = -1;
    double t;
    ssize_t n;

    dup2(fd, 1);
    dup2(fd, 2);
    b = mmap(NULL, sizeof(*b), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/proc", 0755);
    fd = open("/proc/cmdline", O_RDONLY);
    n = read(fd, line, sizeof(line) - 1);
    need(n > 0, "cmdline");
    line[n] = 0;
    close(fd);
    if (strstr(line, "fs=ext4"))
        strcpy(fs, "ext4");
    over = strstr(line, " over") != NULL;
    if (strstr(line, "way="))
        way = atoi(strstr(line, "way=") + 4);
    fd = anew(-1);
    for (i = 0; i < PAGES; i++) {
        fill(buf, i, 1);
        need(pwrite(fd, buf, PG, (off_t)i * PG) == PG, "pwrite");
        b->done[i] = 1;
    }
    need(fsync(fd) == 0, "fsync");
    fd = anew(fd);
    if (way >= 0) {
        close(fd);
        refused(way, strstr(line, "hole") != NULL);
        say("hold: DONE\n");
        sync();
        reboot(RB_POWER_OFF);
        for (;;)
            pause();
    }
    t = now();
    for (r = 0; r < 4000 && now() - t < 20; r++) {
        round_of(fd, r & 1, r >> 1 & 1, (unsigned)r + 2);
        if (r & 4)
            need(fsync(fd) == 0, "fsync");
        else
            sync();
        fd = on_disk(fd, "the disk");
    }
    say("hold: %s: %d rounds, the last with %d changes in front of the reader, %.1f s\n", fs, r, b->go, now() - t);
    close(fd);
    mounts(0);
    say("hold: OK\n");
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
