/* kcost: what one page fault, switch, open or thread costs the kernel, in
 * instructions, cycles and time, on Rach2 and on Linux alike.
 *
 *     kcost FILE [OPERATION [TIMES]]
 *
 * FILE is a file of at least 80 MiB, which it reads into memory first. It
 * stays on processor 0. As root on an AMD processor, with /dev/cpu/N/msr, it
 * counts the kernel's instructions and cycles on all processors by counters 4
 * and 5; elsewhere those columns are 0 and the time alone counts. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096
#define TIMES 20000
#define SPAN  ((size_t)TIMES * PAGE)
#define CPUS  64

/* AMD's core counters: a select register and, one above it, its count. The
 * select has the event, bit 17 for the kernel alone and bit 22 to count. */
#define SELECT_CYCLES 0xc0010208ul
#define SELECT_INSNS  0xc001020aul
#define KERNEL_ONLY   ((uint64_t)1 << 17 | (uint64_t)1 << 22)
#define EVENT_CYCLES  0x76u
#define EVENT_INSNS   0xc0u

/* One operation: `run(n)` does it `n` times, between `pre` and `post`, which
 * are not counted. */
struct op {
    const char *name;
    void (*pre)(void);
    void (*run)(int n);
    void (*post)(void);
    int n;
};

static int msr[CPUS], msrs;
static const char *file;
static int file_fd;
static char *area;                /* the mapping of an operation */
static volatile int word;         /* the futex of ping and pong */
static volatile int stop;         /* ends the helper thread */
static pthread_t helper;

/** Start the two counters on every processor that lets itself be asked. */
static void counters_start(void)
{
    static const uint64_t zero;
    const uint64_t cycles = EVENT_CYCLES | KERNEL_ONLY, insns = EVENT_INSNS | KERNEL_ONLY;
    char path[64];

    for (; msrs < CPUS; msrs++) {
        int fd;

        snprintf(path, sizeof(path), "/dev/cpu/%d/msr", msrs);
        fd = open(path, O_RDWR);
        if (fd < 0) {
            return;
        }
        if (pwrite(fd, &zero, 8, SELECT_CYCLES + 1) != 8 ||
            pwrite(fd, &zero, 8, SELECT_INSNS + 1) != 8 ||
            pwrite(fd, &cycles, 8, SELECT_CYCLES) != 8 || pwrite(fd, &insns, 8, SELECT_INSNS) != 8) {
            close(fd);
            return;
        }
        msr[msrs] = fd;
    }
}

/** The kernel's cycles and instructions so far, over all processors. */
static void counters_read(double *cycles, double *insns)
{
    uint64_t v;
    int i;

    *cycles = *insns = 0;
    for (i = 0; i < msrs; i++) {
        if (pread(msr[i], &v, 8, SELECT_CYCLES + 1) == 8) {
            *cycles += v;
        }
        if (pread(msr[i], &v, 8, SELECT_INSNS + 1) == 8) {
            *insns += v;
        }
    }
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void pin(long cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void futex(int op, int v)
{
    syscall(SYS_futex, &word, op | FUTEX_PRIVATE_FLAG, v, NULL, NULL, 0);
}

static void nothing(int n)
{
    while (n-- > 0) {
        __asm__ volatile("" ::: "memory");
    }
}

static void call_getppid(int n)
{
    while (n-- > 0) {
        syscall(SYS_getppid);
    }
}

/* Memory. */

static void map_anon(void)
{
    area = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    madvise(area, SPAN, MADV_NOHUGEPAGE);
}

static void map_file(void)
{
    area = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE, file_fd, 0);
}

static void unmap(void)
{
    munmap(area, SPAN);
}

static void write_pages(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        area[(size_t)i * PAGE] = 1;
    }
}

static void read_pages(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        (void)*(volatile char *)&area[(size_t)i * PAGE];
    }
}

/** Read one page of each 16, which are what one fault maps of a file. */
static void read_sixteenths(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        (void)*(volatile char *)&area[(size_t)i * 16 * PAGE];
    }
}

static void map_anon_read(void)
{
    map_anon();
    read_pages(TIMES);
}

static void map_anon_written(void)
{
    map_anon();
    write_pages(TIMES);
}

static void map_file_read(void)
{
    map_file();
    read_pages(TIMES);
}

static void unmap_pages(int n)
{
    (void)n;
    unmap();
}

