/*
 * inp.c: the input devices without the big lock: the answers of their calls,
 * keys and motion that QEMU's monitor sends through two keyboards and two mice,
 * a load beside their removal, and the races, each forced by a hold that
 * inphold.py puts into the kernel.
 *
 * The argument names the parts, in order: f the answers, s:SECONDS the load, v
 * a USB keyboard and mouse pulled and plugged, and a letter for each race: b a
 * blank beside an unblank, m a key beside a change of the keyboard's mode, o
 * two keys taken at once, q a queue full of keys, g the LEDs written through
 * two keyboards, w two writes to one device, k a grab beside its open's
 * revocation, p an open beside a registration, n an open whose device is
 * replaced, x a motion written to two mice, c a reset of the keyboard beside
 * its timer, u a write of a mouse's file beside the files' removal. z before s
 * prints during the load where the kernel has its first two programs. A race
 * says "right" or "WRONG". A capital letter runs it without its protection.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define KBD    "AT Translated Set 2 keyboard"
#define VKBD   "QEMU Virtio Keyboard"
#define VMOUSE "QEMU Virtio Mouse"

static int wrong, without, tty;
static volatile int *shared;

static void nap(int ms)
{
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
    int n = snprintf(line, sizeof(line), "%-34s %s: ", name, ok ? "right" : "WRONG");

    n += snprintf(line + n, sizeof(line) - n, how, a, b);
    line[n++] = '\n';
    if (write(1, line, n) != n) {
        wrong++;
    }
    wrong += !ok;
}

static void is(const char *what, long got, long want)
{
    if (got != want) {
        printf("  %-44s %ld   <-- expected %ld\n", what, got, want);
        wrong++;
    }
    shared[1]++;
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

static void raw(int fd)
{
    struct termios t;

    tcgetattr(fd, &t);
    t.c_lflag &= ~(ICANON | ECHO | ISIG);
    t.c_iflag &= ~(IXON | ICRNL);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &t);
}

/* The bytes that wait at the console's input. */
static int bytes(char *buf, int size)
{
    int n = 0, r;

    while (n < size - 1 && (r = read(tty, buf + n, size - 1 - n)) > 0) {
        n += r;
    }
    buf[n] = 0;
    return n;
}

/* Have typist.py give QEMU's monitor a command. */
static void monitor(const char *command)
{
    char line[80];
    int n = sprintf(line, "HMP %s\n", command);

    n = write(1, line, n);
}

/* ---- the devices ---- */

/* The N of the eventN whose name begins with `name`, or -1. */
static int find(const char *name)
{
    char path[40], got[80];
    int i, fd, n;

    for (i = 0; i < 32; i++) {
        sprintf(path, "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        memset(got, 0, sizeof(got));
        n = ioctl(fd, EVIOCGNAME(sizeof(got) - 1), got);
        close(fd);
        if (n > 0 && !strncmp(got, name, strlen(name))) {
            return i;
        }
    }
    return -1;
}

static int event(int n)
{
    char path[40];

    sprintf(path, "/dev/input/event%d", n);
    return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

static int dev(const char *name)
{
    int n = find(name);

    return n < 0 ? -1 : event(n);
}

static void put(int fd, int type, int code, int value)
{
    struct input_event e[2];

    memset(e, 0, sizeof(e));
    e[0].type = type;
    e[0].code = code;
    e[0].value = value;
    /* the second is the SYN_REPORT */
    if (write(fd, e, sizeof(e)) != sizeof(e)) {
        shared[2]++;
    }
}

static int can(int fd, int type, int code)
{
    unsigned char bits[KEY_MAX / 8 + 1];

    memset(bits, 0, sizeof(bits));
    ioctl(fd, EVIOCGBIT(type, sizeof(bits)), bits);
    return bits[code / 8] >> (code % 8) & 1;
}

/* The address of the PCI function behind the device `name`. */
static int function(const char *name, char *at)
{
    char path[60], link[300], *p, *q = NULL;
    int n = find(name);

    if (n < 0) {
        return -1;
    }
    sprintf(path, "/sys/class/input/event%d", n);
    n = readlink(path, link, sizeof(link) - 1);
    if (n < 0) {
        return -1;
    }
    link[n] = 0;
    for (p = link; (p = strstr(p, "0000:")); p++) {
        q = p;
    }
    if (!q) {
        return -1;
    }
    memcpy(at, q, 12);
    at[12] = 0;
    return 0;
}

static int put_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC), n;

    if (fd < 0) {
        return -errno;
    }
    n = write(fd, text, strlen(text));
    n = n < 0 ? -errno : 0;
    close(fd);
    return n;
}

