/*
 * calls.c: the calls on memory that left the big lock, all at once. The
 * argument is PROGRAMS,SECONDS: so many programs give policies to a mapping they
 * share and to one of their own and read them back, look at pages while they
 * unmap them, seal, take and free protection keys, and read, write, advise and
 * move the pages of the next program, each answer checked; one more turns swap
 * on and off and one reads /proc/swaps. Prints the rounds, the wrong answers and
 * the holds of the big lock by system call. A call the kernel lacks is named.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE  4096
#define PAGES 16
#define MOST  8

enum { BIND = 2, INTERLEAVE = 3, F_NODE = 1, F_ADDR = 2 };

static volatile struct {
    unsigned long rounds, wrong, swaps, rows, first[24];
    int go, stop;
    pid_t pid[MOST];
} *all;
static char *common, *mine; /* `mine` is at one address in every program */

/** Count a wrong answer to the check `n`, and print the first. */
static void check(int ok, int n, const char *what, long answer)
{
    if (!ok) {
        int e = errno;

        if (__sync_fetch_and_add(&all->first[n], 1) == 0) {
            printf("calls: %s: %ld: %s\n", what, answer, strerror(e));
        }
        __sync_fetch_and_add(&all->wrong, 1);
    }
}

static long policy(char *at)
{
    int mode = -1;
    long rc = syscall(SYS_get_mempolicy, &mode, NULL, 0, at, F_ADDR);

    return rc < 0 ? rc : mode;
}

static void policies(int id, unsigned long i)
{
    unsigned long node = 1;
    int mode = i % 2 ? BIND : INTERLEAVE, got = -1;
    char *page = common + (size_t)(id * 2 + 1) * PAGE;
    long rc;

    rc = syscall(SYS_mbind, page, PAGE, mode, &node, 2, 0);
    check(rc == 0, 0, "mbind of a shared page", rc);
    rc = policy(page);
    check(rc == mode, 1, "the policy of a shared page", rc);
    rc = syscall(SYS_mbind, mine, 3 * PAGE, mode, &node, 2, 0);
    check(rc == 0, 2, "mbind", rc);
    rc = policy(mine + PAGE);
    check(rc == mode, 3, "the policy of a page", rc);
    rc = syscall(SYS_mbind, mine, 3 * PAGE, 0, NULL, 0, 0);
    check(rc == 0, 4, "mbind to the default", rc);
    rc = syscall(SYS_set_mempolicy, mode, &node, 2);
    check(rc == 0, 5, "set_mempolicy", rc);
    rc = syscall(SYS_get_mempolicy, &got, NULL, 0, NULL, 0);
    check(rc == 0 && got == mode, 6, "get_mempolicy", got);
    rc = syscall(SYS_migrate_pages, 0, 2, &node, &node);
    check(rc == 0, 7, "migrate_pages", rc);
}

static void pages(pid_t other, unsigned long i)
{
    char *p = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char in[4] = {9, 9, 9, 9};
    char word[8], *at[2];
    struct iovec l, r;
    int status[2] = {-9, -9}, key, fd;
    long rc;

    p[0] = p[2 * PAGE] = 1;
    rc = mincore(p, 4 * PAGE, in);
    check(rc == 0 && in[0] == 1 && in[2] == 1, 8, "mincore", rc);
    munmap(p + PAGE, PAGE);
    rc = mincore(p, 4 * PAGE, in);
    check(rc == -1 && errno == ENOMEM, 9, "mincore over a gap", rc);
    if (sizeof(long) == 8 && i % 64 == 0) {
        rc = syscall(462, p, PAGE, 0); /* mseal */
        check(rc == 0, 10, "mseal", rc);
        check(munmap(p, PAGE) == -1 && errno == EPERM, 11, "munmap of a sealed page", 0);
    } else {
        munmap(p, PAGE);
    }
    munmap(p + 2 * PAGE, 2 * PAGE);
    key = (int)syscall(SYS_pkey_alloc, 0, 0);
    check(key > 0 || errno == ENOSYS || errno == ENOSPC, 12, "pkey_alloc", key);
    if (key > 0) {
        rc = syscall(SYS_pkey_free, key);
        check(rc == 0, 13, "pkey_free", rc);
    }
    l.iov_base = word;
    r.iov_base = mine + 4 * PAGE;
    l.iov_len = r.iov_len = sizeof(word);
    rc = process_vm_readv(other, &l, 1, &r, 1, 0);
    check(rc == sizeof(word) && !memcmp(word, "program", 7), 14, "process_vm_readv", rc);
    r.iov_base = mine + 5 * PAGE;
    rc = process_vm_writev(other, &l, 1, &r, 1, 0);
    check(rc == sizeof(word), 15, "process_vm_writev", rc);
    at[0] = mine + 4 * PAGE;
    at[1] = mine + 9 * PAGE;
    rc = syscall(SYS_move_pages, other, 2, at, NULL, status, 0);
    check(rc == 0 && status[0] == 0 && status[1] == -ENOENT, 16, "move_pages", status[1]);
    fd = (int)syscall(SYS_pidfd_open, other, 0);
    r.iov_base = mine + 4 * PAGE;
    r.iov_len = PAGE;
    rc = syscall(440, fd, &r, 1, MADV_COLD, 0); /* process_madvise */
    check(rc == PAGE, 17, "process_madvise", rc);
    rc = syscall(448, fd, 0); /* process_mrelease of one that lives */
    check(rc == -1 && errno == EINVAL, 18, "process_mrelease", rc);
    close(fd);
}

