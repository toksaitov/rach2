/*
 * forks: what a turn of fork, _exit and waitpid takes one, two and four
 * processes at once, each on a processor of its own, and what the machine
 * counted meanwhile for each turn. The argument names what is done first:
 * g, move into a memory group two levels down; b, burn the processors the
 * row leaves free, so that none is halted; l, map 300 pages of one file, which
 * 150 idle processes map too, as the programs of a desktop map a library; r,
 * keep the thread of the grace periods on processor 3; h, leave every eighth
 * page of 128 MiB free, as the frames of a machine that has run for a while
 * lie, with used ones about them; h1024 does it to 1024 MiB; x, end each
 * child on the processor after its parent's; d, fault 2 MiB pages beside the
 * row, each of which empties the lists of all processors when the holes leave
 * no such block free. The last line sets the free memory after the row against
 * that before it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NAMES 128

struct counts {
    int n;
    char name[NAMES][40];
    double at[NAMES];
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) < 0) {
        printf("forks: %s: refused\n", path);
    }
    close(fd);
}

static void add(struct counts *c, const char *name, double v)
{
    int i;

    for (i = 0; i < c->n && strcmp(c->name[i], name) != 0; i++) {
    }
    if (i == c->n && c->n < NAMES) {
        snprintf(c->name[c->n++], sizeof(c->name[0]), "%s", name);
        c->at[i] = 0;
    }
    if (i < NAMES) {
        c->at[i] += v;
    }
}

/* AMD's core counters 2 to 5, a select register and, one above it, its count:
 * cycles, instructions, the reads that miss the second cache, and the lines
 * that come from memory. In a guest under KVM on such a processor they count
 * this guest alone; elsewhere they are left out. */
#define SELECT(i) (0xc0010204ul + 2ul * (unsigned long)(i))
static const unsigned long events[4] = {0x76, 0xc0, 0x0964, 0x4844};
static const char *const event_name[4] = {"kcycles", "kinsns", "l2miss", "dram"};

static void counters(struct counts *c)
{
    static int started;
    unsigned long long v;
    char path[64];
    int cpu, i, fd;

    for (cpu = 0; cpu < 4; cpu++) {
        snprintf(path, sizeof(path), "/dev/cpu/%d/msr", cpu);
        if ((fd = open(path, O_RDWR)) < 0) {
            return;
        }
        for (i = 0; i < 4; i++) {
            if (!started) {
                v = events[i] | 7ull << 16 | 1ull << 22;
                v &= ~(1ull << 18);
                if (pwrite(fd, &v, 8, (off_t)SELECT(i)) != 8) {
                    close(fd);
                    return;
                }
            }
            if (pread(fd, &v, 8, (off_t)SELECT(i) + 1) == 8) {
                snprintf(path, sizeof(path), "cpu%d %s", cpu, event_name[i]);
                add(c, path, (double)v / (i < 2 ? 1000 : 1));
            }
        }
        close(fd);
    }
    started = 1;
}

/** The sums over the processors of /proc/interrupts, the switches of
 * /proc/stat and of each kernel thread, and the events of /proc/vmstat. */
