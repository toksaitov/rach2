/*
 * con.c: the console without the big lock: the answers of its calls, a load
 * whose lines and records must each come out whole (lines.py reads the serial
 * port's file for that), and the races, each forced by a hold that conhold.py
 * puts into the kernel.
 *
 * The argument names the parts, in order: f the answers, s:SECONDS the load,
 * t:SECONDS the same with no rest between the records, i lines typed at the
 * port, and a letter for each race: r a record beside a line of the console, a
 * the answers to two queries, l a stop of output beside its restart, k two
 * changes of the LEDs, y a record read back beside another's delivery, e a
 * record of another processor at the power off, n a record beside netconsole's
 * timer, h the report of a hard lockup while every other processor waits, for
 * which the guest has two, p a panic beside a record half written; w waits 3.5
 * s for netconsole. A race says "right" or "WRONG", but for r and e, which
 * lines.py judges, h, whose time typist.py prints, and p, which is read. A
 * capital letter runs it without its protection.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int wrong, without;
static volatile int *shared;
static const char fill[] = "abcdefghijklmnopqrstuvwxyz0123456789";

static void nap(int ms)
{
    if (ms == 0) {
        return;
    }
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};

    nanosleep(&t, NULL);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void row(const char *name, int ok, const char *how, long a, long b)
{
    char line[200];
    int n = snprintf(line, sizeof(line), "%-28s %s: ", name, ok ? "right" : "WRONG");

    n += snprintf(line + n, sizeof(line) - n, how, a, b);
    line[n++] = '\n';
    if (write(1, line, n) != n) {
        wrong++;
    }
    wrong += !ok;
}

static void is(const char *what, long got, long want)
{
    printf("  %-44s %ld%s\n", what, got, got == want ? "" : "   <-- expected another");
    if (got != want) {
        printf("     expected %ld\n", want);
        wrong++;
    }
}

static long err(long rc)
{
    return rc < 0 ? -errno : 0;
}

static void pin(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

/* Ask the kernel to hold the next thread that reaches the place `where`. */
static void hold(int where)
{
    struct winsize ws = {0, 0, 0xBEEF, (unsigned short)(where + (without ? 256 : 0))};
    static int fd = -1;

    if (fd < 0) {
        fd = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
    }
    ioctl(fd, TIOCSWINSZ, &ws);
}

static int kid(void (*fn)(int), int arg)
{
    int pid = fork();

    if (pid == 0) {
        fn(arg);
        _exit(0);
    }
    return pid;
}

static void raw(int fd, struct termios *old)
{
    struct termios t;

    tcgetattr(fd, old);
    t = *old;
    t.c_lflag &= ~(ICANON | ECHO | ISIG);
    t.c_iflag &= ~(IXON | ICRNL);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &t);
}

/* ---- f: the answers ---- */

