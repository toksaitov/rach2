/*
 * maps.c: the ext2cut load of stores through shared mappings: processes that
 * store numbered sectors into the pages of one file and sync them, beside one
 * that cuts and grows the file's end, with the memory short enough that
 * reclaim takes the file's pages while they are stored to and written back.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cut.h"

/* The file, which replay.py has too: SLOT_PAGES pages, each sector of which
 * is the slot of one of WRITERS processes, and then up to TAIL_PAGES pages
 * whose sectors the process ENDER stores and whose end it moves. */
#define MAPPED     VOLUME "/mapped"
#define SLOT_PAGES 192
#define TAIL_PAGES 16
#define WRITERS    8
#define ENDER      WRITERS
#define TEAM       (WRITERS + 1)
#define SECTOR     512
/* A slot is this many words, each stored whole: its number in the high half
 * and a check of the number and the word's place in the low half. */
#define WORDS      (SECTOR / 4)
#define TAILS      (TAIL_PAGES * (CHUNK / SECTOR))
#define BASE       ((long)SLOT_PAGES * CHUNK)
#define ROOM       ((size_t)(SLOT_PAGES + TAIL_PAGES) * CHUNK)

/* What the processes share: the barrier's count and turn, and the pages that
 * reclaim took from the mapping of a process that had stored to them. */
struct shared {
    int waiting;
    int turn;
    long taken;
};

static struct shared *shared;
static unsigned long long rng;
static int who;
static int file;
static volatile uint32_t *map;
/* By slot, or by sector of the tail: the number it holds, the number a sync
 * has covered, and whether this mapping has stored to its page. */
static unsigned held[SLOT_PAGES], synced[SLOT_PAGES];
static unsigned char stored[SLOT_PAGES + TAIL_PAGES];

/** The next number of the process's generator, xorshift64*, below `n`. */
static long pick(long n)
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return (long)((rng * 2685821657736338717ULL >> 16) % (unsigned long long)n);
}

/** Word `j` of the sector of process `p` in page `page` that holds number
 * `n`, as replay.py makes it; 0 for number 0, a sector never stored. */
static uint32_t word_of(int p, long page, int j, unsigned n)
{
    uint32_t h =
        n * 0x9E3779B1u + (uint32_t)page * 0x85EBCA77u + (uint32_t)(p * WORDS + j) * 0xC2B2AE3Du;

    if (n == 0)
        return 0;
    h = (h ^ h >> 15) * 0x2C1B3C6Du;
    return n << 16 | ((h ^ h >> 16) & 0xFFFFu);
}

/** Map the file, slots and tail, through a descriptor opened anew when
 * `reopen` is set. */
