/*
 * pts.c: pseudo-terminals without the big lock: the answers of the calls that
 * open, close, claim and judge them, a load of all of them at once, and the
 * races between them, each forced by a hold that ptshold.py puts into the
 * kernel.
 *
 * The argument names the parts, in order: f the answers, s:SECONDS the load,
 * and a letter for each race: c two leaders claim one terminal, b an open
 * claims beside a TIOCSCTTY, d both ends close at once, o a slave is opened as
 * its master closes, j a slave's number passes to another user's pair, t
 * /dev/tty's does, g TIOCSPGRP beside the loss of the terminal, v vhangup(2)
 * beside the last close, m chmod beside a chown, u /dev/ptmx beside the umount
 * of /dev/pts, w a walk of the list beside a close, n the most pairs of a
 * devpts. A race says "right" or "WRONG" with what it found. A capital letter
 * runs the race without its protection.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCGPTPEER
#define TIOCGPTPEER 0x5441
#endif

static int wrong;
static volatile int *shared; /* words the processes of a race share */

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
    printf("%-28s %s: ", name, ok ? "right" : "WRONG");
    printf(how, a, b);
    printf("\n");
    fflush(stdout);
    wrong += !ok;
}

/* A master, its slave unlocked, and the slave's name. */
static int master(char *name)
{
    int n = -1, zero = 0, fd = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (fd < 0 || ioctl(fd, TIOCGPTN, &n) != 0 || ioctl(fd, TIOCSPTLCK, &zero) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    sprintf(name, "/dev/pts/%d", n);
    return fd;
}

static int without; /* a race runs without its protection */

/* Ask the kernel to hold the next thread that reaches the place `where`; 0
 * puts every protection back. */
static void hold(int where)
{
    struct winsize ws = {0, 0, 0xBEEF, (unsigned short)(where + (without ? 256 : 0))};
    char name[32];
    static int fd = -1;

    if (fd < 0) {
        fd = master(name);
    }
    ioctl(fd, TIOCSWINSZ, &ws);
}

static int kid(int (*fn)(void *), void *arg)
{
    int pid = fork();

    if (pid == 0) {
        _exit(fn(arg) & 0xff);
    }
    return pid;
}

static int ended(int pid)
{
    int st = 0;

    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}

static void as_user(int uid)
{
    setgroups(0, NULL);
    setresgid(uid, uid, uid);
    setresuid(uid, uid, uid);
}

/* ---- f: the answers ---- */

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

static int leader_part(void *arg)
{
    const char *name = arg;
    int s, t, g = 0, sid = 0, mine;

    setsid();
    is("open /dev/tty with no terminal", err(open("/dev/tty", O_RDWR)), -ENXIO);
    s = open(name, O_RDWR);
    is("a leader's open of a free slave", err(s), 0);
    is("TIOCGSID there", ioctl(s, TIOCGSID, &sid) == 0 && sid == getpid(), 1);
    is("TIOCGPGRP there", ioctl(s, TIOCGPGRP, &g) == 0 && g == getpgrp(), 1);
    t = open("/dev/tty", O_RDWR);
    is("open /dev/tty now", err(t), 0);
    is("ttyname of it", strcmp(ttyname(t) ? ttyname(t) : "none", name), 0);
    g = 99999;
    is("TIOCSPGRP of no group", err(ioctl(s, TIOCSPGRP, &g)), -ESRCH);
    g = -1;
    is("TIOCSPGRP of a negative number", err(ioctl(s, TIOCSPGRP, &g)), -EINVAL);
    g = 1;
    is("TIOCSPGRP of another session's group", err(ioctl(s, TIOCSPGRP, &g)), -EPERM);
    mine = fork();
    if (mine == 0) {
        setpgid(0, 0);
        nap(50);
        _exit(0);
    }
    nap(10);
    g = mine;
    is("TIOCSPGRP of a child's group", err(ioctl(s, TIOCSPGRP, &g)), 0);
    signal(SIGTTOU, SIG_IGN);
    is("TIOCGPGRP gives it", ioctl(s, TIOCGPGRP, &g) == 0 && g == mine, 1);
    g = getpgrp();
    is("TIOCSPGRP from the background, ignored", err(ioctl(s, TIOCSPGRP, &g)), 0);
    waitpid(mine, NULL, 0);
    signal(SIGHUP, SIG_IGN);
    is("TIOCNOTTY", err(ioctl(s, TIOCNOTTY, 0)), 0);
    is("TIOCNOTTY again", err(ioctl(s, TIOCNOTTY, 0)), -ENOTTY);
    is("TIOCGPGRP without it", err(ioctl(s, TIOCGPGRP, &g)), -ENOTTY);
    is("TIOCSCTTY", err(ioctl(s, TIOCSCTTY, 0)), 0);
    is("vhangup", err(vhangup()), 0);
    is("a write to the hung slave", err(write(s, "x", 1)), -EIO);
    is("open /dev/tty after it", err(open("/dev/tty", O_RDWR)), -ENXIO);
    fflush(stdout);
    return wrong;
}

static int user_part(void *arg)
{
    const char *name = arg;

    as_user(1000);
    is("a user's open of root's slave, 0620", err(open(name, O_RDWR | O_NOCTTY)), -EACCES);
    is("a user's chmod of it", err(chmod(name, 0666)), -EPERM);
    is("a user's chown of it", err(chown(name, 1000, 1000)), -EPERM);
    fflush(stdout);
    return wrong;
}

static void answers(void)
{
    char name[32], other[32], peer[64], link[64];
    int m, s, n, m2, one = 1, base = wrong;
    struct stat st, fst;
    ssize_t len;

    m = master(name);
    is("open /dev/ptmx", m >= 0, 1);
    ioctl(m, TIOCGPTN, &n);
    is("stat of the slave", err(stat(name, &st)), 0);
    is("its mode", st.st_mode & 07777, 0620);
    is("its group", st.st_gid, 5);
    is("its device", st.st_rdev, makedev(136, n));
    ioctl(m, TIOCSPTLCK, &one);
    is("open of a locked slave", err(open(name, O_RDWR | O_NOCTTY)), -EIO);
    is("TIOCGPTPEER of a locked slave", err(ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY)), -EIO);
    one = 0;
    ioctl(m, TIOCSPTLCK, &one);
    s = open(name, O_RDWR | O_NOCTTY);
    is("open of it unlocked", err(s), 0);
    is("open with O_DIRECTORY", err(open(name, O_RDONLY | O_DIRECTORY)), -ENOTDIR);
    is("fstat of it", fstat(s, &fst) == 0 && fst.st_ino == st.st_ino && fst.st_dev == st.st_dev, 1);
    is("TIOCGSID on the master", err(ioctl(m, TIOCGSID, &one)), -ENOTTY);
    ended(kid(user_part, name)) ? wrong++ : 0;
    is("fchmod", err(fchmod(s, 0600)), 0);
    is("fchown", err(fchown(s, 1000, 1000)), 0);
    stat(name, &st);
    is("both show", st.st_uid == 1000 && st.st_gid == 1000 && (st.st_mode & 0777) == 0600, 1);
    n = ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY);
    is("TIOCGPTPEER", err(n), 0);
    sprintf(link, "/proc/self/fd/%d", n);
    len = readlink(link, peer, sizeof(peer) - 1);
    peer[len > 0 ? len : 0] = 0;
    is("its name in /proc", strcmp(peer, name), 0);
    close(n);
    ended(kid(leader_part, name)) ? wrong++ : 0;
    m2 = master(other);
    is("the next pair has the next number", strcmp(other, name) > 0, 1);
    close(m);
    is("open once the master has closed", err(open(name, O_RDWR | O_NOCTTY)), -ENXIO);
    is("fstat of the slave still held", err(fstat(s, &fst)), 0);
    is("fchmod of it", err(fchmod(s, 0600)), -EBADF);
    is("a read of it", read(s, peer, 1), 0);
    close(s);
    m = master(peer);
    is("its number is given again", strcmp(peer, name), 0);
    close(m);
    close(m2);
    row("answers", wrong == base, "%ld differ", wrong - base, 0);
}