static void answers(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY), k, n, v, kb;
    struct termios t, old;
    struct winsize ws;
    struct pollfd p;
    char buf[300], c;
    long stopped[6];

    is("open of /dev/console", fd < 0, 0);
    is("TCGETS", tcgetattr(fd, &t), 0);
    is("TCSETSW", tcsetattr(fd, TCSADRAIN, &t), 0);
    is("TIOCGWINSZ", ioctl(fd, TIOCGWINSZ, &ws), 0);
    is("its columns are more than 0", ws.ws_col > 0, 1);
    is("FIONREAD", ioctl(fd, FIONREAD, &n), 0);
    is("and nothing waits", n, 0);
    is("KDGKBMODE", ioctl(fd, KDGKBMODE, &v), 0);
    is("which is K_UNICODE", v, 3);
    is("KDGETLED", ioctl(fd, KDGETLED, &c), 0);
    c = 14;
    is("TIOCLINUX, a blank", ioctl(fd, TIOCLINUX, &c), 0);
    is("KIOCSOUND 0", ioctl(fd, KIOCSOUND, 0), 0);
    is("FIONBIO with a bad address", err(ioctl(fd, FIONBIO, 1)), -EFAULT);
    is("an unknown request", err(ioctl(fd, 0x4BFF, 0)), -ENOTTY);
    is("lseek", err(lseek(fd, 0, SEEK_SET)), -ESPIPE);
    p.fd = fd;
    p.events = POLLIN | POLLOUT;
    is("poll", poll(&p, 1, 0), 1);
    is("which says POLLOUT", p.revents, POLLOUT);
    p.events = POLLOUT;
    n = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, n | O_NONBLOCK);
    stopped[0] = tcflow(fd, TCOOFF);
    stopped[1] = ioctl(fd, KDGKBLED, &c);
    stopped[2] = c & 1;
    stopped[3] = poll(&p, 1, 0);
    stopped[4] = err(write(fd, "x", 1));
    stopped[5] = tcflow(fd, TCOON);
    fcntl(fd, F_SETFL, n);
    is("TCXONC, a stop", stopped[0], 0);
    is("KDGKBLED", stopped[1], 0);
    is("which has Scroll Lock", stopped[2], 1);
    is("poll of a stopped console", stopped[3], 0);
    is("a write to it with O_NONBLOCK", stopped[4], -EAGAIN);
    is("TCXONC, the restart", stopped[5], 0);
    ioctl(fd, KDGKBLED, &c);
    is("and Scroll Lock is off", c & 1, 0);
    raw(fd, &old);
    is("a query for the cursor", write(fd, "\033[6n", 4), 4);
    n = read(fd, buf, sizeof(buf));
    is("whose answer begins with ESC [", n > 5 && !memcmp(buf, "\033[", 2) && buf[n - 1] == 'R', 1);
    is("another read finds nothing", read(fd, buf, sizeof(buf)), 0);
    tcsetattr(fd, TCSANOW, &old);
    k = open("/dev/kmsg", O_RDWR | O_NONBLOCK);
    lseek(k, 0, SEEK_END);
    is("a record", write(k, "<6>con: a record", 16), 16);
    n = read(k, buf, sizeof(buf) - 1);
    buf[n < 0 ? 0 : n] = 0;
    is("which is read back", n > 0 && strstr(buf, "con: a record") != NULL, 1);
    kb = open("/dev/input/event0", O_RDWR);
    is("open of the keyboard", kb < 0, 0);
    is("vhangup, by a process with no terminal", vhangup(), 0);
    close(k);
    close(kb);
    close(fd);
    row("answers", wrong == 0, "%ld differ", wrong, 0);
}

/* ---- s: the load ---- */

static double until;
static int gap, ids;

/* Lines to the console, one write each. */
static void lines(int id)
{
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY), i, n;
    char buf[160];

    for (i = 0; now() < until; i++) {
        n = sprintf(buf, "W%02d %06d %s%s W%02dEND\n", id, i, fill, fill, id);
        if (write(fd, buf, n) != n) {
            __sync_fetch_and_add(&shared[1], 1);
        }
        nap(1);
    }
    n = sprintf(buf, "W%02d total %d\n", id, i);
    if (write(fd, buf, n) != n) {
        shared[1]++;
    }
}

/* Records, one write each, each read back at once from the log. */
static void records(int id)
{
    int fd = open("/dev/kmsg", O_RDWR | O_NONBLOCK), i, n, found;
    char buf[1200], key[32];

    lseek(fd, 0, SEEK_END);
    for (i = 0; now() < until; i++) {
        n = sprintf(buf, "<4>K%02d %06d %s%s K%02dEND", id, i, fill, fill, id);
        if (write(fd, buf, n) != n) {
            __sync_fetch_and_add(&shared[1], 1);
        }
        sprintf(key, "K%02d %06d ", id, i);
        for (found = 0; !found && ((n = read(fd, buf, sizeof(buf) - 1)) > 0 || errno == EPIPE);) {
            buf[n < 0 ? 0 : n] = 0;
            found = strstr(buf, key) != NULL;
        }
        if (!found) {
            __sync_fetch_and_add(&shared[2], 1);
        }
        nap(gap);
    }
    fd = open("/dev/console", O_WRONLY | O_NOCTTY);
    n = sprintf(buf, "K%02d total %d\n", id, i);
    if (write(fd, buf, n) != n) {
        shared[1]++;
    }
}

