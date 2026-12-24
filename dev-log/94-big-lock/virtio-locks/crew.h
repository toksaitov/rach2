/*
 * crew.h: what the programs of forced races share: a guest's init whose rows
 * each run a family of threads or processes at once and count what went wrong,
 * then print the kernel's heap and free memory beside the first pass's. A
 * program gives `rows` and calls `crew_main` with its name. `rounds=N` on the
 * kernel's line changes the length and `only=NAME` runs one family.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 4
struct shared { volatile long go, bad, at[16]; };
static struct shared *sh;
static int rounds = 300;
static const char *crew_name;
static void (*crew_end)(void); /* runs last, before the power off */

static void bad(const char *what, long a, long b)
{
    int e = errno;
    if (__sync_fetch_and_add(&sh->bad, 1) < 6) {
        char line[160];
        int n = snprintf(line, sizeof(line), "%s: wrong: %s %ld %ld errno %d\n", crew_name, what, a, b, e);
        write(1, line, n);
    }
}
static void spin(unsigned n) { while (n--) __asm__ volatile("pause"); }
/* Wait until `n` have come to the meeting `r`, counted from 0 since `crew`. */
static void meet(int n, long r)
{
    unsigned turns = 0;
    __sync_fetch_and_add(&sh->go, 1);
    while (sh->go < (r + 1) * n) { spin(1); if (++turns > 20000) { sched_yield(); } }
}
static void pin(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s); CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}
static void *crew_start(void *arg)
{
    void **a = arg;
    ((void (*)(int))a[0])((int)(long)a[1]);
    return NULL;
}
/* Run `fn` in THREADS threads, each with its number, and wait for all. */
static void crew(void (*fn)(int))
{
    pthread_t t[THREADS];
    void *a[THREADS][2];
    int i;
    sh->go = 0;
    for (i = 0; i < THREADS; i++) {
        a[i][0] = (void *)fn; a[i][1] = (void *)(long)i;
        pthread_create(&t[i], NULL, crew_start, a[i]);
    }
    for (i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
}
/* Run `fn` as a process of its own, whose address space is new. */
static void apart(void (*fn)(void), int round)
{
    int st;
    pid_t p = fork();
    if (p == 0) { fn(); _exit(0); }
    if (waitpid(p, &st, 0) != p || st != 0) bad("a process's end", st, round);
}
/* The text of a file, NUL-terminated: its length, or -1. */
static int slurp(const char *path, char *b, int cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC), n, got = 0;
    if (fd < 0) return -1;
    while (got < cap - 1 && (n = read(fd, b + got, cap - 1 - got)) > 0) got += n;
    close(fd);
    b[got] = 0;
    return got;
}
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC), n;
    if (fd < 0) return -1;
    n = write(fd, text, strlen(text));
    close(fd);
    return n;
}
struct row { const char *name; void (*run)(void); };
static unsigned long meminfo(const char *key)
{
    char b[4096], *w;
    slurp("/proc/meminfo", b, sizeof(b));
    return (w = strstr(b, key)) ? strtoul(strchr(w, ':') + 1, NULL, 10) : 0;
}

static int crew_main(const char *name, const struct row *rows, unsigned n_rows)
{
    char cmd[512] = "", *w;
    unsigned i, pass;
    unsigned long h0 = 0, h1 = 0, m0 = 0, m1 = 0;
    long all = 0;
    crew_name = name;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    if (access("/sys/kernel", F_OK) != 0) mount("sys", "/sys", "sysfs", 0, NULL);
    slurp("/proc/cmdline", cmd, sizeof(cmd));
    if ((w = strstr(cmd, "rounds="))) rounds = atoi(w + 7);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (pass = 0; pass < 2; pass++) {
        int n = rounds;
        if (pass == 0) rounds = n / 10;
        for (i = 0; i < n_rows; i++) {
            struct timespec a, b;
            if ((w = strstr(cmd, "only=")) && strncmp(w + 5, rows[i].name, strlen(rows[i].name))) continue;
            memset((void *)sh, 0, sizeof(*sh));
            printf("begun %s %u\n", rows[i].name, pass);
            clock_gettime(CLOCK_MONOTONIC, &a);
            rows[i].run();
            clock_gettime(CLOCK_MONOTONIC, &b);
            all += sh->bad;
            if (pass) printf("row %s: %d rounds, %ld wrong, %ld ms\n", rows[i].name, rounds, sh->bad,
                             (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
        }
        rounds = n;
        for (i = 0; i < 30; i++) { usleep(100000); h1 = meminfo("HeapUsed"); m1 = meminfo("MemFree"); if (pass && h1 <= h0) break; }
        if (!pass) { h0 = h1; m0 = m1; }
    }
    printf("row heap %lu then %lu, free %lu then %lu kB\n", h0, h1, m0, m1);
    printf("%s: %ld wrong in all\n", name, all);
    fflush(stdout); sync();
    if (crew_end) crew_end();
    reboot(RB_POWER_OFF);
    return 0;
}
