/*
 * guest.c: a root's init that runs rach2-read-ahead once over a volume whose
 * files are in memory in part, alone or beside a program that uses the disk.
 *
 * The first disk, which run.sh makes, is mounted at /nix/store, where the
 * reader opens its files. The words of the kernel's line choose the run:
 *
 *   ra.list=WHAT    what the reader's list names:
 *                   big     one file of 360 MiB, whole (the default)
 *                   many    120 files of 3 MiB, whole
 *                   sparse  seven runs of 8 to 104 pages in each of the 120
 *                   small   runs of 1 to 16 pages in each of the 120
 *   ra.before=HOW   what an ordinary descriptor has read of each file:
 *                   none    nothing (the default)
 *                   head    the first MiB, 128 KiB at a time
 *                   odd     the first MiB and some pages, 4 KiB at a time
 *                   touch   a page at each of some places of a mapping
 *                   pages   a page in each 256 KiB, with no reading ahead
 *   ra.beside=WHO   the program beside the reader, begun 200 ms after the
 *                   reader's first read:
 *                   none    (the default)
 *                   read    reads 200 MiB from start to end
 *                   endless reads 1 GiB from start to end
 *                   random  reads 4 KiB at 4,000 places, 1 ms apart
 *                   start   reads 128 KiB at 800 places, 2 ms apart
 *                   write   writes and syncs 4 KiB 100 times, 100 ms apart
 *                   held:KIB:US:N   reads KIB at N places, US microseconds
 *                           after each, with the map of its file in memory
 *                   order:KIB:US:N  the same from the file's start on
 *                   fault:US:N      touches N pages of a mapping of the file,
 *                           each 128 KiB from the others, with its map in
 *                           memory
 *   ra.reader=0     leave the reader out, for the other program's own time
 *
 * It prints the reader's messages, what the program beside it took and how
 * much the disk read meanwhile for others than that program, and powers the
 * machine off.
 */
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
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

#define PAGE  4096
#define FILES 120
#define MIB   (1024 * 1024)

static char line[4096], buffer[128 * 1024];
static const int sparse[] = {104, 17, 32, 8, 15, 32, 22};