static int get_file(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC), n;

    buf[0] = 0;
    if (fd < 0) {
        return -errno;
    }
    n = read(fd, buf, size - 1);
    buf[n < 0 ? 0 : n] = 0;
    close(fd);
    return n;
}

static int take_off(const char *at)
{
    return put_file("/sys/bus/pci/drivers/virtio-pci/unbind", at);
}

static int bring_back(const char *at)
{
    return put_file("/sys/bus/pci/drivers/virtio-pci/bind", at);
}

/* The next event of `type` at `fd`, in at most half a second. */
static int next(int fd, int type, struct input_event *e)
{
    struct pollfd p = {fd, POLLIN, 0};
    double until = now() + 0.5;

    while (now() < until) {
        while (read(fd, e, sizeof(*e)) == sizeof(*e)) {
            if (e->type == type) {
                return 1;
            }
        }
        poll(&p, 1, 20);
    }
    return 0;
}

/* ---- f: the answers ---- */

static void one_device(const char *name, int bus)
{
    int a = dev(name), b = dev(name), v = 0, rep[2] = {0, 0};
    struct input_event e;
    struct input_id id;
    struct pollfd p;

    printf(" %s: event%d\n", name, find(name));
    is("an open", a >= 0, 1);
    is("EVIOCGVERSION", ioctl(a, EVIOCGVERSION, &v), 0);
    is("which is", v, EV_VERSION);
    is("EVIOCGID", ioctl(a, EVIOCGID, &id), 0);
    is("whose bus is", id.bustype, bus);
    is("EVIOCGID with a bad address", err(ioctl(a, EVIOCGID, 1)), -EFAULT);
    is("an unknown request", err(ioctl(a, 0x5401, 0)), -EINVAL);
    is("EVIOCGREP", err(ioctl(a, EVIOCGREP, rep)), can(a, 0, EV_REP) ? 0 : -ENOSYS);
    is("a grab", err(ioctl(a, EVIOCGRAB, 1)), 0);
    is("a second", err(ioctl(a, EVIOCGRAB, 1)), -EBUSY);
    is("another open's", err(ioctl(b, EVIOCGRAB, 1)), -EBUSY);
    is("another open's release", err(ioctl(b, EVIOCGRAB, 0)), -EINVAL);
    is("its release", err(ioctl(a, EVIOCGRAB, 0)), 0);
    is("a read of an empty queue", err(read(a, &e, sizeof(e))), -EAGAIN);
    is("a short read", err(read(a, &e, 5)), -EINVAL);
    is("a short write", err(write(a, &e, 5)), -EINVAL);
    is("a write from a bad address", err(write(a, (void *)1, sizeof(e))), -EFAULT);
    is("a write of nothing", write(a, &e, 0), 0);
    p.fd = a;
    p.events = POLLIN | POLLOUT;
    is("poll", poll(&p, 1, 0), 1);
    is("which says POLLOUT", p.revents, POLLOUT);
    is("EVIOCGRAB, the open to be revoked", err(ioctl(b, EVIOCGRAB, 1)), 0);
    is("EVIOCREVOKE with an argument", err(ioctl(b, EVIOCREVOKE, 1)), -EINVAL);
    is("EVIOCREVOKE", err(ioctl(b, EVIOCREVOKE, 0)), 0);
    is("a request after it", err(ioctl(b, EVIOCGVERSION, &v)), -ENODEV);
    is("a read after it", err(read(b, &e, sizeof(e))), -ENODEV);
    is("a write after it", err(write(b, &e, sizeof(e))), -ENODEV);
    is("the grab went with it", err(ioctl(a, EVIOCGRAB, 1)), 0);
    close(b);
    close(a);
    a = dev(name);
    is("and with a close", err(ioctl(a, EVIOCGRAB, 1)), 0);
    close(a);
}

