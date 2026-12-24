/*
 * races: six races that the last takes of the big lock on files kept shut,
 * each forced once on a kernel with the holds of hold.py. The word `off` on the
 * kernel's line takes the protection of each away. Process 1 of a guest; writes
 * /out and powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fuse.h"

static volatile int done, ready, over, held_done, counted;
static int race_off, race_spot, taken_off;
static long ra, rb; /* the answers of the two */

static long ctl(int cmd, long off, long spot)
{
    return prctl(0x52414346, cmd, off, spot, 0);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static void on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static long got(long r)
{
    return r < 0 ? -errno : r;
}

/* Wait until a record has been freed, 300 ms at most. */
static void till_freed(void)
{
    int i;

    for (i = 0; i < 300 && !ctl(20, 0, 0); i++) {
        ms(1);
    }
}

static void *rival_main(void *arg)
{
    on(1);
    ready = 1;
    while (ctl(2, 0, 0) != 1) {
        if (over) {
            return NULL;
        }
    }
    ctl(11, 0, 0);
    while (!counted && !over) {
    }
    ((void (*)(void))(uintptr_t)arg)();
    done = 1;
    return NULL;
}

static void *held_main(void *arg)
{
    on(2);
    ctl(1, race_off, race_spot);
    ((void (*)(void))(uintptr_t)arg)();
    held_done = 1;
    return NULL;
}

/* Run `held`, stopped at `spot`, and `rival` once it stands there: 1 when the
 * rival's calls ended before the held one went on, 0 when they waited, -1 when
 * the held call never came to the spot. */
static int meet(int off, int spot, void (*held)(void), void (*rival)(void))
{
    pthread_t a, b;
    int early = 0, i;

    on(0);
    done = ready = over = held_done = counted = 0;
    ra = rb = 0;
    race_off = off;
    race_spot = spot;
    ctl(1, off, 0);
    pthread_create(&b, NULL, rival_main, (void *)(uintptr_t)rival);
    while (!ready) {
        ms(1);
    }
    pthread_create(&a, NULL, held_main, (void *)(uintptr_t)held);
    while (ctl(2, 0, 0) != 1) {
        if (held_done && ctl(2, 0, 0) != 1) {
            printf("races: unmet: the hold is in state %ld, the call gave %ld\n", ctl(2, 0, 0), ra);
            over = 1;
            pthread_join(a, NULL);
            pthread_join(b, NULL);
            return -1;
        }
    }
    ctl(11, 0, 0);
    counted = 1;
    while (ctl(2, 0, 0) == 1 && !early) {
        early = done && ctl(2, 0, 0) == 1;
    }
    ctl(3, 0, 0);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    for (i = 0; i < 1000 && !ctl(20, 0, 0); i++) {
        ms(1);
    }
    return early;
}

static void verdict(const char *what, int early, int wrong, const char *text)
{
    printf("races: %-30s protection %-3s the other %-8s %-5s %s\n", what, taken_off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", text);
    fflush(stdout);
    sync();
}

static void freed(const char *what, int early)
{
    char text[120];
    long bad = ctl(14, 0, 0);

    snprintf(text, sizeof(text), "%s, freed since: %s; answers %ld %ld",
             bad ? "freed under the call" : "kept for the call", ctl(20, 0, 0) ? "yes" : "no", ra, rb);
    verdict(what, early, bad != 0, text);
}

/* ---- A connection of FUSE ends beside a lookup of it and a read ---- */

static char conn[80];
static int waiting;

static void find_conn(void)
{
    struct stat st;

    ra = got(stat(conn, &st));
}

static void read_conn(void)
{
    char b[16];

    ra = got(pread(waiting, b, sizeof(b), 0));
}

static void end_fuse(void)
{
    rb = got(umount2("/m/f", MNT_DETACH));
    till_freed();
}

static pid_t with_conn(struct fctl *c)
{
    struct dirent *d;
    pid_t pid;
    DIR *dir;

    memset(c, 0, sizeof(*c));
    pid = fstart("/m/f", c);
    dir = opendir("/sys/fs/fuse/connections");
    conn[0] = 0;
    while (dir && (d = readdir(dir))) {
        if (d->d_name[0] != '.') {
            snprintf(conn, sizeof(conn), "/sys/fs/fuse/connections/%s", d->d_name);
        }
    }
    if (dir) {
        closedir(dir);
    }
    if (!conn[0]) {
        printf("races: no connection is listed\n");
    }
    return pid;
}

static void race_fuse(void)
{
    struct fctl *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char path[96], b[16];
    struct stat st;
    pid_t pid;
    int early;

    pid = with_conn(c);
    early = meet(taken_off ? 1 : 0, 1, find_conn, end_fuse);
    freed("a connection found, and ended", early);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    printf("races: its name afterwards: %ld\n", got(stat(conn, &st)));
    pid = with_conn(c);
    snprintf(path, sizeof(path), "%s/waiting", conn);
    waiting = open(path, O_RDONLY);
    early = meet(taken_off ? 2 : 0, 2, read_conn, end_fuse);
    freed("a connection read, and ended", early);
    printf("races: a read of the file afterwards: %ld\n", got(pread(waiting, b, sizeof(b), 0)));
    close(waiting);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* ---- A terminal closes beside a listing ---- */

static int master;

static void list_pts(void)
{
    DIR *d = opendir("/dev/pts");
    struct dirent *e;

    while (d && (e = readdir(d))) {
        ra += e->d_name[0] >= '0' && e->d_name[0] <= '9';
    }
    if (d) {
        closedir(d);
    }
}

static void close_pts(void)
{
    rb = got(close(master));
    till_freed();
}

static void race_pts(void)
{
    int early;

    master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (master < 0) {
        printf("races: ptmx: %s\n", strerror(errno));
    }
    early = meet(taken_off ? 4 : 0, 3, list_pts, close_pts);
    freed("a terminal listed, and closed", early);
}

/* ---- The owner of a record lock ends beside F_GETLK ---- */

static pid_t owner;
static int lockfd;

static void get_lock(void)
{
    struct flock l;

    memset(&l, 0, sizeof(l));
    l.l_type = F_WRLCK;
    ra = got(fcntl(lockfd, F_GETLK, &l));
    if (ra == 0) {
        ra = l.l_type == F_UNLCK ? -1 : l.l_pid;
    }
}

static void end_owner(void)
{
    kill(owner, SIGKILL);
    rb = waitpid(owner, NULL, 0) == owner ? 0 : got(-1);
    till_freed();
}

static void race_lock(void)
{
    char text[120];
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0) { /* threads are made in the namespace of their process alone */
        unshare(CLONE_NEWPID);
        pid = fork();
        if (pid != 0) {
            waitpid(pid, NULL, 0);
            _exit(0);
        }
    }
    if (pid == 0) {
        volatile int *locked = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        struct flock l;
        int early;
        long bad;

        lockfd = open("/lock", O_RDWR | O_CREAT, 0644);
        owner = fork();
        if (owner == 0) {
            memset(&l, 0, sizeof(l));
            l.l_type = F_WRLCK;
            *locked = fcntl(lockfd, F_SETLK, &l) == 0 ? 1 : -1;
            for (;;) {
                pause();
            }
        }
        while (!*locked) {
            ms(1);
        }
        early = meet(taken_off ? 8 : 0, 4, get_lock, end_owner);
        bad = ctl(14, 0, 0);
        snprintf(text, sizeof(text), "%s, freed since: %s; pid %ld, the owner's %d",
                 bad ? "freed under the call" : "kept for the call", ctl(20, 0, 0) ? "yes" : "no", ra, owner);
        verdict("a lock's owner named, and ended", early, bad != 0 || (ra != owner && ra != 0), text);
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

/* ---- Two pipes of one user grow to the user's limit ---- */

static int pa[2], pb[2];

static void grow_a(void) { ra = got(fcntl(pa[0], F_SETPIPE_SZ, 131072)); }
static void grow_b(void) { rb = got(fcntl(pb[0], F_SETPIPE_SZ, 131072)); }

static void race_pipes(void)
{
    char text[120];
    pid_t pid;
    int f = open("/proc/sys/fs/pipe-user-pages-soft", O_WRONLY);

    if (f < 0 || write(f, "56", 2) != 2) {
        printf("races: pipe-user-pages-soft: %s\n", strerror(errno));
    }
    close(f);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        int early;

        if (setgid(1000) || setuid(1000) || pipe(pa) || pipe(pb)) {
            printf("races: a user's pipes: %s\n", strerror(errno));
        }
        early = meet(taken_off ? 16 : 0, 5, grow_a, grow_b);
        snprintf(text, sizeof(text), "of 56 pages the user has %d; answers %ld %ld",
                 (fcntl(pa[0], F_GETPIPE_SZ) + fcntl(pb[0], F_GETPIPE_SZ)) / 4096, ra, rb);
        verdict("two pipes grow to one limit", early, ra > 0 && rb > 0, text);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

/* ---- Two first mounts of pstore ---- */

static const char *type;
static char at[2][32];

static void mount_a(void) { ra = got(mount("a", at[0], type, 0, 0)); }
static void mount_b(void) { rb = got(mount("b", at[1], type, 0, 0)); }

static void race_first(const char *name, int bit, int spot)
{
    struct stat a, b;
    char text[120];
    int early;

    type = name;
    snprintf(at[0], sizeof(at[0]), "/m/%s0", name);
    snprintf(at[1], sizeof(at[1]), "/m/%s1", name);
    mkdir(at[0], 0755);
    mkdir(at[1], 0755);
    early = meet(taken_off ? bit : 0, spot, mount_a, mount_b);
    stat(at[0], &a);
    stat(at[1], &b);
    snprintf(text, sizeof(text), "made %s; devices %lx %lx, inodes %lu %lu; answers %ld %ld",
             ctl(14, 0, 0) ? "twice" : "once", (long)a.st_dev, (long)b.st_dev, (long)a.st_ino,
             (long)b.st_ino, ra, rb);
    verdict(name, early, ctl(14, 0, 0) != 0, text);
    ra = got(umount(at[0]));
    rb = got(umount(at[1]));
    printf("races: %s: umounts %ld %ld\n", name, ra, rb);
}

int main(void)
{
    static char line[4096];
    int f;

    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/dev/pts", 0755);
    mount("pts", "/dev/pts", "devpts", 0, 0);
    f = open("/proc/cmdline", O_RDONLY);
    if (f >= 0) {
        (void)!read(f, line, sizeof(line) - 1);
        close(f);
    }
    taken_off = strstr(line, "race=off") != NULL;
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(f, 1);
    dup2(f, 2);
    mkdir("/m", 0755);
    if (mount("c", "/sys/fs/fuse/connections", "fusectl", 0, 0)) {
        printf("races: fusectl: %s\n", strerror(errno));
    }
    race_fuse();
    race_pts();
    race_pipes();
    race_lock();
    race_first("pstore", 32, 6);
    printf("races: fusectl: umount %ld\n", got(umount("/sys/fs/fuse/connections")));
    printf("races: end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