/* ---- s: the load ---- */

static int load_kid(void *arg)
{
    double end = now() + *(int *)arg;
    unsigned seed = getpid();
    long turns = 0;

    signal(SIGHUP, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    setsid();
    while (now() < end) {
        char name[32], buf[64];
        struct stat st;
        int m = master(name), s, t, g = getpgrp(), i, other = rand_r(&seed) % 24;

        if (m < 0) {
            continue;
        }
        s = rand_r(&seed) % 2 ? open(name, O_RDWR) : ioctl(m, TIOCGPTPEER, O_RDWR);
        t = open("/dev/tty", O_RDWR);
        if (s < 0) {
            printf("load: the own slave: errno %d\n", errno);
            return 1;
        }
        if (t < 0) {
            ioctl(s, TIOCSCTTY, 0);
        }
        ioctl(s, TIOCSPGRP, &g);
        fchmod(s, 0600 | (rand_r(&seed) & 077));
        fstat(s, &st);
        if (write(s, "one\n", 4) != 4 || read(m, buf, sizeof(buf)) != 5) {
            printf("load: the output did not come\n");
            return 1;
        }
        /* another's slave: its state may be any, and nothing may break */
        sprintf(name, "/dev/pts/%d", other);
        stat(name, &st);
        i = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (i >= 0) {
            ioctl(i, TIOCSCTTY, 0);
            ioctl(i, TIOCGPGRP, &g);
            chown(name, 0, rand_r(&seed) % 9);
        }
        if (rand_r(&seed) % 8 == 0 && ioctl(s, TIOCGSID, &g) == 0) {
            vhangup(); /* its own terminal, not the other's */
        }
        if (rand_r(&seed) % 2) {
            close(m);
            close(s);
        } else {
            close(s);
            close(m);
        }
        close(i);
        close(t);
        if (rand_r(&seed) % 4 == 0) {
            int pid = fork();

            if (pid == 0) {
                setsid();
                m = master(name);
                s = open(name, O_RDWR);
                _exit(0); /* a leader's end with its terminal open */
            }
            waitpid(pid, NULL, 0);
        }
        turns++;
    }
    __sync_fetch_and_add(&shared[0], (int)turns);
    return 0;
}

static void load(int seconds)
{
    int pids[12], i, bad = 0, m;
    char name[32];

    shared[0] = 0;
    for (i = 0; i < 12; i++) {
        pids[i] = kid(load_kid, &seconds);
    }
    for (i = 0; i < 12; i++) {
        bad += ended(pids[i]) != 0;
    }
    m = master(name);
    row("load", bad == 0 && shared[0] > 0 && strcmp(name, "/dev/pts/0") == 0,
        "%ld turns, the next pair is %ld", shared[0], m < 0 ? -1 : atoi(name + 9));
    close(m);
}

/* ---- the races ---- */

struct pair {
    char name[32];
    int m;
};

/* A process that leads a session of its own and has no terminal claims the
 * slave of `arg`, held at `shared[1]` when that is set by its number. */
static int claims(void *arg)
{
    struct pair *p = arg;
    int s, rc;

    setsid();
    s = open(p->name, O_RDWR | O_NOCTTY);
    if (shared[1] == getppid()) {
        shared[1] = 0;
        hold(1);
    } else {
        nap(10);
    }
    rc = ioctl(s, TIOCSCTTY, 0);
    if (rc == 0) {
        __sync_fetch_and_add(&shared[2], 1);
    }
    nap(120);
    return 0;
}

static void race_claim(void)
{
    struct pair p;
    int a, b;

    p.m = master(p.name);
    shared[1] = getpid();
    shared[2] = 0;
    a = kid(claims, &p);
    nap(3);
    b = kid(claims, &p);
    ended(a);
    ended(b);
    row("c two leaders claim", shared[2] == 1, "%ld leaders got the terminal", shared[2], 0);
    close(p.m);
}

static int opens_held(void *arg)
{
    struct pair *p = arg;
    int s, sid = 0;

    setsid();
    hold(2);
    s = open(p->name, O_RDWR);
    nap(60);
    if (ioctl(s, TIOCGSID, &sid) == 0 && sid == getpid()) {
        __sync_fetch_and_add(&shared[2], 1);
    }
    return 0;
}

static int claims_beside(void *arg)
{
    struct pair *p = arg;
    int s, sid = 0;

    setsid();
    s = open(p->name, O_RDWR | O_NOCTTY);
    shared[3] = 1;
    while (!shared[4]) {
        nap(1);
    }
    nap(10);
    if (ioctl(s, TIOCSCTTY, 0) == 0) {
        __sync_fetch_and_add(&shared[5], 1);
    }
    nap(100);
    if (ioctl(s, TIOCGSID, &sid) != 0 && shared[5]) {
        __sync_fetch_and_add(&shared[6], 1); /* it was given and taken away */
    }
    return 0;
}

static void race_bind(void)
{
    struct pair p;
    int a, b;

    p.m = master(p.name);
    shared[2] = shared[3] = shared[4] = shared[5] = shared[6] = 0;
    a = kid(claims_beside, &p);
    while (!shared[3]) {
        nap(1);
    }
    shared[4] = 1;
    b = kid(opens_held, &p);
    ended(a);
    ended(b);
    row("b an open claims", shared[6] == 0 && shared[2] + shared[5] == 1,
        "%ld terminals were taken from their session, %ld claims", shared[6],
        shared[2] + shared[5]);
    close(p.m);
}

static void *closes(void *arg)
{
    close(*(int *)arg);
    return NULL;
}

/* The pairs a devpts of at most `max` still takes. */
static int room(const char *dir, int max)
{
    char name[64];
    int fd[64], n, i;

    sprintf(name, "%s/ptmx", dir);
    for (n = 0; n <= max && (fd[n] = open(name, O_RDWR | O_NOCTTY)) >= 0; n++) {
    }
    for (i = 0; i < n; i++) {
        close(fd[i]);
    }
    return n;
}

static int devpts(const char *dir, const char *options)
{
    mkdir(dir, 0755);
    return mount("devpts", dir, "devpts", 0, options);
}

static void race_closes(void)
{
    pthread_t t;
    int m, s, n = -1, zero = 0, left;
    char name[64];

    devpts("/tmp/d", "newinstance,ptmxmode=0666,max=8");
    m = open("/tmp/d/ptmx", O_RDWR | O_NOCTTY);
    ioctl(m, TIOCGPTN, &n);
    ioctl(m, TIOCSPTLCK, &zero);
    sprintf(name, "/tmp/d/%d", n);
    s = open(name, O_RDWR | O_NOCTTY);
    hold(3);
    pthread_create(&t, NULL, closes, &s);
    nap(10);
    close(m);
    pthread_join(t, NULL);
    left = room("/tmp/d", 8);
    row("d both ends close", left == 8, "%ld pairs fit in a devpts of 8", left, 0);
    umount("/tmp/d");
}

static void *opens(void *arg)
{
    static int fd;

    fd = open(arg, O_RDWR | O_NOCTTY);
    return &fd;
}

static void race_open_close(void)
{
    pthread_t t;
    int m, n = -1, zero = 0, left, *fd;
    char name[64];

    devpts("/tmp/d", "newinstance,ptmxmode=0666,max=8");
    m = open("/tmp/d/ptmx", O_RDWR | O_NOCTTY);
    ioctl(m, TIOCGPTN, &n);
    ioctl(m, TIOCSPTLCK, &zero);
    sprintf(name, "/tmp/d/%d", n);
    hold(4);
    pthread_create(&t, NULL, opens, name);
    nap(10);
    close(m);
    pthread_join(t, (void **)&fd);
    if (*fd >= 0) {
        close(*fd);
    }
    left = room("/tmp/d", 8);
    row("o an open beside the close", left == 8, "%ld pairs fit in a devpts of 8", left, 0);
    umount("/tmp/d");
}

static int user_opens(void *arg)
{
    struct pair *p = arg;
    struct stat st;
    int fd;

    close(p->m); /* the fork's copy */
    as_user(1000);
    shared[3] = 1;
    while (!shared[4]) {
    }
    fd = open(p->name, O_RDWR | O_NOCTTY);
    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_uid != 1000) {
        shared[2] = 1;
    }
    return 0;
}

