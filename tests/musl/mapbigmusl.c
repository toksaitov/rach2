/**
 * mapbigmusl: a file larger than the machine's memory read again and again
 * through a shared mapping, beside an idle program, first alone and then
 * while other processes write the file: nothing is killed, since the clean
 * pages of the file can always be given back, and no page is lost or old
 * (filemap_disk_page and disk_page_rest in rach2/sys/mm/filemap.c).
 *
 * Usage: mapbigmusl EXT2DEVICE
 *
 * EXT2DEVICE is an ext2 volume of 4 KiB blocks with room for a file a
 * quarter larger than the machine's memory, which the check mounts on
 * /tmp/mapbigmusl.mnt. In order:
 *
 * * A child takes a quarter of the memory, writes each of its pages and
 *   sleeps to the end.
 * * The file is written, each word with a pattern of its page, its place and
 *   the page's generation, 0.
 * * ALONE passes read a word of every page through a mapping of a descriptor
 *   open only to read. A kernel whose reclaim cannot reach the file's pages
 *   stalls here, and the rule of a sustained stall kills the reader or the
 *   idle child.
 * * BESIDE passes do so while one child writes pages with pwrite(2) and
 *   another stores into pages through a writable shared mapping, each page
 *   with its next generation, which the child gives in memory that all share
 *   before it begins the page and again after it. The reader finds each page
 *   with its own number and with a generation from the last one that was
 *   whole before the read to the last one begun after it.
 * * With the writers ended, every word of every page is as the last write
 *   left it, through the mapping, and through read(2) once the volume has
 *   been unmounted and mounted again.
 * * The idle child lives and its memory holds what it wrote, and
 *   /proc/vmstat's oom_kill is what it was.
 *
 * It prints MAPBIGMUSL OK and exits 0 when every check held, or MAPBIGMUSL
 * FAIL with the reason of each that failed and exits 1. `tests/run large`'s
 * case `mapped` runs it as root on a machine of 128 MiB.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE      4096ul
#define WORDS     (PAGE / 4)
#define ALONE     8u
#define BESIDE    3u
#define EVERY     8ul /* one page of so many is each writer's */
#define BURST     8u  /* pages a writer writes between two rests */
#define MOUNT_DIR "/tmp/mapbigmusl.mnt"
#define BIG_FILE  MOUNT_DIR "/big"

/* The failed checks. */
static int failures;

/* The file's pages. */
static unsigned long pages;

/* In memory the processes share: the generation of each page that a writer
 * has begun and the last one it has finished, and the word that ends the
 * writers. */
static volatile uint32_t *begun, *done, *stop;

/** Record the failed check `what`. */
static void miss(const char *what)
{
    printf("MAPBIGMUSL FAIL (%s)\n", what);
    fflush(stdout);
    failures++;
}

/** The number after `name` at the start of a line of the file `path`, or -1
 * when no line has it. */
