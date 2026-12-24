/*
 * count.c: the holds of the big lock that one call on a terminal, the console
 * or an input device begins, from the change of /sys/kernel/debug/bkl/calls
 * over N calls of a kind by one process, with their length and the time of a
 * call. The machine is idle otherwise. It wants QEMU's virtio keyboard and
 * mouse, a PS/2 mouse with vmport off, and a kernel command line that is empty.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static char text[1 << 18], slave[32], event[40], buf[8192];
static int master, pts, tty, kmsg, ev, mouse;
static struct termios termios_now;
static struct input_event key[2];

/* The holds that system calls and their waits began, and their time. */
static void take(long *holds, long *held)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), n = 0, r;
    char kind[20], number[24], *p, *q;
    long calls, wall, h, us, wait;

    while ((r = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += r;
    }
    text[n] = 0;
    close(fd);
    *holds = *held = 0;
    for (p = text; (q = strchr(p, '\n')); p = q + 1) {
        *q = 0;
        if (sscanf(p, "%19s %23s %ld %ld %ld %ld %ld", kind, number, &calls, &wall, &h, &us,
                   &wait) == 7 &&
            (!strcmp(kind, "syscall") || !strcmp(kind, "ia32") || !strcmp(kind, "take") ||
             !strcmp(kind, "slept") || !strcmp(kind, "kthread"))) {
            *holds += h;
            *held += us;
        }
    }
}

static void count(const char *what, int n, void (*fn)(void))
{
    long h0, u0, h1, u1;
    struct timespec a, b;
    int i;

    take(&h0, &u0);
    take(&h1, &u1);
    h0 = h1 - h0; /* of the measure itself */
    u0 = u1 - u0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < n; i++) {
        fn();
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    {
        long h2, u2;

        take(&h2, &u2);
        printf("COUNT %-44s %6.2f holds %8.2f us of %8.2f\n", what, (double)(h2 - h1 - h0) / n,
               (double)(u2 - u1 - u0) / n,
               ((b.tv_sec - a.tv_sec) * 1e9 + b.tv_nsec - a.tv_nsec) / 1000 / n);
    }
}

static void pair(void)
{
    close(open("/dev/ptmx", O_RDWR | O_NOCTTY));
}
static void slave_open(void)
{
    close(open(slave, O_RDWR | O_NOCTTY));
}
static void group(void)
{
    int g;
    ioctl(master, TIOCGPGRP, &g);
}
static void lock(void)
{
    int g = 0;
    ioctl(master, TIOCSPTLCK, &g);
}
static void session(void)
{
    if (fork() == 0) {
        setsid();
        int f = open(slave, O_RDWR);
        int g = getpid();
        ioctl(f, TIOCSPGRP, &g);
        _exit(0);
    }
    wait(NULL);
}
static void plain(void)
{
    if (fork() == 0) {
        setsid();
        int f = open(slave, O_RDWR | O_NOCTTY);
        _exit(f < 0);
    }
    wait(NULL);
}
static void con_open(void)
{
    close(open("/dev/console", O_RDWR | O_NOCTTY));
}
static void con_write(void)
{
    int n = write(tty, "\r", 1);
    (void)n;
}
static void con_read(void)
{
    int n = read(tty, buf, 10);
    (void)n;
}
static void con_set(void)
{
    tcsetattr(tty, TCSANOW, &termios_now);
}
static void con_flow(void)
{
    tcflow(tty, TCOOFF);
    tcflow(tty, TCOON);
}
static void con_mode(void)
{
    ioctl(tty, KDSKBMODE, K_RAW);
    ioctl(tty, KDSKBMODE, K_UNICODE);
}
static void con_leds(void)
{
    ioctl(tty, KDSKBLED, 2);
    ioctl(tty, KDSKBLED, 0);
}
static void con_blank(void)
{
    ioctl(tty, TIOCLINUX, &(char){14});
    ioctl(tty, TIOCLINUX, &(char){4});
}
static void record(void)
{
    int n = write(kmsg, "<7>count\n", 9);
    (void)n;
}
static void hang(void)
{
    extern int vhangup(void);
    vhangup();
}
static void ev_open(void)
{
    close(open(event, O_RDWR | O_NONBLOCK));
}
static void ev_name(void)
{
    ioctl(ev, EVIOCGNAME(sizeof(buf)), buf);
}
static void ev_grab(void)
{
    ioctl(ev, EVIOCGRAB, 1);
    ioctl(ev, EVIOCGRAB, 0);
}
static void ev_read(void)
{
    int n = read(ev, buf, 240);
    (void)n;
}
static void ev_key(void)
{
    int n;
    key[0].value = 1;
    n = write(ev, key, sizeof(key));
    key[0].value = 0;
    n = write(ev, key, sizeof(key));
    (void)n;
}
static void mouse_read(void)
{
    int n = read(mouse, buf, 300);
    (void)n;
}
static void devices(void)
{
    int f = open("/proc/bus/input/devices", O_RDONLY), n = read(f, buf, sizeof(buf));
    (void)n;
    close(f);
}
static void rate(void)
{
    int f = open("/sys/bus/serio/devices/serio1/rate", O_WRONLY), n = write(f, "80", 2);
    (void)n;
    close(f);
}
static void rate_read(void)
{
    int f = open("/sys/bus/serio/devices/serio1/rate", O_RDONLY), n = read(f, buf, 80);
    (void)n;
    close(f);
}
static void put(const char *path, const char *s)
{
    int f = open(path, O_WRONLY), n = write(f, s, strlen(s));
    (void)n;
    close(f);
}
static void replug(void)
{
    put("/sys/bus/pci/drivers/virtio-pci/unbind", "0000:00:02.0");
    put("/sys/bus/pci/drivers/virtio-pci/bind", "0000:00:02.0");
    usleep(30000);
}