static void race_judged(void)
{
    struct pair p;
    int pid;

    p.m = master(p.name);
    chown(p.name, 1000, 5);
    shared[2] = shared[3] = shared[4] = 0;
    pid = kid(user_opens, &p);
    while (!shared[3]) {
        nap(1);
    }
    hold(5);
    shared[4] = 1;
    nap(10);
    close(p.m);
    p.m = master(p.name);
    chmod(p.name, 0600);
    ended(pid);
    row("j the number passes on", shared[2] == 0, "%ld opens of root's terminal by a user",
        shared[2], 0);
    close(p.m);
}

static int tty_opens(void *arg)
{
    struct pair *p = arg;
    struct stat st;
    int fd;

    close(p->m); /* the fork's copy */
    setsid();
    fd = open(p->name, O_RDWR); /* its terminal, which the parent then ends */
    close(fd);
    shared[3] = 1;
    while (!shared[4]) {
    }
    fd = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 4242) {
        shared[2] = 1;
    }
    return 0;
}

static void race_tty(void)
{
    struct pair p;
    int pid;

    p.m = master(p.name);
    shared[2] = shared[3] = shared[4] = 0;
    signal(SIGHUP, SIG_IGN);
    pid = kid(tty_opens, &p);
    while (!shared[3]) {
        nap(1);
    }
    hold(6);
    shared[4] = 1;
    nap(10);
    close(p.m);
    p.m = master(p.name);
    chown(p.name, 4242, 5);
    ended(pid);
    row("t /dev/tty's number passes on", shared[2] == 0,
        "%ld opens of another session's terminal by /dev/tty", shared[2], 0);
    close(p.m);
}

