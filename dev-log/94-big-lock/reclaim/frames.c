/*
 * frames.c: the frame of a page used beside reclaim. One process of a group
 * with a memory.high of 4 MiB walks 10 MiB of its own, so that reclaim runs all
 * the time, and beside it: 1, io_uring registers fresh buffers and reads a file
 * into them; 2, a process writes and reads another's memory by
 * process_vm_writev and process_vm_readv; 3, a store to a shared file page just
 * read; 5, a page in swap read through /proc/self/mem in a region with no
 * access, and by a core dump. The argument is a row, or 0 for all. /dev/disk0
 * is an empty ext2 disk and /dev/disk1 one to swap to.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096u
#define WORDS 1024u
#define SECS  6

static volatile struct {
    int stop, ready, look;
    long wrong, bad_press, looked;
} *all;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void nap(int ms)
{
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}
static void fill(uint32_t *m, uint32_t seed)
{
    uint32_t x = seed * 2654435761u | 1u, w;
    for (w = 0; w < WORDS; w++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        m[w] = x;
    }
}
static int same(const uint32_t *m, uint32_t seed)
{
    uint32_t x = seed * 2654435761u | 1u, w;
    for (w = 0; w < WORDS; w++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        if (m[w] != x)
            return 0;
    }
    return 1;
}
/* The first 512 bytes, one chunk of process_vm_writev. */
static int same_chunk(const uint32_t *m, uint32_t seed)
{
    uint32_t b[WORDS];
    fill(b, seed);
    return memcmp(b, m, 512) == 0;
}
static void *map(uint32_t pages, int flags)
{
    void *p =
        mmap(NULL, (size_t)pages * PAGE, PROT_READ | PROT_WRITE, flags | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        printf("frames: mmap: %s\n", strerror(errno));
        exit(1);
    }
    return p;
}
static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0 || write(fd, text, strlen(text)) < 0)
        printf("frames: %s: %s\n", path, strerror(errno));
    if (fd >= 0)
        close(fd);
}
static void join(void)
{
    char b[16];
    sprintf(b, "%d", (int)getpid());
    put("/sys/fs/cgroup/t/cgroup.procs", b);
}
static pid_t press(void)
{
    pid_t p;
    all->stop = 0;
    fflush(stdout);
    p = fork();
    if (p == 0) {
        uint32_t n = 2560, i, round = 0, *m;
        join();
        m = map(n, MAP_PRIVATE);
        for (i = 0; i < n; i++)
            fill(m + i * WORDS, i + 1u);
        while (!all->stop) {
            for (i = 0; i < n && !all->stop; i++) {
                if (!same(m + i * WORDS, i + 1u + round * n))
                    all->bad_press++;
                fill(m + i * WORDS, i + 1u + (round + 1u) * n);
            }
            if (all->stop)
                break;
            round++;
        }
        _exit(0);
    }
    return p;
}
static void end(pid_t p)
{
    int st;
    all->stop = 1;
    waitpid(p, &st, 0);
    if (st)
        printf("frames: the walker ended with 0x%x\n", st);
}

