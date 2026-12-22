/**
 * pagekeepmusl: a manual check that a page of a process stays the page it is
 * while the kernel holds a second reference on its frame (`page_private`,
 * rach2/sys/mm/paging.c).
 *
 * Usage: pagekeepmusl FILE [SECONDS [CASE]]
 *
 * An io_uring reads parts of FILE into the second halves of PAGES registered
 * pages, one read after another, and each read holds the frame of its page
 * until it ends. FILE is on a slow disk and is dropped from memory again and
 * again, so that most reads wait for the disk. Meanwhile a thread counts up
 * the first word of each page and looks for what it stored there before, and
 * the kernel is made to store to the pages or to pin them, by the case:
 *
 *     none      nothing, the control
 *     vmwrite   another process writes the second word of each page by
 *               process_vm_writev(2) and reads back what it wrote before
 *     mem       the same through /proc/PID/mem
 *     register  a second ring registers the pages and lets them go
 *
 * A kernel that gives the process a copy of such a page loses what the thread
 * stores while the copy is made, and every later read, which goes to the
 * frame the ring still has. No count may go back, no word of the other
 * process be lost, and each read must be found in the pages.
 *
 * It runs each case, or CASE alone, for 5 s or SECONDS, prints for each the
 * reads, stores and registrations made and those lost, then PAGEKEEPMUSL OK
 * and exits 0, or PAGEKEEPMUSL FAIL and exits 1. Run it as root on a machine
 * of four processors with a file of some 50 MB of random bytes on an ext2
 * volume whose disk QEMU slows by `throttling.iops-total=300`:
 *
 *     exec /musl/pagekeepmusl /slow/file
 */
#define _GNU_SOURCE /* process_vm_writev */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../rach2/sys/io/uring/abi.h"

#define PAGE  4096u
#define WORDS (PAGE / sizeof(uint32_t))
#define PAGES 16u
#define HALF  (PAGE / 2)

#define URING_SETUP    425
#define URING_ENTER    426
#define URING_REGISTER 427

enum { NONE, VMWRITE, MEM, REGISTER, CASES };

static const char *const case_name[CASES] = {"none", "vmwrite", "mem", "register"};

struct ring {
    int fd;
    struct uring_params p;
    char *queues;
    struct uring_sqe *sqes;
};

/* What the other process counts. */
struct board {
    uint32_t last[PAGES]; /* the word it wrote last to each page */
    uint32_t writes;
    uint32_t lost;
};

static uint32_t *pages; /* the registered pages */
static struct board *board;
static volatile int stop;
static uint32_t counts, counts_lost, registrations;

/** End the program for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "pagekeepmusl: %s: %s\n", what, strerror(errno));
    _exit(2);
}

/** Make the ring `r` and map its queues and entries. */
static void ring_open(struct ring *r)
{
    memset(r, 0, sizeof(*r));
    r->fd = (int)syscall(URING_SETUP, 1, &r->p);
    if (r->fd < 0) {
        refused("io_uring_setup");
    }
    r->queues = mmap(NULL, r->p.sq.extra + r->p.sq_entries * sizeof(uint32_t),
                     PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, (off_t)URING_OFF_SQ_RING);
    r->sqes = mmap(NULL, r->p.sq_entries * sizeof(*r->sqes), PROT_READ | PROT_WRITE, MAP_SHARED,
                   r->fd, (off_t)URING_OFF_SQES);
    if (r->queues == MAP_FAILED || r->sqes == MAP_FAILED) {
        refused("mmap of a ring");
    }
}

/** A word of the queues of `r` at the offset `at`. */
static uint32_t *ring_word(const struct ring *r, uint32_t at)
{
    return (uint32_t *)(void *)(r->queues + at);
}

/** Register the pages with `r`, or with `on` 0 let them go. */
static void ring_register(const struct ring *r, int on)
{
    struct iovec v;

    v.iov_base = pages;
    v.iov_len = (size_t)PAGES * PAGE;
    if (syscall(URING_REGISTER, r->fd, on ? URING_REGISTER_BUFFERS : URING_UNREGISTER_BUFFERS,
                on ? &v : NULL, on ? 1 : 0) != 0) {
        refused("io_uring_register");
    }
}

