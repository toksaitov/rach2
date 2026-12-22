/**
 * shmswapmusl: a manual check that the pages of a tmpfs file, a memfd, a
 * System V segment and shared anonymous memory go to swap and come back
 * whole (rach2/sys/mm/shmem.h), as Linux's shmem pages do.
 *
 * Usage: shmswapmusl DEVICE
 *
 * DEVICE is a block device that mkswap(8) has prepared, with room for twice
 * the machine's memory, since the ordinary kernel takes no raw write to a
 * disk. With U a sixteenth of MemTotal, it makes four objects, each page
 * holding a pattern of its object, its page and its version that no other
 * page and no page of zeros matches:
 *
 *     file    3U on a tmpfs mount of its own, written by pwrite and never
 *             mapped, so that its pages are on no process's page tables
 *     memfd   3U, mapped shared and written through the mapping
 *     shm     2U of a System V segment, attached and written
 *     anon    2U of shared anonymous memory, which a forked child shares
 *
 * Round one: after `swapon`, an anonymous cycler, a child that writes 13U
 * twice and exits, runs until Shmem in /proc/meminfo shows less than the
 * smallest object in memory, CYCLES_MOST times at most. Then each
 * object must have pages in swap by its own count: cachestat's evicted
 * pages for the file and the memfd, smaps' Swap for the three mappings,
 * SHM_INFO's shm_swp and the swap column of /proc/sysvipc/shm for the
 * segment. While they are out, the file is cut to a size inside a page and
 * grown again, and a hole is punched in the memfd from inside one page to
 * inside another; the child reads its share back, the parent reads every
 * object back and writes a second version into every fourth page of the
 * shared anonymous memory, which the child must see. After a second push,
 * `swapoff` must succeed and every page of every object read as the model
 * says, with SwapTotal 0.
 *
 * Round two: after `swapon` again, the objects are made anew and pushed out,
 * then freed while their pages are in swap: the file unlinked and its mount
 * taken away, the memfd closed and unmapped, the segment removed and
 * detached, the child ended and the anonymous memory unmapped. The area's
 * use in /proc/swaps must come back, within SETTLE_TRIES tenths of a second,
 * to what it was before the objects were made, give or take SLOT_SLACK_KB,
 * and Shmem to its start; `swapoff` must succeed, which it does only when no
 * slot of the area is left in use.
 *
 * It prints SHMSWAPMUSL OK and exits 0 when every check held, or
 * SHMSWAPMUSL FAIL with the reason of each that failed and exits 1. Run it
 * as root on a machine of 128 MiB with no swap area on, from the debug shell,
 * on one processor and on two:
 *
 *     exec /musl/shmswapmusl /dev/disk0
 */
#define _GNU_SOURCE /* memfd_create, fallocate */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE           4096ul
#define CYCLES_MOST    8
#define SETTLE_TRIES   100
#define SLOT_SLACK_KB  1024l
#define SHMEM_SLACK_KB 256l
#define MOUNT_DIR      "/tmp/shmswapmusl"
#define FILE_PATH      MOUNT_DIR "/data"

/* cachestat(2), the same number on both architectures. */
#define SYS_CACHESTAT 451

#define OBJ_FILE  0
#define OBJ_MEMFD 1
#define OBJ_SHM   2
#define OBJ_ANON  3
#define OBJS      4

static const char *const obj_names[OBJS] = {"file", "memfd", "shm", "anon"};

/* What a page must hold: the pattern of version `ver`, but zeros in
 * [zlo, zhi), which is [0, PAGE) for a page of zeros. */
struct page_model {
    uint8_t ver;
    uint16_t zlo, zhi;
};

struct obj {
    unsigned long pages;
    unsigned char *map; /* NULL for the file, which is never mapped */
    struct page_model *model;
};

/* cachestat's struct cachestat is five 64-bit words, the evicted pages the
 * fourth, and its range two, the offset and the length; 0 and 0 is the whole
 * file. */
#define CS_WORDS   5
#define CS_EVICTED 3

static int failures;
static struct obj objs[OBJS];
static int file_fd = -1, memfd = -1, shm_id = -1;
static pid_t child = -1;
static int to_child[2] = {-1, -1}, from_child[2] = {-1, -1};

