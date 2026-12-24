/*
 * pile: how many callbacks of the RCU wait at most while eight threads make
 * what a grace period frees as fast as they can: a file of a tmpfs without a
 * name, a file made and removed, and an open of a file that is there. For each
 * it gives the calls made, the refusals, the most callbacks that waited
 * (RcuPending) and the most pages the kernel's heap had.
 *
 * Run as init of a guest it mounts what it needs and powers off at the end.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define THREADS 8

static volatile int stop, kind;
static unsigned long calls, refused;
static int first;

/** Make one thing of the kind under test after another until told to stop. */
static void *make(void *arg)
{
    char name[32];
    unsigned long n = 0, bad = 0;
    int fd, err;

    sprintf(name, "f%d", (int)(size_t)arg);
    while (!stop) {
        if (kind == 0) {
            fd = open(".", O_TMPFILE | O_RDWR, 0600);
        } else if (kind == 1) {
            fd = open(name, O_CREAT | O_RDWR, 0600);
            err = errno;
            unlink(name);
            errno = err;
        } else {
            fd = open("there", O_RDONLY);
        }
        n++;
        if (fd < 0) {
            bad++;
            first = errno;
        } else {
            close(fd);
        }
    }
    __sync_fetch_and_add(&calls, n);
    __sync_fetch_and_add(&refused, bad);
    return NULL;
}

/** The number after `key` in /proc/meminfo, or 0. */
static unsigned long info(const char *text, const char *key)
{
    const char *at = strstr(text, key);

    return at ? strtoul(at + strlen(key), NULL, 10) : 0;
}

int main(void)
{
    static const char *const names[] = {"O_TMPFILE and close", "create, unlink, close",
                                        "open and close"};
    static char text[8192];
    pthread_t t[THREADS];
    unsigned long most, heap, v;
    int i, n, fd, started;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() != 1) {
        return 2;
    }
    mkdir("/proc", 0755);
    mount("none", "/proc", "proc", 0, NULL);
    mount("none", "/tmp", "tmpfs", 0, "");
    chdir("/tmp");
    close(open("there", O_CREAT | O_RDWR, 0644));
    for (kind = 0; kind < 3; kind++) {
        stop = 0;
        calls = refused = most = heap = 0;
        first = 0;
        for (i = 0; i < THREADS; i++) {
            if (pthread_create(&t[i], NULL, make, (void *)(size_t)i) != 0) {
                break;
            }
        }
        started = i;
        for (i = 0; i < 200; i++) {
            usleep(30000);
            fd = open("/proc/meminfo", O_RDONLY);
            n = fd >= 0 ? (int)read(fd, text, sizeof(text) - 1) : 0;
            text[n > 0 ? n : 0] = '\0';
            close(fd);
            v = info(text, "RcuPending:");
            most = v > most ? v : most;
            v = info(text, "HeapPages:");
            heap = v > heap ? v : heap;
        }
        stop = 1;
        for (i = 0; i < started; i++) {
            pthread_join(t[i], NULL);
        }
        printf("pile: %-22s %8lu calls, %6lu refused (%s), at most %7lu callbacks, %6lu pages, %d threads\n",
               names[kind], calls, refused, first ? strerror(first) : "none", most, heap, started);
    }
    printf("pile: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
