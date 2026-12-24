/*
 * kinds.c: how often each kind of mapping, change and fault takes the big
 * lock: kinds [r|b], with an empty ext2 on /dev/disk0.
 *
 * Runs each kind 500 times beside a second thread of the same space and prints
 * holds and calls of bkl/calls. `r` prints instead what a turn of each kind
 * takes, in microseconds, in one process and in each of four at once; `b` what
 * an open and close of /dev/zero, which needs the big lock, takes a process
 * beside three that run the kind.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PAGE  4096ul
#define N     16
#define TURNS 500
#define CALLS "/sys/kernel/debug/bkl/calls"
static volatile int stop;
static volatile unsigned long spins;
static volatile unsigned sink;
static int ext2, tmp, mem, krf;

/** Print the call that failed. */
static void bad(const char *w)
{
    printf("kinds: %s: %s\n", w, strerror(errno));
}

/** A second thread of the space, so that every change must tell another
 * processor. */
static void *spinner(void *a)
{
    (void)a;
    while (!stop)
        spins++;
    return NULL;
}

/** Touch each page, to store with `w`. */
static void look(char *m, int w)
{
    int i;
    for (i = 0; i < N; i++) {
        if (w)
            m[i * PAGE] = 1;
        else
            sink += m[i * PAGE];
    }
}

/** A mapping of N pages. */
static char *map(int prot, int flags, int fd)
{
    char *m = mmap(NULL, N * PAGE, prot, flags, fd, 0);
    if (m == MAP_FAILED) {
        bad("mmap");
        _exit(1);
    }
    return m;
}
#define RW (PROT_READ | PROT_WRITE)

/** Anonymous memory: made, read, stored to, unmapped. */
static void anon(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    look(m, 0);
    look(m, 1);
    munmap(m, N * PAGE);
}

/** Rights taken away and given back. */
static void rights(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    look(m, 1);
    mprotect(m, 4 * PAGE, PROT_READ);
    mprotect(m, 4 * PAGE, RW);
    look(m, 1);
    mprotect(m + PAGE, PAGE, PROT_NONE);
    munmap(m, N * PAGE);
}

/** The advice a heap gives. */
static void advise(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    look(m, 1);
    madvise(m, N * PAGE, MADV_DONTNEED);
    look(m, 1);
    madvise(m, N * PAGE, MADV_FREE);
    look(m, 1);
    madvise(m, N * PAGE, MADV_COLD);
    madvise(m, N * PAGE, MADV_DONTDUMP);
    madvise(m, N * PAGE, MADV_DONTFORK);
    munmap(m, N * PAGE);
}