/** Read HALF bytes at `off` of `fd` to the registered address `to`. */
static void ring_read(struct ring *r, int fd, void *to, uint64_t off)
{
    uint32_t *head = ring_word(r, r->p.cq.head), *tail = ring_word(r, r->p.sq.tail);
    struct uring_sqe *sqe = &r->sqes[*tail & (r->p.sq_entries - 1)];
    const struct uring_cqe *cqe;

    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = URING_OP_READ_FIXED;
    sqe->fd = fd;
    sqe->off = off;
    sqe->addr = (uintptr_t)to;
    sqe->len = HALF;
    ring_word(r, r->p.sq.extra)[*tail & (r->p.sq_entries - 1)] = *tail & (r->p.sq_entries - 1);
    __atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
    if (syscall(URING_ENTER, r->fd, 1, 1, URING_ENTER_GETEVENTS, NULL, 0) != 1) {
        refused("io_uring_enter");
    }
    cqe = (const struct uring_cqe *)(void *)(r->queues + r->p.cq.payload) +
          (*head & (r->p.cq_entries - 1));
    if (cqe->res != (int32_t)HALF) {
        errno = cqe->res < 0 ? -cqe->res : EIO;
        refused("a read of the ring");
    }
    __atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
}

/** Count up the first word of each page until the case ends. */
static void *count_up(void *arg)
{
    volatile uint32_t *word;
    uint32_t mine[PAGES], i;

    (void)arg;
    for (i = 0; i < PAGES; i++) {
        mine[i] = pages[i * WORDS];
    }
    while (!stop) {
        for (i = 0; i < PAGES; i++) {
            word = &pages[i * WORDS];
            counts_lost += *word != mine[i];
            *word = ++mine[i];
            counts++;
        }
    }
    return NULL;
}

/** Register the pages with a second ring and let them go until the case
 * ends. */
static void *register_again(void *arg)
{
    struct ring r;

    (void)arg;
    ring_open(&r);
    while (!stop) {
        ring_register(&r, 1);
        ring_register(&r, 0);
        registrations++;
        usleep(500); /* interval: the second ring rests 500 us after each registration */
    }
    munmap(r.queues, r.p.sq.extra + r.p.sq_entries * sizeof(uint32_t));
    munmap(r.sqes, r.p.sq_entries * sizeof(*r.sqes));
    close(r.fd);
    return NULL;
}

/** Move the word `*v` to or, with `write` 0, from `at` of the process `pid`,
 * through its memory file `mem` or by the call when `mem` is -1. */
static void other_word(pid_t pid, int mem, uint32_t *at, uint32_t *v, int write)
{
    struct iovec here, there;
    ssize_t n;

    here.iov_base = v;
    there.iov_base = at;
    here.iov_len = there.iov_len = sizeof(*v);
    if (mem >= 0) {
        n = write ? pwrite(mem, v, sizeof(*v), (off_t)(uintptr_t)at)
                  : pread(mem, v, sizeof(*v), (off_t)(uintptr_t)at);
    } else {
        n = write ? process_vm_writev(pid, &here, 1, &there, 1, 0)
                  : process_vm_readv(pid, &here, 1, &there, 1, 0);
    }
    if (n != (ssize_t)sizeof(*v)) {
        refused("the other process's access");
    }
}

/** The other process: write the second word of each page of its parent and
 * look for what it wrote there before, until it is killed. */
static void other_process(int now)
{
    pid_t parent = getppid();
    uint32_t v, got, i;
    char path[64];
    int mem = -1;

    if (now == MEM) {
        snprintf(path, sizeof(path), "/proc/%d/mem", (int)parent);
        mem = open(path, O_RDWR);
        if (mem < 0) {
            refused(path);
        }
    }
    for (v = 1;; v++) {
        for (i = 0; i < PAGES; i++) {
            other_word(parent, mem, &pages[i * WORDS + 1], &got, 0);
            board->lost += got != board->last[i];
            other_word(parent, mem, &pages[i * WORDS + 1], &v, 1);
            board->last[i] = v;
            board->writes++;
        }
        usleep(500); /* interval: the other process rests 500 us after each round */
    }
}