static void discard(int n)
{
    madvise(area, (size_t)n * PAGE, MADV_DONTNEED);
}

static void map_and_unmap(int n)
{
    while (n-- > 0) {
        munmap(mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), PAGE);
    }
}

static void protect(int n)
{
    while (n-- > 0) {
        mprotect(area, PAGE, n & 1 ? PROT_READ : PROT_READ | PROT_WRITE);
    }
}

/* Files. */

static void open_close(int n)
{
    while (n-- > 0) {
        close(open(file, O_RDONLY));
    }
}

static void stat_file(int n)
{
    struct stat s;

    while (n-- > 0) {
        stat(file, &s);
    }
}

static void fstat_file(int n)
{
    struct stat s;

    while (n-- > 0) {
        fstat(file_fd, &s);
    }
}

static void access_missing(int n)
{
    while (n-- > 0) {
        (void)!access("/tmp/no/such", F_OK);
    }
}

static void readlink_proc(int n)
{
    char b[256];

    while (n-- > 0) {
        (void)!readlink("/proc/self/exe", b, sizeof(b));
    }
}

static void readlink_plain(int n)
{
    char b[256];

    while (n-- > 0) {
        (void)!readlink(file, b, sizeof(b));
    }
}

static void read_bytes(int n, size_t size)
{
    static char b[65536];

    while (n-- > 0) {
        (void)!pread(file_fd, b, size, 0);
    }
}

static void read_1(int n)
{
    read_bytes(n, 1);
}

static void read_4k(int n)
{
    read_bytes(n, 4096);
}

static void read_64k(int n)
{
    read_bytes(n, 65536);
}

static void eventfd_round(int n)
{
    static int fd = -1;
    uint64_t v = 1;

    if (fd < 0) {
        fd = eventfd(0, 0);
    }
    while (n-- > 0) {
        (void)!write(fd, &v, 8);
        (void)!read(fd, &v, 8);
    }
}

/* Switches and waits. */

static void call_getrusage(int n)
{
    struct rusage r;

    while (n-- > 0) {
        getrusage(RUSAGE_THREAD, &r);
    }
}

static void wake_nobody(int n)
{
    while (n-- > 0) {
        futex(FUTEX_WAKE, 1);
    }
}

static void wait_refused(int n)
{
    while (n-- > 0) {
        futex(FUTEX_WAIT, 12345);
    }
}

static void yield(int n)
{
    while (n-- > 0) {
        sched_yield();
    }
}

static void *yielder(void *cpu)
{
    pin((long)cpu);
    while (!stop) {
        sched_yield();
    }
    return NULL;
}

/** Answer each step of `ping` with one of its own. */
static void *pong(void *cpu)
{
    pin((long)cpu);
    for (;;) {
        int v;

        while ((v = word) % 2 == 0) {
            if (stop) {
                return NULL;
            }
            futex(FUTEX_WAIT, v);
        }
        word = v + 1;
        futex(FUTEX_WAKE, 1);
    }
}

static void ping(int n)
{
    while (n-- > 0) {
        int v = word;

        word = v + 1;
        futex(FUTEX_WAKE, 1);
        while (word == v + 1) {
            futex(FUTEX_WAIT, v + 1);
        }
    }
}

static void helper_start(void *(*run)(void *), long cpu)
{
    stop = 0;
    word = 0;
    pthread_create(&helper, NULL, run, (void *)cpu);
    usleep(20000);
}

static void yielder_here(void)
{
    helper_start(yielder, 0);
}

static void pong_here(void)
{
    helper_start(pong, 0);
}

static void pong_there(void)
{
    helper_start(pong, 2);
}

static void helper_end(void)
{
    stop = 1;
    futex(FUTEX_WAKE, 1);
    pthread_join(helper, NULL);
}

static void nap(int n)
{
    struct timespec t = {0, 50000};

    while (n-- > 0) {
        clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL);
    }
}

/* Threads and processes. */

static void *empty(void *arg)
{
    return arg;
}

static void thread_join(int n)
{
    pthread_t t;

    while (n-- > 0) {
        pthread_create(&t, NULL, empty, NULL);
        pthread_join(t, NULL);
    }
}

static void vfork_wait(int n)
{
    static volatile int left; /* the child shares the parent's stack */

    for (left = n; left > 0; left--) {
        pid_t pid = vfork();

        if (pid == 0) {
            _exit(0);
        }
        waitpid(pid, NULL, 0);
    }
}