static void a_key(const char *name, const char *key, int code)
{
    int fd = dev(name);
    struct input_event e;
    char buf[64], what[60];

    bytes(buf, sizeof(buf));
    sprintf(what, "sendkey %s", key);
    monitor(what);
    sprintf(what, "the key %s through %s", key, name);
    e.code = 0;
    is(what, next(fd, EV_KEY, &e) ? e.code : -1, code);
    is("its release", next(fd, EV_KEY, &e) ? e.value : -1, 0);
    nap(50);
    is("one byte at the console", bytes(buf, sizeof(buf)), 1);
    is("the key's", buf[0], key[0]);
    close(fd);
}

static void a_motion(const char *name)
{
    int fd = dev(name), m = open("/mouse", O_RDONLY | O_NONBLOCK), n, i, dx = 0;
    struct input_event e;
    signed char p[300];
    struct stat st;

    n = read(m, p, sizeof(p));
    monitor("mouse_move 5 3");
    printf(" a motion through %s\n", name);
    is("REL_X", next(fd, EV_REL, &e) && e.code == REL_X ? e.value : -1, 5);
    is("REL_Y", next(fd, EV_REL, &e) && e.code == REL_Y ? e.value : -1, 3);
    nap(50);
    n = read(m, p, sizeof(p));
    for (i = 0; i + 2 < n; i += 3) {
        dx += p[i + 1];
    }
    is("the motion of /mouse", dx, 5);
    is("fstat of /mouse", err(fstat(m, &st)), 0);
    is("lseek", err(lseek(m, 0, SEEK_SET)), -ESPIPE);
    is("a write", err(write(m, p, 3)), -EBADF);
    is("an empty read", read(m, p, sizeof(p)), 0);
    is("a read to a bad address, with nothing there", err(read(m, (void *)1, 300)), 0);
    close(fd);
    close(m);
}

static void replug(const char *name, const char *at)
{
    int fd = dev(name), old = find(name), v = 0, i;
    struct input_event e;
    struct pollfd p = {fd, POLLIN, 0};

    is("unbind", take_off(at), 0);
    is("the open: a request", err(ioctl(fd, EVIOCGVERSION, &v)), -ENODEV);
    is("a read", err(read(fd, &e, sizeof(e))), -ENODEV);
    is("a write", err(write(fd, &e, sizeof(e))), -ENODEV);
    is("poll", poll(&p, 1, 0), 1);
    is("which says", p.revents & (POLLHUP | POLLERR), POLLHUP | POLLERR);
    is("the device is gone", find(name), -1);
    is("and its node", event(old) < 0, 1);
    is("bind", bring_back(at), 0);
    for (i = 0; i < 100 && find(name) < 0; i++) {
        nap(10);
    }
    is("the device is back", find(name) >= 0, 1);
    close(fd);
}