static void look(struct counts *c)
{
    char line[512], name[64], path[300], comm[40];
    unsigned long v, vol;
    struct dirent *e;
    FILE *f;
    DIR *d;

    memset(c, 0, sizeof(*c));
    counters(c);
    if ((f = fopen("/proc/interrupts", "r")) != NULL) {
        while (fgets(line, sizeof(line), f)) {
            char *p = strchr(line, ':'), *end;
            double sum = 0;

            if (!p || sscanf(line, " %30[^:]", name) != 1) {
                continue;
            }
            for (p++; (v = strtoul(p, &end, 10)), end != p; p = end) {
                sum += (double)v;
            }
            snprintf(path, sizeof(path), "irq %s", name);
            add(c, path, sum);
        }
        fclose(f);
    }
    if ((f = fopen("/proc/stat", "r")) != NULL) {
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "ctxt %lu", &v) == 1) {
                add(c, "switches", (double)v);
            } else if (sscanf(line, "tlb_%60s %lu", name, &v) == 2) {
                add(c, name, (double)v);
            }
        }
        fclose(f);
    }
    d = opendir("/proc");
    while (d && (e = readdir(d)) != NULL) {
        snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
        if (e->d_name[0] < '1' || e->d_name[0] > '9' || !(f = fopen(path, "r"))) {
            continue;
        }
        comm[0] = 0;
        vol = 0;
        v = 1;
        while (fgets(line, sizeof(line), f)) {
            sscanf(line, "Name: %30s", comm);
            sscanf(line, "PPid: %lu", &v);
            sscanf(line, "voluntary_ctxt_switches: %lu", &vol);
        }
        fclose(f);
        if (strncmp(comm, "rcu", 3) == 0 || strncmp(comm, "k", 1) == 0) {
            snprintf(path, sizeof(path), "wakes %s", comm);
            add(c, path, (double)vol);
        }
    }
    if (d) {
        closedir(d);
    }
}