static long field(const char *path, const char *name)
{
    char line[256];
    size_t n = strlen(name);
    long v = -1;
    FILE *f = fopen(path, "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, name, n) == 0 && (line[n] == ' ' || line[n] == ':')) {
            v = strtol(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(f);
    return v;
}

/** Word `w` of page `page` in its generation `gen`: the page's number, the
 * generation, and then a mix of the three. */
static uint32_t word(unsigned long page, unsigned long w, uint32_t gen)
{
    if (w < 2) {
        return w == 0 ? (uint32_t)page : gen;
    }
    return (uint32_t)(page * 2654435761ul) ^ (uint32_t)(w * 40503ul) ^ (gen * 0x9E3779B1u);
}

/** Write page `page`, at `p`, in its generation `gen`. */
static void fill(volatile uint32_t *p, unsigned long page, uint32_t gen)
{
    unsigned long w;

    for (w = 0; w < WORDS; w++) {
        p[w] = word(page, w, gen);
    }
}

/** Whether every word of the page at `p` is page `page`'s last. */
static int whole(const volatile uint32_t *p, unsigned long page)
{
    unsigned long w;

    for (w = 0; w < WORDS; w++) {
        if (p[w] != word(page, w, done[page])) {
            printf("mapbigmusl: page %lu word %lu: %08x, not %08x of generation %u\n", page, w,
                   (unsigned)p[w], (unsigned)word(page, w, done[page]), (unsigned)done[page]);
            return 0;
        }
    }
    return 1;
}

/** Start the idle child: a quarter of the memory, written, and held. It
 * answers SIGTERM by leaving with 0 when its memory is as it wrote it. The
 * child's pid, once it has written its memory. */
static pid_t start_idle(unsigned long bytes)
{
    int ready[2];
    char c;
    pid_t pid;
    sigset_t term;

    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    if (pipe(ready) != 0) {
        return -1;
    }
    sigprocmask(SIG_BLOCK, &term, NULL);
    pid = fork();
    if (pid == 0) {
        volatile uint32_t *held =
            mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned long i;
        int sig;

        if (held == MAP_FAILED) {
            _exit(2);
        }
        for (i = 0; i < bytes / PAGE; i++) {
            held[i * WORDS] = (uint32_t)i + 1;
        }
        (void)!write(ready[1], "r", 1);
        sigwait(&term, &sig);
        for (i = 0; i < bytes / PAGE; i++) {
            if (held[i * WORDS] != (uint32_t)i + 1) {
                _exit(1);
            }
        }
        _exit(0);
    }
    sigprocmask(SIG_UNBLOCK, &term, NULL);
    close(ready[1]);
    if (pid > 0 && read(ready[0], &c, 1) != 1) {
        pid = -1;
    }
    close(ready[0]);
    return pid;
}

/** A writer: the pages that leave `rest` when divided by EVERY, each in its
 * next generation, through `map` or, when that is NULL, with pwrite(2) on
 * `fd`, until `*stop`. Leaves with 0, or 1 for a write that failed. */
static void writer(int fd, volatile uint32_t *map, unsigned long rest)
{
    static uint32_t buf[WORDS];
    unsigned long page = rest;
    unsigned int n = 0;

    while (!*stop) {
        begun[page]++;
        if (map) {
            fill(map + page * WORDS, page, begun[page]);
        } else {
            fill(buf, page, begun[page]);
            if (pwrite(fd, buf, PAGE, (off_t)(page * PAGE)) != (ssize_t)PAGE) {
                _exit(1);
            }
        }
        done[page] = begun[page];
        /* A step prime to the count of the writer's pages spreads them. */
        page += EVERY * 509;
        if (page >= pages) {
            page = page % (EVERY * 509) / EVERY * EVERY + rest;
            page = page + EVERY < pages ? page + EVERY : rest;
        }
        if (++n % BURST == 0) {
            /* interval: some pages a tick leave the reader the disk */
            usleep(1000);
        }
    }
    _exit(0);
}

/** Read two words of every page at `map`, `passes` times, and judge the
 * page's number and generation. */
static void read_passes(const volatile uint32_t *map, unsigned int passes, const char *what)
{
    unsigned long page, other = 0, old = 0, early = 0;
    unsigned int n;

    for (n = 0; n < passes; n++) {
        for (page = 0; page < pages; page++) {
            uint32_t least = done[page];
            uint32_t number = map[page * WORDS], gen = map[page * WORDS + 1];

            other += number != (uint32_t)page;
            old += gen < least;
            early += gen > begun[page];
        }
        printf("mapbigmusl: %s: pass %u of %u: pgsteal_file %ld\n", what, n + 1, passes,
               field("/proc/vmstat", "pgsteal_file"));
        fflush(stdout);
    }
    if (other || old || early) {
        printf("mapbigmusl: %s: %lu of another page, %lu old, %lu not yet written\n", what, other,
               old, early);
        miss("a page read through the mapping was not the file's");
    }
}

/** The passes beside the two writers, and every page after them. */
static void check_beside(int fd)
{
    volatile uint32_t *map = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned long page, wrong = 0, written = 0;
    pid_t pid[2];
    int i, status;

    if (map == MAP_FAILED) {
        miss("the writable mapping");
        return;
    }
    for (i = 0; i < 2; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            writer(fd, i ? map : NULL, i ? 3 : 1);
        }
    }
    read_passes(map, BESIDE, "beside writers");
    *stop = 1;
    for (i = 0; i < 2; i++) {
        if (pid[i] < 0 || waitpid(pid[i], &status, 0) != pid[i] || status != 0) {
            miss(i ? "the child that stores" : "the child that writes");
        }
    }
    for (page = 0; page < pages; page++) {
        wrong += !whole(map + page * WORDS, page);
        written += done[page];
    }
    printf("mapbigmusl: %lu pages written beside the reader\n", written);
    if (wrong) {
        miss("a page of the mapping is not as the last write left it");
    }
    if (written == 0) {
        miss("no page was written beside the reader");
    }
    munmap((void *)map, pages * PAGE);
}

/** Every page of the file through read(2), once the volume has been unmounted
 * and mounted again. */
static void check_disk(const char *device)
{
    static uint32_t buf[WORDS];
    unsigned long page, wrong = 0;
    int fd;

    if (umount(MOUNT_DIR) != 0 || mount(device, MOUNT_DIR, "ext2", 0, NULL) != 0 ||
        (fd = open(BIG_FILE, O_RDONLY)) < 0) {
        miss("the volume does not mount again");
        return;
    }
    for (page = 0; page < pages; page++) {
        wrong += read(fd, buf, PAGE) != (ssize_t)PAGE || !whole(buf, page);
    }
    if (wrong) {
        miss("a page on the disk is not as the last write left it");
    }
    close(fd);
}

/** Write the file, every page in its generation 0; 0, or -1. */
static int make_file(void)
{
    static uint32_t buf[WORDS];
    unsigned long page;
    int fd = open(BIG_FILE, O_RDWR | O_CREAT | O_TRUNC, 0644);

    for (page = 0; fd >= 0 && page < pages; page++) {
        fill(buf, page, 0);
        if (write(fd, buf, PAGE) != (ssize_t)PAGE) {
            close(fd);
            return -1;
        }
    }
    return fd < 0 ? -1 : close(fd);
}

int main(int argc, char **argv)
{
    long total = field("/proc/meminfo", "MemTotal"), kills = field("/proc/vmstat", "oom_kill");
    volatile uint32_t *map;
    pid_t idle;
    int fd, status;

    if (argc != 2 || total <= 0 || kills < 0) {
        fprintf(stderr, "usage: mapbigmusl EXT2DEVICE, with /proc mounted\n");
        return 2;
    }
    pages = (unsigned long)total / 4 * 5 / 4;
    begun = mmap(NULL, (2 * pages + 1) * sizeof(*begun), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (begun == MAP_FAILED) {
        perror("mapbigmusl: mmap");
        return 1;
    }
    done = begun + pages;
    stop = done + pages;
    idle = start_idle((unsigned long)total / 4 * 1024);
    mkdir(MOUNT_DIR, 0755);
    if (idle < 0 || mount(argv[1], MOUNT_DIR, "ext2", 0, NULL) != 0 || make_file() != 0 ||
        (fd = open(BIG_FILE, O_RDONLY)) < 0) {
        printf("MAPBIGMUSL FAIL (setup: %s)\n", strerror(errno));
        return 1;
    }
    printf("mapbigmusl: %lu pages, memory %ld kB\n", pages, total);
    fflush(stdout);
    map = mmap(NULL, pages * PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        miss("the mapping");
    } else {
        read_passes(map, ALONE, "alone");
        munmap((void *)map, pages * PAGE);
    }
    close(fd);
    fd = open(BIG_FILE, O_RDWR);
    check_beside(fd);
    close(fd);
    check_disk(argv[1]);
    kill(idle, SIGTERM);
    if (waitpid(idle, &status, 0) != idle || status != 0) {
        miss("the idle child was killed, or its memory changed");
    }
    if (field("/proc/vmstat", "oom_kill") != kills) {
        miss("the kernel killed a process");
    }
    unlink(BIG_FILE);
    umount(MOUNT_DIR);
    if (failures) {
        return 1;
    }
    printf("MAPBIGMUSL OK\n");
    return 0;
}