/* The settings, the flow, the LEDs and the state of the console. */
static void requests(int id)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY), n, i;
    struct termios t;
    struct pollfd p = {fd, POLLOUT, 0};
    char c;

    (void)id;
    for (i = 0; now() < until; i++) {
        tcgetattr(fd, &t);
        t.c_cc[VTIME] = (cc_t)(i & 1);
        tcsetattr(fd, i & 2 ? TCSADRAIN : TCSANOW, &t);
        tcflow(fd, TCOOFF);
        tcflow(fd, TCOON);
        ioctl(fd, FIONREAD, &n);
        ioctl(fd, KDSKBLED, i & 7);
        ioctl(fd, KDSETLED, i & 8 ? 0xff : i & 7);
        ioctl(fd, KDGKBLED, &c);
        ioctl(fd, TIOCLINUX, &(char){14});
        poll(&p, 1, 0);
        close(open("/dev/console", O_RDWR | O_NOCTTY));
        __sync_fetch_and_add(&shared[0], 1);
        sched_yield();
    }
    tcflow(fd, TCOON);
}

/* Queries, whose answers one reader takes. */
static void queries(int id)
{
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

    while (now() < until) {
        if (write(fd, id ? "\033[6n" : "\033[c", id ? 4 : 3) > 0) {
            __sync_fetch_and_add(&shared[3], 1);
        }
        nap(1);
    }
}

/* Whether the bytes at `b` are whole answers, ESC [ ? 6 c or ESC [ ROW ; COL R,
 * with typed bytes only between them, kept in `keys`; their number, or -1. */
static char keys[1 << 16];
static int nkeys;

static int answers_in(const char *b, int n)
{
    int i = 0, count = 0, lead;

    for (nkeys = 0; i < n; count++) {
        while (i < n && b[i] != '\033' && nkeys < (int)sizeof(keys)) {
            keys[nkeys++] = b[i++];
        }
        if (i == n) {
            break;
        }
        if (b[i + 1] != '[') {
            return -1;
        }
        i += 2;
        lead = b[i] == '?';
        i += lead;
        while (isdigit((unsigned char)b[i]) || b[i] == ';') {
            i++;
        }
        if (b[i++] != (lead ? 'c' : 'R')) {
            return -1;
        }
    }
    return i == n ? count : -1;
}

/* How many of the typed digits do not follow the one before. */
static int digits_wrong(void)
{
    int i, bad = 0;

    for (i = 1; i < nkeys; i++) {
        bad += keys[i] != '0' + (keys[i - 1] - '0' + 1) % 10;
    }
    return bad;
}

static void ask(const char *what)
{
    if (write(1, what, strlen(what)) < 0) {
        wrong++;
    }
}

static char got[1 << 20];

static void load(int seconds)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY), pids[12], np = 0, n = 0, r, i, whole;
    struct termios old;

    raw(fd, &old);
    memset((void *)shared, 0, 64);
    ids += 10;
    until = now() + seconds;
    for (i = 0; i < 3; i++) {
        pids[np++] = kid(lines, i + ids);
        pids[np++] = kid(records, i + ids);
    }
    pids[np++] = kid(requests, 0);
    ask("TYPE DIGITS\n");
    pids[np++] = kid(queries, 0);
    pids[np++] = kid(queries, 1);
    while (now() < until + 0.3) {
        r = read(fd, got + n, sizeof(got) - n);
        n += r > 0 ? r : 0;
        nap(1);
    }
    for (i = 0; i < np; i++) {
        waitpid(pids[i], NULL, 0);
    }
    ask("STOP DIGITS\n");
    nap(100);
    while ((r = read(fd, got + n, sizeof(got) - n)) > 0) {
        n += r;
    }
    tcsetattr(fd, TCSANOW, &old);
    close(fd);
    whole = answers_in(got, n);
    row("load, the writes", shared[1] == 0, "%ld short, %ld turns of the requests", shared[1],
        shared[0]);
    row("load, the records", shared[2] == 0, "%ld not read back", shared[2], 0);
    row("load, the answers", whole == shared[3], "%ld whole of %ld", whole, shared[3]);
    row("load, the typed bytes", digits_wrong() == 0, "%ld typed, %ld out of order", nkeys,
        digits_wrong());
}