/** Report a failed check. */
static void fail(const char *what)
{
    printf("shmswapmusl: fail: %s\n", what);
    failures++;
}

/** The value of `name` in /proc/meminfo in kB, or -1. */
static long meminfo_kb(const char *name)
{
    char line[256];
    size_t n = strlen(name);
    long v = -1;
    FILE *f = fopen("/proc/meminfo", "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, name, n) == 0 && line[n] == ':') {
            v = strtol(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(f);
    return v;
}

/** The Used column of the first row of /proc/swaps in kB, 0 with none. */
static long swaps_used_kb(void)
{
    char line[512];
    long used = 0;
    FILE *f = fopen("/proc/swaps", "r");

    if (!f) {
        return -1;
    }
    if (fgets(line, sizeof(line), f) && fgets(line, sizeof(line), f)) {
        char name[256], type[32];
        long size;

        if (sscanf(line, "%255s %31s %ld %ld", name, type, &size, &used) != 4) {
            used = -1;
        }
    }
    fclose(f);
    return used;
}

/** The Swap of the region of /proc/self/smaps that starts at `at`, in kB,
 * or -1 when there is no such region. */
static long smaps_swap_kb(const void *at)
{
    char line[512];
    unsigned long start = (unsigned long)at, lo, hi;
    int in = 0;
    long v = -1;
    FILE *f = fopen("/proc/self/smaps", "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2 && strchr(line, '-') < strchr(line, ' ')) {
            in = lo == start;
            continue;
        }
        if (in && strncmp(line, "Swap:", 5) == 0) {
            v = strtol(line + 5, NULL, 10);
            break;
        }
    }
    fclose(f);
    return v;
}

/** The swap column of the segment `id` in /proc/sysvipc/shm, in bytes, or
 * -1. */
static long long sysvipc_swap(int id)
{
    char line[512];
    long long v = -1;
    FILE *f = fopen("/proc/sysvipc/shm", "r");

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        long long col[16];
        unsigned long long mode;
        int key, shmid, n;

        n = sscanf(line,
                   "%d %d %llo %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld",
                   &key, &shmid, &mode, &col[1], &col[2], &col[3], &col[4], &col[5], &col[6],
                   &col[7], &col[8], &col[9], &col[10], &col[11], &col[12], &col[13]);
        if (n == 16 && shmid == id) {
            v = col[13];
            break;
        }
    }
    fclose(f);
    return v;
}

/** cachestat's evicted pages of the file `fd`, or -1. */
static long long evicted_pages(int fd)
{
    uint64_t r[2] = {0, 0}, out[CS_WORDS];

    if (syscall(SYS_CACHESTAT, fd, r, out, 0) != 0) {
        return -1;
    }
    return (long long)out[CS_EVICTED];
}

/** The pattern's word `i` of page `page` of object `o` in version `ver`,
 * never 0. */
static uint32_t word(unsigned o, unsigned long page, unsigned ver, unsigned i)
{
    uint32_t x = (uint32_t)o * 0x9E3779B1u ^ (uint32_t)page * 0x85EBCA77u ^
                 (uint32_t)ver * 0xC2B2AE3Du ^ (uint32_t)i * 0x27D4EB2Fu;

    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 12;
    return x | 1u;
}

/** Fill `buf` with the page `page` of object `o` in version `ver`. */
static void fill(unsigned char *buf, unsigned o, unsigned long page, unsigned ver)
{
    uint32_t *w = (uint32_t *)buf;
    unsigned i;

    for (i = 0; i < PAGE / 4; i++) {
        w[i] = word(o, page, ver, i);
    }
}

/** Whether `buf` holds what the model `m` of page `page` of object `o`
 * says. */
static int page_ok(const unsigned char *buf, unsigned o, unsigned long page,
                   const struct page_model *m)
{
    const uint32_t *w = (const uint32_t *)buf;
    unsigned i, b;

    for (i = 0; i < PAGE / 4; i++) {
        uint32_t want = word(o, page, m->ver, i);

        for (b = 0; b < 4; b++) {
            unsigned at = i * 4 + b;
            unsigned char got = (unsigned char)(w[i] >> (8 * b));
            unsigned char exp = at >= m->zlo && at < m->zhi ? 0 : (unsigned char)(want >> (8 * b));

            if (got != exp) {
                return 0;
            }
        }
    }
    return 1;
}

