/* camload.c: the mouse-hub step's load, the same program on Rach2 and on
 * Linux: the UVC camera streamed at a constant 30 frames a second, every USB
 * input device held open and read, and a file written again and again.
 *
 *   camload SECONDS DIR MIB
 *
 * The camera streams /dev/video0 as camfix.h holds it, through four mapped
 * buffers. Each USB event device, /dev/input/eventN whose bus is USB, is
 * opened and read as it comes, since Linux polls a mouse's endpoint only
 * while a program has it open and Rach2 polls it always. The writer writes
 * DIR/camload.PID, MIB MiB through the page cache, syncs it, removes it and
 * starts again. Every 10 s a line gives the frames, those the sequence
 * skipped and those flagged in error, the longest gap between two frames, the
 * MiB written and the USB input devices open; each device that comes or
 * goes has a line of its own. Times are the monotonic clock's, the uptime the
 * kernel's log is stamped with. Exits 0 after SECONDS, 1 when the camera
 * never streamed; SIGTERM ends it early, its file removed. Built static:
 *
 *   RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -Os -static \
 *       -Idev-log/92-apps/mouse-hub dev-log/92-apps/mouse-hub/camload.c -o camload
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "camfix.h"

#define EVENT_NODES 32
#define CAM_BUFS    4u
#define INTERVAL_S  10

/* The rest of V4L2 and evdev that the readers use, as Linux lays them out;
 * `long` gives Linux's timeval on both ABIs. */
struct cam_reqbufs {
    uint32_t count, type, memory, capabilities;
    uint8_t flags, reserved[3];
};
struct cam_buffer {
    uint32_t index, type, bytesused, flags, field;
    struct {
        long sec, usec;
    } timestamp;
    struct {
        uint32_t type, flags;
        uint8_t frames, seconds, minutes, hours, userbits[4];
    } timecode;
    uint32_t sequence, memory;
    union {
        uint32_t offset;
        unsigned long userptr;
        void *planes;
        int32_t fd;
    } m;
    uint32_t length, reserved2, reserved;
};
#define CAM_REQBUFS    _IOWR('V', 8, struct cam_reqbufs)
#define CAM_QUERYBUF   _IOWR('V', 9, struct cam_buffer)
#define CAM_QBUF       _IOWR('V', 15, struct cam_buffer)
#define CAM_DQBUF      _IOWR('V', 17, struct cam_buffer)
#define CAM_STREAMON   _IOW('V', 18, int)
#define CAM_MMAP       1u
#define CAM_FLAG_ERROR 0x40u
#define EV_GETID       _IOR('E', 0x02, unsigned short[4])
#define EV_BUS_USB     0x03

/* The counts the workers keep and the parent prints. */
struct shared {
    volatile int streaming;               /* the camera's stream began */
    volatile unsigned long frames;        /* frames taken */
    volatile unsigned long skipped;       /* frames the sequence skipped */
    volatile unsigned long flagged;       /* frames flagged in error */
    volatile unsigned long failed;        /* calls that failed */
    volatile unsigned long gap_us;        /* longest gap since the last line */
    volatile unsigned long gap_all_us;    /* longest gap of the run */
    volatile unsigned long written_mib;   /* MiB the writer wrote */
    volatile unsigned long input_events;  /* events read from USB devices */
    volatile int inputs;                  /* USB event devices open */
};

static struct shared *sh;
static pid_t workers[3];
static char file[256];

/** Seconds of the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** Print one line, stamped with the uptime, and flush it. */
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;

    printf("camload: %.3f: ", now());
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/** Raise `*at` to `value` when `value` is larger, against the parent's
 * reset of it. */
static void raise_to(volatile unsigned long *at, unsigned long value)
{
    unsigned long seen = *at;

    while (value > seen && !__sync_bool_compare_and_swap(at, seen, value)) {
        seen = *at;
    }
}

/** The camera reader: hold the camera as camfix.h says, stream it and count
 * each frame. Waits up to 30 s for /dev/video0; a call that fails later is
 * counted and tried again 100 ms on. */