/* ---- i: lines typed at the port ---- */

static void typed(void)
{
    int fd, n, i, bad = 0;
    char buf[300], want[64];

    if (fork() == 0) {
        setsid();
        fd = open("/dev/console", O_RDWR);
        ioctl(fd, TIOCSCTTY, 0);
        ask("TYPE NOW\n");
        for (i = 0; i < 200; i++) {
            n = read(fd, buf, sizeof(buf));
            sprintf(want, "typed line %d of the port\n", i);
            if (n != (int)strlen(want) || memcmp(buf, want, n)) {
                bad++;
            }
        }
        _exit(bad > 200 ? 200 : bad);
    }
    wait(&n);
    row("lines typed at the port", n == 0, "status %ld", n, 0);
}

/* ---- the races ---- */

static int place = 1;

static void one_record(int ms)
{
    int fd = open("/dev/kmsg", O_WRONLY), n;
    char buf[160];

    nap(ms);
    if (ms == 0) {
        hold(place);
    }
    ms = ms ? 91 : place == 6 ? 93 : 90;
    n = sprintf(buf, "<4>K%02d %06d %s%s K%02dEND", ms, 0, fill, fill, ms);
    if (write(fd, buf, n) != n) {
        perror("record");
    }
}

/* A record held in its middle, and beside it a line and a second record. */
static void race_record(void)
{
    char buf[160];
    int a = kid(one_record, 0), b = kid(one_record, 25), n;

    nap(15);
    n = sprintf(buf, "W92 %06d %s%s W92END\n", 0, fill, fill);
    n = write(1, buf, n) != n;
    waitpid(a, NULL, 0);
    waitpid(b, NULL, 0);
    row("a record beside a line", n == 0, "lines.py judges it", 0, 0);
}

/* An answer held after its first byte, and beside it a byte typed at the port,
 * whose interrupt the first processor takes: it goes to the input at once,
 * since a session owns the console. */
static void race_answers(void)
{
    int fd, n = 0, r;
    struct termios old;
    cpu_set_t set;

    if (fork() == 0) {
        setsid();
        fd = open("/dev/console", O_RDWR);
        ioctl(fd, TIOCSCTTY, 0);
        CPU_ZERO(&set);
        CPU_SET(1, &set);
        sched_setaffinity(0, sizeof(set), &set);
        raw(fd, &old);
        hold(2);
        ask("TYPE ONE\n");
        r = write(fd, "\033[6n", 4);
        nap(150);
        while ((r = read(fd, got + n, sizeof(got) - n)) > 0) {
            n += r;
        }
        tcsetattr(fd, TCSANOW, &old);
        r = answers_in(got, n);
        printf("  %d bytes, %d of them typed\n", n, nkeys);
        _exit(r != 1 || nkeys != 1);
    }
    wait(&r);
    row("an answer beside a typed byte", r == 0, "status %ld", r, 0);
}

static void flow_kid(int stop)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY);

    if (stop) {
        hold(3);
    }
    tcflow(fd, stop ? TCOOFF : TCOON);
}

static void race_flow(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY), a;
    char c = 0;

    a = kid(flow_kid, 1);
    nap(20);
    flow_kid(0);
    waitpid(a, NULL, 0);
    ioctl(fd, KDGKBLED, &c);
    close(fd);
    row("a stop beside its restart", (c & 1) == 0, "the Scroll Lock flag is %ld", c & 1, 0);
}

static void led_kid(int flags)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY);

    if (flags == 2) {
        hold(4);
    }
    ioctl(fd, KDSKBLED, flags);
}