static void answers(void)
{
    char kbd[16] = "", mouse[16] = "", text[8192], *s;
    int fd, other, leds = 0, rep[2] = {0, 0}, was[2], n;
    struct input_event e;

    one_device(KBD, BUS_I8042);
    one_device("ImExPS/2", BUS_I8042);
    one_device(VKBD, BUS_VIRTUAL);
    one_device(VMOUSE, BUS_VIRTUAL);
    is("the keyboard's PCI function", function(VKBD, kbd), 0);
    is("the mouse's", function(VMOUSE, mouse), 0);
    fd = dev(KBD);
    other = dev(VKBD);
    put(fd, EV_LED, LED_CAPSL, 1);
    is("a LED's event at the other keyboard", next(other, EV_LED, &e) ? e.code * 2 + e.value : -1,
       3);
    ioctl(other, EVIOCGLED(sizeof(leds)), &leds);
    is("the LEDs of both", leds, 2);
    put(other, EV_LED, LED_CAPSL, 0);
    ioctl(fd, EVIOCGREP, was);
    rep[0] = 300;
    rep[1] = 40;
    is("EVIOCSREP", err(ioctl(fd, EVIOCSREP, rep)), 0);
    memset(rep, 0, sizeof(rep));
    ioctl(other, EVIOCGREP, rep);
    is("the delay at the other", rep[0], 300);
    is("the period", rep[1], 40);
    ioctl(fd, EVIOCSREP, was);
    close(fd);
    close(other);
    a_key(VKBD, "a", KEY_A);
    a_motion(VMOUSE);
    replug(VKBD, kbd);
    a_key(VKBD, "b", KEY_B);
    is("unbind", take_off(kbd), 0);
    a_key(KBD, "c", KEY_C);
    is("bind", bring_back(kbd), 0);
    replug(VMOUSE, mouse);
    a_motion(VMOUSE);
    is("unbind", take_off(mouse), 0);
    a_motion("ImExPS/2");
    is("bind", bring_back(mouse), 0);
    n = get_file("/proc/bus/input/devices", text, sizeof(text));
    for (n = 0, s = text; (s = strstr(s, "N: Name=")); s++) {
        n++;
    }
    is("the devices of /proc at least", n >= 4, 1);
#define MF "/sys/bus/serio/devices/serio1/"
    is("a write of rate", put_file(MF "rate", "80"), 0);
    get_file(MF "rate", text, sizeof(text));
    is("which reads", atoi(text), 80);
    is("a write of rate that is none", put_file(MF "rate", "x"), -EINVAL);
    is("a write of protocol", put_file(MF "protocol", "bare"), 0);
    get_file(MF "protocol", text, sizeof(text));
    is("which reads bare", strncmp(text, "PS/2", 4) == 0 || strncmp(text, "bare", 4) == 0, 1);
    is("a write of protocol", put_file(MF "protocol", "auto"), 0);
    get_file(MF "protocol", text, sizeof(text));
    is("which reads ImExPS/2", strncmp(text, "ImExPS/2", 8), 0);
    nap(100);
    one_device("ImExPS/2", BUS_I8042);
    row("the answers", wrong == 0, "%ld asked, %ld wrong", shared[1], wrong);
}

/* ---- v: a USB keyboard and mouse, pulled and plugged by the monitor ---- */

static int there(const char *name, int want)
{
    int i;

    for (i = 0; i < 300 && (find(name) >= 0) != want; i++) {
        nap(10);
    }
    return find(name) >= 0;
}

static void usb(void)
{
    struct input_event e;
    int i, fd;

    is("the USB keyboard", there("QEMU QEMU USB Keyboard", 1), 1);
    is("the USB mouse", there("QEMU QEMU USB Mouse", 1), 1);
    one_device("QEMU QEMU USB Keyboard", BUS_USB);
    one_device("QEMU QEMU USB Mouse", BUS_USB);
    for (i = 0; i < 3; i++) {
        a_key("QEMU QEMU USB Keyboard", "a", KEY_A);
        fd = dev("QEMU QEMU USB Keyboard");
        monitor("device_del kb");
        is("the keyboard goes", there("QEMU QEMU USB Keyboard", 0), 0);
        is("and its open answers", err(read(fd, &e, sizeof(e))), -ENODEV);
        close(fd);
        monitor("device_add usb-kbd,id=kb,bus=xhci.0");
        is("and comes", there("QEMU QEMU USB Keyboard", 1), 1);
        monitor("device_del ms");
        is("the mouse goes", there("QEMU QEMU USB Mouse", 0), 0);
        monitor("device_add usb-mouse,id=ms,bus=xhci.0");
        is("and comes", there("QEMU QEMU USB Mouse", 1), 1);
        nap(300);
        a_motion("QEMU QEMU USB Mouse");
    }
    row("the USB devices", wrong == 0, "%ld asked, %ld wrong", shared[1], wrong);
}

/* ---- s: the load ---- */

static double until;
static int spy;
static char vk[16], vm[16];

static void turn(int who)
{
    __sync_fetch_and_add(&shared[16 + who], 1);
}

static void rebinds(int mouse)
{
    const char *at = mouse ? vm : vk;
    double from, off = 0, on = 0, t;

    while ((from = now()) < until) {
        take_off(at);
        t = now() - from;
        off = t > off ? t : off;
        nap(3);
        from = now();
        bring_back(at);
        t = now() - from;
        on = t > on ? t : on;
        nap(20);
        turn(mouse);
    }
    printf("  an unbind took at most %.0f ms, a bind %.0f\n", off * 1000, on * 1000);
}