static void camera(void)
{
    struct cam_reqbufs rb;
    struct cam_buffer b;
    char what[192];
    uint32_t next = 0;
    unsigned i;
    int fd = -1, type = FIX_CAPTURE, first = 1, tries;
    double t, last = 0.0;

    for (tries = 0; fd < 0 && tries < 300; tries++) {
        fd = open("/dev/video0", O_RDWR);
        if (fd < 0) {
            usleep(100000);
        }
    }
    if (fd < 0) {
        say("camera: /dev/video0: %s", strerror(errno));
        _exit(1);
    }
    say("camera fixed: %s%s", camfix(fd, what, sizeof(what)) == 0 ? "" : "NOT HELD: ", what);
    memset(&rb, 0, sizeof(rb));
    rb.count = CAM_BUFS;
    rb.type = FIX_CAPTURE;
    rb.memory = CAM_MMAP;
    if (ioctl(fd, CAM_REQBUFS, &rb) != 0 || rb.count == 0) {
        say("camera: VIDIOC_REQBUFS: %s", strerror(errno));
        _exit(1);
    }
    for (i = 0; i < rb.count; i++) {
        memset(&b, 0, sizeof(b));
        b.index = i;
        b.type = FIX_CAPTURE;
        b.memory = CAM_MMAP;
        if (ioctl(fd, CAM_QUERYBUF, &b) != 0 ||
            mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)b.m.offset) ==
                MAP_FAILED ||
            ioctl(fd, CAM_QBUF, &b) != 0) {
            say("camera: buffer %u: %s", i, strerror(errno));
            _exit(1);
        }
    }
    if (ioctl(fd, CAM_STREAMON, &type) != 0) {
        say("camera: VIDIOC_STREAMON: %s", strerror(errno));
        _exit(1);
    }
    say("camera: streaming, %u buffers of %u bytes", rb.count, b.length);
    sh->streaming = 1;
    for (;;) {
        memset(&b, 0, sizeof(b));
        b.type = FIX_CAPTURE;
        b.memory = CAM_MMAP;
        if (ioctl(fd, CAM_DQBUF, &b) != 0) {
            __sync_fetch_and_add(&sh->failed, 1ul);
            usleep(100000);
            continue;
        }
        t = now();
        __sync_fetch_and_add(&sh->frames, 1ul);
        if (b.flags & CAM_FLAG_ERROR) {
            __sync_fetch_and_add(&sh->flagged, 1ul);
        }
        if (!first) {
            __sync_fetch_and_add(&sh->skipped, (unsigned long)(b.sequence - next));
            raise_to(&sh->gap_us, (unsigned long)((t - last) * 1e6));
            raise_to(&sh->gap_all_us, (unsigned long)((t - last) * 1e6));
        }
        next = b.sequence + 1u;
        last = t;
        first = 0;
        while (ioctl(fd, CAM_QBUF, &b) != 0) {
            __sync_fetch_and_add(&sh->failed, 1ul);
            usleep(100000);
        }
    }
}

/** The input reader: open each USB event device as it appears, read it, and
 * close it when it goes, a line for each. Looks for new devices every
 * second. */
