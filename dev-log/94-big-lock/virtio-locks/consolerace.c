/*
 * consolerace.c: a guest's init that forces the races of the virtio console:
 * a port that comes and goes under its readers and writers, two opens and a
 * close at once, the end of a file beside its last bytes, a device unbound
 * under its vports and its hvc terminal, the console's input unbound beside a
 * flush, and at the end a power-off beside an unbinding. host.py is the host's
 * end of each port and console.sh starts both.
 */
#define _GNU_SOURCE
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <termios.h>
static int stop_beside(int how);
#define reboot(how) stop_beside(how)
#include "crew.h"
#undef reboot

#define ECHO_PORT "/dev/vport0p1"
#define END_PORT  "/dev/vport0p2"
#define SWAPPED   "/dev/vport0p3"
#define GOING     "/dev/vport1p1"
#define HVC       "/dev/hvc0"
#define DRIVER    "/sys/bus/pci/drivers/virtio-pci/"
#define GOING_AT  "0000:00:13.0"
#define INPUT_AT  "0000:00:14.0"

static long now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* The console is hung up when its input's device goes, so its descriptors are
 * opened anew. */
static void console_again(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY);
    if (fd < 0) return;
    dup2(fd, 1); dup2(fd, 2);
    if (fd > 2) close(fd);
}
/* Whether a family goes on: for `rounds` times 20 ms, and past them until its
 * event, counted in `at[12]`, has come often enough for a loaded machine. */
static int going(long end)
{
    long now = now_ms();
    return now < end || (sh->at[12] < rounds / 5 + 2 && now < end + 12000);
}
static int opened(const char *name) { return open(name, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOCTTY); }
static int ready(int fd, short what, int ms)
{
    struct pollfd p = {fd, what, 0};
    return poll(&p, 1, ms) > 0 ? p.revents : 0;
}
/* The errors of a port or a device that comes and goes. */
static int gone(int e) { return e == ENOENT || e == ENXIO || e == ENODEV || e == EBUSY || e == EAGAIN || e == EBADF || e == EIO; }

/* ---- a port that the host takes out and puts back: a descriptor's bytes
 * follow each other, and a write reaches no port that has gone */

static volatile int shared_fd = -1;
static void swaps_thread(int me)
{
    static unsigned char out[5000];
    unsigned char b[3000];
    long end = now_ms() + rounds * 20, took = 0, opens = 0;
    int fd, n, i, last;
    while (going(end)) {
        if (me > 1) {
            fd = shared_fd;
            if (fd < 0) { spin(200); continue; }
            n = write(fd, out, sizeof(out));
            if (n < 0 && !gone(errno)) bad("a write of a port", n, 0);
            if (n > 0) took++;
            ready(fd, POLLOUT, 1);
            continue;
        }
        fd = opened(SWAPPED);
        if (fd < 0) { if (!gone(errno)) bad("an open of a port", fd, 0); spin(500); continue; }
        opens++;
        __sync_fetch_and_add(&sh->at[12], 1);
        shared_fd = fd;
        for (last = -1; going(end);) {
            ready(fd, POLLIN, 5);
            n = read(fd, b, 1 + took * 97 % sizeof(b));
            if (n < 0 && errno == ENODEV) break;
            if (n < 0 && !gone(errno)) bad("a read of a port", n, 0);
            for (i = 0; i < n; i++) {
                if (last >= 0 && b[i] != (last + 1) % 251) { bad("a byte of a port", b[i], last); i = n; break; }
                last = b[i];
            }
            if (n > 0) took++;
            if (n <= 0) usleep(100);
        }
        shared_fd = -1;
        close(fd);
    }
    __sync_fetch_and_add(&sh->at[me > 1], took);
    __sync_fetch_and_add(&sh->at[2], opens);
}
static void swaps(void)
{
    crew(swaps_thread);
    printf("consolerace: swaps: %ld opens, %ld reads, %ld writes\n", sh->at[2], sh->at[0], sh->at[1]);
    if (!sh->at[0] || !sh->at[1] || sh->at[2] < 3) bad("nothing was swapped", sh->at[0], sh->at[2]);
}

/* ---- opens and closes of one port: one descriptor at a time, and the host
 * hears of each and answers it */