static void calls(int who)
{
    struct input_event e[8];
    unsigned char bits[100];
    struct pollfd p;
    int i, fd, v[4];
    char path[40];

    while (now() < until) {
        for (i = 0; i < 12; i++) {
            sprintf(path, "/dev/input/event%d", i);
            fd = open(path, O_RDWR | O_NONBLOCK);
            if (fd < 0) {
                continue;
            }
            ioctl(fd, EVIOCGNAME(sizeof(bits)), bits);
            ioctl(fd, EVIOCGID, v);
            ioctl(fd, EVIOCGKEY(sizeof(bits)), bits);
            ioctl(fd, EVIOCGLED(sizeof(bits)), bits);
            ioctl(fd, EVIOCGREP, v);
            ioctl(fd, EVIOCGRAB, 1);
            memset(e, 0, sizeof(e));
            e[0].type = EV_MSC;
            e[0].code = MSC_SCAN;
            e[0].value = who;
            v[0] = write(fd, e, 2 * sizeof(e[0]));
            v[0] = read(fd, e, sizeof(e));
            p.fd = fd;
            p.events = POLLIN;
            poll(&p, 1, 0);
            ioctl(fd, i & 1 ? EVIOCREVOKE : EVIOCGRAB, 0);
            close(fd);
        }
        turn(who);
    }
}

static void keys(int who)
{
    int i = 0, k = dev(KBD), m = dev("ImExPS/2");

    while (now() < until) {
        put(k, EV_KEY, KEY_Z, 1);
        put(k, EV_KEY, KEY_Z, 0);
        put(k, EV_LED, i % 3, i & 1);
        put(m, EV_REL, i & 1, 3);
        put(m, EV_KEY, BTN_LEFT, i++ & 1);
        turn(who);
    }
}

static void reads(int who)
{
    char buf[8192], path[80];
    struct dirent *d;
    DIR *dir;
    int m = open("/mouse", O_RDONLY | O_NONBLOCK);

    while (now() < until) {
        get_file("/proc/bus/input/devices", buf, sizeof(buf));
        dir = opendir("/sys/class/input");
        while (dir && (d = readdir(dir))) {
            snprintf(path, sizeof(path), "/sys/class/input/%s/name", d->d_name);
            get_file(path, buf, sizeof(buf));
            snprintf(path, sizeof(path), "/sys/class/input/%s/uevent", d->d_name);
            get_file(path, buf, sizeof(buf));
        }
        if (dir) {
            closedir(dir);
        }
        m = read(m, buf, sizeof(buf)) < 0 ? m : m;
        turn(who);
    }
}

static void modes(int who)
{
    char buf[256];
    int i = 0;

    while (now() < until) {
        ioctl(tty, KDSKBMODE, i & 1 ? K_RAW : K_MEDIUMRAW);
        ioctl(tty, KDSKBMODE, K_UNICODE);
        ioctl(tty, TIOCLINUX, &(char){i & 1 ? 14 : 4});
        ioctl(tty, KDSETLED, i & 7);
        ioctl(tty, KDSETLED, 0xff);
        bytes(buf, sizeof(buf));
        i++;
        turn(who);
    }
}

static void files(int who)
{
    char buf[256];
    int i = 0;

    while (now() < until) {
        put_file("/sys/bus/serio/devices/serio1/rate", i & 1 ? "80" : "100");
        put_file("/sys/bus/serio/devices/serio1/resolution", i & 1 ? "100" : "200");
        get_file("/sys/bus/serio/devices/serio1/protocol", buf, sizeof(buf));
        if (i % 4 == 3) {
            put_file("/sys/bus/serio/devices/serio1/protocol", i & 4 ? "bare" : "auto");
        }
        i++;
        turn(who);
    }
}