/** Map 300 pages of one file in this process and in 150 that sleep. */
static void library(void)
{
    static char page[4096];
    int fd = open("/tmp/lib", O_RDWR | O_CREAT, 0755), i, j;
    volatile char *m;
    int sum = 0;

    for (i = 0; i < 300; i++) {
        page[0] = (char)i;
        if (write(fd, page, sizeof(page)) != (ssize_t)sizeof(page)) {
            perror("forks: /tmp/lib");
        }
    }
    for (j = 0; j <= 150; j++) {
        if (j < 150 && fork() != 0) {
            continue;
        }
        m = mmap(NULL, 300 * 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        for (i = 0; i < 300; i++) {
            sum += m[i * 4096];
        }
        if (j < 150) {
            for (;;) {
                pause();
            }
        }
    }
    close(fd);
    usleep(300000);
}

/** Take `mib` MiB and free every eighth page of it: single frames, each between
 * two used ones. */
static void holes(long mib)
{
    long i, n = mib * 256;
    char *m = mmap(NULL, (size_t)n * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                   0);

    if (m == MAP_FAILED) {
        perror("forks: holes");
        return;
    }
    madvise(m, (size_t)n * 4096, MADV_NOHUGEPAGE);
    for (i = 0; i < n; i++) {
        m[i * 4096] = 1;
    }
    for (i = 0; i < n; i += 8) {
        madvise(m + i * 4096, 4096, MADV_DONTNEED);
    }
}

/** Fault 2 MiB pages for ever. */
static void drains(void)
{
    size_t n = 8ul << 20;

    for (;;) {
        char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        size_t i;

        if (m == MAP_FAILED) {
            _exit(1);
        }
        madvise(m, n, MADV_HUGEPAGE);
        for (i = 0; i < n; i += 2ul << 20) {
            m[i] = 1;
        }
        munmap(m, n);
    }
}

/** The free memory, in KiB, once the grace periods of the last forks ended. */
static long free_kib(void)
{
    struct sysinfo i;

    usleep(500000);
    sysinfo(&i);
    return (long)(i.freeram * i.mem_unit / 1024);
}

/** Keep the thread `rcu_sched` on processor 3, which has nothing to do while
 * one or two processes fork. */
static void rcu_away(void)
{
    char path[300], comm[40];
    struct dirent *e;
    DIR *d = opendir("/proc");
    cpu_set_t c;
    FILE *f;

    CPU_ZERO(&c);
    CPU_SET(3, &c);
    while (d && (e = readdir(d)) != NULL) {
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        if (e->d_name[0] >= '1' && e->d_name[0] <= '9' && (f = fopen(path, "r")) != NULL) {
            if (fgets(comm, sizeof(comm), f) && strncmp(comm, "rcu_sched", 9) == 0 &&
                sched_setaffinity(atoi(e->d_name), sizeof(c), &c) != 0) {
                perror("forks: rcu_sched");
            }
            fclose(f);
        }
    }
}

int main(int argc, char **argv)
{
    const char *how = argc > 1 ? argv[1] : "";
    double *out = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    volatile int *go = (int *)(out + 64);
    static struct counts a, b;
    int k, i, r, st, away = strchr(how, 'x') != NULL;
    pid_t beside = 0;
    long before;

    if (strchr(how, 'g')) {
        mkdir("/tmp/g", 0755);
        if (mount("cgroup2", "/tmp/g", "cgroup2", 0, NULL) != 0) {
            perror("forks: cgroup2");
        }
        put("/tmp/g/cgroup.subtree_control", "+memory +pids +cpu");
        mkdir("/tmp/g/a", 0755);
        put("/tmp/g/a/cgroup.subtree_control", "+memory +pids +cpu");
        mkdir("/tmp/g/a/b", 0755);
        put("/tmp/g/a/b/cgroup.procs", "0");
    }
    if (strchr(how, 'l')) {
        library();
    }
    if (strchr(how, 'h')) {
        if (fork() == 0) {
            holes(atol(strchr(how, 'h') + 1) > 0 ? atol(strchr(how, 'h') + 1) : 128);
            for (;;) {
                pause();
            }
        }
        sleep(3);
    }
    if (strchr(how, 'r')) {
        rcu_away();
    }
    before = free_kib();
    if (strchr(how, 'd') && (beside = fork()) == 0) {
        drains();
    }
    for (k = 1; k <= 4; k *= 2) {
        double best = 1e9, turns = 0;

        for (r = 0; r < 3; r++) {
            double sum = 0;
            pid_t burn[4] = {0};

            *go = 0;
            for (i = 0; i < 4; i++) {
                pid_t p;

                if (i >= k && !strchr(how, 'b')) {
                    continue;
                }
                p = fork();
                if (p == 0) {
                    cpu_set_t c;
                    long n = 0;
                    double t;

                    CPU_ZERO(&c);
                    CPU_SET(i, &c);
                    sched_setaffinity(0, sizeof(c), &c);
                    while (i >= k) {
                    }
                    while (!*go) {
                        sched_yield();
                    }
                    t = now();
                    while (now() - t < 0.5) {
                        int j;

                        for (j = 0; j < 20; j++) {
                            pid_t q = fork();

                            if (q == 0) {
                                if (away) {
                                    CPU_ZERO(&c);
                                    CPU_SET((i + 1) % 4, &c);
                                    sched_setaffinity(0, sizeof(c), &c);
                                }
                                _exit(0);
                            }
                            waitpid(q, &st, 0);
                        }
                        n += 20;
                    }
                    out[i] = (now() - t) * 1e6 / (double)n;
                    out[8 + i] = (double)n;
                    _exit(0);
                }
                burn[i] = p;
            }
            usleep(50000);
            look(&a);
            *go = 1;
            for (i = 0; i < k; i++) {
                waitpid(burn[i], &st, 0);
            }
            look(&b);
            for (i = k; i < 4; i++) {
                if (burn[i]) {
                    kill(burn[i], SIGKILL);
                    waitpid(burn[i], &st, 0);
                }
            }
            turns = 0;
            for (i = 0; i < k; i++) {
                sum += out[i];
                turns += out[8 + i];
            }
            if (sum / k < best) {
                best = sum / k;
            }
        }
        printf("forks %d: %.1f us a turn; a turn of the last run:", k, best);
        for (i = 0; i < b.n; i++) {
            double d = 0;
            int j;

            for (j = 0; j < a.n; j++) {
                if (strcmp(a.name[j], b.name[i]) == 0) {
                    d = (b.at[i] - a.at[j]) / turns;
                }
            }
            if (d > 0.0004) {
                printf(" %s %.3f;", b.name[i], d);
            }
        }
        printf("\n");
        fflush(stdout);
    }
    if (beside > 0) {
        kill(beside, SIGKILL);
        waitpid(beside, &st, 0);
    }
    printf("forks: free KiB: %ld before, %ld after\n", before, free_kib());
    return 0;
}