/* ---- 1 ---- */
struct sqe {
    uint8_t op, flags;
    uint16_t prio;
    int32_t fd;
    uint64_t off, addr;
    uint32_t len, rw;
    uint64_t data;
    uint16_t buf, pers;
    int32_t x;
    uint64_t pad[2];
};
struct cqe {
    uint64_t data;
    int32_t res;
    uint32_t flags;
};
struct params {
    uint32_t sq, cq, flags, cpu, idle, feat, wq, resv[3];
    uint32_t so[8];
    uint64_t sa;
    uint32_t co[8];
    uint64_t ca;
};
static void row1(void)
{
    struct params pr;
    long n = 0, wrong = 0, refused = 0, reads = 0;
    double t;
    int fd, rfd, i, st;
    pid_t p = press(), c;
    uint32_t page[WORDS];
    fd = open("/mnt/data", O_RDWR | O_CREAT | O_TRUNC, 0600);
    for (i = 0; i < 64; i++) {
        fill(page, 900000u + (uint32_t)i);
        if (write(fd, page, PAGE) != PAGE)
            printf("frames: data\n");
    }
    fsync(fd);
    memset(&pr, 0, sizeof(pr));
    rfd = (int)syscall(SYS_io_uring_setup, 4, &pr);
    if (rfd < 0) {
        printf("frames: io_uring_setup: %s\n", strerror(errno));
        end(p);
        return;
    }
    fflush(stdout);
    c = fork();
    if (c == 0) {
        size_t rs = pr.so[6] + pr.sq * 4u, cs = pr.co[5] + pr.cq * sizeof(struct cqe);
        char *ring, *cring;
        struct sqe *sqes;
        join();
        ring = mmap(NULL, rs > cs ? rs : cs, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd,
                    0);
        cring = pr.feat & 1u ? ring
                             : mmap(NULL, cs, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                                    rfd, 0x8000000);
        sqes = mmap(NULL, pr.sq * sizeof(struct sqe), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_POPULATE, rfd, 0x10000000);
        if (ring == MAP_FAILED || sqes == MAP_FAILED || cring == MAP_FAILED) {
            printf("frames: ring: %s\n", strerror(errno));
            _exit(1);
        }
        for (t = now(); now() - t < SECS; n++) {
            uint32_t *b = map(4, MAP_PRIVATE), k, *tail = (uint32_t *)(ring + pr.so[1]),
                     *arr = (uint32_t *)(ring + pr.so[6]), mask = *(uint32_t *)(ring + pr.so[2]);
            struct iovec v = {b, 4 * PAGE};
            uint32_t at = (uint32_t)n % 60u, *chead = (uint32_t *)(cring + pr.co[0]);
            struct cqe *cq = (struct cqe *)(cring + pr.co[5]);
            for (k = 0; k < 4; k++)
                fill(b + k * WORDS, 77u + k);
            if (syscall(SYS_io_uring_register, rfd, 0, &v, 1) != 0) {
                refused++;
                munmap(b, 4 * PAGE);
                continue;
            }
            memset(&sqes[*tail & mask], 0, sizeof(struct sqe));
            sqes[*tail & mask].op = 4;
            sqes[*tail & mask].fd = fd;
            sqes[*tail & mask].off = (uint64_t)at * PAGE;
            sqes[*tail & mask].addr = (uint64_t)(uintptr_t)b;
            sqes[*tail & mask].len = 4 * PAGE;
            arr[*tail & mask] = *tail & mask;
            __sync_synchronize();
            *(volatile uint32_t *)tail = *tail + 1;
            if (syscall(SYS_io_uring_enter, rfd, 1, 1, 1, NULL, 0) != 1)
                printf("frames: enter: %s\n", strerror(errno));
            k = *chead & (pr.cq - 1u);
            if (cq[k].res == (int)(4 * PAGE))
                reads++;
            else if (reads < 3)
                printf("frames: read: %d\n", cq[k].res);
            *(volatile uint32_t *)chead = *chead + 1;
            for (k = 0; k < 4; k++)
                wrong += !same(b + k * WORDS, 900000u + at + k);
            syscall(SYS_io_uring_register, rfd, 1, NULL, 0);
            munmap(b, 4 * PAGE);
        }
        printf("frames: 1 a buffer registered beside reclaim: %ld buffers, %ld refused, %ld reads, "
               "%ld pages without what was read\n",
               n, refused, reads, wrong);
        fflush(stdout);
        _exit(0);
    }
    waitpid(c, &st, 0);
    if (st)
        printf("frames: 1: status 0x%x\n", st);
    end(p);
    close(rfd);
    close(fd);
}