/** Write every page of object `o` with version `ver`, through its mapping
 * or by pwrite for the file. 0, or -1. */
static int write_obj(unsigned o, unsigned ver)
{
    struct obj *ob = &objs[o];
    unsigned char buf[PAGE];
    unsigned long p;

    for (p = 0; p < ob->pages; p++) {
        if (ob->map) {
            fill(ob->map + p * PAGE, o, p, ver);
        } else {
            fill(buf, o, p, ver);
            if (pwrite(file_fd, buf, PAGE, (off_t)(p * PAGE)) != (ssize_t)PAGE) {
                return -1;
            }
        }
        ob->model[p].ver = (uint8_t)ver;
        ob->model[p].zlo = ob->model[p].zhi = 0;
    }
    return 0;
}

/** Check every page of object `o` against its model; reports the first
 * page that differs under `when`. 1 when all hold. */
static int check_obj(unsigned o, const char *when)
{
    struct obj *ob = &objs[o];
    unsigned char buf[PAGE];
    unsigned long p;
    char what[160];

    for (p = 0; p < ob->pages; p++) {
        const unsigned char *at = ob->map ? ob->map + p * PAGE : buf;

        if (!ob->map && pread(file_fd, buf, PAGE, (off_t)(p * PAGE)) != (ssize_t)PAGE) {
            snprintf(what, sizeof(what), "%s: %s: page %lu: read: %s", when, obj_names[o], p,
                     strerror(errno));
            fail(what);
            return 0;
        }
        if (!page_ok(at, o, p, &ob->model[p])) {
            snprintf(what, sizeof(what), "%s: %s: page %lu differs from version %u", when,
                     obj_names[o], p, ob->model[p].ver);
            fail(what);
            return 0;
        }
    }
    return 1;
}

/** The child's loop: on 'c' it checks its view of the shared anonymous
 * memory, every fourth page of version `v` read next and the rest of
 * version 1, and answers '0' or 'F'; on 'q' it exits. */
static void child_main(void)
{
    struct obj *ob = &objs[OBJ_ANON];
    char cmd, v, ok;
    unsigned long p;

    for (;;) {
        if (read(to_child[0], &cmd, 1) != 1 || cmd == 'q') {
            _exit(0);
        }
        if (read(to_child[0], &v, 1) != 1) {
            _exit(1);
        }
        ok = '0';
        for (p = 0; p < ob->pages && ok == '0'; p++) {
            struct page_model m;

            m.ver = (uint8_t)(p % 4 == 0 ? v - '0' : 1);
            m.zlo = m.zhi = 0;
            if (!page_ok(ob->map + p * PAGE, OBJ_ANON, p, &m)) {
                ok = 'F';
            }
        }
        if (write(from_child[1], &ok, 1) != 1) {
            _exit(1);
        }
    }
}

/** Ask the child to check its view with every fourth page of version
 * `v`. */
static void child_check(char v, const char *when)
{
    char ok = 'F';
    char what[128];

    if (write(to_child[1], "c", 1) != 1 || write(to_child[1], &v, 1) != 1 ||
        read(from_child[0], &ok, 1) != 1 || ok != '0') {
        snprintf(what, sizeof(what), "%s: the child's view of the shared anonymous memory", when);
        fail(what);
    }
}

/** End the child and reap it. */
static void child_end(void)
{
    if (child > 0) {
        (void)write(to_child[1], "q", 1);
        (void)waitpid(child, NULL, 0);
        child = -1;
    }
    close(to_child[1]);
    close(from_child[0]);
}

/** Make the four objects of `unit` pages a unit, the file and its mount
 * among them, and fork the child that shares the anonymous memory. 0, or
 * -1. */
