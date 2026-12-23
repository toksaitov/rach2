/* late.c: a preload for labwc that makes sure of the two orders in which
 * wlroots 0.20.2 loses an X11 window. LATE_MS has labwc read its X socket so
 * many milliseconds after it became readable, as a compositor does that was
 * kept off the processor meanwhile, and serve its other sockets first.
 * QUEUE_MS has it wait so long after each read and then ask the X server for a
 * reply, so that libxcb takes what came meanwhile into its own queue. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

typedef int (*fd_func)(int fd, uint32_t mask, void *data);
typedef struct {
    unsigned int sequence;
} cookie;
static int x_fd = -1;
static void *x_conn;
static fd_func x_func;
static long late_ms, queue_ms, since;

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

__attribute__((constructor)) static void setup(void)
{
    const char *late = getenv("LATE_MS"), *queue = getenv("QUEUE_MS");

    late_ms = late ? atol(late) : 0;
    queue_ms = queue ? atol(queue) : 0;
    unsetenv("LD_PRELOAD");
    unsetenv("LD_LIBRARY_PATH");
}

/* Take the X server's reply to a request, and with it every event before it. */
static void take_reply(void)
{
    cookie (*ask)(void *) = (cookie(*)(void *))dlsym(RTLD_DEFAULT, "xcb_get_input_focus");
    void *(*reply)(void *, cookie, void **) =
        (void *(*)(void *, cookie, void **))dlsym(RTLD_DEFAULT, "xcb_get_input_focus_reply");

    free(reply(x_conn, ask(x_conn), NULL));
}

static int late(int fd, uint32_t mask, void *data)
{
    struct pollfd p = {fd, POLLIN, 0};
    int count;

    if (late_ms > 0) {
        if (!since && poll(&p, 1, 0) == 1) {
            since = now();
        }
        if (since && now() - since < late_ms) {
            return 0;
        }
        since = 0;
    }
    count = x_func(fd, mask, data);
    if (queue_ms > 0 && mask == 1) { /* readable, and neither closed nor the check */
        usleep(queue_ms * 1000);
        take_reply();
    }
    return count;
}

void *xcb_connect_to_fd(int fd, void *auth)
{
    void *(*real)(int, void *) = (void *(*)(int, void *))dlsym(RTLD_NEXT, "xcb_connect_to_fd");

    x_fd = fd;
    x_conn = real(fd, auth);
    return x_conn;
}

void *wl_event_loop_add_fd(void *loop, int fd, uint32_t mask, fd_func func, void *data)
{
    void *(*real)(void *, int, uint32_t, fd_func, void *) =
        (void *(*)(void *, int, uint32_t, fd_func, void *))dlsym(RTLD_NEXT, "wl_event_loop_add_fd");

    if (fd == x_fd && late_ms + queue_ms > 0) {
        fprintf(stderr, "late: X socket %d read %ld ms late, asked for a reply %ld ms after\n", fd, late_ms,
                queue_ms);
        x_func = func;
        func = late;
    }
    return real(loop, fd, mask, func, data);
}
