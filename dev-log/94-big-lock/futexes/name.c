/*
 * name.c: a waiter on a futex in memory that two processes share is found by
 * the other's wake after the word's page has been to swap and is back in
 * another frame. The argument names the memory: m for a tmpfs file's, a for
 * shared anonymous memory. For a guest of 128 MiB, with a swap disk of 1000
 * MiB as /dev/disk0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FUTEX_WAIT  0
#define FUTEX_WAKE  1
#define PAGE        4096
#define PAGES       20480 /* of the shared memory, whose first has the word */
#define BALLAST_MIB 400
#define PUSHES      6

static long fx(volatile uint32_t *w, int op, uint32_t val, long seconds)
{
    long limit[2] = {seconds, 0};
    long rc = syscall(SYS_futex, w, op, val, seconds ? limit : NULL, NULL, 0);

    return rc < 0 ? -errno : rc;
}

/** Wait until process `pid` sleeps. */
static void asleep(pid_t pid)
{
    char path[40], text[300], *at;
    int fd, n;

    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    do {
        usleep(20000);
        fd = open(path, O_RDONLY);
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
        text[n > 0 ? n : 0] = 0;
        at = strrchr(text, ')');
    } while (!at || at[2] != 'S');
}

/** Read every shared page, so that each is as active as the word's, which
 * reclaim would else keep as the only one that two processes use. */
static uint32_t use(volatile uint32_t *all)
{
    uint32_t sum = 0;
    int i;

    for (i = 0; i < PAGES; i++) {
        sum += all[i * (PAGE / 4)];
    }
    return sum;
}

/** Write more than the machine's memory in another process, since a fault that
 * reclaims passes over the pages of its own space. */
static void push(volatile uint32_t *all)
{
    volatile uint32_t *b;
    pid_t pid = fork();
    int i;

    if (pid == 0) {
        munmap((void *)all, PAGES * PAGE);
        b = mmap(NULL, BALLAST_MIB << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (i = 0; i < BALLAST_MIB * 256; i++) {
            b[i * (PAGE / 4)] = i + 1;
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

int main(int argc, char **argv)
{
    int file = argc > 1 && argv[1][0] == 'm', fd = -1, i, status;
    volatile uint32_t *all;
    unsigned char in = 1;
    pid_t pid;
    long rc;

    if (swapon("/dev/disk0", 0) != 0) {
        perror("name: swapon");
        return 1;
    }
    if (file) {
        (void)mount("tmpfs", "/mnt", "tmpfs", 0, "size=100m");
        fd = open("/mnt/word", O_RDWR | O_CREAT, 0600);
        (void)!ftruncate(fd, PAGES * PAGE);
    }
    all = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE,
               MAP_SHARED | (file ? 0 : MAP_ANONYMOUS), fd, 0);
    for (i = 0; i < PAGES; i++) {
        all[i * (PAGE / 4)] = 7;
    }
    pid = fork();
    if (pid == 0) {
        (void)use(all);
        rc = fx(all, FUTEX_WAIT, 7, 25);
        _exit(rc == 0 ? 0 : 1);
    }
    asleep(pid);
    (void)use(all);
    for (i = 0; i < PUSHES && in; i++) {
        push(all);
        (void)mincore((void *)all, PAGE, &in);
        in &= 1;
    }
    *all = 8;
    rc = fx(all, FUTEX_WAKE, 1, 0);
    waitpid(pid, &status, 0);
    printf("name: %s: the page %s after %d pushes, the wake answered %ld, the sleeper %s\n",
           in ? "NOTHING SHOWN" : rc == 1 && status == 0 ? "right" : "WRONG",
           in ? "never left" : "was out", i, rc,
           status == 0 ? "was woken" : "stayed until its deadline");
    return 0;
}
