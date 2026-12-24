/*
 * share.c: process 1 that races threads which share a working directory and a
 * root (CLONE_FS) with every kind of call that starts there: chdir, chroot,
 * removal and unmount of the directory, moves of its mount and pivot_root.
 * Words: secs=N for each race, and the races to leave out as no-NAME.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MS_MOVE
#define MS_MOVE 8192
#endif
#define SYS_OPENAT2 437
#define SYS_OPEN_TREE 428
#ifdef __x86_64__
#define SYS_PIVOT 155
#else
#define SYS_PIVOT 217
#endif
struct how { uint64_t flags, mode, resolve; };

static char line[4096];
static double secs = 1;
static int word(const char *w) { return strstr(line, w) != 0; }
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void put(const char *path, const char *text)
{
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0 || write(f, text, strlen(text)) < 0) printf("put %s: %d\n", path, errno);
    close(f);
}

/* What the threads of one race share. */
struct race {
    volatile int stop;
    volatile unsigned long done, wrong, away;
    char first[200];
    char dirs[8][300]; /* the paths getcwd may give */
    ino_t ino[8];
    int ndirs, gone_ok, odd_paths, proc;
};
static struct race *R;
static void bad(const char *what, long got)
{
    if (__sync_fetch_and_add(&R->wrong, 1) == 0) snprintf(R->first, sizeof(R->first), "%s: %ld", what, got);
}
static void must(const char *what, long got, long want)
{
    __sync_fetch_and_add(&R->done, 1);
    if (got == want) return;
    if (R->gone_ok && got == -ENOENT) { __sync_fetch_and_add(&R->away, 1); return; }
    bad(what, got);
}
static void letter(const char *what, int f)
{
    char c = 0;
    long rc = f < 0 ? -errno : read(f, &c, 1) == 1 && c >= 'a' && c <= 'h' ? 0 : -1000 - c;
    must(what, rc, 0);
    if (f >= 0) close(f);
}
static void a_dir(const char *what, long rc, ino_t ino)
{
    int i;
    if (rc < 0) { must(what, rc, 0); return; }
    for (i = 0; i < R->ndirs && R->ino[i] != ino; i++) {}
    must(what, i < R->ndirs || R->odd_paths ? 0 : (long)ino, 0);
}
static void a_path(const char *what, char *p)
{
    int i;
    char *d = strstr(p, " (deleted)");
    if (d) *d = 0;
    for (i = 0; i < R->ndirs && strcmp(R->dirs[i], p); i++) {}
    must(what, i < R->ndirs || R->odd_paths ? 0 : -2000, 0);
    if (i == R->ndirs && !R->odd_paths && R->wrong == 1) snprintf(R->first, sizeof(R->first), "%s: '%.150s'", what, p);
}
static long ret(long r) { return r < 0 ? -errno : 0; }
#define OPS 17
static void rel(int op)
{
    struct how h = {O_RDONLY, 0, 0};
    struct stat st;
    char b[5000], s[32];
    int f, n;
    struct sockaddr_un sa = {AF_UNIX, "me"};

    switch (op) {
    case 0: letter("open", open("me", O_RDONLY)); break;
    case 1: f = R->gone_ok ? open("me", O_RDWR) : open("me", O_RDWR | O_CREAT, 0644); if (f >= 0 || errno != ETXTBSY) letter("open rw creat", f); break;
    case 2: h.resolve = 8; letter("openat2 beneath", syscall(SYS_OPENAT2, AT_FDCWD, "me", &h, sizeof(h))); break;
    case 3: h.resolve = 16; letter("openat2 in root", syscall(SYS_OPENAT2, AT_FDCWD, "/s/../me", &h, sizeof(h))); break;
    case 4: letter("open s/..", open("s/../me", O_RDONLY)); break;
    case 5: must("stat ..", ret(stat("..", &st)), 0); break;
    case 6: if (getcwd(b, sizeof(b))) a_path("getcwd", b); else must("getcwd", -errno, 0); break;
    case 7: n = readlinkat(R->proc, "self/cwd", b, sizeof(b) - 1); if (n > 0) { b[n] = 0; a_path("readlink cwd", b); } else must("readlink cwd", -errno, 0); break;
    case 8: must("stat proc cwd me", ret(fstatat(R->proc, "self/cwd/me", &st, 0)), 0); break;
    case 9: f = open(".", O_PATH | O_DIRECTORY); n = f < 0 ? -errno : fstat(f, &st); a_dir("open .", n, st.st_ino); if (f >= 0) close(f); break;
    case 10: must("umount me", ret(umount2("me", 0)), -EINVAL); break;
    case 11: n = ret(fstatat(AT_FDCWD, "", &st, AT_EMPTY_PATH)); a_dir("stat empty", n, st.st_ino); break;
    case 12: f = inotify_init1(0); must("watch", inotify_add_watch(f, "me", IN_MODIFY) > 0 ? 0 : -errno, 0); close(f); break;
    case 13: f = syscall(SYS_OPEN_TREE, AT_FDCWD, "me", 0); letter("open_tree", f < 0 ? f : 0 * f + open((sprintf(s, "/proc/self/fd/%d", f), R->odd_paths ? "me" : s), O_RDONLY)); if (f >= 0) close(f); break;
    case 14: f = syscall(SYS_OPEN_TREE, AT_FDCWD, "", AT_EMPTY_PATH); n = f < 0 ? -errno : fstat(f, &st); a_dir("open_tree empty", n, st.st_ino); if (f >= 0) close(f); break;
    case 15: n = ret(syscall(SYS_swapon, "me", 0)); must("swapon", n == -EIO || n == -ETXTBSY ? -EINVAL : n, -EINVAL); break;
    case 16: f = socket(AF_UNIX, SOCK_STREAM, 0); must("connect", ret(connect(f, (void *)&sa, sizeof(sa))), -ECONNREFUSED); close(f); break;
    }
}
static void *rels(void *a)
{
    unsigned i = (unsigned)(uintptr_t)a * 5;
    while (!R->stop) rel(i++ % OPS);
    return 0;
}
static void *absolutes(void *a)
{
    unsigned i = (unsigned)(uintptr_t)a * 3;
    struct how h = {O_RDONLY, 0, 0};
    struct stat st;
    char b[300];
    int n;

    while (!R->stop) {
        switch (i++ % 8) {
        case 0: letter("open /", open("/id", O_RDONLY)); break;
        case 1: letter("open / rw creat", open("/id", O_RDWR | O_CREAT, 0644)); break;
        case 2: letter("open /..", open("/../id", O_RDONLY)); break;
        case 3: letter("open /s/..", open("/s/../id", O_RDONLY)); break;
        case 4: letter("open link", open("/l", O_RDONLY)); break;
        case 5: letter("openat2 /", syscall(SYS_OPENAT2, AT_FDCWD, "/l", &h, sizeof(h))); break;
        case 6: must("umount /id", ret(umount2("/id", 0)), -EINVAL); break;
        case 7: n = readlinkat(R->proc, "self/root", b, sizeof(b) - 1); must("readlink root", n > 0 ? 0 : -errno, 0);
            must("stat proc root", ret(fstatat(R->proc, "self/root/id", &st, 0)), 0); break;
        }
    }
    return 0;
}
static struct race *fresh(void)
{
    struct race *r = mmap(0, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    r->proc = open("/proc", O_PATH | O_DIRECTORY);
    return r;
}
static void add_dir(const char *p)
{
    struct stat st;
    if (stat(p, &st) != 0) printf("stat %s: %d\n", p, errno);
    strcpy(R->dirs[R->ndirs], p);
    R->ino[R->ndirs++] = st.st_ino;
}
static void furnish(const char *d, const char *text)
{
    char p[400];
    mkdir(d, 0755);
    sprintf(p, "%s/me", d); put(p, text);
    sprintf(p, "%s/id", d); put(p, text);
    sprintf(p, "%s/s", d); mkdir(p, 0755);
    sprintf(p, "%s/l", d); symlink("/id", p);
}
static void tell(const char *name, unsigned long rounds)
{
    printf("%s: rounds=%lu calls=%lu away=%lu wrong=%lu %s\n", name, rounds, R->done, R->away, R->wrong, R->first);
    fflush(stdout);
}
#define THREADS 5
static pthread_t th[THREADS];
static void begin(void *(*f)(void *)) { long i; for (i = 0; i < THREADS; i++) pthread_create(&th[i], 0, f, (void *)i); }
static void end(void) { int i; R->stop = 1; for (i = 0; i < THREADS; i++) pthread_join(th[i], 0); }

static char longdir[300];
static void cwds(void)
{
    double t = now() + secs;
    unsigned long n = 0;

    add_dir("/t/a"); add_dir(longdir); add_dir("/ext/c"); add_dir("/ext/deep/er/d");
    chdir("/t/a");
    begin(rels);
    while (now() < t) { int i; for (i = 0; i < R->ndirs; i++, n++) if (chdir(R->dirs[i])) bad("chdir", -errno); }
    end();
    tell("cwd", n);
}
/* The directory is one whose type counts its holds under the big lock. */
static void *peers(void *a)
{
    char b[300], p[32];
    struct stat st;
    int pid = (int)(uintptr_t)a, n;

    while (!R->stop) {
        sprintf(p, "%d/cwd", pid);
        n = readlinkat(R->proc, p, b, sizeof(b) - 1); must("peer readlink", n > 0 ? 0 : -errno, 0);
        must("peer stat", ret(fstatat(R->proc, p, &st, 0)), 0);
        sprintf(p, "%d/fd/77", pid);
        must("peer fd", ret(fstatat(R->proc, p, &st, 0)), 0);
        sprintf(p, "%d/fd/77/", pid);
        must("peer fd/", ret(fstatat(R->proc, p, &st, 0)), 0);
        must("stat .", ret(stat(".", &st)), 0);
        n = open(".", O_PATH); must("open .", n < 0 ? -errno : 0, 0); close(n);
    }
    return 0;
}
static void debugs(void)
{
    double t = now() + secs;
    unsigned long n = 0;
    int i, f = open("/sys/kernel/debug", O_RDONLY | O_DIRECTORY);

    if (f < 0) { printf("dbg: no debugfs %d\n", errno); return; }
    dup2(f, 77);
    for (i = 0; i < THREADS; i++) pthread_create(&th[i], 0, peers, (void *)(uintptr_t)getpid());
    while (now() < t) { if (chdir("/sys/kernel/debug") || chdir("/dev/mqueue") || chdir("/proc/self") || chdir("/sys/class") || chdir("/dev") || chdir("/t/a")) bad("chdir", -errno); n++; if (n % 16 == 0 && fork() == 0) { struct stat st; _exit(stat(".", &st) != 0); } while (waitpid(-1, 0, WNOHANG) > 0) {} }
    end();
    tell("dbg", n);
}
static void gone(void)
{
    double t = now() + secs;
    unsigned long n = 0;
    char d[340];

    R->gone_ok = R->odd_paths = 1;
    begin(rels);
    while (now() < t) {
        const char *top = n % 3 == 0 ? "/ext" : n % 3 == 1 ? "/t" : longdir;
        sprintf(d, "%s/x%lu", top, n);
        if (mkdir(d, 0755) || chdir(d)) bad("mkdir chdir", -errno);
        if (rmdir(d)) bad("rmdir", -errno);
        n++;
    }
    chdir("/");
    end();
    tell("gone", n);
}
static void mounts(void)
{
    double t = now() + secs;
    unsigned long n = 0;
    double u;
    int tries;

    mkdir("/t/m", 0755);
    R->odd_paths = 1;
    chdir("/t/a");
    begin(rels);
    while (now() < t) {
        if (mount("m", "/t/m", "tmpfs", 0, "")) { bad("mount", -errno); break; }
        furnish("/t/m", "h");
        if (chdir("/t/m") || chdir("/t/a")) bad("chdir", -errno);
        for (tries = 0, u = now() + 2; umount2("/t/m", 0) != 0; tries++) if (errno != EBUSY || now() > u) { bad("umount", -errno); umount2("/t/m", MNT_DETACH); break; } else sched_yield();
        n++;
    }
    end();
    tell("um", n);
}
static void roots(void)
{
    double t = now() + secs;
    unsigned long n = 0;
    int a, b;

    furnish("/t/r1", "a"); furnish("/ext/r2", "b");
    a = open("/t/r1", O_PATH | O_DIRECTORY); b = open("/ext/r2", O_PATH | O_DIRECTORY);
    fchdir(a); chroot(".");
    begin(absolutes);
    while (now() < t) { if (fchdir(b) || chroot(".") || fchdir(a) || chroot(".")) bad("chroot", -errno); n++; }
    end();
    tell("root", n);
}

/* Rounds of two processes: the mover changes the mounts once a round while
 * the threads of the other chdir, and then both stand still for the look. */
struct meet { volatile unsigned go, here[4]; volatile int over, ready; };
static struct meet *M;
static void each_wait(unsigned round) { unsigned s = 0; while (M->go < round && !M->over) if (++s > 200) sched_yield(); }
static void all_wait(int who, int n, unsigned round)
{
    int i; unsigned s = 0;
    for (i = 0; i < n; i++) while (i != who && M->here[i] < round && !M->over) if (++s > 200) sched_yield();
}
static int fd_in, fd_out;
static void *wander(void *a)
{
    unsigned round, i; int me = (int)(uintptr_t)a;
    for (round = 1; ; round++) {
        each_wait(round);
        if (M->over) return 0;
        if (word("once")) { if (me == 1 && (fchdir(fd_out) || fchdir(fd_in))) bad("fchdir", -errno); M->here[me] = round; continue; }
        for (i = 0; i < 3 + round * 13 % 300; i++) if (fchdir(i % 2 ? fd_out : fd_in)) bad("fchdir", -errno);
        if (fchdir(round / 2 % 2 ? fd_out : fd_in)) bad("fchdir", -errno);
        M->here[me] = round;
    }
}
static int may_be_out;
static int look(void)
{
    struct stat a, b; char p[5000];
    if (stat(".", &a)) { bad("look .", -errno); return 0; }
    if (!getcwd(p, sizeof(p)) || p[0] != '/') { if (may_be_out) return 0; int e = errno, n = readlinkat(R->proc, "self/cwd", p, 150); p[n > 0 ? n : 0] = 0; if (__sync_fetch_and_add(&R->wrong, 1) == 0) snprintf(R->first, 199, "getcwd %d, link '%s'", e, p); return 0; }
    if (stat(p, &b)) { if (__sync_fetch_and_add(&R->wrong, 1) == 0) snprintf(R->first, 199, "stale path '%.150s': %d", p, errno); return 0; }
    __sync_fetch_and_add(&R->done, 1);
    if (a.st_ino != b.st_ino || a.st_dev != b.st_dev) if (__sync_fetch_and_add(&R->wrong, 1) == 0) snprintf(R->first, 199, "other directory '%.150s'", p);
    return 1;
}
static void moves(void)
{
    double t;
    unsigned round = 0;
    int child;

    M = mmap(0, sizeof(*M), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (unshare(CLONE_NEWNS) || mount(0, "/", 0, MS_REC | MS_PRIVATE, 0)) printf("unshare: %d\n", errno);
    mkdir("/t/p1", 0755); mkdir("/t/p2", 0755); mount("p", "/t/p1", "tmpfs", 0, ""); mkdir("/t/p1/d", 0755);
    child = fork();
    if (child == 0) {
        pthread_t a, b;
        fd_in = open("/t/p1/d", O_PATH | O_DIRECTORY); fd_out = open("/t/a", O_PATH | O_DIRECTORY);
        if (fd_in < 0 || fd_out < 0) bad("fds", -errno);
        fchdir(fd_in);
        M->ready = 1;
        pthread_create(&a, 0, wander, (void *)1); pthread_create(&b, 0, wander, (void *)2);
        for (round = 1; ; round++) {
            each_wait(round);
            if (M->over) break;
            all_wait(3, 3, round);
            look();
            M->here[3] = round;
        }
        pthread_join(a, 0); pthread_join(b, 0);
        _exit(0);
    }
    while (!M->ready) sched_yield();
    for (t = now() + secs; now() < t;) {
        round++;
        M->go = round;
        if (word("once")) usleep(round * 700 % 9000);
        if (mount(round % 2 ? "/t/p1" : "/t/p2", round % 2 ? "/t/p2" : "/t/p1", 0, MS_MOVE, 0)) { bad("move", -errno); break; }
        M->here[0] = round;
        { unsigned s = 0; while (M->here[3] < round) if (++s > 200) sched_yield(); }
    }
    M->over = 1;
    waitpid(child, 0, 0);
    tell("move", round);
}
/* One pivot_root a round, by a process beside two threads that chdir between
 * two directories of the new root; each keeps its place. */
static void *stroll(void *a)
{
    unsigned i, n = 2 + (unsigned)(uintptr_t)a % 7;
    __sync_fetch_and_add(&M->go, 1);
    while (M->go < 4) {}
    for (i = 0; i < n; i++) if (fchdir(i % 2 ? fd_out : fd_in)) bad("fchdir", -errno);
    return 0;
}
static void pivot_round(unsigned round)
{
    pthread_t a, b;
    int pid, st, third;

    M->go = 0;
    if (unshare(CLONE_NEWNS) || mount(0, "/", 0, MS_REC | MS_PRIVATE, 0)) printf("unshare: %d\n", errno);
    if (mount("nr", "/t/nr", "tmpfs", 0, "") || mkdir("/t/nr/old", 0755) || mkdir("/t/nr/d", 0755) || mkdir("/t/nr/o", 0755)) bad("new root", -errno);
    fd_in = open("/t/nr/d", O_PATH | O_DIRECTORY); fd_out = open("/t/nr/o", O_PATH | O_DIRECTORY);
    if (fchdir(fd_in)) bad("fchdir", -errno);
    third = fork();
    if (third == 0) {
        __sync_fetch_and_add(&M->go, 1);
        while (M->go < 4) {}
        for (volatile unsigned i = 0; i < round * 37 % 3000; i++) {}
        if (unshare(CLONE_NEWNS)) bad("unshare", -errno);
        may_be_out = 1; look();
        _exit(0);
    }
    pid = fork();
    if (pid == 0) {
        __sync_fetch_and_add(&M->go, 1);
        while (M->go < 4) {}
        if (syscall(SYS_PIVOT, "/t/nr", "/t/nr/old")) bad("pivot_root", -errno);
        _exit(0);
    }
    pthread_create(&a, 0, stroll, (void *)(uintptr_t)round); pthread_create(&b, 0, stroll, (void *)(uintptr_t)(round / 7));
    pthread_join(a, 0); pthread_join(b, 0); waitpid(pid, &st, 0); waitpid(third, &st, 0);
    look();
    if (umount2("/old", MNT_DETACH)) bad("umount old", -errno);
    _exit(0);
}
static void pivots(void)
{
    double t;
    unsigned round = 0;
    int pid;

    mkdir("/t/nr", 0755);
    M = mmap(0, sizeof(*M), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (t = now() + secs; now() < t; round++) {
        pid = fork();
        if (pid == 0) pivot_round(round);
        waitpid(pid, 0, 0);
    }
    tell("pivot", round);
}
/* A mount two names below the root of /sys comes, moves and goes beside walks
 * through it, from it and by the links of /proc. */
#define DEEP "/sys/kernel/debug"
static ino_t up_ino[2];
static dev_t deep_dev;
static void soft(const char *what, int f) { struct stat st; if ((f < 0 && errno == ENOENT) || (f >= 0 && fstat(f, &st) == 0 && st.st_size == 0)) { if (f >= 0) close(f); __sync_fetch_and_add(&R->away, 1); return; } letter(what, f); }
static volatile int pause_now, paused;
static void *deeps(void *a)
{
    unsigned i = (unsigned)(uintptr_t)a * 3;
    struct stat st, up;
    char b[300], p[64];
    int f, n;

    while (!R->stop) {
        if (pause_now) { __sync_fetch_and_add(&paused, 1); while (pause_now) usleep(1000); __sync_fetch_and_sub(&paused, 1); }
        switch (i++ % 9) {
        case 0: soft("deep me", open(DEEP "/me", O_RDONLY)); break;
        case 1: n = ret(stat(DEEP "/..", &st)); must("deep ..", n ? n : st.st_ino == up_ino[0] ? 0 : 1, 0); break;
        case 2: soft("deep s/..", open(DEEP "/s/../me", O_RDONLY)); break;
        case 3: soft("deep again", open(DEEP "/../debug/me", O_RDONLY)); break;
        case 4: f = open(DEEP, O_PATH | O_DIRECTORY); if (f < 0) { bad("deep path", -errno); break; }
            sprintf(p, "self/fd/%d/me", f); soft("deep fd", openat(R->proc, p, O_RDONLY));
            sprintf(p, "self/fd/%d", f); n = readlinkat(R->proc, p, b, 299); must("deep link", n > 0 ? 0 : -errno, 0);
            fstat(f, &st); n = ret(fstatat(f, "..", &up, 0));
            must("deep fd ..", n ? n : up.st_ino == up_ino[0] || up.st_ino == up_ino[1] ? 0 : up.st_ino, 0); close(f); break;
        case 5: sprintf(p, "%d/fd/78/me", getpid()); soft("held fd", openat(R->proc, p, O_RDONLY)); break;
        case 6: soft("held cwd", openat(R->proc, "self/cwd/me", O_RDONLY)); break;
        case 7: soft("cwd me", open("me", O_RDONLY)); break;
        case 8: n = ret(stat(DEEP "/", &st)); must("deep stat", n ? n : st.st_dev == deep_dev || S_ISDIR(st.st_mode) ? 0 : 1, 0); break;
        }
    }
    return 0;
}
static void deep(void)
{
    double t, u;
    unsigned long n = 0;
    struct stat st;
    int f, rc;

    if (unshare(CLONE_NEWNS) || mount(0, "/", 0, MS_REC | MS_PRIVATE, 0)) printf("unshare: %d\n", errno);
    umount2(DEEP, MNT_DETACH);
    mkdir("/t/dp", 0755);
    stat("/sys/kernel", &st); up_ino[0] = st.st_ino; stat("/t", &st); up_ino[1] = st.st_ino; stat(DEEP, &st); deep_dev = st.st_dev;
    chdir("/t/a");
    begin(deeps);
    for (t = now() + secs; now() < t; n++) {
        const char *at = DEEP;
        if (mount("m", DEEP, "tmpfs", 0, "")) { bad("mount", -errno); break; }
        furnish(DEEP, "h");
        f = open(DEEP, O_RDONLY | O_DIRECTORY); dup2(f, 78); close(f);
        if (chdir(DEEP)) bad("chdir", -errno);
        if (n % 2) { if (mount(DEEP, "/t/dp", 0, MS_MOVE, 0)) bad("move", -errno); else at = "/t/dp"; }
        close(78);
        if (chdir("/t/a")) bad("chdir", -errno);
        for (u = now() + 2; (rc = umount2(at, 0)) != 0;) if (errno != EBUSY || now() > u) {
            pause_now = 1; while (paused < THREADS) usleep(1000);
            usleep(20000); rc = umount2(at, 0);
            printf("deep: round %lu: %s stayed busy; with all still: %d\n", n, at, rc ? errno : 0); if (rc) { bad("umount", -EBUSY); umount2(at, MNT_DETACH); }
            pause_now = 0; while (paused) usleep(1000);
            break;
        } else sched_yield();
    }
    end();
    tell("deep", n);
}
/* Several first binds of a namespace at once. */
static volatile int gate;
static dev_t ns_dev[8];
static void *ns_bind(void *a)
{
    long i = (long)a; char p[32]; struct stat st; struct statfs sf;
    sprintf(p, "/t/n%ld", i); put(p, "");
    __sync_fetch_and_add(&gate, 1); while (gate < 8) {}
    must("bind ns", ret(mount("/proc/self/ns/net", p, 0, MS_BIND, 0)), 0);
    must("statfs ns", statfs(p, &sf) ? -errno : sf.f_type == 0x6e736673 ? 0 : 1, 0);
    must("stat ns", ret(stat(p, &st)), 0); ns_dev[i] = st.st_dev;
    must("umount ns", ret(umount2(p, 0)), 0);
    return 0;
}
static void names(void)
{
    pthread_t a[8]; long i; char s[64]; int f; ssize_t n; char *b = malloc(1 << 16);
    for (i = 0; i < 8; i++) pthread_create(&a[i], 0, ns_bind, (void *)i);
    for (i = 0; i < 8; i++) pthread_join(a[i], 0);
    for (i = 1; i < 8; i++) must("one nsfs", ns_dev[i] == ns_dev[0], 1);
    f = open("/proc/self/mountinfo", O_RDONLY); n = read(f, b, (1 << 16) - 1); b[n > 0 ? n : 0] = 0; close(f);
    must("left", strstr(b, "nsfs") != 0, 0); (void)s;
    tell("ns", 1);
}
static void run(const char *name, void (*f)(void))
{
    char no[32]; int st, pid; double t = now();
    sprintf(no, "no-%s", name);
    if (word(no) || (word("only-") && !(sprintf(no, "only-%s", name), word(no)))) return;
    pid = fork();
    if (pid == 0) { R = fresh(); f(); _exit(0); }
    waitpid(pid, &st, 0);
    if (st) printf("%s: ended with %x\n", name, st);
    if (word("times")) printf("%s took %.1f\n", name, now() - t);
    fflush(stdout); fsync(1);
}
int main(void)
{
    int f;

    if (getpid() == 1 && mount("proc", "/proc", "proc", 0, 0) == 0) { f = open("/proc/cmdline", O_RDONLY); read(f, line, sizeof(line) - 1); close(f); umount("/proc");
        if (word("onlinux")) { mkdir("/z", 0755); mount("z", "/z", "tmpfs", 0, ""); chdir("/z"); mkdir("t", 0755); mkdir("proc", 0755); mkdir("sys", 0755); mkdir("dev", 0755); mkdir("ext", 0755); mkdir("m", 0755); mount("dev", "dev", "devtmpfs", 0, ""); mkdir("dev/mqueue", 0755); mount("mq", "dev/mqueue", "mqueue", 0, ""); mount(".", "/", 0, MS_MOVE, 0); chroot("."); chdir("/"); } }

    mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); if (word("onlinux")) f = open("/dev/console", O_WRONLY); dup2(f, 1); dup2(f, 2);
    mount("d", "/sys/kernel/debug", "debugfs", 0, 0);
    if (mount("t", "/t", "tmpfs", 0, "")) printf("tmpfs %d\n", errno);
    chdir("/"); furnish("/t/a", "a"); 
    sprintf(longdir, "/t/%0100d", 7); mkdir(longdir, 0755); sprintf(longdir + strlen(longdir), "/%0100d", 8); furnish(longdir, "b");
    furnish("/ext/c", "c"); mkdir("/ext/deep", 0755); mkdir("/ext/deep/er", 0755); furnish("/ext/deep/er/d", "d");
    signal(SIGPIPE, SIG_IGN);
    run("ns", names); run("cwd", cwds); run("dbg", debugs); run("gone", gone); run("um", mounts); run("deep", deep); run("root", roots); run("move", moves); run("pivot", pivots);
    if (umount2("/t", 0)) printf("umount /t: %d\n", errno); else printf("umount /t: 0\n");
    printf("end\n"); fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