static void load(int seconds)
{
    static void (*const fn[])(int) = {rebinds, rebinds, calls, calls, keys, reads, modes, files};
    int i, pids[8], least = 1 << 30, st, bad = 0;

    if (function(VKBD, vk) < 0 || function(VMOUSE, vm) < 0) {
        printf("no virtio devices\n");
        wrong++;
        return;
    }
    until = now() + seconds;
    for (i = 0; i < 8; i++) {
        pids[i] = kid(fn[i], i);
    }
    if (getenv("STACKS") || spy) {
        while (now() < until) {
            char path[64], buf[2048];

            nap(700);
            for (i = 0; i < 2; i++) {
                sprintf(path, "/proc/%d/stack", pids[i]);
                get_file(path, buf, sizeof(buf));
                printf("STACK %d at %.1f: %s\n", i, until - now(), buf);
                sprintf(path, "/proc/%d/wchan", pids[i]);
                get_file(path, buf, sizeof(buf));
                printf("WCHAN %d: %s\n", i, buf);
            }
        }
    }
    for (i = 0; i < 8; i++) {
        waitpid(pids[i], &st, 0);
        bad += st != 0;
        printf("  turns of %d: %d\n", i, shared[16 + i]);
        least = shared[16 + i] < least ? shared[16 + i] : least;
    }
    ioctl(tty, TIOCLINUX, &(char){4});
    put_file("/sys/bus/serio/devices/serio1/protocol", "auto");
    ioctl(tty, KDSKBMODE, K_UNICODE);
    ioctl(tty, KDSETLED, 0xff);
    ioctl(tty, KDSKBLED, 0);
    nap(200);
    row("the load", bad == 0 && least > 0, "%ld ended badly, least turns %ld", bad, least);
}

/* ---- the races ---- */

/* The last record of the kernel's log that has `mark`, after what waits now. */
static int logged(const char *mark, void (*ask)(void), char *out)
{
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC), n, found = 0;
    char buf[1200];

    lseek(fd, 0, SEEK_END);
    ask();
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0 || (n < 0 && errno == EPIPE)) {
        buf[n < 0 ? 0 : n] = 0;
        if (strstr(buf, mark)) {
            strcpy(out, strstr(buf, mark));
            found = 1;
        }
    }
    close(fd);
    return found;
}

static void ask_state(void)
{
    hold(33);
}

static void blank_kid(int code)
{
    char c = (char)code;

    ioctl(tty, TIOCLINUX, &c);
}

static void race_blank(void)
{
    char got[1200] = "";
    int a, dark = -1, two;

    hold(21);
    a = kid(blank_kid, 14);
    nap(20);
    blank_kid(4);
    waitpid(a, NULL, 0);
    logged("dark ", ask_state, got);
    sscanf(got, "dark %d, two %d", &dark, &two);
    a = ioctl(tty, TIOCLINUX, &(char){15});
    row("a blank beside an unblank", dark == 0 && a == 0,
        "the screen is dark %ld, the console blank %ld", dark, a);
    blank_kid(14);
    blank_kid(4);
}

/* The devices, opened before a hold: a look for a name asks each of them, and
 * would wait for the one whose write is held. */
static int at[2], mice[2];

static void open_all(void)
{
    at[0] = dev(KBD);
    at[1] = dev(VKBD);
    mice[0] = dev("ImExPS/2");
    mice[1] = dev(VMOUSE);
}

static void close_all(void)
{
    close(at[0]);
    close(at[1]);
    close(mice[0]);
    close(mice[1]);
}

static void key_kid(int arg)
{
    put(at[arg >> 8], EV_KEY, arg & 255, 1);
}

static void up(int arg)
{
    put(at[arg >> 8], EV_KEY, arg & 255, 0);
}

static void race_mode(void)
{
    char buf[64];
    int a, n, mode;

    bytes(buf, sizeof(buf));
    ioctl(tty, KDGKBMODE, &mode);
    hold(22);
    a = kid(key_kid, KEY_A);
    nap(30);
    ioctl(tty, KDSKBMODE, K_RAW);
    waitpid(a, NULL, 0);
    n = bytes(buf, sizeof(buf));
    ioctl(tty, KDSKBMODE, mode);
    up(KEY_A);
    row("a key beside a change of mode", n == 0, "%ld bytes in the new mode, the first %#lx", n,
        buf[0]);
    bytes(buf, sizeof(buf));
}

static void race_order(void)
{
    char buf[64];
    int a, b;

    bytes(buf, sizeof(buf));
    hold(23);
    a = kid(key_kid, KEY_A);
    nap(30);
    b = kid(key_kid, KEY_B | 256);
    waitpid(a, NULL, 0);
    waitpid(b, NULL, 0);
    up(KEY_A);
    up(KEY_B | 256);
    bytes(buf, sizeof(buf));
    row("two keys at once", !strcmp(buf, "ab"), "they came as %#lx %#lx", buf[0], buf[1]);
}

