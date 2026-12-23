/* late.c: a preload for labwc that reads its X socket LATE_MS milliseconds
 * after it became readable, as a compositor does that was kept off the
 * processor meanwhile, and serves its other sockets first. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int (*fd_func)(int fd, uint32_t mask, void *data);
static int x_fd = -1;
static fd_func x_func;
static long wait_ms, since;

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

__attribute__((constructor)) static void setup(void)
{
    const char *ms = getenv("LATE_MS");

    wait_ms = ms ? atol(ms) : 0;
    unsetenv("LD_PRELOAD");
    unsetenv("LD_LIBRARY_PATH");
}

static int late(int fd, uint32_t mask, void *data)
{
    struct pollfd p = {fd, POLLIN, 0};

    if (!since && poll(&p, 1, 0) == 1) {
        since = now();
    }
    if (since && now() - since < wait_ms) {
        return 0;
    }
    since = 0;
    return x_func(fd, mask, data);
}

void *xcb_connect_to_fd(int fd, void *auth)
{
    void *(*real)(int, void *) = (void *(*)(int, void *))dlsym(RTLD_NEXT, "xcb_connect_to_fd");

    x_fd = fd;
    return real(fd, auth);
}

void *wl_event_loop_add_fd(void *loop, int fd, uint32_t mask, fd_func func, void *data)
{
    void *(*real)(void *, int, uint32_t, fd_func, void *) =
        (void *(*)(void *, int, uint32_t, fd_func, void *))dlsym(RTLD_NEXT, "wl_event_loop_add_fd");

    if (fd == x_fd && wait_ms > 0) {
        fprintf(stderr, "late: X socket %d read %ld ms late\n", fd, wait_ms);
        x_func = func;
        func = late;
    }
    return real(loop, fd, mask, func, data);
}