/* ---- 2 ---- */
static void row2(void)
{
    enum { N = 64 };
    static uint32_t have[N], page[WORDS];
    uint32_t *r = map(N, MAP_PRIVATE), i, v = 1000;
    long wrote = 0, read_ = 0, wrong = 0, failed = 0, last = 0;
    int st, err = 0;
    double t;
    pid_t p = press(), p2 = press(), c;
    all->ready = all->look = 0;
    all->wrong = 0;
    fflush(stdout);
    c = fork();
    if (c == 0) {
        join();
        for (i = 0; i < N; i++)
            fill(r + i * WORDS, i + 1u);
        all->ready = 1;
        while (!all->look)
            nap(5);
        for (i = 0; i < N; i++)
            all->wrong += !same_chunk(r + i * WORDS, i + 1u);
        _exit(0);
    }
    while (!all->ready)
        nap(1);
    join(); /* a page it brings in is charged to the group of the caller */
    for (i = 0; i < N; i++)
        have[i] = i + 1u;
    for (t = now(), i = 0; now() - t < SECS; i = (i * 5u + 13u) % N) {
        struct iovec l = {page, 512}, f = {r + i * WORDS, 512};
        uint32_t q = (i + 29u) % N;
        fill(page, ++v);
        if (syscall(SYS_process_vm_writev, c, &l, 1, &f, 1, 0) == 512) {
            have[i] = v;
            wrote++;
        } else {
            failed++;
            err = errno;
            break;
        }
        f.iov_base = r + q * WORDS;
        if (syscall(SYS_process_vm_readv, c, &l, 1, &f, 1, 0) == 512) {
            read_++;
            wrong += !same_chunk(page, have[q]);
        } else {
            failed++;
            err = errno;
        }
    }
    for (i = 0; i < N; i++) { /* what the process has at the end, by its own look after a last write
                                 of the first pattern */
        struct iovec l = {page, 512}, f = {r + i * WORDS, 512};
        if (syscall(SYS_process_vm_readv, c, &l, 1, &f, 1, 0) != 512 || !same_chunk(page, have[i]))
            last++;
        fill(page, i + 1u);
        syscall(SYS_process_vm_writev, c, &l, 1, &f, 1, 0);
    }
    all->look = 1;
    waitpid(c, &st, 0);
    printf("frames: 2 another's memory beside reclaim: %ld pages written, %ld read, %ld failed "
           "(%s), %ld read wrong, %ld wrong at the end, %ld wrong to the process\n",
           wrote, read_, failed, failed ? strerror(err) : "-", wrong, last, all->wrong);
    if (st)
        printf("frames: 2: status 0x%x\n", st);
    munmap(r, N * PAGE);
    {
        char b[16];
        sprintf(b, "%d", (int)getpid());
        put("/sys/fs/cgroup/cgroup.procs", b);
    }
    end(p);
    end(p2);
}