static int make_objs(unsigned long unit)
{
    unsigned o;

    objs[OBJ_FILE].pages = 3 * unit;
    objs[OBJ_MEMFD].pages = 3 * unit;
    objs[OBJ_SHM].pages = 2 * unit;
    objs[OBJ_ANON].pages = 2 * unit;
    for (o = 0; o < OBJS; o++) {
        objs[o].model = calloc(objs[o].pages, sizeof(struct page_model));
        objs[o].map = NULL;
        if (!objs[o].model) {
            return -1;
        }
    }
    (void)mkdir(MOUNT_DIR, 0700);
    if (mount("tmpfs", MOUNT_DIR, "tmpfs", 0, "mode=0700") != 0) {
        perror("shmswapmusl: mount");
        return -1;
    }
    file_fd = open(FILE_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memfd = memfd_create("shmswapmusl", 0);
    if (file_fd < 0 || memfd < 0 || ftruncate(memfd, (off_t)(objs[OBJ_MEMFD].pages * PAGE)) != 0) {
        perror("shmswapmusl: file");
        return -1;
    }
    objs[OBJ_MEMFD].map =
        mmap(NULL, objs[OBJ_MEMFD].pages * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    shm_id = shmget(IPC_PRIVATE, objs[OBJ_SHM].pages * PAGE, IPC_CREAT | 0600);
    objs[OBJ_SHM].map = shm_id >= 0 ? shmat(shm_id, NULL, 0) : (void *)-1;
    objs[OBJ_ANON].map = mmap(NULL, objs[OBJ_ANON].pages * PAGE, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (objs[OBJ_MEMFD].map == MAP_FAILED || objs[OBJ_SHM].map == (void *)-1 ||
        objs[OBJ_ANON].map == MAP_FAILED) {
        perror("shmswapmusl: map");
        return -1;
    }
    for (o = 0; o < OBJS; o++) {
        if (write_obj(o, 1) != 0) {
            perror("shmswapmusl: write");
            return -1;
        }
    }
    if (pipe(to_child) != 0 || pipe(from_child) != 0) {
        return -1;
    }
    child = fork();
    if (child == 0) {
        close(to_child[1]);
        close(from_child[0]);
        child_main();
    }
    close(to_child[0]);
    close(from_child[1]);
    return child > 0 ? 0 : -1;
}

/** Free the four objects, the child among them, whatever is in swap. */
static void free_objs(void)
{
    unsigned o;

    child_end();
    if (objs[OBJ_MEMFD].map && objs[OBJ_MEMFD].map != MAP_FAILED) {
        munmap(objs[OBJ_MEMFD].map, objs[OBJ_MEMFD].pages * PAGE);
    }
    if (objs[OBJ_SHM].map && objs[OBJ_SHM].map != (void *)-1) {
        shmdt(objs[OBJ_SHM].map);
    }
    if (shm_id >= 0) {
        shmctl(shm_id, IPC_RMID, NULL);
    }
    if (objs[OBJ_ANON].map && objs[OBJ_ANON].map != MAP_FAILED) {
        munmap(objs[OBJ_ANON].map, objs[OBJ_ANON].pages * PAGE);
    }
    if (memfd >= 0) {
        close(memfd);
    }
    if (file_fd >= 0) {
        close(file_fd);
        unlink(FILE_PATH);
    }
    umount(MOUNT_DIR);
    rmdir(MOUNT_DIR);
    for (o = 0; o < OBJS; o++) {
        free(objs[o].model);
        objs[o].model = NULL;
        objs[o].map = NULL;
    }
    file_fd = memfd = shm_id = -1;
}

/** Run the cycler: a child that writes `kb` of anonymous memory twice and
 * exits. 0, or -1. */
static int cycle(long kb)
{
    pid_t pid = fork();
    int status;

    if (pid == 0) {
        unsigned long len = (unsigned long)kb * 1024ul, i;
        int pass;
        unsigned char *m =
            mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (m == MAP_FAILED) {
            _exit(1);
        }
        for (pass = 0; pass < 2; pass++) {
            for (i = 0; i < len; i += PAGE) {
                m[i] = (unsigned char)(i / PAGE + (unsigned long)pass + 1u);
            }
        }
        _exit(0);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        return -1;
    }
    return 0;
}

/** Push the objects out until less than the smallest object is in memory,
 * so each object must have pages in swap. `made_kb` is the kB of Shmem
 * the ten units hold above `base_kb`; the smallest holds two units.
 * 1 when the count falls below two units. */
static int push(long unit_kb, long base_kb, long made_kb, const char *when)
{
    long page_kb = PAGE / 1024, smallest = 2 * (unit_kb / page_kb) * page_kb;
    int i;
    char what[128];

    for (i = 0; i < CYCLES_MOST; i++) {
        if (cycle(13 * unit_kb) != 0) {
            snprintf(what, sizeof(what), "%s: the cycler failed", when);
            fail(what);
            return 0;
        }
        if (meminfo_kb("Shmem") - base_kb < smallest) {
            printf("shmswapmusl: %s: Shmem %ld kB of %ld kB after %d cycles, swap used %ld kB\n",
                   when, meminfo_kb("Shmem") - base_kb, made_kb, i + 1, swaps_used_kb());
            return 1;
        }
    }
    snprintf(what, sizeof(what), "%s: Shmem still holds %ld kB of %ld kB after %d cycles", when,
             meminfo_kb("Shmem") - base_kb, made_kb, CYCLES_MOST);
    fail(what);
    return 0;
}

/** Check that each object has pages in swap by its own count. */
static void check_out(void)
{
    struct shm_info use;
    char what[160];
    long long ev;
    long sw;

    ev = evicted_pages(file_fd);
    if (ev <= 0) {
        snprintf(what, sizeof(what), "file: cachestat gives %lld evicted pages", ev);
        fail(what);
    }
    ev = evicted_pages(memfd);
    sw = smaps_swap_kb(objs[OBJ_MEMFD].map);
    if (ev <= 0 || sw <= 0) {
        snprintf(what, sizeof(what), "memfd: cachestat gives %lld evicted pages, smaps %ld kB", ev,
                 sw);
        fail(what);
    }
    sw = smaps_swap_kb(objs[OBJ_SHM].map);
    memset(&use, 0, sizeof(use));
    if (shmctl(0, SHM_INFO, (struct shmid_ds *)(void *)&use) < 0 || use.shm_swp == 0 || sw <= 0 ||
        sysvipc_swap(shm_id) <= 0) {
        snprintf(what, sizeof(what),
                 "shm: SHM_INFO gives %lu pages in swap and %lu in memory, smaps %ld kB, "
                 "/proc/sysvipc/shm %lld bytes",
                 use.shm_swp, use.shm_rss, sw, sysvipc_swap(shm_id));
        fail(what);
    }
    sw = smaps_swap_kb(objs[OBJ_ANON].map);
    if (sw <= 0) {
        snprintf(what, sizeof(what), "anon: smaps gives %ld kB in swap", sw);
        fail(what);
    }
}

/** Cut the file to a size inside page `p`, `tail` bytes into it, and grow
 * it back, and punch the memfd from inside page `q` to inside page
 * `q + n`, while their pages are out; the models follow. */
static void cut_and_punch(unsigned long p, unsigned tail, unsigned long q, unsigned long n)
{
    struct obj *f = &objs[OBJ_FILE], *m = &objs[OBJ_MEMFD];
    unsigned long i;

    if (ftruncate(file_fd, (off_t)(p * PAGE + tail)) != 0 ||
        ftruncate(file_fd, (off_t)(f->pages * PAGE)) != 0) {
        fail("file: ftruncate");
        return;
    }
    f->model[p].zlo = (uint16_t)tail;
    f->model[p].zhi = PAGE;
    for (i = p + 1; i < f->pages; i++) {
        f->model[i].zlo = 0;
        f->model[i].zhi = PAGE;
    }
    if (fallocate(memfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(q * PAGE + 50),
                  (off_t)(n * PAGE)) != 0) {
        fail("memfd: fallocate");
        return;
    }
    m->model[q].zlo = 50;
    m->model[q].zhi = PAGE;
    for (i = q + 1; i < q + n; i++) {
        m->model[i].zlo = 0;
        m->model[i].zhi = PAGE;
    }
    m->model[q + n].zlo = 0;
    m->model[q + n].zhi = 50;
}

/** Write version 2 into every fourth page of the shared anonymous
 * memory. */
static void write_second(void)
{
    struct obj *a = &objs[OBJ_ANON];
    unsigned long p;

    for (p = 0; p < a->pages; p += 4) {
        fill(a->map + p * PAGE, OBJ_ANON, p, 2);
        a->model[p].ver = 2;
    }
}

/** Round two: make the objects again on `dev`, push them out and free them
 * while out; every slot and Shmem must come back. 0, or 1 when the swap or
 * the objects could not be had. */
static int round_two(const char *dev, unsigned long unit, long unit_kb, long base_kb, long made_kb)
{
    long used_before, used;
    int i;

    if (swapon(dev, 0) != 0) {
        printf("SHMSWAPMUSL FAIL: swapon again: %s\n", strerror(errno));
        return 1;
    }
    used_before = swaps_used_kb();
    if (make_objs(unit) != 0) {
        printf("SHMSWAPMUSL FAIL: the objects could not be made again\n");
        return 1;
    }
    if (push(unit_kb, base_kb, made_kb, "third push")) {
        used = swaps_used_kb();
        free_objs();
        for (i = 0; i < SETTLE_TRIES && swaps_used_kb() > used_before + SLOT_SLACK_KB; i++) {
            struct timespec ts = {0, 100000000L};

            /* interval: the slots in use are read again every 100 ms */
            nanosleep(&ts, NULL);
        }
        printf("shmswapmusl: swap used %ld kB before, %ld kB out, %ld kB after the free\n",
               used_before, used, swaps_used_kb());
        if (swaps_used_kb() > used_before + SLOT_SLACK_KB) {
            fail("the slots of the freed objects stay in use");
        }
        if (meminfo_kb("Shmem") > base_kb + SHMEM_SLACK_KB) {
            fail("Shmem after the free");
        }
    } else {
        free_objs();
    }
    if (swapoff(dev) != 0) {
        printf("shmswapmusl: swapoff again: %s\n", strerror(errno));
        fail("swapoff after the free");
    }
    return 0;
}

int main(int argc, char **argv)
{
    long total_kb, unit_kb, base_kb, made_kb, shmem;
    unsigned long unit;
    unsigned o;

    if (argc != 2) {
        fprintf(stderr, "usage: shmswapmusl DEVICE\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    total_kb = meminfo_kb("MemTotal");
    base_kb = meminfo_kb("Shmem");
    if (total_kb <= 0 || base_kb < 0) {
        printf("SHMSWAPMUSL FAIL: /proc/meminfo has no MemTotal or Shmem\n");
        return 1;
    }
    unit_kb = total_kb / 16;
    unit = (unsigned long)unit_kb / (PAGE / 1024);
    made_kb = 10 * unit_kb;
    printf("shmswapmusl: MemTotal %ld kB, a unit of %lu pages\n", total_kb, unit);

    /* Round one: out, cut and punched, read back, out again, swapoff. */
    if (swapon(argv[1], 0) != 0) {
        printf("SHMSWAPMUSL FAIL: swapon %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    if (make_objs(unit) != 0) {
        printf("SHMSWAPMUSL FAIL: the objects could not be made\n");
        return 1;
    }
    shmem = meminfo_kb("Shmem") - base_kb;
    if (shmem < made_kb - SHMEM_SLACK_KB) {
        printf("shmswapmusl: Shmem rose %ld kB for %ld kB made\n", shmem, made_kb);
        fail("Shmem does not count the objects");
    }
    if (push(unit_kb, base_kb, made_kb, "first push")) {
        check_out();
        cut_and_punch(unit + 3, 1000, unit / 2, 20);
        child_check('1', "out");
        for (o = 0; o < OBJS; o++) {
            check_obj(o, "read back");
        }
        write_second();
        child_check('2', "read back");
        if (push(unit_kb, base_kb, made_kb, "second push")) {
            child_check('2', "out again");
        }
    }
    if (swapoff(argv[1]) != 0) {
        printf("shmswapmusl: swapoff: %s\n", strerror(errno));
        fail("swapoff with the objects out");
    } else {
        for (o = 0; o < OBJS; o++) {
            check_obj(o, "after swapoff");
        }
        child_check('2', "after swapoff");
        if (meminfo_kb("SwapTotal") != 0) {
            fail("SwapTotal after swapoff");
        }
    }
    free_objs();

    if (round_two(argv[1], unit, unit_kb, base_kb, made_kb) != 0) {
        return 1;
    }
    if (failures) {
        printf("SHMSWAPMUSL FAIL: %d checks failed\n", failures);
        return 1;
    }
    printf("SHMSWAPMUSL OK\n");
    return 0;
}
