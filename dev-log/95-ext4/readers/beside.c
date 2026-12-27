/*
 * beside.c: process 1 of the guests of run.sh. Six readers of one mapped file
 * that is larger than the memory, four by faults of a mapping and the others by
 * pread(2) too, beside one process that writes pages, punches holes, and cuts
 * the file and lets it grow again. On ext4 the file lies in some 14,000 runs of
 * three blocks, in the holes of another file, so that a window of 32 pages ends
 * inside a run and the next one asks for that run again.
 *
 * A word names its page and the generation of the page's bytes. The process
 * that changes a page raises the page's `high` before the change and its `low`
 * after it, so a reader may find what a generation from the `low` before its
 * look to the `high` after it gave the page, and nothing else.
 *
 * Words of the command line: fs=TYPE; hot, four readers keep their mappings of
 * the last 4 MiB, where all the changes are then, so that a page which stayed
 * mapped behind a cut or a reclaim shows.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG      4096u
#define PAGES   40960u /* 160 MiB */
#define HOT     1024u
#define TURNS   24u /* the looks at a mapping that is kept */
#define BLOCKS  3u  /* of a run */
#define RUN     64u
#define AT_ONCE 16u
#define READERS 6
#define SECONDS 14
#define F       "/data/f"

/* What a generation gives a page, by its low two bits: 0 and 1 a word that
 * names both, 2 zeros, 3 nothing, since the file ends before the page. */
#define ZEROS 2u
#define GONE  3u

static struct board {
    volatile int stop, bad;
    volatile unsigned long looks[READERS], zeros[READERS], past[READERS], late[READERS], changes;
    volatile unsigned low[PAGES], high[PAGES];
} *b;

static unsigned buf[AT_ONCE * PG / 4] __attribute__((aligned(4096)));
static int ext4, hot;
static sigjmp_buf past_end;

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("beside: FAIL %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

static void on_bus(int sig)
{
    (void)sig;
    siglongjmp(past_end, 1);
}

static unsigned word(unsigned page, unsigned g)
{
    return 0xf0000000u | (page & 0xffffu) << 12 | (g & 0xfffu);
}

/* The generation after `g` that gives a page a word, zeros or nothing. */
static unsigned after(unsigned g, unsigned kind)
{
    do
        g++;
    while (kind ? (g & 3u) != kind : (g & 3u) >= ZEROS);
    return g;
}

static int fits(unsigned page, unsigned low, unsigned high, int gone, unsigned v)
{
    unsigned g;

    for (g = low; g <= high; g++)
        if (gone ? (g & 3u) == GONE : (g & 3u) >= ZEROS ? v == 0 : v == word(page, g))
            return 1;
    return 0;
}

/* Hold three words of a page, of the mapping `m` or by pread(2), to what the
 * page may have. A finished write may show late, once reclaim's flush is done. */
static void look(int k, volatile unsigned *m, int fd, unsigned page)
{
    static const unsigned at[] = {0, 511, 1023};
    volatile unsigned low, v;
    volatile int i, tries, gone;
    unsigned high, got;

    for (i = 0; i < 3; i++) {
        for (tries = 0;; tries++) {
            low = b->low[page];
            __sync_synchronize();
            gone = 0;
            v = 0;
            if (!m) {
                gone = pread(fd, &got, 4, (off_t)page * PG + at[i] * 4) != 4;
                v = gone ? 0 : got;
            } else if (sigsetjmp(past_end, 1)) {
                gone = 1;
            } else {
                v = m[at[i]];
            }
            __sync_synchronize();
            high = b->high[page];
            if (fits(page, low, high, gone, v))
                break;
            b->late[k]++;
            if (tries == 60) {
                printf("beside: FAIL page %u by %s: %s %x, generations %u to %u\n", page,
                       m ? "the mapping" : "pread", gone ? "past the end" : "word", v, low, high);
                b->bad = 1;
                return;
            }
            if (tries < 20)
                sched_yield();
            else
                usleep(1000);
        }
        b->looks[k]++;
        b->past[k] += gone != 0;
        b->zeros[k] += !gone && v == 0;
    }
}

static void reader(int k)
{
    unsigned seed = 77u * (unsigned)k + 5u, page = PAGES / READERS * (unsigned)k, i, turn;
    int fd = open(F, O_RDONLY), keeps = hot && k % 3 != 0;
    char *m = mmap(NULL, (size_t)PAGES * PG, PROT_READ, MAP_SHARED, fd, 0);

    need(fd >= 0 && m != MAP_FAILED, "map the file");
    signal(SIGBUS, on_bus);
    while (!b->stop && !b->bad) {
        seed = seed * 1103515245u + 12345u;
        if (keeps)
            page = PAGES - HOT + (seed >> 8) % (HOT - RUN);
        else
            page = k % 2 ? (seed >> 8) % (PAGES - RUN) : (page + RUN) % (PAGES - RUN);
        for (turn = 0; turn < (keeps ? TURNS : 1u) && !b->stop; turn++) {
            for (i = page; i < page + RUN; i++)
                look(k, k % 4 == 3 && !keeps ? NULL : (unsigned *)(m + (size_t)i * PG), fd, i);
            if (keeps)
                usleep(500);
        }
        madvise(m + (size_t)page * PG, RUN * PG, MADV_DONTNEED);
    }
    _exit(0);
}

static void begin(unsigned page, unsigned n, unsigned kind)
{
    for (; n > 0; n--, page++)
        b->high[page] = after(b->high[page], kind);
    __sync_synchronize();
}

static void end(unsigned page, unsigned n)
{
    __sync_synchronize();
    for (; n > 0; n--, page++)
        b->low[page] = b->high[page];
}

static void put(int fd, unsigned page, unsigned n)
{
    unsigned i;

    begin(page, n, 0);
    for (i = 0; i < n * PG / 4; i++)
        buf[i] = word(page + i / (PG / 4), b->high[page + i / (PG / 4)]);
    need(pwrite(fd, buf, n * PG, (off_t)page * PG) == (ssize_t)(n * PG), "pwrite");
    end(page, n);
}

/* Cut the file before `page`, give its blocks to another file, and let the
 * file grow again, first as zeros and then with every second piece written. */
static void cut(int fd, unsigned page)
{
    unsigned n = PAGES - page, i;
    int other;

    begin(page, n, GONE);
    need(ftruncate(fd, (off_t)page * PG) == 0, "cut");
    end(page, n);
    other = open("/data/o", O_RDWR | O_CREAT | O_TRUNC, 0600);
    need(other >= 0, "the other file");
    memset(buf, 0xee, sizeof(buf));
    for (i = 0; i < n && i < 2 * HOT; i += AT_ONCE)
        need(pwrite(other, buf, sizeof(buf), (off_t)i * PG) > 0, "write the other file");
    close(other);
    begin(page, n, ZEROS);
    need(ftruncate(fd, (off_t)PAGES * PG) == 0, "grow");
    end(page, n);
    for (; page + AT_ONCE <= PAGES && !b->stop; page += 2 * AT_ONCE)
        put(fd, page, AT_ONCE);
}

static void changes(void)
{
    int fd = open(F, O_RDWR);
    unsigned seed = 991, what, page, n;

    need(fd >= 0, "open");
    while (!b->stop && !b->bad) {
        seed = seed * 1103515245u + 12345u;
        what = (seed >> 16) % 16;
        n = 1 + (seed >> 20) % AT_ONCE;
        page = hot ? PAGES - HOT + (seed >> 4) % (HOT - AT_ONCE) : (seed >> 4) % (PAGES - AT_ONCE);
        if (what == 15) {
            cut(fd, PAGES - 1 - (seed >> 6) % (hot ? HOT / 2 : PAGES / 8));
        } else if (what >= 9 && ext4) {
            begin(page, n, ZEROS);
            need(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)page * PG,
                           (off_t)n * PG) == 0,
                 "punch");
            end(page, n);
        } else {
            put(fd, page, n);
        }
        if (++b->changes % 8 == 0)
            usleep(1000);
    }
    _exit(0);
}