static int member(void *arg)
{
    int s = *(int *)arg, g;

    signal(SIGTTOU, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    setpgid(0, 0);
    g = getpgrp();
    shared[7] = g;
    hold(7);
    ioctl(s, TIOCSPGRP, &g);
    nap(100);
    return 0;
}

static int gives_up(void *arg)
{
    struct pair *p = arg;
    int s, pid;

    signal(SIGHUP, SIG_IGN);
    setsid();
    s = open(p->name, O_RDWR);
    pid = kid(member, &s);
    nap(10);
    ioctl(s, TIOCNOTTY, 0);
    shared[3] = 1;
    waitpid(pid, NULL, 0);
    return 0;
}

static int takes_over(void *arg)
{
    struct pair *p = arg;
    int s;

    setsid();
    s = open(p->name, O_RDWR | O_NOCTTY);
    while (!shared[3]) {
    }
    shared[5] = ioctl(s, TIOCSCTTY, 0);
    shared[6] = getpgrp();
    nap(100);
    return 0;
}

static void race_foreground(void)
{
    struct pair p;
    int a, b, g = 0;

    p.m = master(p.name);
    memset((void *)shared, 0, 64);
    shared[5] = -1;
    a = kid(takes_over, &p);
    b = kid(gives_up, &p);
    nap(80);
    ioctl(p.m, TIOCGPGRP, &g);
    row("g TIOCSPGRP beside the loss", shared[5] == 0 && g == shared[6],
        "group %ld is in front of a session whose own is %ld", g, shared[6]);
    ended(a);
    ended(b);
    close(p.m);
}

/* Fill the memory a pair of 29 KiB had with zeros: datagrams of that size. */
static int filled[8][2];

static void refill(void)
{
    static char zeros[29160];
    int i, j;

    for (i = 0; i < 8; i++) {
        socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, filled[i]);
        for (j = 0; j < 7; j++) {
            send(filled[i][0], zeros, sizeof(zeros) - 64 * j, 0);
        }
    }
}