static void fork_wait(int n)
{
    while (n-- > 0) {
        pid_t pid = fork();

        if (pid == 0) {
            _exit(0);
        }
        waitpid(pid, NULL, 0);
    }
}

static const struct op ops[] = {
    {"nothing", NULL, nothing, NULL, TIMES},
    {"getppid", NULL, call_getppid, NULL, TIMES},
    {"anon write fault", map_anon, write_pages, unmap, TIMES},
    {"anon read fault", map_anon, read_pages, unmap, TIMES},
    {"write after read", map_anon_read, write_pages, unmap, TIMES},
    {"file fault, 16 pages", map_file, read_sixteenths, unmap, TIMES / 16},
    {"file cow fault", map_file_read, write_pages, unmap, TIMES},
    {"file write fault first", map_file, write_pages, unmap, TIMES},
    {"unmap of a page", map_anon_written, unmap_pages, NULL, TIMES},
    {"dontneed of a page", map_anon_written, discard, unmap, TIMES},
    {"mmap+munmap", NULL, map_and_unmap, NULL, TIMES},
    {"mprotect", map_anon_written, protect, unmap, TIMES},
    {"open+close", NULL, open_close, NULL, TIMES},
    {"stat", NULL, stat_file, NULL, TIMES},
    {"fstat", NULL, fstat_file, NULL, TIMES},
    {"access enoent", NULL, access_missing, NULL, TIMES},
    {"readlink proc", NULL, readlink_proc, NULL, TIMES},
    {"readlink einval", NULL, readlink_plain, NULL, TIMES},
    {"pread 1", NULL, read_1, NULL, TIMES},
    {"pread 4k", NULL, read_4k, NULL, TIMES},
    {"pread 64k", NULL, read_64k, NULL, TIMES / 4},
    {"eventfd write+read", NULL, eventfd_round, NULL, TIMES},
    {"getrusage thread", NULL, call_getrusage, NULL, TIMES},
    {"futex wake none", NULL, wake_nobody, NULL, TIMES},
    {"futex wait eagain", NULL, wait_refused, NULL, TIMES},
    {"yield alone", NULL, yield, NULL, TIMES},
    {"yield to another", yielder_here, yield, helper_end, TIMES},
    {"futex round, one cpu", pong_here, ping, helper_end, TIMES},
    {"futex round, two cpus", pong_there, ping, helper_end, TIMES / 2},
    {"sleep 50 us", NULL, nap, NULL, 2000},
    {"thread", NULL, thread_join, NULL, 3000},
    {"vfork", NULL, vfork_wait, NULL, 2000},
    {"fork", NULL, fork_wait, NULL, 1000},
    {NULL, NULL, NULL, NULL, 0},
};

int main(int argc, char **argv)
{
    static char b[1 << 20];
    double c0, i0, c1, i1, cycles, insns, t;
    const struct op *o;
    size_t at;
    int i, times = argc > 3 ? atoi(argv[3]) : 1;

    file = argc > 1 ? argv[1] : "";
    file_fd = open(file, O_RDONLY);
    if (file_fd < 0 || lseek(file_fd, 0, SEEK_END) < (off_t)SPAN) {
        fprintf(stderr, "kcost: a readable file of 80 MiB is needed: %s\n", file);
        return 1;
    }
    pin(0);
    counters_start();
    for (at = 0; at < SPAN; at += sizeof(b)) {
        (void)!pread(file_fd, b, sizeof(b), (off_t)at);
    }
    counters_read(&c0, &i0);
    for (i = 0; i < 100; i++) {
        counters_read(&c1, &i1);
    }
    cycles = (c1 - c0) / 100;
    insns = (i1 - i0) / 100;
    for (o = ops; o->name; o++) {
        if (argc > 2 && strcmp(argv[2], o->name) != 0) {
            continue;
        }
        for (i = 0; i < times; i++) {
            if (o->pre) {
                o->pre();
            }
            t = now();
            counters_read(&c0, &i0);
            o->run(o->n);
            counters_read(&c1, &i1);
            t = now() - t;
            if (o->post) {
                o->post();
            }
            printf("KCOST %-26s %8.0f instr %8.0f cycles %7.2f us\n", o->name,
                   (i1 - i0 - insns) / o->n, (c1 - c0 - cycles) / o->n, t * 1e6 / o->n);
            fflush(stdout);
        }
    }
    return 0;
}