static void race_queue(void)
{
    char buf[256];
    int a, i, n, fd = dev(VKBD);

    bytes(buf, sizeof(buf));
    hold(24);
    a = kid(key_kid, KEY_A);
    nap(20);
    for (i = 0; i < 60; i++) {
        put(fd, EV_KEY, KEY_B, 1);
        put(fd, EV_KEY, KEY_B, 0);
    }
    waitpid(a, NULL, 0);
    up(KEY_A);
    close(fd);
    n = bytes(buf, sizeof(buf));
    row("a queue full of keys", n == 61, "%ld of %ld came", n, 61);
}

static void led_kid(int arg)
{
    put(at[arg], EV_LED, arg ? LED_CAPSL : LED_NUML, 1);
}

static void race_leds(void)
{
    int a, leds = 0, fd = dev(KBD);

    hold(25);
    a = kid(led_kid, 0);
    nap(30);
    led_kid(1);
    waitpid(a, NULL, 0);
    ioctl(fd, EVIOCGLED(sizeof(leds)), &leds);
    row("the LEDs through two keyboards", leds == 3, "lit %ld of %ld", leds, 3);
    put(fd, EV_LED, LED_NUML, 0);
    put(fd, EV_LED, LED_CAPSL, 0);
    close(fd);
}

static void write_kid(int from)
{
    struct input_event e[9];
    int i;

    memset(e, 0, sizeof(e));
    for (i = 0; i < 8; i++) {
        e[i].type = EV_MSC;
        e[i].code = MSC_SCAN;
        e[i].value = from + i;
    }
    i = write(at[0], e, sizeof(e));
}

static void race_writes(void)
{
    struct input_event e;
    int a, fd = dev(KBD), last = 0, broken = 0, n = 0;

    hold(26);
    a = kid(write_kid, 1);
    nap(30);
    write_kid(101);
    waitpid(a, NULL, 0);
    while (read(fd, &e, sizeof(e)) == sizeof(e)) {
        if (e.type == EV_MSC && e.code == MSC_SCAN) {
            broken += n % 8 != 0 && e.value != last + 1;
            last = e.value;
            n++;
        }
    }
    close(fd);
    row("two writes to one device", n == 16 && broken == 0, "%ld events, %ld out of their place", n,
        broken);
}

static int shared_fd;

static void grab_kid(int arg)
{
    ioctl(shared_fd, arg ? EVIOCGRAB : EVIOCREVOKE, arg);
}

static void race_revoke(void)
{
    int a, rc, fd = dev(KBD);

    shared_fd = dev(KBD);
    hold(27);
    a = kid(grab_kid, 1);
    nap(30);
    grab_kid(0);
    waitpid(a, NULL, 0);
    rc = err(ioctl(fd, EVIOCGRAB, 1));
    row("a grab beside its revocation", rc == 0, "another open's grab answers %ld", rc, 0);
    close(shared_fd);
    close(fd);
}

static void bind_kid(int arg)
{
    if (arg) {
        nap(50); /* the open is held meanwhile */
        take_off(vk);
        nap(20);
    }
    bring_back(vk);
}

static void race_register(void)
{
    int a, n, fd, leds = 0;
    double end;

    function(VKBD, vk);
    close(at[1]); /* an open keeps its place from the next device */
    at[1] = -1;
    take_off(vk);
    bring_back(vk); /* it takes the first free place, and again below */
    n = find(VKBD);
    take_off(vk);
    put(at[0], EV_LED, LED_CAPSL, 1); /* which the device takes over */
    hold(28);
    a = kid(bind_kid, 0);
    for (end = now() + 1; now() < end;) {
        fd = event(n);
        if (fd >= 0) {
            ioctl(fd, EVIOCGLED(sizeof(leds)), &leds);
            close(fd);
            break;
        }
    }
    waitpid(a, NULL, 0);
    row("an open beside a registration", leds == 2, "its LEDs are %ld, the other keyboard's %ld",
        leds, 2);
    put(at[0], EV_LED, LED_CAPSL, 0);
}

static void race_replaced(void)
{
    int a, n = find(VKBD), fd, rc;

    function(VKBD, vk);
    close(at[1]);
    at[1] = -1;
    hold(29);
    a = kid(bind_kid, 1);
    fd = event(n);
    rc = fd < 0 ? -errno : 0;
    close(fd);
    waitpid(a, NULL, 0);
    fd = event(n);
    row("an open of a replaced device", rc == -ENODEV && fd >= 0,
        "it answers %ld, and the next %ld", rc, fd >= 0);
    close(fd);
}

