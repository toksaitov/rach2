/*
 * power: a process makes, renames and removes files on the KRFFS root, with a
 * rest after each change, while another powers the machine off. It rests without
 * a sleep, since no sleeper runs again once the shutdown has turned scheduling
 * off, but a thread on another processor goes on. Run as init by guest.py, on a kernel of power.py, which says how many changes came between
 * the shutdown's look for one and the clear of the root's dirty flag.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void rest(void)
{
    struct timespec t, now;

    clock_gettime(CLOCK_MONOTONIC, &t);
    do {
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - t.tv_sec) * 1000000000L + now.tv_nsec - t.tv_nsec < 8000000L);
}

int main(void)
{
    static const struct timespec half = {0, 500000000};
    static char data[6000];
    char a[32], b[32];
    int fd, i;

    mkdir("/w", 0755);
    if (fork() == 0) {
        for (i = 0;; i++) {
            snprintf(a, sizeof(a), "/w/a%d", i % 7);
            snprintf(b, sizeof(b), "/w/b%d", i % 5);
            fd = open(a, O_CREAT | O_RDWR, 0644);
            if (fd < 0 || write(fd, data, (size_t)(i % 6000)) < 0) {
                printf("power: %s: %s\n", a, strerror(errno));
            }
            close(fd);
            rest();
            rename(a, b);
            rest();
            if (i % 3 == 0) {
                unlink(b);
            }
        }
    }
    nanosleep(&half, NULL);
    printf("power: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