static void opens_thread(int me)
{
    char b[4096];
    int i, fd, got, n;
    pin(me);
    for (i = 0; i < rounds; i++) {
        uint64_t token = 0x6f70656e00000000ull | (unsigned)(me << 24 | i);
        long end;
        while ((fd = opened(ECHO_PORT)) < 0) { if (errno != EBUSY) { bad("an open", i, 0); return; } spin(300 + me * 70); }
        if (__sync_add_and_fetch(&sh->at[0], 1) != 1) bad("two opens of one port", sh->at[0], i);
        if (i % 3 == 1) usleep(6000); /* past a close that is told late */
        if (!(ready(fd, POLLOUT, 2000) & POLLOUT) || write(fd, &token, 8) != 8) bad("a write", i, 0);
        if (i % 4 != 3) {
            if (i % 3 == 0) usleep(6000);
            for (got = 0, end = now_ms() + 1500; now_ms() < end;) {
                ready(fd, POLLIN, 100);
                n = read(fd, b + got, sizeof(b) - got);
                if (n > 0) got += n;
                if (n > 0 && memmem(b, got, &token, 8)) break;
                if (got == sizeof(b)) got = 0;
            }
            if (now_ms() >= end) bad("no answer to an open", me, i);
            else __sync_fetch_and_add(&sh->at[1], 1);
        }
        __sync_fetch_and_sub(&sh->at[0], 1);
        close(fd);
        if (sh->bad > 8) return;
    }
}
static void opens(void)
{
    crew(opens_thread);
    printf("consolerace: opens: %ld answers\n", sh->at[1]);
}

/* ---- the host writes and closes: the end of the file comes after the bytes */

static void ends(void)
{
    unsigned char b[4096];
    int fd = opened(END_PORT), i, n, total, late = 0;
    if (fd < 0) { bad("the end's port", 0, 0); return; }
    for (i = 0; i < rounds && sh->bad < 6; i++) {
        long end = now_ms() + 3000;
        while (!(ready(fd, POLLOUT, 100) & POLLOUT) && now_ms() < end) usleep(200); /* POLLHUP ends the poll */
        if (write(fd, "g", 1) != 1) { bad("the host's end", i, 0); break; }
        for (total = 0; (n = read(fd, b, sizeof(b))) != 0;) {
            if (n > 0) total += n;
            else if (errno != EAGAIN) { bad("a read", i, 0); break; }
            else if (!ready(fd, POLLIN, 300)) break; /* the host was back before the look */
        }
        usleep(8000);
        while ((n = read(fd, b, sizeof(b))) > 0) { bad("bytes after the end", total, n); late += n; }
        if (total + late > 0) sh->at[0]++;
        late = 0;
    }
    close(fd);
    printf("consolerace: ends: %ld files\n", sh->at[0]);
    if (sh->at[0] < i) bad("a file without a byte", sh->at[0], i);
}

/* ---- a device unbound and bound under its vport and its hvc terminal */

static int driver(const char *what, const char *at)
{
    char path[80];
    snprintf(path, sizeof(path), DRIVER "%s", what);
    return put(path, at) < 0 ? errno : 0;
}
static void unbinds_thread(int me)
{
    static unsigned char out[5000];
    char b[600];
    long end = now_ms() + rounds * 20, done = 0;
    int fd, n;
    pin(me);
    while (going(end)) {
        if (me == 0) {
            long t = now_us();
            if ((n = driver("unbind", GOING_AT)) != 0) bad("an unbind", n, done);
            t = now_us() - t;
            sh->at[8] += t;
            if (t > sh->at[9]) sh->at[9] = t;
            if (access(GOING, F_OK) == 0 || access(HVC, F_OK) == 0) bad("a node left", 0, done);
            t = now_us();
            if ((n = driver("bind", GOING_AT)) != 0) bad("a bind", n, done);
            t = now_us() - t;
            sh->at[10] += t;
            if (t > sh->at[11]) sh->at[11] = t;
            usleep(1000 + done % 5 * 1500);
            done++;
            sh->at[12]++;
        } else if (me == 1) {
            fd = opened(GOING);
            if (fd < 0) { if (!gone(errno)) bad("an open", fd, done); spin(300); continue; }
            shared_fd = fd;
            n = write(fd, out, sizeof(out));
            if (n < 0 && !gone(errno)) bad("a write", n, done);
            if (n > 0) done++;
            n = read(fd, b, sizeof(b));
            if (done % 3) ready(fd, POLLIN, 3);
            shared_fd = -1;
            close(fd);
            usleep(100);
        } else if (me == 2) {
            fd = shared_fd;
            if (fd < 0) { spin(100); continue; }
            n = write(fd, out, sizeof(out));
            if (n < 0 && !gone(errno)) bad("a write", n, done);
            if (n > 0) done++;
            usleep(100);
        } else {
            fd = opened(HVC);
            if (fd < 0) { if (!gone(errno)) bad("an open of hvc0", fd, done); spin(300); continue; }
            n = write(fd, "a line of the terminal\n", 23);
            if (n > 0) done++;
            n = read(fd, b, sizeof(b));
            if (done % 7 == 0) tcflush(fd, TCIOFLUSH);
            close(fd);
            usleep(100);
        }
    }
    sh->at[me] = done;
}
static void unbinds(void)
{
    crew(unbinds_thread);
    printf("consolerace: unbinds: %ld, %ld and %ld writes, %ld lines\n", sh->at[0], sh->at[1], sh->at[2], sh->at[3]);
    if (sh->at[0]) printf("consolerace: unbinds: an unbind %ld us, at most %ld; a bind %ld, at most %ld\n", sh->at[8] / sh->at[0], sh->at[9], sh->at[10] / sh->at[0], sh->at[11]);
    if (!sh->at[0] || !sh->at[1] || !sh->at[3]) bad("nothing was unbound", sh->at[0], sh->at[1]);
}

