/*
 * cut.c: one process shrinks and grows a mapped file while others store to
 * it, read it and fork: cut SECONDS, with an empty ext2 on /dev/disk0. After
 * each round of 40 cuts every mapping must show the file.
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PAGE  4096u
#define N     32u
#define USERS 4
static struct shared {
    volatile int phase, in, out, stop;
    volatile long bad, rounds, cuts, faults, stores, forks;
} *all;
static volatile unsigned *m;
static int fd;
static sigjmp_buf back;
static volatile int comparing;

/** SIGBUS: a page past the end, or, while the round is compared, a page of the
 * file that the mapping refuses. */
static void onbus(int s)
{
    (void)s;
    if (comparing) {
        __sync_fetch_and_add(&all->bad, 1);
        printf("cut: %d: refused a page of the file\n", (int)getpid());
        siglongjmp(back, 2);
    }
    siglongjmp(back, 1);
}

/** The time in seconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Store to and read random pages until the round's cuts are over. */
static void use(unsigned seed, int round)
{
    unsigned x = seed * 2654435761u + (unsigned)round, sum = 0;
    volatile long n = 0;
    while (all->phase == 2 * round + 1) {
        if (sigsetjmp(back, 1) != 0) {
            __sync_fetch_and_add(&all->faults, 1);
        }
        x = x * 1103515245u + 12345u;
        n++;
        if (x & 0x10000)
            m[(x >> 20) % N * (PAGE / 4)] = x;
        else
            sum += m[(x >> 20) % N * (PAGE / 4)];
        if ((n & 63) == 0)
            madvise((void *)m, N * PAGE, MADV_DONTNEED);
    }
    __sync_fetch_and_add(&all->stores, n);
}

/** Compare the mapping with the file, page by page, while nobody stores. */
static void compare(const char *who, int round)
{
    unsigned i, got;
    comparing = 1;
    if (sigsetjmp(back, 1) != 0) {
        comparing = 0;
        return;
    }
    for (i = 0; i < N; i++) {
        if (pread(fd, &got, 4, i * PAGE) != 4 || got != m[i * (PAGE / 4)]) {
            if (__sync_fetch_and_add(&all->bad, 1) < 5)
                printf("cut: %s: round %d: page %u: file 0x%x, mapping 0x%x\n", who, round, i, got,
                       m[i * (PAGE / 4)]);
        }
    }
    comparing = 0;
}

/** Print where the kernel stands in the faults of a round that does not end.
 * */
static void stuck(void)
{
    char l[600];
    FILE *f = fopen("/sys/kernel/debug/bkl/profile", "w");
    if (f) {
        fputs("kernel", f);
        fclose(f);
    }
    usleep(500000);
    f = fopen("/sys/kernel/debug/bkl/profile", "r");
    while (f && fgets(l, 600, f))
        if (strstr(l, "vector 14"))
            printf("cut: profile: %s", l);
}

/** Wait until `*w` is `n` or the run ends. */
static void wait_for(volatile int *w, int n)
{
    while (*w < n && !all->stop)
        sched_yield();
}

/** Cut and grow the file for the seconds given, with the users in processes of
 * their own. */
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 10, i, k, round;
    struct sigaction sa;
    double end;
    char type[16] = "ext2";
    const char *c;
    if (argc > 1 && (c = strchr(argv[1], ','))) {
        strncpy(type, c + 1, 15);
        type[strcspn(type, "\n")] = 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onbus;
    sigaction(SIGBUS, &sa, NULL);
    if (mount("/dev/disk0", "/mnt", type, 0, NULL) != 0) {
        perror("cut: mount");
        return 1;
    }
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    fd = open("/mnt/f", O_RDWR | O_CREAT | O_TRUNC, 0600);
    ftruncate(fd, N * PAGE);
    for (i = 0; i < USERS; i++) {
        if (fork() != 0)
            continue;
        m = mmap(NULL, N * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        for (round = 0; !all->stop; round++) {
            pid_t p = -1;
            int st;
            wait_for(&all->phase, 2 * round + 1);
            if (all->stop)
                break;
            if (i >= 2) {
                p = fork();
                if (p == 0) {
                    use((unsigned)i + 40u, round);
                    __sync_fetch_and_add(&all->in, 1);
                    wait_for(&all->in, USERS + 2);
                    compare("child", round);
                    _exit(0);
                }
                __sync_fetch_and_add(&all->forks, 1);
            }
            use((unsigned)i + 1u, round);
            __sync_fetch_and_add(&all->in, 1);
            wait_for(&all->in, USERS + 2);
            compare("user", round);
            if (p > 0)
                waitpid(p, &st, 0);
            __sync_fetch_and_add(&all->out, 1);
        }
        _exit(0);
    }
    for (end = now() + secs, round = 0; now() < end; round++) {
        all->in = 0;
        all->out = 0;
        __sync_synchronize();
        all->phase = 2 * round + 1;
        for (k = 0; k < 40; k++) {
            if (ftruncate(fd, (k * 7 % N) * PAGE + (k & 1 ? 100 : 0)) != 0)
                perror("cut: shrink");
            if (ftruncate(fd, N * PAGE) != 0)
                perror("cut: grow");
            all->cuts++;
        }
        all->phase = 2 * round + 2;
        {
            double t = now() + 5;
            while (all->out < USERS && now() < t)
                sched_yield();
        }
        if (all->out < USERS) {
            printf("cut: stuck: round %d in %d out %d touches %ld\n", round, all->in, all->out,
                   all->stores);
            all->bad++;
            stuck();
            break;
        }
        all->rounds++;
    }
    all->stop = 1;
    if (all->out >= USERS)
        while (wait(NULL) > 0)
            ;
    printf("cut: %ld rounds, %ld cuts, %ld touches, %ld refused, %ld forks, %ld bad\ncut: %s\n",
           all->rounds, all->cuts, all->stores, all->faults, all->forks, all->bad,
           all->bad ? "BAD" : "OK");
    {
        char l[200];
        FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
        while (f && fgets(l, 200, f))
            if (strstr(l, sizeof(long) == 8 ? "syscall 77 " : "syscall 194 ") ||
                strstr(l, "vector 14 "))
                printf("cut: %s", l);
        f = fopen("/proc/lockdep_stats", "r");
        while (f && fgets(l, 200, f))
            if (strstr(l, "report") || strstr(l, "checking"))
                printf("cut: %s", l);
    }
    return all->bad != 0;
}
