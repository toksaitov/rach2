/* missing-pages.c: threads and processes fault on the same missing pages of a
 * private file mapping and of memory they share, and each page is checked
 * after. As process 1 it works on the ext2 file system of /dev/disk0, also
 * checks that no memory is lost, and powers the machine off at the end. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE    4096
#define PAGES   1024
#define THREADS 4
#define ROUNDS  12

static volatile unsigned char *pages;
static pthread_barrier_t barrier;
static int failures;
static sigjmp_buf jump;

/** Print one row. */
static void row(int ok, const char *what)
{
    printf("missing-pages: %s: %s\n", ok ? "ok" : "FAILED", what);
    failures += !ok;
}

/** The byte `i` of page `p` of the file. */
static unsigned char byte_of(unsigned int p, unsigned int i)
{
    return (unsigned char)(p * 7u + i * 13u + 1u);
}

/** Leave the access that faulted. */
static void on_bus(int sig)
{
    siglongjmp(jump, sig);
}

/** Whether a read of `p` raises SIGBUS. */
static int bus(const volatile unsigned char *p)
{
    if (sigsetjmp(jump, 1)) {
        return 1;
    }
    (void)*p;
    return 0;
}

/** Store this thread's byte in each page as the other threads do; the last
 * thread reads the page instead, which must have the file's bytes. */
static void *storer(void *arg)
{
    unsigned int id = *(unsigned int *)arg, p;
    long bad = 0;

    for (p = 0; p < PAGES; p++) {
        (void)pthread_barrier_wait(&barrier);
        if (id == THREADS - 1) {
            bad += pages[p * PAGE + 100] != byte_of(p, 100);
        } else {
            pages[p * PAGE + id] = (unsigned char)(0xA0 + id);
        }
    }
    return (void *)bad;
}

/** Fill `fd` with the file's bytes. */
static void fill(int fd)
{
    unsigned char page[PAGE];
    unsigned int p, i;

    for (p = 0; p < PAGES; p++) {
        for (i = 0; i < PAGE; i++) {
            page[i] = byte_of(p, i);
        }
        if (pwrite(fd, page, PAGE, (off_t)p * PAGE) != PAGE) {
            perror("missing-pages: write");
        }
    }
}

/** The pages of `at` whose bytes are not the file's, the first THREADS - 1
 * being the threads' own when `stored`. */
static unsigned int wrong(const volatile unsigned char *at, int stored)
{
    unsigned int p, i, bad = 0;

    for (p = 0; p < PAGES; p++) {
        for (i = 0; i < PAGE; i++) {
            unsigned char want =
                stored && i < THREADS - 1 ? (unsigned char)(0xA0 + i) : byte_of(p, i);

            if (at[p * PAGE + i] != want) {
                bad++;
                break;
            }
        }
    }
    return bad;
}

/** MemFree and the caches, in KiB. */
static long free_kib(void)
{
    char line[128];
    long sum = 0, v;
    FILE *f = fopen("/proc/meminfo", "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemFree: %ld", &v) == 1 || sscanf(line, "Cached: %ld", &v) == 1 ||
            sscanf(line, "Buffers: %ld", &v) == 1) {
            sum += v;
        }
    }
    if (f) {
        fclose(f);
    }
    return sum;
}

/** Threads store to the same missing pages of a private mapping of `fd`. */
static void private_rows(int fd, const char *kind)
{
    unsigned int id[THREADS] = {0, 1, 2, 3}, i, round, bad = 0, file = 0;
    pthread_t t[THREADS];
    void *res;
    char what[160];
    long before = 0, after;

    for (round = 0; round < ROUNDS; round++) {
        if (round == 2) {
            before = free_kib();
        }
        pages = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if (pages == MAP_FAILED) {
            row(0, "mmap of a private file");
            return;
        }
        for (i = 0; i < THREADS; i++) {
            pthread_create(&t[i], NULL, storer, &id[i]);
        }
        for (i = 0; i < THREADS; i++) {
            pthread_join(t[i], &res);
            bad += (unsigned int)(long)res;
        }
        bad += wrong(pages, 1);
        munmap((void *)pages, PAGES * PAGE);
    }
    after = free_kib();
    pages = mmap(NULL, PAGES * PAGE, PROT_READ, MAP_SHARED, fd, 0);
    file = wrong(pages, 0);
    munmap((void *)pages, PAGES * PAGE);
    snprintf(what, sizeof(what), "%s: %d rounds of stores by three threads, one reading: %u bad",
             kind, ROUNDS, bad);
    row(bad == 0, what);
    snprintf(what, sizeof(what), "%s: the file keeps its bytes: %u bad", kind, file);
    row(file == 0, what);
    snprintf(what, sizeof(what), "%s: memory after against before: %ld KiB", kind, after - before);
    row(getpid() != 1 || after - before > -2048, what);
}

/** Map the private pages of a file again and again while another process
 * truncates it: a page reads as the file's or raises SIGBUS. */