/* ---- the console's input, a port that the host writes to all the time,
 * unbound and bound beside a flush: once it has gone nothing of it is read */

static int raw_console(void)
{
    struct termios t;
    int fd = opened("/dev/console");
    if (fd >= 0 && tcgetattr(fd, &t) == 0) { cfmakeraw(&t); t.c_oflag |= OPOST | ONLCR; tcsetattr(fd, TCSANOW, &t); }
    return fd;
}
static void inputs_thread(int me)
{
    char b[600];
    long end = now_ms() + rounds * 20, done = 0;
    int fd = -1, n, state;
    pin(me);
    while (going(end)) {
        if (me == 0) {
            /* A tenth of a second at most for a byte, which a flush may take. */
            long was = sh->at[8];
            for (n = 0; n < 200 && sh->at[8] == was; n++) usleep(500);
            usleep(done % 5 * 1000);
            sh->at[4] = 1; /* no reader while the port goes */
            usleep(500);
            was = now_ms();
            if ((n = driver("unbind", INPUT_AT)) != 0) bad("an unbind", n, done);
            was = now_ms() - was;
            if (was > sh->at[9]) sh->at[9] = was;
            sh->at[10] += was;
            usleep(45000); /* past a flush that began before */
            sh->at[4] = 2; /* and none finds a byte now */
            usleep(3000);
            sh->at[4] = 0;
            if ((n = driver("bind", INPUT_AT)) != 0) bad("a bind", n, done);
            done++;
            sh->at[12]++;
            continue;
        }
        if (fd < 0 && (fd = raw_console()) < 0) { usleep(200); continue; }
        if (me == 2) {
            if (tcflush(fd, TCIFLUSH) != 0) { close(fd); fd = -1; } else done++;
            continue;
        }
        state = sh->at[4];
        if (me == 3 || state == 1) { usleep(100); continue; }
        n = read(fd, b, sizeof(b));
        if (n > 0) { done++; sh->at[8]++; }
        if (n > 0 && state == 2) { console_again(); bad("bytes of a port that has gone", n, done); }
        if (n == 0 || (n < 0 && errno != EAGAIN)) { close(fd); fd = -1; }
    }
    if (fd >= 0) close(fd);
    sh->at[me] = done;
}
static void inputs(void)
{
    crew(inputs_thread);
    usleep(50000);
    console_again();
    printf("consolerace: inputs: %ld unbinds, %ld ms each, the longest %ld, %ld reads, %ld flushes\n", sh->at[0], sh->at[10] / (sh->at[0] + !sh->at[0]), sh->at[9], sh->at[1], sh->at[2]);
    if (!sh->at[0] || !sh->at[1] || !sh->at[2]) bad("no input came", sh->at[0], sh->at[1]);
}

/* ---- the power-off beside an unbinding */

static void *stop_thread(void *arg)
{
    (void)arg;
    pin(1);
    for (;;) { driver("unbind", GOING_AT); driver("bind", GOING_AT); }
    return NULL;
}
static int stop_beside(int how)
{
    pthread_t t;
    pin(0);
    pthread_create(&t, NULL, stop_thread, NULL);
    usleep(30000 + now_ms() % 5 * 1300);
    return syscall(SYS_reboot, 0xfee1dead, 672274793, how, NULL);
}

static const struct row rows[] = {{"swaps", swaps}, {"opens", opens}, {"ends", ends}, {"unbinds", unbinds}, {"inputs", inputs}};
int main(void)
{
    signal(SIGHUP, SIG_IGN);
    return crew_main("consolerace", rows, sizeof(rows) / sizeof(rows[0]));
}