/* ---- 3 ---- */
static void row3(void)
{
    enum { N = 2048 };
    uint32_t page[WORDS], i;
    long stores = 0, wrong = 0;
    int fd = open("/mnt/shared", O_RDWR | O_CREAT | O_TRUNC, 0600), st;
    pid_t p, c;
    for (i = 0; i < N; i++) {
        fill(page, i + 5000u);
        if (write(fd, page, PAGE) != PAGE)
            printf("frames: shared: %s\n", strerror(errno));
    }
    fsync(fd);
    p = press();
    fflush(stdout);
    c = fork();
    if (c == 0) {
        double t = now();
        uint32_t *m, sum = 0;
        join();
        m = mmap(NULL, N * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        for (i = 0; i < N && now() - t < SECS; i++) {
            sum += ((volatile uint32_t *)m)[i * WORDS + 7u];
            ((volatile uint32_t *)m)[i * WORDS] = i ^ 0xabcdu;
            stores++;
            if (i % 64u == 63u)
                msync(m + (i - 63u) * WORDS, 64 * PAGE, MS_SYNC);
        }
        msync(m, N * PAGE, MS_SYNC);
        munmap(m, N * PAGE);
        for (i = 0; i < N; i++) {
            uint32_t was[WORDS];
            fill(was, i + 5000u);
            if ((long)i < stores)
                was[0] = i ^ 0xabcdu;
            if (pread(fd, page, PAGE, (off_t)i * PAGE) != PAGE || memcmp(was, page, PAGE) != 0)
                wrong++;
        }
        printf("frames: 3 a store to a file's page beside reclaim: %ld stores, %ld pages of the "
               "file wrong\n",
               stores, wrong);
        fflush(stdout);
        _exit(0);
    }
    waitpid(c, &st, 0);
    if (st)
        printf("frames: 3: status 0x%x\n", st);
    end(p);
    close(fd);
}

/* ---- 5 ---- */
static int resident(void *m, int n)
{
    unsigned char v[64];
    int i, k = 0;
    mincore(m, (size_t)n * PAGE, v);
    for (i = 0; i < n; i++)
        k += v[i] & 1;
    return k;
}
static void row5(void)
{
    enum { N = 64 };
    uint32_t page[WORDS];
    int st, i;
    pid_t p = press(), c;
    fflush(stdout);
    c = fork();
    if (c == 0) {
        struct rlimit rl = {RLIM_INFINITY, RLIM_INFINITY};
        uint32_t *m;
        int fd = open("/proc/self/mem", O_RDONLY), in, bad = 0;
        double t;
        join();
        m = map(N, MAP_PRIVATE);
        for (i = 0; i < N; i++)
            fill(m + (uint32_t)i * WORDS, 300u + (uint32_t)i);
        for (t = now(); (in = resident(m, N)) > N / 4 && now() - t < SECS;)
            nap(5);
        mprotect(m, N * PAGE, PROT_NONE);
        for (i = 0; i < N; i++)
            if (pread(fd, page, PAGE, (off_t)(uintptr_t)(m + (uint32_t)i * WORDS)) != PAGE ||
                !same(page, 300u + (uint32_t)i))
                bad++;
        printf("frames: 5 a page in swap read by force: %d of %d in memory, %d wrong\n", in, N,
               bad);
        mprotect(m, N * PAGE, PROT_READ | PROT_WRITE);
        for (t = now(); (in = resident(m, N)) > N / 4 && now() - t < SECS;)
            nap(5);
        printf("frames: 5 a core dump: %d of %d in memory\n", in, N);
        fflush(stdout);
        chdir("/mnt");
        setrlimit(RLIMIT_CORE, &rl);
        signal(SIGABRT, SIG_DFL);
        syscall(SYS_kill, getpid(), SIGABRT);
        _exit(3);
    }
    waitpid(c, &st, 0);
    end(p);
    {
        char name[64];
        int fd = open("/mnt/core", O_RDONLY), found = 0, seen[N] = {0};
        long pages = 0;
        if (fd < 0) {
            sprintf(name, "/mnt/core.%d", (int)c);
            fd = open(name, O_RDONLY);
        }
        while (fd >= 0 && read(fd, page, PAGE) == PAGE) {
            pages++;
            for (i = 0; i < N; i++)
                if (!seen[i] && same(page, 300u + (uint32_t)i)) {
                    seen[i] = 1;
                    found++;
                }
        }
        printf("frames: 5 a core dump: status 0x%x, %ld pages, %d of %d pages of the program "
               "missing\n",
               st, pages, N - found, N);
        close(fd);
    }
}

int main(int argc, char **argv)
{
    int row = argc > 1 ? atoi(argv[1]) : 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    all = map(1, MAP_SHARED);
    mlock((void *)all, PAGE);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL))
        printf("frames: /mnt: %s\n", strerror(errno));
    if (swapon("/dev/disk1", 0))
        printf("frames: swapon: %s\n", strerror(errno));
    if (access("/sys/fs/cgroup/cgroup.procs", F_OK) != 0 &&
        mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL))
        printf("frames: cgroup2: %s\n", strerror(errno));
    put("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
    if (mkdir("/sys/fs/cgroup/t", 0755))
        printf("frames: group: %s\n", strerror(errno));
    put("/sys/fs/cgroup/t/memory.high", "4194304");
    if (!row || row == 1)
        row1();
    if (!row || row == 2 || row == 4)
        row2();
    if (!row || row == 3)
        row3();
    if (!row || row == 5)
        row5();
    printf("frames: end: %ld pages of the walker wrong\n", all->bad_press);
    return 0;
}