static void inputs(void)
{
    struct pollfd pfd[EVENT_NODES];
    unsigned short id[EVENT_NODES][4];
    char buf[24 * 64], path[32];
    int fd[EVENT_NODES], n, k, m, idx[EVENT_NODES];

    for (n = 0; n < EVENT_NODES; n++) {
        fd[n] = -1;
    }
    for (;;) {
        for (n = 0; n < EVENT_NODES; n++) {
            unsigned short got[4];

            if (fd[n] >= 0) {
                continue;
            }
            snprintf(path, sizeof(path), "/dev/input/event%d", n);
            fd[n] = open(path, O_RDONLY | O_NONBLOCK);
            if (fd[n] < 0) {
                continue;
            }
            if (ioctl(fd[n], EV_GETID, got) != 0 || got[0] != EV_BUS_USB) {
                close(fd[n]);
                fd[n] = -1;
                continue;
            }
            memcpy(id[n], got, sizeof(got));
            __sync_fetch_and_add(&sh->inputs, 1);
            say("input: event%d usb %04x:%04x came", n, id[n][1], id[n][2]);
        }
        for (n = 0, m = 0; n < EVENT_NODES; n++) {
            if (fd[n] >= 0) {
                pfd[m].fd = fd[n];
                pfd[m].events = POLLIN;
                pfd[m].revents = 0;
                idx[m++] = n;
            }
        }
        if (poll(pfd, (nfds_t)m, 1000) <= 0) {
            continue;
        }
        for (k = 0; k < m; k++) {
            ssize_t got;

            n = idx[k];
            if (!pfd[k].revents) {
                continue;
            }
            got = read(fd[n], buf, sizeof(buf));
            if (got > 0) {
                __sync_fetch_and_add(&sh->input_events, (unsigned long)got / 24ul);
                continue;
            }
            if (got < 0 && errno == EAGAIN && !(pfd[k].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                continue;
            }
            say("input: event%d usb %04x:%04x went (%s)", n, id[n][1], id[n][2],
                got < 0 ? strerror(errno) : "end of file");
            close(fd[n]);
            fd[n] = -1;
            __sync_fetch_and_sub(&sh->inputs, 1);
        }
    }
}

/** The writer: write `mib` MiB to `file` through the page cache, sync it,
 * remove it, and again. */
static void writer(unsigned long mib)
{
    static char block[1u << 20];
    unsigned long i;
    int fd;

    memset(block, 0x5a, sizeof(block));
    for (;;) {
        fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            say("writer: %s: %s", file, strerror(errno));
            _exit(1);
        }
        for (i = 0; i < mib; i++) {
            if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) {
                say("writer: %s: %s", file, strerror(errno));
                close(fd);
                unlink(file);
                _exit(1);
            }
            __sync_fetch_and_add(&sh->written_mib, 1ul);
        }
        fsync(fd);
        close(fd);
        unlink(file);
    }
}

/** Start `body` in a child of its own and keep its pid at `slot`. */
static void start(int slot, void (*body)(void))
{
    pid_t pid = fork();

    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        body();
        _exit(0);
    }
    workers[slot] = pid;
}

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

static unsigned long write_mib;

static void write_body(void)
{
    writer(write_mib);
}

int main(int argc, char **argv)
{
    unsigned long frames = 0, skipped = 0, flagged = 0;
    double start_at, line_at;
    int seconds, i, rc;

    if (argc != 4 || (seconds = atoi(argv[1])) <= 0 || (write_mib = strtoul(argv[3], NULL, 10)) == 0) {
        fprintf(stderr, "usage: camload SECONDS DIR MIB\n");
        return 2;
    }
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        perror("camload: shared page");
        return 1;
    }
    memset((void *)sh, 0, sizeof(*sh));
    snprintf(file, sizeof(file), "%s/camload.%d", argv[2], (int)getpid());
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    say("start: %d s, %lu MiB files in %s", seconds, write_mib, argv[2]);
    start(0, camera);
    start(1, inputs);
    for (i = 0; i < 300 && !sh->streaming && !stop; i++) {
        usleep(100000);
    }
    start(2, write_body);
    start_at = line_at = now();
    while (!stop && now() - start_at < seconds) {
        usleep(200000);
        if (now() - line_at < INTERVAL_S) {
            continue;
        }
        line_at = now();
        say("frames %lu (+%lu) skipped %lu (+%lu) flagged %lu (+%lu) gap %.1f ms; written %lu "
            "MiB; inputs %d events %lu; failed calls %lu",
            sh->frames, sh->frames - frames, sh->skipped, sh->skipped - skipped, sh->flagged,
            sh->flagged - flagged, __sync_lock_test_and_set(&sh->gap_us, 0ul) / 1e3,
            sh->written_mib, sh->inputs, sh->input_events, sh->failed);
        frames = sh->frames;
        skipped = sh->skipped;
        flagged = sh->flagged;
    }
    for (i = 0; i < 3; i++) {
        if (workers[i] > 0) {
            kill(workers[i], SIGKILL);
            waitpid(workers[i], NULL, 0);
        }
    }
    unlink(file);
    rc = sh->streaming ? 0 : 1;
    say("end after %.1f s%s: frames %lu skipped %lu flagged %lu longest gap %.1f ms; written %lu "
        "MiB; failed calls %lu",
        now() - start_at, stop ? ", stopped" : "", sh->frames, sh->skipped, sh->flagged,
        sh->gap_all_us / 1e3, sh->written_mib, sh->failed);
    return rc;
}
