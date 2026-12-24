/* kbdtry.c: press and release a key through the keyboard controller itself
 * (debugfs kbd/inject of a throwaway kernel, command 0xD2), and time each
 * event at the keyboard's event device, beside programs that hold the big
 * lock and beside changes of the Caps Lock light.
 *
 *   kbdtry ROUNDS LOADERS    ROUNDS presses beside LOADERS forking programs
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EV_SYN 0
#define EV_KEY 1
#define EV_MSC 4
#define EV_LED 0x11
#define LED_CAPSL 1
#define EVIOCGNAME(len) _IOC(_IOC_READ, 'E', 0x06, len)
#define EVIOCGLED(len) _IOC(_IOC_READ, 'E', 0x19, len)
#ifndef _IOC_READ
#define _IOC_READ 2U
#endif

struct event {
    long sec, usec;
    unsigned short type, code;
    int value;
};

static int inject = -1, dev = -1;

static double now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int find_keyboard(void)
{
    char path[64], name[128];
    int i, fd;

    for (i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) {
            continue;
        }
        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strstr(name, "Set 2 keyboard")) {
            printf("kbdtry: %s: %s\n", path, name);
            return fd;
        }
        close(fd);
    }
    return -1;
}

/* Put `byte` in and wait for the key event with `value`: its time in us, -1
 * for none within a second, -2 for another key event. */
static double press(unsigned char byte, int code, int value)
{
    struct pollfd p;
    struct event ev[16];
    double t0 = now_us(), left;
    int n, i;

    if (write(inject, &byte, 1) != 1) {
        printf("kbdtry: inject: %s\n", strerror(errno));
        return -3;
    }
    for (;;) {
        left = 1e6 - (now_us() - t0);
        if (left <= 0) {
            return -1;
        }
        p.fd = dev;
        p.events = POLLIN;
        if (poll(&p, 1, (int)(left / 1000) + 1) <= 0) {
            return -1;
        }
        while ((n = (int)read(dev, ev, sizeof(ev))) > 0) {
            for (i = 0; i < n / (int)sizeof(ev[0]); i++) {
                if (ev[i].type == EV_KEY) {
                    return ev[i].code == code && ev[i].value == value ? now_us() - t0 : -2;
                }
            }
        }
    }
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

/* A program that holds the big lock much: it copies a process of 32 MiB. */
static void loader(void)
{
    char *m = mmap(NULL, 32u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pid_t pid;

    if (m != MAP_FAILED) {
        memset(m, 1, 32u << 20);
    }
    for (;;) {
        pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        if (pid > 0) {
            waitpid(pid, NULL, 0);
        }
    }
}

/* Turn the Caps Lock light over each 70 ms: its command's answers come on the
 * same interrupt as the keys. */
static void lights(void)
{
    struct event ev[2];
    int fd = find_keyboard(), on = 0;
    struct timespec t;

    for (;;) {
        on = !on;
        memset(ev, 0, sizeof(ev));
        ev[0].type = EV_LED;
        ev[0].code = LED_CAPSL;
        ev[0].value = on;
        if (write(fd, ev, sizeof(ev)) != (int)sizeof(ev)) {
            printf("kbdtry: light: %s\n", strerror(errno));
        }
        t.tv_sec = 0;
        t.tv_nsec = 70000000;
        nanosleep(&t, NULL);
    }
}

static void repeats(void)
{
    struct pollfd p;
    struct event ev[16];
    unsigned char byte = 0x64;
    double t0, first = 0, last = 0, at;
    int n, i, count = 0, after = 0, released = 0;

    while (read(dev, ev, sizeof(ev)) > 0) {
    }
    t0 = now_us();
    write(inject, &byte, 1);
    while (now_us() - t0 < 1500e3) {
        if (!released && now_us() - t0 > 1000e3) {
            byte = 0xE4;
            write(inject, &byte, 1);
            released = 1;
        }
        p.fd = dev;
        p.events = POLLIN;
        poll(&p, 1, 5);
        while ((n = (int)read(dev, ev, sizeof(ev))) > 0) {
            for (i = 0; i < n / (int)sizeof(ev[0]); i++) {
                if (ev[i].type != EV_KEY) {
                    continue;
                }
                at = now_us() - t0;
                if (ev[i].value == 2) {
                    count++;
                    first = first == 0 ? at : first;
                    last = at;
                    after += released == 2;
                } else if (ev[i].value == 0) {
                    released = 2;
                }
            }
        }
    }
    printf("kbdtry: held for 1000 ms: %d repeats, the first after %.0f ms, one each %.1f ms, "
           "%d after the release, release %s\n",
           count, first / 1000, count > 1 ? (last - first) / 1000 / (count - 1) : 0, after,
           released == 2 ? "seen" : "LOST");
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 1000, loaders = argc > 2 ? atoi(argv[2]) : 3;
    int guest = getpid() == 1, i, lost = 0, wrong = 0, n = 0;
    unsigned char led[8] = {0};
    struct event ev[2];
    pid_t pids[32];
    double *us, t;
    struct timespec gap = {0, 1500000};

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (guest) {
        mkdir("/dev", 0755);
        mount("devtmpfs", "/dev", "devtmpfs", 0, "");
        mkdir("/sys", 0755);
        mount("sysfs", "/sys", "sysfs", 0, "");
        mount("debugfs", "/sys/kernel/debug", "debugfs", 0, "");
        open("/dev/console", O_RDWR);
        dup2(open("/dev/ttyS0", O_RDWR), 1);
    }
    dev = find_keyboard();
    inject = open("/sys/kernel/debug/kbd/inject", O_WRONLY);
    us = calloc((size_t)rounds * 2 + 1, sizeof(*us));
    if (dev < 0 || inject < 0 || !us) {
        printf("kbdtry: no keyboard (%d) or no inject file (%d): %s\n", dev, inject, strerror(errno));
        goto out;
    }
    ioctl(dev, EVIOCGLED(sizeof(led)), led);
    for (i = 0; i < loaders + 1; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            if (i < loaders) {
                loader();
            }
            lights();
        }
    }
    for (i = 0; i < rounds * 2; i++) {
        t = press(i & 1 ? 0xE4 : 0x64, 183, i & 1 ? 0 : 1);
        if (t >= 0) {
            us[n++] = t;
        } else if (t == -1) {
            lost++;
            printf("kbdtry: byte %d: no event in a second\n", i);
        } else if (t == -2) {
            wrong++;
        } else {
            break;
        }
        if (lost > 5) {
            break;
        }
        nanosleep(&gap, NULL);
    }
    qsort(us, (size_t)n, sizeof(*us), compare);
    if (n > 0) {
        printf("kbdtry: %d events beside %d loaders and the lights: %d lost, %d wrong; "
               "us: half %.0f, 99 of 100 %.0f, longest %.0f\n",
               n, loaders, lost, wrong, us[n / 2], us[n * 99 / 100], us[n - 1]);
    }
    repeats();
    for (i = 0; i < loaders + 1; i++) {
        kill(pids[i], SIGKILL);
        waitpid(pids[i], NULL, 0);
    }
    memset(ev, 0, sizeof(ev));
    ev[0].type = EV_LED;
    ev[0].code = LED_CAPSL;
    ev[0].value = (led[0] >> LED_CAPSL) & 1;
    write(dev, ev, sizeof(ev));
out:
    printf("kbdtry: done\n");
    if (guest) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return lost || wrong;
}