static void map_file(int reopen)
{
    void *p;

    if (reopen) {
        require(file < 0 || close(file) == 0, "close " MAPPED);
        file = open(MAPPED, O_RDWR);
        require(file >= 0, MAPPED);
    }
    p = mmap(NULL, ROOM, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    require(p != MAP_FAILED, "map " MAPPED);
    map = p;
    memset(stored, 0, sizeof(stored));
}

/** The page faults of the process so far. */
static long faults(void)
{
    struct rusage ru;

    require(getrusage(RUSAGE_SELF, &ru) == 0, "getrusage");
    return ru.ru_minflt + ru.ru_majflt;
}

/** Count the pages from `lo` to `hi` - 1 that reclaim took: those this mapping
 * has stored to and has no entry of now, so that a read of one faults, since a
 * write-back leaves an entry in place without its write access. mincore(2)
 * would not tell: it reports a page that another process brought back. */
static void count_taken(long lo, long hi)
{
    long g, before, n = 0;

    for (g = lo; g < hi; g++) {
        if (stored[g]) {
            before = faults();
            (void)map[g * CHUNK / 4];
            n += faults() != before;
        }
        stored[g] = 0;
    }
    __sync_fetch_and_add(&shared->taken, n);
}

/** Unmap the file. */
static void unmap_file(void)
{
    count_taken(0, SLOT_PAGES + TAIL_PAGES);
    require(munmap((void *)map, ROOM) == 0, "unmap " MAPPED);
    map = NULL;
}

/** Fail unless sector `s` of page `page`, stored by this process as `p`,
 * holds number `n` in every word: read through the mapping, or with read(2)
 * one time in eight. */
static void look(int p, long page, long s, unsigned n)
{
    volatile uint32_t *at = map + (page * CHUNK + s * SECTOR) / 4;
    uint32_t buf[WORDS];
    int j, read = pick(8) == 0;

    if (read)
        require(pread(file, buf, SECTOR, page * CHUNK + s * SECTOR) == SECTOR, "read " MAPPED);
    for (j = 0; j < WORDS; j++) {
        uint32_t got = read ? buf[j] : at[j];

        if (got != word_of(p, page, j, n))
            fail("page %ld, sector %ld, word %d %s 0x%08x, not number %u of process %d", page, s, j,
                 read ? "reads" : "holds", (unsigned)got, n, p);
    }
}

/** Store number `n` in sector `s` of page `page`, a word at a time from the
 * first on, so that a write-back that meets the store writes some first
 * words of it and the rest as they were. */
static void store(int p, long page, long s, unsigned n)
{
    volatile uint32_t *at = map + (page * CHUNK + s * SECTOR) / 4;
    int j;

    for (j = 0; j < WORDS; j++)
        at[j] = word_of(p, page, j, n);
    stored[page] = 1;
}

/** Tell the host of each slot of this process in the pages from `lo` to `hi`
 * - 1 that a sync which has returned put on the disk and none before. */
static void promise(long lo, long hi)
{
    char line[1024];
    int n = 0;
    long g;

    for (g = lo; g < hi; g++) {
        if (synced[g] == held[g])
            continue;
        synced[g] = held[g];
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %ld:%u", g, held[g]);
        if (n > (int)sizeof(line) - 32) {
            say("ext2cut: held %d%s\n", who, line);
            n = 0;
        }
    }
    if (n > 0)
        say("ext2cut: held %d%s\n", who, line);
}

/** Wait until all of the team have come here. */
static void meet(void)
{
    int turn = __atomic_load_n(&shared->turn, __ATOMIC_ACQUIRE);

    if (__sync_add_and_fetch(&shared->waiting, 1) == TEAM) {
        shared->waiting = 0;
        __atomic_store_n(&shared->turn, turn + 1, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&shared->turn, __ATOMIC_ACQUIRE) == turn)
        usleep(500);
}

/** One step of a writer: a few of its slots looked at and stored, each with
 * the number after its last, and then an msync of a range of pages, an fsync,
 * an fdatasync, an unmap and a new mapping, an msync that does not wait, or
 * nothing. */
static void write_step(void)
{
    long i, n = 1 + pick(6), lo, hi;

    for (i = 0; i < n; i++) {
        long g = pick(SLOT_PAGES);

        count_taken(g, g + 1);
        look(who, g, who, held[g]);
        store(who, g, who, ++held[g]);
    }
    lo = pick(SLOT_PAGES);
    hi = lo + 1 + pick(SLOT_PAGES - lo);
    switch (pick(10)) {
    case 0:
    case 1:
    case 2:
        require(msync((char *)map + lo * CHUNK, (size_t)(hi - lo) * CHUNK, MS_SYNC) == 0, "msync");
        promise(lo, hi);
        break;
    case 3:
        require(fsync(file) == 0, "fsync " MAPPED);
        promise(0, SLOT_PAGES);
        break;
    case 4:
        require(fdatasync(file) == 0, "fdatasync " MAPPED);
        promise(0, SLOT_PAGES);
        break;
    case 5:
        unmap_file();
        map_file(0);
        break;
    case 6:
        require(msync((char *)map + lo * CHUNK, (size_t)(hi - lo) * CHUNK, MS_ASYNC) == 0,
                "msync MS_ASYNC");
        break;
    default:
        break;
    }
}

/** One step of the process that moves the file's end, its step `i`: the end
 * put at a sector of the tail drawn, which it tells the host before, since a
 * cut may find it from then on; the tail's sectors looked at, where those a
 * cut took and a growth gave back must hold zeros; some of them stored with
 * the step's number; and an fsync now and then, which keeps the end. */
static void end_step(unsigned i)
{
    static unsigned tail[TAILS];
    static long sectors;
    long to = pick(TAILS + 1), s, n;

    move_end(i, BASE + to * SECTOR);
    require(ftruncate(file, BASE + to * SECTOR) == 0, "set the end of " MAPPED);
    for (s = to; s < sectors; s++)
        tail[s] = 0;
    for (s = to / 8 + (to % 8 != 0); s < TAIL_PAGES; s++)
        stored[SLOT_PAGES + s] = 0; /* the cut took these, not reclaim */
    sectors = to;
    for (s = 0; s < sectors; s++) {
        count_taken(SLOT_PAGES + s / 8, SLOT_PAGES + s / 8 + 1);
        look(ENDER, SLOT_PAGES + s / 8, s % 8, tail[s]);
    }
    for (n = sectors > 0 ? 1 + pick(6) : 0; n > 0; n--) {
        s = pick(sectors);
        store(ENDER, SLOT_PAGES + s / 8, s % 8, tail[s] = i);
    }
    if (pick(3) == 0) {
        require(fsync(file) == 0, "fsync " MAPPED);
        say("ext2cut: ended %u\n", i);
    }
}

/**
 * Process `p` of the team: `rounds` rounds of `steps` steps. At the end of a
 * round all unmap the file, half of them then sync what they stored through
 * the mapping that is gone, some close it, and none maps it again before all
 * are there, so that the file's last mapping goes and its record with it.
 */
static void run(long seed, int p, long rounds, long steps)
{
    long r, i;
    unsigned end = 0;

    who = p;
    rng = (unsigned long long)seed * 0x9E3779B97F4A7C15ULL + (unsigned long long)p + 1;
    file = -1;
    map_file(1);
    for (r = 0; r < rounds; r++) {
        for (i = 0; i < steps; i++) {
            if (p == ENDER)
                end_step(++end);
            else
                write_step();
        }
        unmap_file();
        if (p != ENDER && pick(2)) {
            require(fsync(file) == 0, "fsync " MAPPED);
            promise(0, SLOT_PAGES);
        }
        meet();
        map_file((int)pick(2));
        if (p != ENDER)
            for (i = 0; i < SLOT_PAGES; i++)
                look(p, i, p, held[i]);
    }
    unmap_file();
    require(close(file) == 0, "close " MAPPED);
    _exit(0);
}

/** The number after `name` in the file `path` of /proc. */
static long count_in(const char *path, const char *name)
{
    static char buf[8192];
    int fd = open(path, O_RDONLY);
    ssize_t n;
    char *at;

    require(fd >= 0, path);
    n = read(fd, buf, sizeof(buf) - 1);
    require(n > 0 && close(fd) == 0, path);
    buf[n] = 0;
    at = strstr(buf, name);
    require(at != NULL, name);
    return strtol(at + strlen(name), NULL, 10);
}

/** Tell how many pages the kernel has taken back from its caches and from
 * processes, and fail when they are fewer than `cut.taken=`: memory was then
 * not short, whatever hog there was. */
void was_short(void)
{
    long taken =
        count_in("/proc/vmstat", "pgsteal_kswapd ") + count_in("/proc/vmstat", "pgsteal_direct ");

    say("ext2cut: the kernel took %ld pages back\n", taken);
    if (taken < opt("cut.taken=", 0))
        fail("memory was not short: the kernel took %ld pages back", taken);
}

/**
 * Take memory, 64 KiB at a time, until less than `leave` KiB is available,
 * give a quarter of `leave` back and take it again, until killed: the memory
 * is then always short enough that kswapd and the team's own faults take the
 * file's pages, which count as available, and never so short that the kernel
 * ends a process for it, as a hog of a fixed size makes it.
 */
void press(long leave)
{
    const size_t room = (size_t)1 << 30, step = 65536;
    size_t at = 0, i;
    char *p;

    p = mmap(NULL, room, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1,
             0);
    require(p != MAP_FAILED, "map the hog");
    for (;;) {
        if (at + step <= room && count_in("/proc/meminfo", "MemAvailable:") > leave) {
            for (i = 0; i < step; i += CHUNK)
                p[at + i] = 1;
            at += step;
            continue;
        }
        for (i = 0; at >= step && i < (size_t)leave * 256; i += step) {
            at -= step;
            require(madvise(p + at, step, MADV_DONTNEED) == 0, "give memory back");
        }
        usleep(2000);
    }
}

/** Make the group /cg/team, which holds its processes to `high` KiB of
 * memory by its memory.high. */
static void make_group(long high)
{
    char text[32];

    require(mkdir("/cg", 0755) == 0 && mount("none", "/cg", "cgroup2", 0, NULL) == 0,
            "mount cgroup2");
    sysctl("/cg/cgroup.subtree_control", "+memory");
    require(mkdir("/cg/team", 0755) == 0, "mkdir /cg/team");
    snprintf(text, sizeof(text), "%ld", high * 1024);
    sysctl("/cg/team/memory.high", text);
}

/**
 * The load of cut.load=mapped: a file of SLOT_PAGES pages, all holes and
 * synced, which WRITERS processes and ENDER map shared and store to for
 * `cut.rounds=` rounds of `cut.steps=` steps each (`run`), with the flusher
 * waking every 50 ms. Reclaim takes the file's pages in two ways: `cut.high=`
 * KiB is the memory.high of the team's group, over which each of them
 * reclaims from the group itself, whose pages are nearly all the file's; and
 * a process outside the group leaves `cut.leave=` KiB of the machine's memory
 * (`press`), for kswapd. The second alone takes other caches first and hardly
 * a page of the file. Say how many pages reclaim took from under a mapping
 * that had stored to them, and fail when it took fewer than `cut.taken=`,
 * since the case is then not the one it is for.
 */
void mapped_load(void)
{
    long seed = opt("cut.seed=", 6315), rounds = opt("cut.rounds=", 4);
    long steps = opt("cut.steps=", 20), leave = opt("cut.leave=", 0);
    long high = opt("cut.high=", 0);
    pid_t team[TEAM], hogger = -1;
    int p, status;

    require(rounds > 0 && steps > 0 && rounds * steps < 65536, "the load's arguments");
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(shared != MAP_FAILED, "map the team's counts");
    file = open(MAPPED, O_CREAT | O_EXCL | O_RDWR, 0644);
    require(file >= 0 && ftruncate(file, BASE) == 0 && fsync(file) == 0 && close(file) == 0,
            MAPPED);
    sync();
    sysctl("/proc/sys/vm/dirty_writeback_centisecs", "5");
    sysctl("/proc/sys/vm/dirty_expire_centisecs", "5");
    move_end(0, BASE);
    say("ext2cut: ended 0\n");
    say("ext2cut: ready\n");
    if (high > 0)
        make_group(high);
    if (leave > 0) {
        hogger = fork();
        require(hogger >= 0, "fork");
        if (hogger == 0)
            press(leave);
    }
    for (p = 0; p < TEAM; p++) {
        team[p] = fork();
        require(team[p] >= 0, "fork");
        if (team[p] == 0 && high > 0)
            sysctl("/cg/team/cgroup.procs", "0");
        if (team[p] == 0)
            run(seed, p, rounds, steps);
    }
    for (p = 0; p < TEAM; p++) {
        require(waitpid(team[p], &status, 0) == team[p], "wait");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            fail("process %d of the team ends with status 0x%x", p, status);
    }
    if (hogger > 0)
        end_process(hogger, "end the hog");
    say("ext2cut: reclaim took %ld pages stored to, and %ld came back\n", shared->taken,
        count_in("/proc/vmstat", "workingset_refault_file "));
    if (shared->taken < opt("cut.taken=", 0))
        fail("reclaim took %ld pages of " MAPPED ", too few", shared->taken);
    say("ext2cut: mapped done\n");
}