int main(void)
{
    int i, zero = 0, n;

    setvbuf(stdout, NULL, _IOLBF, 0);
    usleep(700000);
    master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    ioctl(master, TIOCSPTLCK, &zero);
    ioctl(master, TIOCGPTN, &n);
    sprintf(slave, "/dev/pts/%d", n);
    pts = open(slave, O_RDWR | O_NOCTTY);
    tty = open("/dev/console", O_RDWR | O_NOCTTY | O_NONBLOCK);
    kmsg = open("/dev/kmsg", O_RDWR | O_NONBLOCK);
    mouse = open("/mouse", O_RDONLY | O_NONBLOCK);
    tcgetattr(tty, &termios_now);
    for (i = 0; i < 16; i++) {
        sprintf(event, "/dev/input/event%d", i);
        ev = open(event, O_RDWR | O_NONBLOCK);
        if (ev >= 0 && ioctl(ev, EVIOCGNAME(sizeof(buf)), buf) > 0 &&
            !strcmp(buf, "QEMU Virtio Keyboard")) {
            break;
        }
        close(ev);
    }
    key[0].type = EV_KEY;
    key[0].code = KEY_LEFTCTRL;
    count("open and close of /dev/ptmx", 500, pair);
    count("open and close of a slave", 500, slave_open);
    count("TIOCGPGRP of a master", 1000, group);
    count("TIOCSPTLCK", 1000, lock);
    count("a session of its own that has no terminal", 100, plain);
    count("the same that takes it and sets its group", 100, session);
    count("vhangup with no terminal", 1000, hang);
    count("open and close of /dev/console", 500, con_open);
    count("a byte written to the console", 500, con_write);
    count("a read of the console, empty", 1000, con_read);
    count("TCSETS", 1000, con_set);
    count("TCXONC, stop and start", 500, con_flow);
    count("KDSKBMODE, twice", 500, con_mode);
    count("KDSKBLED, twice", 500, con_leds);
    count("TIOCLINUX, a blank and an unblank", 100, con_blank);
    count("a record written to /dev/kmsg", 300, record);
    count("open and close of an event device", 500, ev_open);
    count("EVIOCGNAME", 1000, ev_name);
    count("EVIOCGRAB, twice", 1000, ev_grab);
    count("a read of an event device, empty", 1000, ev_read);
    count("a key's press and release written", 500, ev_key);
    count("a read of /mouse, empty", 1000, mouse_read);
    count("/proc/bus/input/devices", 500, devices);
    count("the mouse's rate in /sys, read", 500, rate_read);
    count("the same, written", 20, rate);
    count("a virtio keyboard's unbind and bind", 5, replug);
    return 0;
}