/** The value of the word `name` of the kernel's line, or `other`. */
static const char *word(const char *name, const char *other)
{
    static char value[8][32];
    static int used;
    const char *at = strstr(line, name);
    char *to = value[used++ % 8];

    if (!at) {
        return other;
    }
    at += strlen(name);
    snprintf(to, 32, "%.*s", (int)strcspn(at, " \n"), at);
    return to;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static void rest(long us)
{
    struct timespec t = {us / 1000000, us % 1000000 * 1000};

    nanosleep(&t, NULL);
}

/** End the machine with a message when `bad`. */
static void check(int bad, const char *what)
{
    if (bad) {
        perror(what);
        sync();
        reboot(RB_POWER_OFF);
    }
}

/** A number below `n` of a fixed sequence. */
static uint32_t pick(uint32_t n)
{
    static uint32_t x = 2463534242u;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x % n;
}

/** Bring part of the file `path` into memory in the way `how`; `turn` counts
 * the files. */
static void before(const char *path, const char *how, int turn)
{
    int fd = open(path, O_RDONLY);
    long size, at, end, step;
    volatile const char *map;

    check(fd < 0, path);
    size = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    if (!strcmp(how, "head") || !strcmp(how, "odd")) {
        step = !strcmp(how, "odd") ? PAGE : (long)sizeof(buffer);
        end = MIB + (step == PAGE ? (turn + 7) % 32 * PAGE : 0);
        for (at = 0; at < end; at += step) {
            check(read(fd, buffer, (size_t)step) != step, "read");
        }
    } else if (!strcmp(how, "touch")) {
        map = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
        check(map == MAP_FAILED, "mmap");
        for (at = 0; at < size / MIB * 2; at++) {
            (void)map[(long)pick((uint32_t)(size / PAGE)) * PAGE];
        }
        munmap((void *)map, (size_t)size);
    } else if (!strcmp(how, "pages")) {
        posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
        for (at = 65536; at < size; at += 262144) {
            check(pread(fd, buffer, PAGE, at) != PAGE, "pread");
        }
    }
    close(fd);
}

/** Add to `list` the line of the file `path` with the runs that `what` says. */
static void add(FILE *list, const char *path, const char *what)
{
    struct stat st;
    long pages, at = 0;
    int i;

    check(stat(path, &st) != 0, path);
    pages = st.st_size / PAGE;
    fprintf(list, "%lld ", (long long)st.st_size);
    if (!strcmp(what, "sparse")) {
        for (i = 0; i < 7; i++) {
            fprintf(list, "%s%ld+%d", i ? "," : "", at, sparse[i]);
            at += pages / 7;
        }
    } else if (!strcmp(what, "small")) {
        for (i = 0; at + 64 < pages; i++) {
            long count = 1 + (long)pick(16);

            fprintf(list, "%s%ld+%ld", i ? "," : "", at, count);
            at += count + 1 + (long)pick(48);
        }
    } else {
        fprintf(list, "0+%ld", pages);
    }
    fprintf(list, " %s\n", path);
}

/** The sectors that the first disk has read. */
static long sectors(void)
{
    char text[256];
    long n = 0;
    FILE *f = fopen("/proc/diskstats", "r");

    while (f && fgets(text, sizeof(text), f)) {
        if (sscanf(text, "%*u %*u disk0 %*u %*u %ld", &n) == 1) {
            break;
        }
    }
    if (f) {
        fclose(f);
    }
    return n;
}

/** Wait until the reader has done with its first list, which is empty. */
static void begun(void)
{
    char text[256];
    int seen = 0;
    FILE *f;

    while (!seen) {
        rest(5000);
        f = fopen("/tmp/log", "r");
        while (f && !seen && fgets(text, sizeof(text), f)) {
            seen = strstr(text, "begin: 0 MiB") != NULL;
        }
        if (f) {
            fclose(f);
        }
    }
}

/* What the program beside the reader does `n` times, `gap` microseconds after
 * each, with `size` bytes. */
struct load {
    enum { ORDER, PLACES, HELD, FAULT, WRITE } how;
    long size, gap, n;
};

/** Give the load that `who` names. */
static struct load load_of(const char *who)
{
    struct load l = {WRITE, PAGE, 100000, 100};

    if (!strcmp(who, "read") || !strcmp(who, "endless")) {
        l.how = ORDER;
        l.size = sizeof(buffer);
        l.gap = 0;
        l.n = (!strcmp(who, "read") ? 200L : 1024L) * MIB / l.size;
    } else if (!strcmp(who, "random") || !strcmp(who, "start")) {
        l.how = PLACES;
        l.size = !strcmp(who, "random") ? PAGE : (long)sizeof(buffer);
        l.gap = !strcmp(who, "random") ? 1000 : 2000;
        l.n = !strcmp(who, "random") ? 4000 : 800;
    } else if (sscanf(who, "held:%ld:%ld:%ld", &l.size, &l.gap, &l.n) == 3) {
        l.how = HELD;
        l.size *= 1024;
    } else if (sscanf(who, "order:%ld:%ld:%ld", &l.size, &l.gap, &l.n) == 3) {
        l.how = ORDER;
        l.size *= 1024;
    } else if (sscanf(who, "fault:%ld:%ld", &l.gap, &l.n) == 2) {
        l.how = FAULT;
        l.size = sizeof(buffer);
    } else {
        check(strcmp(who, "write") != 0, who);
    }
    check(l.size <= 0 || l.size > (long)sizeof(buffer), who);
    return l;
}

/** Bring the map of the other program's file into memory alone, by the last
 * page of each 4 MiB, which has a block of the map of its own. */
static void hold_map(void)
{
    int fd = open("/nix/store/x/other", O_RDONLY);
    long at;

    check(fd < 0, "/nix/store/x/other");
    posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
    for (at = 4L * MIB; at <= 1024L * MIB; at += 4L * MIB) {
        check(pread(fd, buffer, PAGE, at - PAGE) != PAGE, "pread");
    }
    close(fd);
}

/** Use the disk as `who` says and say what it took. The reader runs when
 * `reads`. */
static void beside(const char *who, int reads)
{
    const struct load l = load_of(who);
    const long pieces = 1024L * MIB / (long)sizeof(buffer);
    int fd = open(l.how == WRITE ? "/nix/store/x/note" : "/nix/store/x/other",
                  l.how == WRITE ? O_RDWR | O_CREAT : O_RDONLY, 0644);
    volatile const char *map = NULL;
    double start, took, most = 0, sum = 0;
    long was, i;

    check(fd < 0, "beside");
    if (l.how == PLACES || l.how == HELD) {
        posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
    } else if (l.how == FAULT) {
        map = mmap(NULL, 1024L * MIB, PROT_READ, MAP_PRIVATE, fd, 0);
        check(map == MAP_FAILED, "mmap");
    }
    if (reads) {
        begun();
    }
    rest(200000);
    was = sectors();
    start = now();
    for (i = 0; i < l.n; i++) {
        double at = now();

        if (l.how == WRITE) {
            check(pwrite(fd, buffer, (size_t)l.size, 0) != l.size || fsync(fd) != 0, "write");
        } else if (l.how == FAULT) {
            /* The middle of a piece, since a fault reads as much on each side. */
            (void)map[i * 37 % pieces * (long)sizeof(buffer) + (long)sizeof(buffer) / 2];
        } else if (l.how == ORDER) {
            check(read(fd, buffer, (size_t)l.size) != l.size, "read");
        } else {
            long piece = l.how == HELD ? i % pieces : (long)pick((uint32_t)pieces);

            check(pread(fd, buffer, (size_t)l.size, piece * (long)sizeof(buffer)) != l.size,
                  "pread");
        }
        took = now() - at;
        sum += took;
        most = took > most ? took : most;
        if (l.gap) {
            rest(l.gap);
        }
    }
    took = now() - start;
    i = l.how == WRITE ? 0 : l.n * (l.size / 512);
    printf("beside: %s: %.0f ms, a call %.2f ms, the longest %.1f, disk read %.1f MiB for others\n",
           who, took, sum / (double)l.n, most, (double)(sectors() - was - i) / 2048);
    fflush(stdout);
}

/** Run the reader in the idle classes, its messages in /tmp/log. */
static void reader(void)
{
    struct sched_param none = {0};
    int fd = open("/tmp/log", O_WRONLY | O_CREAT | O_TRUNC, 0600);

    check(fd < 0, "/tmp/log");
    dup2(fd, 2);
    syscall(SYS_sched_setscheduler, 0, SCHED_IDLE, &none);
    syscall(SYS_ioprio_set, 1, 0, 3 << 13);
    setenv("RACH2_READ_AHEAD_TRACE", "1", 1);
    execl("/reader", "rach2-read-ahead", "/tmp/begin", "/tmp/list", (char *)NULL);
    check(1, "/reader");
}

int main(void)
{
    const char *what, *how, *who;
    char path[64];
    FILE *f;
    int i, status = 0, files;
    pid_t reads = -1, other = -1;

    f = fopen("/proc/cmdline", "r");
    check(!f || !fgets(line, sizeof(line), f), "/proc/cmdline");
    fclose(f);
    what = word("ra.list=", "big");
    how = word("ra.before=", "none");
    who = word("ra.beside=", "none");
    check(mount("tmpfs", "/tmp", "tmpfs", 0, "") != 0, "/tmp");
    check(mount("/dev/disk0", "/nix/store", "ext2", 0, "") != 0, "/nix/store");

    f = fopen("/tmp/begin", "w");
    check(!f, "/tmp/begin");
    fclose(f);
    f = fopen("/tmp/list", "w");
    check(!f, "/tmp/list");
    files = strcmp(what, "big") ? FILES : 1;
    for (i = 0; i < files; i++) {
        snprintf(path, sizeof(path), files == 1 ? "/nix/store/x/big" : "/nix/store/x/f%03d", i);
        before(path, how, i);
        add(f, path, what);
    }
    fclose(f);
    if (!strncmp(who, "held:", 5) || !strncmp(who, "fault:", 6)) {
        hold_map();
    }

    if (strcmp(word("ra.reader=", "1"), "0") != 0 && (reads = fork()) == 0) {
        reader();
    }
    if (strcmp(who, "none") != 0 && (other = fork()) == 0) {
        beside(who, reads > 0);
        _exit(0);
    }
    /* The console is slow, so nothing is printed while a program runs. */
    if (other > 0) {
        waitpid(other, NULL, 0);
    }
    if (reads > 0) {
        waitpid(reads, &status, 0);
        f = fopen("/tmp/log", "r");
        while (f && fgets(line, sizeof(line), f)) {
            fputs(line, stdout);
        }
        printf("reader: status %d\n", WEXITSTATUS(status));
    }
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