/** Read parts of `fd`, of `blocks` pages, into the pages by the ring `r` for
 * `seconds`: the reads made, with those not found there in `*lost`. */
static uint32_t read_into(struct ring *r, int fd, uint32_t blocks, int seconds, uint32_t *lost)
{
    static unsigned char want[HALF];
    time_t end = time(NULL) + seconds;
    uint32_t reads = 0, block = 0, i;

    while (time(NULL) < end) {
        for (i = 0; i < PAGES; i++) {
            off_t off = (off_t)((block + i * 97u) % blocks) * (off_t)PAGE;
            unsigned char *to = (unsigned char *)&pages[i * WORDS] + HALF;

            ring_read(r, fd, to, (uint64_t)off);
            if (pread(fd, want, HALF, off) != (ssize_t)HALF) {
                refused("pread");
            }
            *lost += memcmp(to, want, HALF) != 0;
            reads++;
        }
        block = (block + 1613u) % blocks;
        (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    }
    return reads;
}

/** Run the case `now` on fresh pages: 1 when something was lost. */
static int run_case(int now, int fd, uint32_t blocks, int seconds)
{
    pthread_t counter, again;
    uint32_t reads, lost = 0;
    struct ring r;
    pid_t other = 0;
    int status;

    memset(board, 0, sizeof(*board));
    stop = 0;
    counts = counts_lost = registrations = 0;
    pages = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                 -1, 0);
    if (pages == MAP_FAILED) {
        refused("mmap");
    }
    memset(pages, 0, (size_t)PAGES * PAGE);
    ring_open(&r);
    ring_register(&r, 1);
    if (now == VMWRITE || now == MEM) {
        other = fork();
        if (other == 0) {
            other_process(now);
        }
    }
    if (other < 0 || pthread_create(&counter, NULL, count_up, NULL) != 0 ||
        (now == REGISTER && pthread_create(&again, NULL, register_again, NULL) != 0)) {
        refused("a thread or a process");
    }
    reads = read_into(&r, fd, blocks, seconds, &lost);
    stop = 1;
    pthread_join(counter, NULL);
    if (now == REGISTER) {
        pthread_join(again, NULL);
    }
    if (other) {
        kill(other, SIGKILL);
        if (waitpid(other, &status, 0) != other || !WIFSIGNALED(status)) {
            errno = ECHILD;
            refused("the other process");
        }
    }
    close(r.fd);
    munmap(r.queues, r.p.sq.extra + r.p.sq_entries * sizeof(uint32_t));
    munmap(r.sqes, r.p.sq_entries * sizeof(*r.sqes));
    munmap(pages, (size_t)PAGES * PAGE);
    printf("pagekeepmusl: %s: %u reads, %u lost; %u counts, %u lost; %u writes of another process, "
           "%u lost; %u registrations\n",
           case_name[now], (unsigned)reads, (unsigned)lost, (unsigned)counts, (unsigned)counts_lost,
           (unsigned)board->writes, (unsigned)board->lost, (unsigned)registrations);
    fflush(stdout);
    return lost || counts_lost || board->lost;
}

int main(int argc, char **argv)
{
    int seconds = argc > 2 ? atoi(argv[2]) : 5, failed = 0, ran = 0, now, fd;
    off_t size;

    if (argc < 2 || seconds <= 0) {
        fprintf(stderr, "usage: pagekeepmusl FILE [SECONDS [CASE]]\n");
        return 2;
    }
    fd = open(argv[1], O_RDONLY);
    size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    if (size < (off_t)PAGE) {
        refused(argv[1]);
    }
    board = mmap(NULL, sizeof(*board), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED) {
        refused("mmap");
    }
    for (now = 0; now < CASES; now++) {
        if (argc < 4 || strcmp(argv[3], case_name[now]) == 0) {
            failed |= run_case(now, fd, (uint32_t)(size / (off_t)PAGE), seconds);
            ran++;
        }
    }
    if (!ran) {
        fprintf(stderr, "pagekeepmusl: no such case: %s\n", argv[3]);
        return 2;
    }
    puts(failed ? "PAGEKEEPMUSL FAIL" : "PAGEKEEPMUSL OK");
    return failed;
}
