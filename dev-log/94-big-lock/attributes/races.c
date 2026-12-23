/*
 * races: each race of a listing, a truncation and a change of rights, forced
 * once with its protection off and once with it, on a kernel with the holds of
 * hold.py. Run as init with an empty ext2 as second disk; powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { LIST = 1, CUT = 2, PLAN = 4, SEQ = 8, WALK = 16, WRITER = 32 };

static char *shared; /* what the processes tell each other, a page */
static const char *what;
static int faults[2], met;
static int mfd, own_fd;

/* What a rival does before the held call begins. */
static void before(void)
{
    own_fd = strstr(what, "mapping") ? open("/e/m", O_RDWR) : -1;
}

static long ctl(int cmd, int off, int spot, int nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

/* Run `held`, which stops at the `nth` visit of `spot`, and `rival`, a process
 * made before, once it stands there; say whether the rival's calls ended before
 * the held call went on: 1, or 0 when they waited, or -1 when the held call
 * never came to the spot. Nothing here enters the kernel but by the switch
 * while the spot is held, since the held call may have the big lock. */
static int meet(int off, int spot, int nth, void (*held)(void), void (*rival)(void))
{
    volatile char *done = shared + 4000, *ready = shared + 4001, *over = shared + 4002;
    pid_t a, b;
    int st, early = 0;

    *done = *ready = *over = 0;
    ctl(1, off, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        before();
        *ready = 1;
        while (ctl(2, 0, 0, 0) != 1) {
            if (*over) {
                if (*over == 1) {
                    printf("races: %s: the rival never saw the hold\n", what);
                }
                fflush(stdout);
                _exit(0);
            }
        }
        rival();
        *done = 1;
        _exit(0);
    }
    while (!*ready) {
        ms(1);
    }
    a = fork();
    if (a == 0) {
        ctl(1, off, spot, nth);
        held();
        _exit(0);
    }
    while (ctl(2, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            *done = 1;
            *over = 2;
            waitpid(b, &st, 0);
            return -1;
        }
        __asm__ volatile("pause");
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = *done;
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    *over = 1;
    waitpid(b, &st, 0);
    ctl(1, 0, 0, 0);
    return early;
}

static void verdict(int off, int early, int wrong, const char *text)
{
    printf("races: %-28s protection %-3s the other call %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-"
           : early   ? "went on"
                     : "waited",
           early < 0 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           text);
    faults[off != 0] += wrong;
    met++;
}

static int put(const char *p, const char *text, int mode, int uid, int gid)
{
    int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);

    if (fd < 0 || write(fd, text, strlen(text)) < 0) {
        printf("races: %s: %s\n", p, strerror(errno));
    }
    fchown(fd, uid, gid);
    fchmod(fd, mode);
    close(fd);
    return 0;
}

/* ---- a listing beside a removal and a create ---- */

static char dir_of[32], long1[300], long2[300];
static int dfd;

static void list_held(void)
{
    char buf[2048];
    int n, at, used;

    n = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
    used = snprintf(shared, 2000, "%d%s%s:", n, n < 0 ? " " : "", n < 0 ? strerror(errno) : "");
    for (at = 0; at < n;) {
        struct dirent *e = (struct dirent *)(buf + at);

        used +=
            snprintf(shared + used, 2000 - used, " %.8s(%d)", e->d_name, (int)strlen(e->d_name));
        at += e->d_reclen;
    }
}

static void list_rival(void)
{
    int fd;

    unlinkat(dfd, long1, 0);
    unlinkat(dfd, "x1", 0);
    fd = openat(dfd, long2, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        printf("races: create: %s\n", strerror(errno));
    }
}

static void list(int off)
{
    static int round;
    char buf[300];
    int early, n;

    what = "list, removal and create";
    snprintf(dir_of, sizeof(dir_of), "/e/l%d", round++);
    mkdir(dir_of, 0755);
    dfd = open(dir_of, O_RDONLY | O_DIRECTORY);
    memset(long1, 'n', 200);
    memset(long2, 'x', 210);
    close(openat(dfd, "p", O_CREAT | O_RDWR, 0644));
    close(openat(dfd, long1, O_CREAT | O_RDWR, 0644));
    close(openat(dfd, "x1", O_CREAT | O_RDWR, 0644));
    close(openat(dfd, "z", O_CREAT | O_RDWR, 0644));
    n = syscall(SYS_getdents64, dfd, buf, sizeof(buf));
    if (n != 296) {
        printf("races: the first listing gave %d bytes\n", n);
    }
    early = meet(off, 1, 1, list_held, list_rival);
    verdict(off, early, shared[0] == '-', shared);
    close(dfd);
}

/* ---- a truncation beside a mapping ---- */

static char *map;
static int by_fd;

static void cut_held(void)
{
    int rc = by_fd ? ftruncate(mfd, 0) : truncate("/e/m", 0);

    if (rc != 0) {
        printf("races: truncate: %s\n", strerror(errno));
    }
}

static void cut_rival(void)
{
    ftruncate(own_fd, 8192);
    shared[0] = map[4096];
    map[4096] = 'B';
}

static void cut(int off, int fd)
{
    char text[100], page[8192], now = '?';
    int early;

    by_fd = fd;
    what = fd ? "ftruncate and a mapping" : "truncate and a mapping";
    memset(page, 'A', sizeof(page));
    unlink("/e/m");
    mfd = open("/e/m", O_CREAT | O_RDWR, 0644);
    write(mfd, page, sizeof(page));
    map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    page[0] = map[0] + map[4096];
    early = meet(off, fd ? 3 : 2, 1, cut_held, cut_rival);
    msync(map, 8192, MS_SYNC);
    pread(mfd, &now, 1, 4096);
    snprintf(text, sizeof(text),
             "the grown page read %d, the store after it is %d there and %d in the file", shared[0],
             map[4096], now);
    verdict(off, early, shared[0] != 0 || map[4096] != 'B' || now != 'B', text);
    munmap(map, 8192);
    close(mfd);
}

/* ---- a change of the owner beside a change of the mode ---- */

static void plan_held(void)
{
    chown("/e/c", 0, 0);
}

static void plan_rival(void)
{
    setgroups(0, NULL);
    setgid(1000);
    setuid(1000);
    shared[0] = chmod("/e/c", 04755) == 0 ? 0 : errno;
}

static void plan(int off)
{
    struct stat st;
    char text[100];
    int early;

    what = "chown and the owner's chmod";
    put("/e/c", "c", 0755, 1000, 1000);
    early = meet(off, 4, 1, plan_held, plan_rival);
    stat("/e/c", &st);
    snprintf(text, sizeof(text), "chmod answered %d, the file is %o of %d", shared[0],
             (unsigned)st.st_mode & 07777, (int)st.st_uid);
    verdict(off, early, (st.st_mode & 04000) && st.st_uid == 0, text);
}

/* ---- a change of rights beside an exec and an open ---- */

static void exec_held(void)
{
    char *argv[] = {"prog", "euid", NULL};

    setgroups(0, NULL);
    setgid(2000);
    setuid(2000);
    execve("/e/prog", argv, argv + 1);
    shared[0] = 1;
}

static void exec_rival(void)
{
    chown("/e/prog", 0, 0);
}

static void copy(const char *from, const char *to)
{
    static char buf[65536];
    int a = open(from, O_RDONLY), b = open(to, O_CREAT | O_RDWR | O_TRUNC, 0755), n;

    while ((n = read(a, buf, sizeof(buf))) > 0) {
        write(b, buf, n);
    }
    close(a);
    close(b);
}

static void exec_race(int off, int nth)
{
    char text[100], line[16] = "";
    int early, fd;

    what = "chown and an exec";
    unlink("/e/euid");
    fd = open("/e/euid", O_CREAT | O_RDWR | O_TRUNC, 0666);
    fchmod(fd, 0666);
    chown("/e/prog", 1000, 1000);
    chmod("/e/prog", 04755);
    early = meet(off, 5, nth, exec_held, exec_rival);
    if (early < 0) {
        close(fd);
        return;
    }
    read(fd, line, sizeof(line) - 1);
    close(fd);
    snprintf(text, sizeof(text), "look %d, the program of user 1000, started by 2000, ran as %s",
             nth, line);
    verdict(off, early, line[0] == '0', text);
}

static void open_held(void)
{
    gid_t g = 200;
    int fd;

    setgroups(1, &g);
    setgid(1000);
    setuid(1000);
    fd = open("/e/o", O_RDWR);
    shared[0] = fd >= 0 ? 0 : errno;
}

static void open_rival(void)
{
    chown("/e/o", 1000, 200);
}

static void open_race(int off, int nth)
{
    char text[100];
    int early;

    what = "chown and an open";
    unlink("/e/o");
    put("/e/o", "o", 060, 0, 100);
    early = meet(off, 6, nth, open_held, open_rival);
    if (early < 0) {
        return;
    }
    snprintf(text, sizeof(text), "look %d, open answered %d, refused before and after the change",
             nth, shared[0]);
    verdict(off, early, shared[0] == 0, text);
}

/* ---- a change by path beside a rename over it ---- */

static void walk_held(void)
{
    chmod("/e/f", 0600);
}

static void walk_rival(void)
{
    rename("/e/g", "/e/f");
}

static void walk(int off)
{
    struct stat a, b;
    char text[100];
    int early;

    what = "chmod and a rename over it";
    unlink("/e/f");
    unlink("/e/old");
    put("/e/f", "f", 0644, 0, 0);
    put("/e/g", "g", 0644, 0, 0);
    link("/e/f", "/e/old");
    early = meet(off, 7, 1, walk_held, walk_rival);
    stat("/e/old", &a);
    stat("/e/f", &b);
    snprintf(text, sizeof(text), "the file replaced is %o, the one there now %o",
             (unsigned)a.st_mode & 07777, (unsigned)b.st_mode & 07777);
    verdict(off, early, (b.st_mode & 07777) != 0600, text);
}

/* ---- a change of attributes beside a remount read-only ---- */

static const char *place;

static void store_held(void)
{
    shared[0] = chown(place, 5, 5) == 0 ? 0 : errno;
}

static void store_rival(void)
{
    int bind = place[1] == 'b';

    shared[1] = mount(NULL, bind ? "/b" : "/e", NULL, MS_REMOUNT | MS_RDONLY | (bind ? MS_BIND : 0),
                      NULL) == 0
                    ? 0
                    : errno;
}

static void store(int off, const char *path)
{
    struct stat st;
    char text[100];
    int early, bind = path[1] == 'b';

    what = bind ? "chown and a bind read-only" : "chown and a volume read-only";
    place = path;
    unlink("/e/s");
    put("/e/s", "s", 0644, 0, 0);
    early = meet(off, 8, 1, store_held, store_rival);
    stat("/e/s", &st);
    mount(NULL, bind ? "/b" : "/e", NULL, MS_REMOUNT | (bind ? MS_BIND : 0), NULL);
    snprintf(text, sizeof(text), "chown answered %d, the remount %d, the owner is %d", shared[0],
             shared[1], (int)st.st_uid);
    verdict(off, early, early == 1 && shared[1] == 0 && shared[0] == 0, text);
}

int main(int argc, char **argv)
{
    int i, n;

    if (argc > 1 && strcmp(argv[1], "euid") == 0) {
        char line[16];
        int fd = open("/e/euid", O_WRONLY);

        write(fd, line, snprintf(line, sizeof(line), "%d", (int)geteuid()));
        return 0;
    }
    mkdir("/e", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) {
        printf("races: ext2: %s\n", strerror(errno));
    }
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    copy("/sbin/init", "/e/prog");
    mkdir("/b", 0755);
    mount("/e", "/b", NULL, MS_BIND, NULL);
    for (i = 0; i < 2; i++) {
        int on = i; /* first off, then on */

        cut(on ? 0 : CUT, 0);
        cut(on ? 0 : CUT, 1);
        plan(on ? 0 : PLAN);
        for (n = 1; n <= 12; n++) {
            exec_race(on ? 0 : SEQ, n);
        }
        for (n = 1; n <= 12; n++) {
            open_race(on ? 0 : SEQ, n);
        }
        walk(on ? 0 : WALK);
        store(on ? 0 : WRITER, "/b/s");
        store(on ? 0 : WRITER, "/e/s");
    }
    list(0);
    list(LIST); /* last, since it marks the volume as damaged */
    printf("races: %d rows, %d wrong with the protections, %d without\n", met, faults[0],
           faults[1]);
    printf("races: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