static void program(int id, int programs)
{
    unsigned long i;

    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);
    memcpy(mine + 4 * PAGE, "program", 8);
    all->pid[id] = getpid();
    while (!all->go) {
        usleep(1000);
    }
    for (i = 0; !all->stop; i++) {
        policies(id, i);
        pages(all->pid[(id + 1) % programs], i);
        __sync_fetch_and_add(&all->rounds, 1);
    }
    while (all->stop < 2) { /* the one before reads this one still */
        usleep(1000);
    }
}

static void swapper(void)
{
    while (!all->stop) {
        long rc = swapon("/dev/disk1", 0);

        check(rc == 0, 19, "swapon", rc);
        rc = swapon("/dev/disk1", 0);
        check(rc == -1 && errno == EBUSY, 20, "swapon again", rc);
        rc = swapoff("/dev/disk1");
        check(rc == 0, 21, "swapoff", rc);
        all->swaps++;
    }
}

static void reader(void)
{
    char text[512], *line;

    while (!all->stop) {
        int fd = open("/proc/swaps", O_RDONLY);
        ssize_t n = read(fd, text, sizeof(text) - 1);

        text[n < 0 ? 0 : n] = '\0';
        line = strchr(text, '\n');
        check(line && (line[1] == '\0' || !strncmp(line + 1, "/dev/disk1", 10)), 22,
              "a row of /proc/swaps", (long)n);
        all->rows += line && line[1] != '\0';
        close(fd);
    }
}

/** Print the lines of the holds that a system call began, over 20 of them. */
static void holds(void)
{
    char line[256], kind[16];
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
    unsigned long nr, calls, wall, n;

    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%15s %lu %lu %lu %lu", kind, &nr, &calls, &wall, &n) == 5 && n > 20) {
            printf("calls: hold %s %lu: %lu calls, %lu holds\n", kind, nr, calls, n);
        }
    }
    if (f) {
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    int programs = 4, seconds = 4, i, st, fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) {
        sscanf(argv[1], "%d,%d", &programs, &seconds);
    }
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    common = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mine = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (i = 0; i < programs + 2; i++) {
        if (fork() == 0) {
            if (i < programs) {
                program(i, programs);
            } else if (i == programs) {
                swapper();
            } else {
                reader();
            }
            _exit(0);
        }
    }
    sleep(1);
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    if (fd >= 0) {
        write(fd, "0", 1);
        close(fd);
    }
    all->go = 1;
    sleep((unsigned)seconds);
    holds();
    all->stop = 1;
    sleep(1);
    all->stop = 2;
    for (i = 0; i < programs + 2; i++) {
        wait(&st);
        if (st != 0) {
            printf("calls: a program ended with 0x%x\n", st);
        }
    }
    printf("calls: %lu rounds, %lu swapons, %lu rows, %lu wrong\n", all->rounds, all->swaps,
           all->rows, all->wrong);
    return 0;
}