/* The datagrams of `refill` that no longer are zeros. */
static int spoilt(void)
{
    static char got[29160];
    int i, n, bad = 0;

    for (i = 0; i < 8; i++) {
        while ((n = recv(filled[i][1], got, sizeof(got), 0)) > 0) {
            bad += got[0] != 0 || memcmp(got, got + 1, n - 1) != 0;
        }
        close(filled[i][0]);
        close(filled[i][1]);
    }
    return bad;
}

static int hangs_up(void *arg)
{
    struct pair *p = arg;
    int s;

    close(p->m); /* the fork's copy */
    signal(SIGHUP, SIG_IGN);
    setsid();
    s = open(p->name, O_RDWR);
    close(s);
    shared[3] = 1;
    while (!shared[4]) {
    }
    vhangup();
    return 0;
}

static void race_vhangup(void)
{
    struct pair p;
    int pid, bad;

    p.m = master(p.name);
    shared[3] = shared[4] = 0;
    pid = kid(hangs_up, &p);
    while (!shared[3]) {
        nap(1);
    }
    hold(8);
    shared[4] = 1;
    nap(5);
    close(p.m);
    nap(15); /* a grace period, after which the record is free */
    refill();
    ended(pid);
    bad = spoilt();
    row("v vhangup beside the close", bad == 0, "%ld datagrams were written over", bad, 0);
    close(p.m);
}

