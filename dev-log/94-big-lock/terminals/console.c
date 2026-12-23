/*
 * console.c: the console's terminal, as process 1 of a guest of ours on whose
 * serial line and keyboard console.sh types. Each step prints a line that asks
 * for its input, "console: ask: NAME", and then what came of it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define KEYS 40 /* pressed during the step "mix", a to t twice */

static volatile int ints;
static int fd;
static char buf[4096];

static void on_int(int signo)
{
    (void)signo;
    ints++;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/** A ^C typed while no session has the console, and nobody who reads. */
static void early(void)
{
    double t;

    printf("console: ask: early\n");
    usleep(300000);
    t = now();
    if (ioctl(fd, TIOCSCTTY, 0) != 0) {
        printf("console: early: TIOCSCTTY: %s\n", strerror(errno));
    }
    while (ints == 0 && now() - t < 500) {
        usleep(1000);
    }
    printf("console: early: %s %.0f ms after the session took the console\n",
           ints ? "SIGINT" : "nothing", now() - t);
}

/** A line with two characters erased. A ^C of the step before that comes only
 * now ends the first read. */
static void line(void)
{
    long n;

    printf("console: ask: line\n");
    n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR) {
        printf("console: line: a late SIGINT ended the read, which is made again\n");
        n = read(fd, buf, sizeof(buf));
    }
    printf("console: line: %ld bytes, %s\n", n,
           n == 8 && memcmp(buf, "help me\n", 8) == 0 ? "right" : "wrong");
}

/** A line typed on the keyboard. */
static void keys(void)
{
    long n;

    printf("console: ask: keys\n");
    n = read(fd, buf, sizeof(buf));
    printf("console: keys: %ld bytes, %s\n", n,
           n == 5 && memcmp(buf, "keys\n", 5) == 0 ? "right" : "wrong");
}

/** A write between two keys 200 ms apart, the first of which stops output and
 * the second starts it: ^S and ^Q on the line, or Scroll Lock twice. */
static void stop(const char *how)
{
    double t;

    printf("console: ask: %s\n", how);
    usleep(80000);
    t = now();
    (void)!write(fd, "held\n", 5);
    t = now() - t;
    printf("console: %s: the write took %.0f ms\n", how, t);
}

/** ^C at a read that waits. */
static void interrupt(void)
{
    int before = ints;
    long n;

    printf("console: ask: int\n");
    n = read(fd, buf, sizeof(buf));
    printf("console: int: %ld %s, %d SIGINT\n", n, n < 0 ? strerror(errno) : "bytes",
           ints - before);
}

/** Take the keys, the letters a to t, out of the `n` bytes of `buf` and add
 * them to the string `typed`. */
static void take_keys(long *n, char *typed)
{
    long i, kept = 0;
    size_t at = strlen(typed);

    for (i = 0; i < *n; i++) {
        if (buf[i] >= 'a' && buf[i] <= 't' && at < KEYS) {
            typed[at++] = buf[i];
        } else {
            buf[kept++] = buf[i];
        }
    }
    *n = kept;
}

/**
 * Read `lines` numbered lines of the serial line, and the keys pressed
 * meanwhile among them, beside a process that sets the terminal's settings, the
 * same ones, again and again. `how` is the step's name: "flood" comes as fast as
 * QEMU's line gives it, with no key, and "mix" at 115200 baud with KEYS keys.
 */
static void flood(const char *how, int lines)
{
    struct termios t;
    char typed[KEYS + 1] = "";
    int got = 0, bad = 0, sets = 0, ends[2];
    double began;
    pid_t setter;

    tcgetattr(fd, &t);
    t.c_lflag &= ~ECHO;
    tcsetattr(fd, TCSANOW, &t);
    (void)!pipe(ends);
    setter = fork();
    if (setter == 0) {
        signal(SIGTERM, SIG_DFL);
        for (;;) {
            tcsetattr(fd, TCSANOW, &t);
            sets++;
            (void)!write(ends[1], &sets, sizeof(sets));
        }
    }
    fcntl(ends[0], F_SETFL, O_NONBLOCK);
    printf("console: ask: %s\n", how);
    began = now();
    while (got < lines) {
        long n = read(fd, buf, sizeof(buf));

        take_keys(&n, typed);
        if (n != 64 || atoi(buf) != got) {
            bad++;
        }
        got++;
        while (read(ends[0], buf, sizeof(buf)) > 0) {
            memcpy(&sets, buf, sizeof(sets));
        }
    }
    began = now() - began;
    kill(setter, SIGTERM);
    waitpid(setter, NULL, 0);
    close(ends[0]);
    close(ends[1]);
    printf("console: %s: %d lines, %d wrong, keys %s, %d changes of the settings, %.0f ms\n", how,
           got, bad, typed[0] ? typed : "none", sets, began);
}

int main(void)
{
    struct sigaction sa;
    long n;

    setvbuf(stdout, NULL, _IONBF, 0);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    if (fork() == 0) {
        setsid();
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_int;
        sigaction(SIGINT, &sa, NULL);
        fd = open("/dev/console", O_RDWR | O_NOCTTY);
        early();
        line();
        keys();
        stop("stop");
        stop("scroll");
        interrupt();
        flood("flood", 1000);
        flood("mix", 500);
        printf("console: done\n");
        _exit(0);
    }
    wait(NULL);
    fd = open("/proc/lockdep_stats", O_RDONLY);
    n = fd < 0 ? 0 : read(fd, buf, sizeof(buf));
    (void)!write(1, buf, n > 0 ? n : 0);
    reboot(RB_POWER_OFF);
    return 0;
}