static void race_leds(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY), a, i;
    unsigned char leds[2] = {0, 0};
    char name[32];

    ioctl(fd, KDSETLED, 0xff);
    ioctl(fd, KDSKBLED, 0);
    a = kid(led_kid, 2);
    nap(20);
    led_kid(4);
    waitpid(a, NULL, 0);
    close(fd);
    for (i = 0; i < 8; i++) {
        unsigned char can[2] = {0, 0};

        sprintf(name, "/dev/input/event%d", i);
        fd = open(name, O_RDONLY);
        if (fd >= 0 && ioctl(fd, EVIOCGBIT(EV_LED, sizeof(can)), can) > 0 && (can[0] & 7)) {
            ioctl(fd, EVIOCGLED(sizeof(leds)), leds);
            close(fd);
            break;
        }
        close(fd);
    }
    row("two changes of the LEDs", leds[0] == 2,
        "the keyboard shows %ld, Caps Lock is 2 (event%ld)", leds[0], i);
}

static void crash(int at)
{
    *(volatile int *)(long)at = 1;
}

static void race_read_back(void)
{
    int fd = open("/dev/kmsg", O_RDWR | O_NONBLOCK), a, n, found = 0;
    char buf[1200];

    place = 6;
    a = kid(one_record, 0);
    place = 1;
    nap(20);
    lseek(fd, 0, SEEK_END);
    waitpid(kid(crash, 0), NULL, 0); /* the kernel logs the fault */
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        found |= strstr(buf, "fault: killing pid") != NULL;
    }
    waitpid(a, NULL, 0);
    row("a record read back", found, "found %ld", found, 0);
}

/* A panic beside a record half written. */
static void race_panic(void)
{
    kid(one_record, 0);
    nap(20);
    hold(8);
}

/* netconsole's timer held in a send, and beside it a record, which the host
 * looks for half a second later. */
static void race_net(void)
{
    char buf[160];
    int fd = open("/dev/kmsg", O_WRONLY), n;

    nap(4500);
    pin(1);
    hold(9);
    pin(2); /* the timer runs where it was started */
    nap(30);
    n = sprintf(buf, "<4>K94 %06d %s%s K94END", 0, fill, fill);
    n = write(fd, buf, n);
    nap(500);
    ask("NET NOW\n");
    nap(100);
}

static void waits(int cpu)
{
    pin(cpu);
    nap(cpu == 0 ? 0 : 100);
    hold(cpu == 0 ? 10 : 11);
}

/* A holder of the big lock with interrupts off, for whom every other processor
 * waits: the report of its hard lockup comes out before it ends. */
static void race_lockup(void)
{
    int i, pids[2], fd = open("/proc/sys/kernel/watchdog_thresh", O_WRONLY);

    if (write(fd, "1", 1) != 1) {
        perror("watchdog_thresh");
    }
    close(fd);
    hold(0); /* opens the terminal, which may wait for the big lock too */
    nap(1500);
    for (i = 0; i < 2; i++) {
        pids[i] = kid(waits, i);
    }
    for (i = 0; i < 2; i++) {
        waitpid(pids[i], NULL, 0);
    }
    ask("LOCKUP ENDED\n");
}

int main(int argc, char **argv)
{
    const char *p = argc > 1 ? argv[1] : "f";
    char line[64];

    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (; *p; p++) {
        without = isupper((unsigned char)*p) != 0;
        switch (tolower((unsigned char)*p)) {
        case 'f':
            answers();
            break;
        case 's':
        case 't':
            gap = *p == 's' ? 2 : 0;
            load(p[1] == ':' ? atoi(p + 2) : 3);
            while (p[1] == ':' || isdigit((unsigned char)p[1])) {
                p++;
            }
            break;
        case 'i':
            typed();
            break;
        case 'r':
            race_record();
            break;
        case 'a':
            race_answers();
            break;
        case 'l':
            race_flow();
            break;
        case 'k':
            race_leds();
            break;
        case 'y':
            race_read_back();
            break;
        case 'w':
            nap(3500);
            break;
        case 'p':
            race_panic();
            break;
        case 'n':
            race_net();
            break;
        case 'h':
            race_lockup();
            break;
        case 'e':
            hold(5);
            break;
        default:
            printf("no part %c\n", *p);
            break;
        }
        if (tolower((unsigned char)*p) != 'e') {
            without = 0;
            hold(0);
        }
    }
    snprintf(line, sizeof(line), wrong ? "CON %d WRONG\n" : "CON OK\n", wrong);
    return write(1, line, strlen(line)) < 0 || wrong != 0;
}
