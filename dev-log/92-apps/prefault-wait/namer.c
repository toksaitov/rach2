/* namer: task 6653's load for a system call whose copy from user memory
 * finds a frame refused at the reserve. Each round maps FILE, whose first
 * bytes are a name and its NUL, private and read-only, as libgdk's
 * read-only data is mapped, after its last mapping has gone and the file's
 * cached page has been dropped, so that the page holding the name must be
 * read into a new frame; it then creates a memfd with the name read from
 * that page, as GTK's memfd_create("gdk-wayland") does. Each failure is
 * printed with its errno and the round's number; ROUNDS is rewritten every
 * 50 rounds, after each failure and at the end with the rounds and the
 * counts of successes and failures, so that no other allocation of a round
 * waits before the next memfd_create. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Set by SIGTERM: the load ends after its round and writes its counts. */
static volatile sig_atomic_t stop;

/** SIGTERM's handler: end the load (`stop`). */
static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

/** Write to the file `path` the rounds and the counts of successes and
 * failures. */
static void counts(const char *path, long round, long ok, long efault, long other)
{
    FILE *f = fopen(path, "w");

    if (f) {
        fprintf(f, "rounds %ld ok %ld efault %ld other %ld\n", round, ok, efault, other);
        fclose(f);
    }
}

/** Print the failure `what` of round `round` with errno's text and the
 * second of the monotonic clock it came at. */
static void fail(long round, const char *what)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    printf("namer: round %ld at %ld s: %s: %s\n", round, (long)t.tv_sec, what, strerror(errno));
    fflush(stdout);
}

/** Run the load until SIGTERM, a round every MS milliseconds (5 unless
 * given), and return 0; 2 for a wrong usage and 1 when FILE cannot be
 * opened. */
int main(int argc, char **argv)
{
    long round, ok = 0, efault = 0, other = 0, failed;
    const char *name;
    int fd, mfd;

    if (argc != 3 && argc != 4) {
        fprintf(stderr, "usage: namer FILE ROUNDS [MS]\n");
        return 2;
    }
    fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        perror("namer: open");
        return 1;
    }
    signal(SIGTERM, on_term);
    for (round = 1; !stop; round++) {
        failed = efault + other;
        errno = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        if (errno != 0) {
            fail(round, "posix_fadvise");
        }
        name = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        if (name == MAP_FAILED) {
            other++;
            fail(round, "mmap");
        } else {
            mfd = (int)syscall(SYS_memfd_create, name, 0u);
            if (mfd >= 0) {
                ok++;
                close(mfd);
            } else {
                if (errno == EFAULT) {
                    efault++;
                } else {
                    other++;
                }
                fail(round, "memfd_create");
            }
            munmap((void *)name, 4096);
        }
        if (round % 50 == 0 || efault + other != failed) {
            counts(argv[2], round, ok, efault, other);
        }
        usleep(1000u * (unsigned)(argc == 4 ? atoi(argv[3]) : 5));
    }
    counts(argv[2], round - 1, ok, efault, other);
    return 0;
}
