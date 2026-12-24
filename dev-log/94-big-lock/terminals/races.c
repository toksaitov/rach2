/*
 * races.c: the races of a pseudo-terminal's two ends, each forced once. As
 * process 1 of a guest of ours (guest.sh) whose kernel has the holds of
 * races.py: one side stands still for 30 ms at the place asked for, and the
 * other acts 10 ms after it has begun. On the lock checker's kernel its counts
 * follow.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* The places, as races.py numbers them. */
enum {
    MASTER_READ = 1, /* the ring found empty, the slave's end not yet looked at */
    SLAVE_READ,      /* the input found empty, the master's end not yet looked at */
    SLAVE_WRITE,     /* the slave found alive, its bytes not yet written */
    SLAVE_TAKE,      /* a line found ready, not yet taken */
    MASTER_PIECE,    /* the first 512 bytes read, the next not yet taken */
    SLAVE_OPEN,      /* the pair found, the descriptor not yet made */
    LIST_WALK        /* on another pair, on the way to the slave's own */
};

static int m, s, number;
static char name[32];
static volatile int *ready;
static double began;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void pair(int flags)
{
    int zero = 0;

    m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (m < 0 || ioctl(m, TIOCSPTLCK, &zero) != 0 || ioctl(m, TIOCGPTN, &number) != 0) {
        printf("races: no master: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    snprintf(name, sizeof(name), "/dev/pts/%d", number);
    s = open(name, O_RDWR | O_NOCTTY | flags);
    if (s < 0) {
        printf("races: no slave: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    *ready = 0;
}

/* Ask for the hold at `where`, and let the other side begin its 10 ms. */
static void hold(int fd, int where)
{
    struct winsize w = {0, 0, 0xBEEF, 0};

    w.ws_ypixel = (unsigned short)where;
    if (ioctl(fd, TIOCSWINSZ, &w) != 0) {
        printf("races: no hold: %s\n", strerror(errno));
    }
    began = now();
    *ready = 1;
}

/* The other side's wait for its turn. */
static void turn(void)
{
    while (!*ready) {
    }
    usleep(10000);
}

static void say(const char *what, long n, int error)
{
    printf("  %s: %ld%s%s, %.0f ms after the start\n", what, n, n < 0 ? " " : "",
           n < 0 ? strerror(error) : "", now() - began);
}

/* An fstat of the slave, as its type, its mode and its device's numbers. */
static void look(const char *what)
{
    struct stat st;

    if (fstat(s, &st) != 0) {
        printf("  %s: %s\n", what, strerror(errno));
        return;
    }
    printf("  %s: mode %o, device %u:%u\n", what, (unsigned)st.st_mode, major(st.st_rdev),
           minor(st.st_rdev));
}

/* The other side of race 7: a pair of its own, last made and so first in the
 * list, closed while the fstat stands on it, and its memory, 8 pages, taken by
 * a call that fills it with 0. */
static void other_pair(void)
{
    static const char zeros[30000];
    int f = open("/tmp/f", O_RDWR | O_CREAT, 0600);
    int other = open("/dev/ptmx", O_RDWR | O_NOCTTY);

    if (f < 0 || other < 0) {
        printf("races: no other pair: %s\n", strerror(errno));
    }
    ready[1] = 1;
    turn();
    close(other);
    fsetxattr(f, "user.race", zeros, sizeof(zeros), 0);
    _exit(0);
}

static void gather(void)
{
    while (wait(NULL) > 0) {
    }
}

int main(void)
{
    char buf[4096];
    long n;
    int left, i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/dev", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    signal(SIGHUP, SIG_IGN);
    ready = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    printf("races: 1: the slave writes 10 bytes and closes beside a read of the master\n");
    pair(0);
    if (fork() == 0) {
        turn();
        (void)!write(s, "last words", 10);
        _exit(0);
    }
    close(s);
    hold(m, MASTER_READ);
    for (i = 0; i < 2; i++) {
        n = read(m, buf, sizeof(buf));
        say("the master's read", n, errno);
    }
    gather();
    close(m);

    printf("races: 2: the master writes a line and closes beside a read of the slave that does "
           "not wait\n");
    pair(O_NONBLOCK);
    if (fork() == 0) {
        turn();
        (void)!write(m, "last line\n", 10);
        _exit(0);
    }
    close(m);
    hold(s, SLAVE_READ);
    for (i = 0; i < 3; i++) {
        n = read(s, buf, sizeof(buf));
        say("the slave's read", n, errno);
        gather();
    }
    close(s);

    printf("races: 3: a vhangup beside a write of the slave\n");
    pair(0);
    if (fork() == 0) {
        setsid();
        close(open(name, O_RDWR));
        turn();
        n = vhangup();
        if (n != 0) {
            printf("  vhangup: %s\n", strerror(errno));
        }
        _exit(0);
    }
    usleep(20000);
    hold(m, SLAVE_WRITE);
    n = write(s, "old", 3);
    say("the slave's write", n, errno);
    gather();
    left = -1;
    ioctl(m, FIONREAD, &left);
    printf("  bytes of the hung-up writer that the master can still read: %d\n", left);
    close(s);
    close(m);

    printf("races: 4: a change of the settings with a flush beside a read of the slave\n");
    pair(0);
    if (fork() == 0) {
        struct termios t;

        tcgetattr(s, &t);
        turn();
        tcsetattr(s, TCSAFLUSH, &t);
        _exit(0);
    }
    (void)!write(m, "abc\n", 4);
    hold(m, SLAVE_TAKE);
    n = read(s, buf, sizeof(buf));
    say("the slave's read of a line of 4", n, errno);
    gather();
    close(s);
    close(m);

    printf("races: 5: a flush beside a read of the master of 2000 bytes\n");
    pair(0);
    memset(buf, 'x', sizeof(buf));
    n = write(s, buf, 2000);
    if (fork() == 0) {
        turn();
        tcflush(m, TCIFLUSH);
        _exit(0);
    }
    hold(m, MASTER_PIECE);
    n = read(m, buf, 2000);
    say("the master's read", n, errno);
    gather();
    left = -1;
    ioctl(m, FIONREAD, &left);
    printf("  bytes left to read: %d\n", left);
    close(s);
    close(m);

    printf("races: 6: the master closes beside an open of the slave\n");
    pair(0);
    close(s);
    if (fork() == 0) {
        close(m);
        while (!*ready) {
        }
        began = now();
        n = open(name, O_RDWR | O_NOCTTY);
        say("the open", n, errno);
        _exit(0);
    }
    hold(m, SLAVE_OPEN);
    usleep(10000);
    close(m);
    gather();
    i = number;
    pair(0);
    printf("  the next pair has %s number\n", i == number ? "the same" : "another");
    close(s);
    close(m);

    printf("races: 7: another pair closes beside an fstat of a slave that TIOCGPTPEER opened with "
           "no devpts mounted\n");
    mkdir("/tmp", 0755);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    if (umount("/dev/pts") != 0) {
        printf("  the devpts stays: %s\n", strerror(errno));
    }
    m = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    i = 0;
    ioctl(m, TIOCSPTLCK, &i);
    s = ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY);
    look("alone");
    *ready = 0;
    if (fork() == 0) {
        other_pair();
    }
    while (!ready[1]) {
    }
    hold(m, LIST_WALK);
    look("beside the close");
    say("the fstat", 0, 0);
    gather();
    look("after it");
    printf("races: done\n");
    i = open("/proc/lockdep_stats", O_RDONLY);
    n = i < 0 ? 0 : read(i, buf, sizeof(buf));
    (void)!write(1, buf, n > 0 ? n : 0);
    reboot(RB_POWER_OFF);
    return 0;
}