static void motion_kid(int arg)
{
    struct input_event e;

    memset(&e, 0, sizeof(e));
    e.type = EV_REL;
    e.code = REL_X;
    e.value = arg ? 3 : 5;
    arg = write(mice[!arg], &e, sizeof(e));
}

static void race_motion(void)
{
    signed char p[300];
    int m = open("/mouse", O_RDONLY | O_NONBLOCK), a, i, n, dx = 0;

    n = read(m, p, sizeof(p));
    hold(30);
    a = kid(motion_kid, 1);
    nap(30);
    motion_kid(0);
    waitpid(a, NULL, 0);
    i = dev(VMOUSE);
    put(i, EV_REL, REL_Y, 1);
    close(i);
    n = read(m, p, sizeof(p));
    for (i = 0; i + 2 < n; i += 3) {
        dx += p[i + 1];
    }
    close(m);
    row("a motion through two mice", dx == 8, "%ld of %ld counts", dx, 8);
}

static void reset_kbd(void)
{
    pin(2);
    hold(31);
    nap(300);
    hold(33);
}

static void race_reset(void)
{
    char got[1200] = "";
    int dark, two = -1, fd;
    cpu_set_t all;

    sched_getaffinity(0, sizeof(all), &all);
    logged("dark ", reset_kbd, got);
    sched_setaffinity(0, sizeof(all), &all);
    sscanf(got, "dark %d, two %d", &dark, &two);
    fd = dev(KBD);
    row("the keyboard's reset", two == 1 && fd >= 0,
        "at most %ld at once in its driver, the keyboard there %ld", two, fd >= 0);
    close(fd);
}

static void file_kid(int arg)
{
    put_file(arg ? "/sys/bus/serio/devices/serio1/rate" : "/sys/bus/serio/devices/serio1/protocol",
             arg ? "60" : "ImExPS/2");
}

static void race_files(void)
{
    int a, b, i, ended = 0;

    hold(32);
    a = kid(file_kid, 0);
    nap(30);
    b = kid(file_kid, 1);
    for (i = 0; i < 200 && ended < 2; i++) {
        ended += waitpid(a, NULL, WNOHANG) > 0;
        ended += waitpid(b, NULL, WNOHANG) > 0;
        nap(10);
    }
    row("a write beside the files' removal", ended == 2, "%ld of %ld writes ended", ended, 2);
}

int main(int argc, char **argv)
{
    const char *p = argc > 1 ? argv[1] : "f";
    char line[64];

    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    setsid();
    tty = open("/dev/console", O_RDWR | O_NONBLOCK);
    ioctl(tty, TIOCSCTTY, 0);
    raw(tty);
    nap(500); /* the devices are found */
    for (; *p; p++) {
        without = isupper((unsigned char)*p) != 0;
        if (*p != 'f' && *p != 's' && *p != 'v') {
            open_all();
        }
        switch (tolower((unsigned char)*p)) {
        case 'f':
            answers();
            break;
        case 'v':
            usb();
            break;
        case 'z':
            spy = 1;
            break;
        case 's':
            load(p[1] == ':' ? atoi(p + 2) : 3);
            while (p[1] == ':' || isdigit((unsigned char)p[1])) {
                p++;
            }
            break;
        case 'b':
            race_blank();
            break;
        case 'm':
            race_mode();
            break;
        case 'o':
            race_order();
            break;
        case 'q':
            race_queue();
            break;
        case 'g':
            race_leds();
            break;
        case 'w':
            race_writes();
            break;
        case 'k':
            race_revoke();
            break;
        case 'p':
            race_register();
            break;
        case 'n':
            race_replaced();
            break;
        case 'x':
            race_motion();
            break;
        case 'c':
            race_reset();
            break;
        case 'u':
            race_files();
            break;
        default:
            printf("no part %c\n", *p);
            break;
        }
        without = 0;
        if (*p != 'f' && *p != 's' && *p != 'v') {
            hold(0);
            close_all();
        }
    }
    snprintf(line, sizeof(line), wrong ? "INP %d WRONG\n" : "INP OK\n", wrong);
    return write(1, line, strlen(line)) < 0 || wrong != 0;
}
