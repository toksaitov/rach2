/*
 * buffers.c: reads and writes of files whose buffer another thread takes away
 * meanwhile, by munmap, mprotect, mremap, madvise and fork, on each file
 * system of the guest: buffers DIR SECONDS [TYPE], with the disk /dev/disk0
 * mounted on /mnt as TYPE when it is given.
 *
 * A kernel that looks whether a page is there and then copies with no fault
 * expected panics here once an unmap waits for no lock of the reader's. A call
 * must move bytes or answer EFAULT, never 0 and never another error, and each
 * byte of the file must be one that was written.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096ul
#define SPAN   (16 * PAGE) /* the buffer of one call */
#define FILEB  (64 * PAGE)
#define MOVERS 3

static char *arena[MOVERS]; /* each mover's buffer */
static volatile int stop;
static int fd;
static long moved[MOVERS], shorts[MOVERS], faults[MOVERS], bad;
static volatile long taken;

/** A small random number of the thread's own. */
static unsigned rnd(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 12;
}

/** Mover `arg`: writes from its buffer (even) or reads into it (odd). */
static void *mover(void *arg)
{
    int me = (int)(long)arg;
    unsigned s = 77u + (unsigned)me;

    while (!stop) {
        size_t at = rnd(&s) % (FILEB - SPAN), skew = rnd(&s) % PAGE, n = SPAN - PAGE;
        ssize_t got = me % 2 ? pread(fd, arena[me] + skew, n, (off_t)at)
                             : pwrite(fd, arena[me] + skew, n, (off_t)at);

        if (got == (ssize_t)n) {
            moved[me]++;
        } else if (got > 0) {
            shorts[me]++;
        } else if (got < 0 && errno == EFAULT) {
            faults[me]++;
        } else if (__sync_fetch_and_add(&bad, 1) < 5) {
            printf("buffers: mover %d: %ld, errno %d\n", me, (long)got, got < 0 ? errno : 0);
        }
    }
    return NULL;
}

/** Takes pages of every buffer away and puts them back, filled with 'A'. */
static void *taker(void *arg)
{
    unsigned s = 5;
    char *spare = mmap(NULL, SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    (void)arg;
    while (!stop) {
        char *a = arena[rnd(&s) % MOVERS];
        size_t first = rnd(&s) % 16, n = 1 + rnd(&s) % (16 - first);
        char *p = a + first * PAGE;
        pid_t pid;

        switch (rnd(&s) % 5) {
        case 0:
            munmap(p, n * PAGE);
            break;
        case 1:
            mprotect(p, n * PAGE, PROT_NONE);
            mprotect(p, n * PAGE, PROT_READ | PROT_WRITE);
            break;
        case 2:
            if (mremap(p, n * PAGE, n * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, spare) == MAP_FAILED) {
                perror("buffers: mremap");
            }
            break;
        case 3:
            madvise(p, n * PAGE, MADV_DONTNEED);
            break;
        default:
            pid = fork();
            if (pid == 0) {
                _exit(0);
            }
            waitpid(pid, NULL, 0);
        }
        mmap(p, n * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        memset(p, 'A', n * PAGE);
        taken++;
    }
    return NULL;
}

/** One run on a file of `dir`: 0, or 1 when something was wrong. */
static int run(const char *dir, int seconds)
{
    static char back[FILEB];
    pthread_t t[MOVERS + 1];
    char path[64];
    long i, wrong = 0;

    snprintf(path, sizeof(path), "%s/buffers", dir);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(back, 'A', sizeof(back));
    if (fd < 0 || write(fd, back, sizeof(back)) != (ssize_t)sizeof(back)) {
        printf("buffers: %s: no file: errno %d\n", dir, errno);
        return 1;
    }
    stop = 0;
    bad = taken = 0;
    for (i = 0; i < MOVERS; i++) {
        moved[i] = shorts[i] = faults[i] = 0;
        arena[i] = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(arena[i], 'A', SPAN);
        pthread_create(&t[i], NULL, mover, (void *)i);
    }
    pthread_create(&t[MOVERS], NULL, taker, NULL);
    sleep((unsigned)seconds);
    stop = 1;
    for (i = 0; i <= MOVERS; i++) {
        pthread_join(t[i], NULL);
    }
    if (pread(fd, back, sizeof(back), 0) != (ssize_t)sizeof(back)) {
        wrong = -1;
    }
    for (i = 0; i < (long)FILEB && wrong >= 0; i++) {
        wrong += back[i] != 'A' && back[i] != 0;
    }
    close(fd);
    unlink(path);
    for (i = 0; i < MOVERS; i++) {
        munmap(arena[i], SPAN);
        printf("buffers: %s: %s: whole %ld, short %ld, EFAULT %ld\n", dir,
               i % 2 ? "reads" : "writes", moved[i], shorts[i], faults[i]);
    }
    printf("buffers: %s: taken %ld, bad answers %ld, wrong bytes %ld: %s\n", dir, taken, bad, wrong,
           bad || wrong ? "FAIL" : "OK");
    return bad || wrong;
}

/** Print the rows of bkl/calls for the calls that change a mapping. */
static void holds(void)
{
    static const char *want[] = {"munmap", "mmap", "mprotect", "mremap", "madvise", "fault", NULL};
    char line[256];
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
    int i;

    while (f && fgets(line, sizeof(line), f)) {
        for (i = 0; want[i]; i++) {
            if (strstr(line, want[i]) || strstr(line, "wall")) {
                fputs(line, stdout);
                break;
            }
        }
    }
    if (f) {
        fclose(f);
    }
}

/** Run the calls on each file system named and judge what they answered. */
int main(int argc, char **argv)
{
    char text[64] = "", *type = NULL, *secs;
    int seconds, rc;

    strncpy(text, argc > 1 ? argv[1] : "3", sizeof(text) - 1);
    secs = strtok(text, ",");
    type = strtok(NULL, ",");
    seconds = atoi(secs);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (type && mount("/dev/disk0", "/mnt", type, 0, NULL) != 0) {
        perror("buffers: mount");
        return 1;
    }
    rc = run("", seconds) | run("/tmp", seconds) | (type ? run("/mnt", seconds) : 0);
    holds();
    printf("buffers: %s\n", rc ? "FAIL" : "OK");
    return rc;
}