/* Fill the volume with one file and free every second run of it. */
static void scatter(void)
{
    int fd = open("/data/w", O_RDWR | O_CREAT, 0600);
    unsigned pages = 0, i;
    ssize_t n;

    need(fd >= 0, "the file in the way");
    memset(buf, 0xdd, sizeof(buf));
    while ((n = write(fd, buf, sizeof(buf))) > 0)
        pages += (unsigned)n / PG;
    for (i = 0; i + BLOCKS < pages; i += 2 * BLOCKS)
        need(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)i * PG,
                       BLOCKS * PG) == 0,
             "free a run");
    need(fsync(fd) == 0 && close(fd) == 0, "fsync");
}

int main(void)
{
    char line[512] = "", type[8] = "ext4";
    unsigned long looks = 0, zeros = 0, past = 0, late = 0;
    int fd = open("/dev/console", O_RDWR), i, status;
    unsigned k, page;

    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    need(read(fd, line, sizeof(line) - 1) > 0, "the words");
    if (strstr(line, "fs="))
        sscanf(strstr(line, "fs="), "fs=%7s", type);
    ext4 = strcmp(type, "ext4") == 0;
    hot = strstr(line, " hot") != NULL;
    b = mmap(NULL, sizeof(*b), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    need(b != MAP_FAILED, "the board");
    need(mount("/dev/disk0", "/data", type, 0, NULL) == 0, "mount");
    if (ext4)
        scatter();
    fd = open(F, O_RDWR | O_CREAT, 0600);
    need(fd >= 0, "the file");
    for (page = 0; page < PAGES; page += k) {
        k = PAGES - page < BLOCKS ? PAGES - page : BLOCKS;
        put(fd, page, k);
    }
    close(fd);
    need(umount("/data") == 0 && mount("/dev/disk0", "/data", type, 0, NULL) == 0, "mount anew");
    for (i = 0; i <= READERS; i++) {
        if (fork() == 0) {
            if (i == READERS)
                changes();
            reader(i);
        }
    }
    for (i = 0; i < SECONDS * 10 && !b->bad; i++)
        usleep(100000);
    b->stop = 1;
    while (wait(&status) > 0)
        b->bad |= status != 0;
    for (i = 0; i < READERS; i++) {
        looks += b->looks[i];
        zeros += b->zeros[i];
        past += b->past[i];
        late += b->late[i];
    }
    need(umount("/data") == 0, "umount");
    printf("beside: %s: %s%s: %lu looks, %lu of zeros, %lu past the end, %lu late, %lu changes\n",
           b->bad ? "FAIL" : "OK", type, hot ? " hot" : "", looks, zeros, past, late, b->changes);
    reboot(RB_POWER_OFF);
    return 1;
}