static void truncate_rows(int fd, const char *kind)
{
    pid_t child = fork();
    unsigned int round, p, bad = 0;
    int status = 0;
    char what[160];

    if (child == 0) {
        for (round = 0; round < 200; round++) {
            (void)!ftruncate(fd, (off_t)(PAGES / 2) * PAGE);
            (void)!ftruncate(fd, (off_t)PAGES * PAGE);
        }
        _exit(0);
    }
    for (round = 0; round < 200; round++) {
        unsigned char *m =
            mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);

        for (p = PAGES / 2 - 8; p < PAGES / 2 + 8; p++) {
            if (sigsetjmp(jump, 1) == 0) {
                m[p * PAGE + 9] = 1;
                if (p < PAGES / 2 && m[p * PAGE + 8] != byte_of(p, 8)) {
                    bad++;
                }
            } else if (p < PAGES / 2) {
                bad++;
            }
        }
        munmap(m, PAGES * PAGE);
    }
    (void)waitpid(child, &status, 0);
    snprintf(what, sizeof(what), "%s: stores beside a truncation: %u bad", kind, bad);
    row(bad == 0 && status == 0, what);
}

/** A child reads the memory `at` its parent wrote every page of, or with
 * `holes` all but each fifth, by at most `most` faults. */
static void shared_rows(volatile unsigned char *at, const char *kind, int holes, long most)
{
    unsigned int p;
    int status = 0;
    pid_t child;
    char what[160];

    for (p = 0; p < PAGES; p++) {
        if (!holes || p % 5) {
            at[p * PAGE + 3] = byte_of(p, 3);
        }
    }
    fflush(stdout);
    child = fork();
    if (child == 0) {
        struct rusage a, b;
        unsigned int bad = 0;

        failures = 0;
        (void)madvise((void *)at, PAGES * PAGE, MADV_DONTNEED);
        getrusage(RUSAGE_SELF, &a);
        for (p = 0; p < PAGES; p++) {
            bad += at[p * PAGE + 3] != (holes && p % 5 == 0 ? 0 : byte_of(p, 3));
        }
        getrusage(RUSAGE_SELF, &b);
        snprintf(what, sizeof(what), "%s: a child reads its parent's pages: %u bad, %ld faults",
                 kind, bad, b.ru_minflt - a.ru_minflt);
        row(bad == 0 && b.ru_minflt - a.ru_minflt <= most, what);
        at[5 * PAGE + 3] = 0x5A;
        fflush(stdout);
        _exit(failures != 0);
    }
    (void)waitpid(child, &status, 0);
    snprintf(what, sizeof(what), "%s: the parent sees the child's store", kind);
    row(status == 0 && at[5 * PAGE + 3] == 0x5A, what);
}

int main(void)
{
    const char *paths[] = {"/tmp/missing-pages", "/dev/shm/missing-pages"};
    volatile unsigned char *at;
    struct sigaction act;
    unsigned int i;
    int fd, id;

    setvbuf(stdout, NULL, _IOLBF, 0);
    memset(&act, 0, sizeof(act));
    act.sa_handler = on_bus;
    sigaction(SIGBUS, &act, NULL);
    pthread_barrier_init(&barrier, NULL, THREADS);
    if (getpid() == 1) {
        (void)mkdir("/dev/shm", 01777);
        if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) == 0) {
            paths[0] = "/mnt/missing-pages";
        }
    }
    for (i = 0; i < 2; i++) {
        fd = open(paths[i], O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            printf("missing-pages: skipped: %s: %s\n", paths[i], strerror(errno));
            continue;
        }
        fill(fd);
        private_rows(fd, paths[i]);
        truncate_rows(fd, paths[i]);
        close(fd);
        unlink(paths[i]);
    }
    fd = memfd_create("missing-pages", 0);
    if (fd >= 0) {
        fill(fd);
        private_rows(fd, "memfd");
        truncate_rows(fd, "memfd");
        fill(fd);
        (void)!ftruncate(fd, 10 * PAGE + 100);
        at = mmap(NULL, 16 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        row(at[0] == byte_of(0, 0) && at[9 * PAGE] == byte_of(9, 0) && !bus(at + 10 * PAGE) &&
                bus(at + 11 * PAGE),
            "memfd: the page past the end raises SIGBUS after its neighbours are mapped");
        munmap((void *)at, 16 * PAGE);
        close(fd);
    }
    at = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    shared_rows(at, "shared anonymous", 0, PAGES / 8);
    munmap((void *)at, PAGES * PAGE);
    at = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    shared_rows(at, "shared anonymous with holes", 1, PAGES / 2);
    munmap((void *)at, PAGES * PAGE);
    id = shmget(IPC_PRIVATE, PAGES * PAGE, 0600);
    if (id >= 0) {
        at = shmat(id, NULL, 0);
        shared_rows(at, "System V", 0, PAGES + 8);
        shmdt((const void *)at);
        shmctl(id, IPC_RMID, NULL);
    }
    printf("missing-pages: %s\n", failures ? "FAILED" : "done");
    fflush(stdout);
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return failures != 0;
}