/** Two huge pages, one of them split by a change of rights and by advice. */
static void huge(void)
{
    char *m = mmap(NULL, 4u << 20, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return;
    madvise(m, 4u << 20, MADV_HUGEPAGE);
    m[2u << 20] = 1;
    m[0] = 1;
    m[(4u << 20) - 1] = 1;
    mprotect(m + (2u << 20), PAGE, PROT_READ);
    madvise(m + (3u << 20), PAGE, MADV_DONTNEED);
    munmap(m, 4u << 20);
}

/** Small pages collapsed into huge ones on request. */
static void collapse(void)
{
    char *m = mmap(NULL, 4u << 20, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    size_t i;
    if (m == MAP_FAILED)
        return;
    madvise(m, 4u << 20, MADV_NOHUGEPAGE);
    for (i = 0; i < 4u << 20; i += PAGE)
        m[i] = 1;
    madvise(m, 4u << 20, MADV_HUGEPAGE);
    madvise(m, 4u << 20, 25);
    munmap(m, 4u << 20);
}

/** A private mapping of a file. */
static void priv(int fd)
{
    char *m = map(RW, MAP_PRIVATE, fd);
    madvise(m, N * PAGE, MADV_WILLNEED);
    look(m, 0);
    look(m, 1);
    mprotect(m, 2 * PAGE, PROT_READ);
    madvise(m, N * PAGE, MADV_DONTNEED);
    look(m, 0);
    munmap(m, N * PAGE);
}

/** A shared mapping of a file. */
static void shared(int fd)
{
    char *m = map(RW, MAP_SHARED, fd);
    madvise(m, N * PAGE, MADV_WILLNEED);
    look(m, 0);
    look(m, 1);
    mprotect(m, 2 * PAGE, PROT_READ);
    madvise(m, N * PAGE, MADV_DONTNEED);
    look(m, 0);
    munmap(m, N * PAGE);
}

/** `priv` on ext2. */
static void fpriv(void)
{
    priv(ext2);
}

/** `shared` on ext2. */
static void fshared(void)
{
    shared(ext2);
}

/** A shared mapping on ext2, written back. */
static void fsync1(void)
{
    char *m = map(RW, MAP_SHARED, ext2);
    look(m, 1);
    msync(m, N * PAGE, MS_ASYNC);
    munmap(m, N * PAGE);
}

/** What the program loader does with a library. */
static void loader(void)
{
    char *m = map(PROT_READ, MAP_PRIVATE, ext2);
    if (mmap(m + 4 * PAGE, 4 * PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, ext2,
             4 * PAGE) == MAP_FAILED ||
        mmap(m + 8 * PAGE, 4 * PAGE, RW, MAP_PRIVATE | MAP_FIXED, ext2, 8 * PAGE) == MAP_FAILED ||
        mmap(m + 12 * PAGE, 4 * PAGE, RW, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) ==
            MAP_FAILED)
        bad("fixed");
    m[8 * PAGE] = 1;
    m[12 * PAGE] = 1;
    mprotect(m + 8 * PAGE, PAGE, PROT_READ);
    look(m, 0);
    munmap(m, N * PAGE);
}

/** A private mapping of a file of the first root. */
static void kpriv(void)
{
    char *m = map(PROT_READ, MAP_PRIVATE, krf);
    sink += m[0];
    munmap(m, N * PAGE);
}

/** `priv` on tmpfs. */
static void tpriv(void)
{
    priv(tmp);
}

/** `shared` on tmpfs. */
static void tshared(void)
{
    shared(tmp);
}

/** `shared` on a memfd. */
static void mshared(void)
{
    shared(mem);
}

/** Anonymous memory shared with children. */
static void ashared(void)
{
    char *m = map(RW, MAP_SHARED | MAP_ANONYMOUS, -1);
    look(m, 1);
    munmap(m, N * PAGE);
}

/** A private mapping of /dev/zero. */
static void zero(void)
{
    int fd = open("/dev/zero", O_RDWR);
    char *m = map(RW, MAP_PRIVATE, fd);
    look(m, 1);
    munmap(m, N * PAGE);
    close(fd);
}

/** The break moved up and down. */
static void heap(void)
{
    char *b = (char *)syscall(SYS_brk, 0);
    b = (char *)(((uintptr_t)b + PAGE - 1) & ~(PAGE - 1));
    syscall(SYS_brk, b + N * PAGE);
    look(b, 1);
    syscall(SYS_brk, b);
}

/** A mapping grown to another place and shrunk. */
static void move(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1), *g;
    look(m, 1);
    g = mremap(m, N * PAGE, 4 * N * PAGE, MREMAP_MAYMOVE);
    if (g == MAP_FAILED) {
        bad("mremap");
        return;
    }
    look(g, 1);
    g = mremap(g, 4 * N * PAGE, N * PAGE, 0);
    munmap(g, N * PAGE);
}

/** A reserved range, a part of it used. */
static void reserve(void)
{
    char *m = mmap(NULL, 256u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) {
        bad("reserve");
        return;
    }
    mprotect(m + (8u << 20), N * PAGE, RW);
    look(m + (8u << 20), 1);
    madvise(m + (8u << 20), N * PAGE, MADV_DONTNEED);
    mprotect(m + (8u << 20), N * PAGE, PROT_NONE);
    munmap(m, 256u << 20);
}

/** Memory locked and let go. */
static void locked(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    mlock(m, N * PAGE);
    munlock(m, N * PAGE);
    munmap(m, N * PAGE);
}

/** Reads by the kernel into pages not there yet. */
static void copied(void)
{
    char *m = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    struct stat st;
    pread(ext2, m, 2 * PAGE, 0);
    fstat(ext2, (struct stat *)(m + 8 * PAGE));
    (void)st;
    munmap(m, N * PAGE);
}
static char *forked;

/** Pages copied after a fork, on both sides. */
static void cow(void)
{
    pid_t p;
    int st;
    look(forked, 1);
    p = fork();
    if (p == 0) {
        look(forked, 1);
        _exit(0);
    }
    look(forked, 1);
    waitpid(p, &st, 0);
}
static sigjmp_buf back;

/** SIGSEGV: back to the store. */
static void onsegv(int s)
{
    (void)s;
    siglongjmp(back, 1);
}

/** A fault that the program handles. */
static void segv(void)
{
    char *m = map(PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    if (sigsetjmp(back, 1) == 0)
        m[0] = 1;
    munmap(m, N * PAGE);
}

/** Use 20 pages of a stack. */
static void *deep(void *a)
{
    volatile char s[20 * PAGE];
    int i;
    for (i = 19; i >= 0; i--)
        s[(unsigned)i * PAGE] = 1;
    return a;
}

/** A thread with a stack of its own. */
static void thread(void)
{
    pthread_t t;
    pthread_create(&t, NULL, deep, NULL);
    pthread_join(t, NULL);
}
static const struct {
    const char *name;
    void (*run)(void);
    int turns;
} kinds[] = {
    {"anonymous", anon, 0},       {"rights", rights, 0},
    {"advice", advise, 0},        {"huge", huge, 100},
    {"collapse", collapse, 20},   {"ext2 private", fpriv, 0},
    {"ext2 shared", fshared, 0},  {"ext2 msync", fsync1, 0},
    {"loader", loader, 0},        {"krffs private", kpriv, 0},
    {"tmpfs private", tpriv, 0},  {"tmpfs shared", tshared, 0},
    {"memfd shared", mshared, 0}, {"anonymous shared", ashared, 0},
    {"/dev/zero", zero, 0},       {"brk", heap, 0},
    {"mremap", move, 0},          {"reserve", reserve, 0},
    {"mlock", locked, 0},         {"read into", copied, 0},
    {"fork, copies", cow, 100},   {"handled fault", segv, 0},
    {"thread", thread, 100},
};
/** Zero the counts before a kind, or print its rows: the calls that change a mapping and any with a
 * take. */
static void rows(const char *name)
{
    static const long mine[] = {(sizeof(long) == 8 ? 9 : 192),
                                SYS_munmap,
                                SYS_mprotect,
                                SYS_madvise,
                                SYS_mremap,
                                SYS_brk,
                                SYS_mlock,
                                SYS_munlock,
                                SYS_msync};
    static char text[1 << 18];
    char kind[32], *l;
    long number, calls, wall, holds;
    int fd = open(CALLS, name ? O_RDONLY : O_WRONLY), n, at = 0;
    unsigned i;
    if (!name) {
        if (write(fd, "0", 1) != 1)
            bad("zero");
        close(fd);
        return;
    }
    while ((n = read(fd, text + at, sizeof(text) - 1 - at)) > 0)
        at += n;
    close(fd);
    text[at] = 0;
    printf("%-17s", name);
    for (l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        if (sscanf(l, "%31s %ld %ld %ld %ld", kind, &number, &calls, &wall, &holds) != 5)
            continue;
        for (i = 0; i < sizeof(mine) / sizeof(mine[0]) && mine[i] != number; i++)
            ;
        if (!strcmp(kind, "syscall") ? i < sizeof(mine) / sizeof(mine[0])
                                     : !strcmp(kind, "vector") && number == 14) {
            static const char *names[] = {"mmap", "munmap", "mprotect", "madvise", "mremap",
                                          "brk",  "mlock",  "munlock",  "msync"};
            printf(" %s %ld/%ld", !strcmp(kind, "vector") ? "fault" : names[i], holds, calls);
        } else if (holds > 20)
            printf(" (%s %ld %ld/%ld)", kind, number, holds, calls);
    }
    printf("\n");
}

/** The time in microseconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** Microseconds a turn of the kind `k` takes one of `n` processes that run it at once, the best of
 * three slices of 100 ms. */
static double rate(int k, int n)
{
    static struct {
        volatile int go;
        volatile long turns;
    } *w;
    double best = 0, t;
    int i, j, st;
    if (!w)
        w = mmap(NULL, PAGE, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (j = 0; j < 3; j++) {
        w->go = 0;
        w->turns = 0;
        for (i = 0; i < n; i++)
            if (fork() == 0) {
                long c = 0;
                double end;
                kinds[k].run();
                while (!w->go)
                    ;
                end = now() + 100000;
                while (now() < end) {
                    kinds[k].run();
                    c++;
                }
                __sync_fetch_and_add(&w->turns, c);
                _exit(0);
            }
        usleep(20000);
        w->go = 1;
        for (i = 0; i < n; i++)
            wait(&st);
        t = w->turns ? 100000.0 * n / w->turns : 0;
        if (best == 0 || t < best)
            best = t;
    }
    return best;
}

/** The order of two times. */
static int cmpf(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/** What an open and close of /dev/zero takes one process beside three that run the kind `k`, or
 * beside none for -1. */
static void beside(int k)
{
    static float took[1 << 20];
    static volatile int *quit;
    long n = 0;
    int i, st;
    double end, t, u, sum = 0;
    if (!quit)
        quit = mmap(NULL, PAGE, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *quit = 0;
    for (i = 0; k >= 0 && i < 3; i++)
        if (fork() == 0) {
            while (!*quit)
                kinds[k].run();
            _exit(0);
        }
    usleep(30000);
    end = now() + 400000;
    for (t = now(); t < end && n < 1 << 20; t = u) {
        close(open("/dev/zero", O_RDONLY));
        u = now();
        took[n++] = (float)(u - t);
        sum += u - t;
    }
    *quit = 1;
    for (i = 0; k >= 0 && i < 3; i++)
        wait(&st);
    qsort(took, (size_t)n, sizeof(took[0]), cmpf);
    printf("beside: %-17s mean %6.2f median %6.2f 99%% %7.2f 99.9%% %7.2f max %8.1f calls %ld\n",
           k < 0 ? "nothing" : kinds[k].name, sum / n, took[n / 2], took[n * 99 / 100],
           took[n * 999 / 1000], took[n - 1], n);
}

/** Count each kind, or time it with `r`, or time a neighbour with `b`. */
int main(int argc, char **argv)
{
    static char page[64 * PAGE];
    pthread_t t;
    unsigned i;
    int k;
    struct sigaction sa;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        bad("mount");
        if (argc < 2 || (argv[1][0] != 'r' && argv[1][0] != 'b'))
            return 1;
        mkdir("/mnt", 0755);
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
        printf("kinds: no ext2: its rows are tmpfs\n");
    }
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    ext2 = open("/mnt/f", O_RDWR | O_CREAT, 0600);
    tmp = open("/tmp/f", O_RDWR | O_CREAT, 0600);
    mem = memfd_create("f", 0);
    krf = open("/sbin/prog", O_RDONLY);
    if (krf < 0)
        krf = open("/prog", O_RDONLY);
    if (write(ext2, page, sizeof(page)) < 0 || write(tmp, page, sizeof(page)) < 0 ||
        write(mem, page, sizeof(page)) < 0 || krf < 0) {
        bad("files");
        return 1;
    }
    fsync(ext2);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onsegv;
    sigaction(SIGSEGV, &sa, NULL);
    forked = map(RW, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    if (argc > 1 && argv[1][0] == 'b') {
        beside(-1);
        for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
            if (kinds[i].turns != 20 && kinds[i].run != segv && kinds[i].run != kpriv)
                beside((int)i);
        printf("kinds: OK\n");
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'r') {
        for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
            if (kinds[i].turns != 20 && kinds[i].run != segv && kinds[i].run != kpriv) {
                double one = rate((int)i, 1);
                printf("rate: %-17s %8.1f %8.1f\n", kinds[i].name, one, rate((int)i, 4));
            }
        printf("kinds: OK\n");
        return 0;
    }
    pthread_create(&t, NULL, spinner, NULL);
    for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        kinds[i].run();
        rows(NULL);
        for (k = 0; k < (kinds[i].turns ? kinds[i].turns : TURNS); k++)
            kinds[i].run();
        rows(kinds[i].name);
    }
    stop = 1;
    pthread_join(t, NULL);
    printf("kinds: OK\n");
    return 0;
}