static int user_chmods(void *arg)
{
    struct pair *p = arg;

    as_user(1000);
    shared[3] = 1;
    while (!shared[4]) {
    }
    chmod(p->name, 0666);
    return 0;
}

static void race_mode(void)
{
    struct pair p;
    struct stat st;
    int pid;

    p.m = master(p.name);
    chown(p.name, 1000, 5);
    shared[3] = shared[4] = 0;
    pid = kid(user_chmods, &p);
    while (!shared[3]) {
        nap(1);
    }
    hold(9);
    shared[4] = 1;
    nap(10);
    chown(p.name, 0, 0);
    chmod(p.name, 0600);
    ended(pid);
    stat(p.name, &st);
    row("m chmod beside a chown", (st.st_mode & 0777) == 0600, "root's terminal has mode %lo",
        st.st_mode & 0777, 0);
    close(p.m);
}

static void race_umount(void)
{
    pthread_t t;
    int *fd, bad;

    bad = devpts("/dev/pts", "newinstance,ptmxmode=0666,max=8");
    hold(10);
    pthread_create(&t, NULL, opens, "/dev/ptmx");
    nap(10);
    bad |= umount("/dev/pts");
    pthread_join(t, (void **)&fd);
    row("u /dev/ptmx beside the umount", bad == 0 && *fd >= 0, "the open gave %ld, the umount %ld",
        *fd >= 0 ? 0 : -1, bad);
    if (*fd >= 0) {
        close(*fd);
    }
}

static void on_cpu(int n)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(n, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void *stats(void *arg)
{
    static struct stat st;
    static long rc;

    on_cpu(1); /* where its hold stands */
    rc = fstat(*(int *)arg, &st) == 0 ? major(st.st_rdev) : -1;
    return &rc;
}

static void race_walk(void)
{
    struct pair p[3];
    pthread_t t;
    long *rc;
    int i, s;

    for (i = 0; i < 3; i++) {
        p[i].m = master(p[i].name);
    }
    s = open(p[0].name, O_RDWR | O_NOCTTY);
    on_cpu(0);
    hold(11); /* on the first of the list, the pair made last */
    pthread_create(&t, NULL, stats, &s);
    nap(5);
    close(p[2].m);
    refill();
    pthread_join(t, (void **)&rc);
    spoilt();
    row("w a walk beside a close", *rc == 136, "an fstat of a slave gave the major number %ld", *rc,
        0);
    close(s);
    close(p[0].m);
    close(p[1].m);
}

static void race_most(void)
{
    pthread_t t;
    int *a, b;

    devpts("/tmp/d", "newinstance,ptmxmode=0666,max=1");
    hold(12);
    pthread_create(&t, NULL, opens, "/tmp/d/ptmx");
    nap(10);
    b = open("/tmp/d/ptmx", O_RDWR | O_NOCTTY);
    pthread_join(t, (void **)&a);
    row("n the most pairs", (*a >= 0) + (b >= 0) == 1, "%ld pairs in a devpts of 1",
        (*a >= 0) + (b >= 0), 0);
    close(*a);
    close(b);
    umount("/tmp/d");
}

int main(int argc, char **argv)
{
    const char *p = argc > 1 ? argv[1] : "f";
    static const struct {
        char c;
        void (*fn)(void);
    } parts[] = {{'f', answers},     {'c', race_claim},      {'b', race_bind},
                 {'d', race_closes}, {'o', race_open_close}, {'j', race_judged},
                 {'t', race_tty},    {'g', race_foreground}, {'v', race_vhangup},
                 {'m', race_mode},   {'u', race_umount},     {'w', race_walk},
                 {'n', race_most}};
    unsigned i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/tmp/d", 0755);
    if (strcspn(p, "fs") != 0) {
        hold(0); /* the terminal of the requests is made before any other */
    }
    for (; *p; p++) {
        if (*p == 's') {
            load(atoi(p + 2));
            for (p++; p[1] >= '0' && p[1] <= '9'; p++) {
            }
            continue;
        }
        without = isupper(*p);
        for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
            if (parts[i].c == tolower(*p)) {
                parts[i].fn();
                without = 0;
                if (*p != 'f') {
                    hold(0);
                }
            }
        }
    }
    printf("PTS %s\n", wrong ? "WRONG" : "OK");
    return 0;
}
