/*
 * made.c: process 1 that asks inotify_add_watch for files of every kind and
 * works on the directories and links it makes under /dev, one answer a line
 * ("answers"), and that races changes of those names, of their owners and of
 * watched files with their readers ("race").
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static char line[4096];
static int word(const char *w) { return strstr(line, w) != 0; }
static double number(const char *w, double none)
{
    char *p = strstr(line, w);
    return p ? atof(p + strlen(w)) : none;
}
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static int put(const char *path, const char *text, int mode)
{
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (f < 0) return -errno;
    write(f, text, strlen(text));
    fchmod(f, mode);
    close(f);
    return 0;
}

/* Answers. */

static int fdf, fdd, fdp[2], fdo, fdod, fdm;
static void events(int in, const char *what)
{
    char b[4096] __attribute__((aligned(8)));
    int n;

    printf("ev %s:", what);
    while ((n = read(in, b, sizeof(b))) > 0) {
        char *p = b;
        while (p < b + n) {
            struct inotify_event *e = (void *)p;
            printf(" %d/%x%s%s", e->wd, e->mask, e->len ? "/" : "", e->len ? e->name : "");
            p += sizeof(*e) + e->len;
        }
    }
    printf("\n");
}
static void watches(int uid)
{
    static const char *const names[] = {
        "/t", "/t/", "/t/.", "/t/..", "/t/f", "/t/f/", "/t/f/x", "/t/f/.", "/t/s", "/t/s/", "/t/d", "/t/d/", "/t/l", "/t/l/", "/t/ld", "/t/ld/",
        "/t/ld/.", "/t/gone", "/t/gone/", "/t/absent", "/t/absent/", "/t/absent/x", "/t/loop", "/t/loop/", "/t/x7", "/t/x7/", "/t/x7/in", "/t/p",
        "/e", "/e/", "/e/f", "/e/f/", "/e/s", "/e/s/", "/e/d", "/e/d/", "/e/l", "/e/ld", "/e/ld/", "/e/gone", "/e/absent", "/e/x7", "/e/x7/in", "/",
        "f", "d/", "", ".", "..", "./l", "../t/f",
        "/dev", "/dev/", "/dev/null", "/dev/null/", "/dev/null/x", "/dev/zero", "/dev/absent", "/dev/absent/", "/dev/pts", "/dev/pts/", "/dev/ptmx",
        "/dev/m", "/dev/m/", "/dev/m/deep", "/dev/m/deep/..", "/dev/m/x", "/dev/m/x/", "/dev/m/nul", "/dev/m/nul/", "/dev/m/gone", "/dev/m/absent",
        "/dev/m/shut", "/dev/m/shut/", "/dev/m/shut/in", "/dev/m/up", "/dev/m/up/", "/dev/tty", "/dev/console", "/dev/full",
        "/proc", "/proc/", "/proc/self", "/proc/self/", "/proc/1", "/proc/1/", "/proc/1/fd", "/proc/1/fd/", "/proc/1/ns", "/proc/1/ns/net", "/proc/1/ns/net/",
        "/proc/1/exe", "/proc/1/cwd", "/proc/1/cwd/", "/proc/1/root/t/f", "/proc/1/status", "/proc/1/status/", "/proc/1/environ", "/proc/99999", "/proc/99999/", "/proc/mounts", "/proc/sys", "/proc/sys/kernel",
        "/proc/sys/kernel/hostname", "/proc/sys/kernel/hostname/", "/proc/uptime", "/proc/uptime/", "/proc/net/dev", "/proc/absent",
        "/sys", "/sys/", "/sys/class", "/sys/class/", "/sys/class/net/lo", "/sys/class/net/lo/", "/sys/class/net/lo/ifindex", "/sys/class/net/lo/ifindex/", "/sys/kernel", "/sys/absent",
    };
    static const char *const kinds[] = {"tmpfs file", "tmpfs dir", "pipe", "O_PATH file", "O_PATH dir", "made dir"};
    int own[6], i, k;
    static const struct { const char *n; uint32_t m; } masks[] = {{"", 0}, {" onlydir", IN_ONLYDIR}, {" nofollow", IN_DONT_FOLLOW}, {" both", IN_ONLYDIR | IN_DONT_FOLLOW}};
    char p[64], q[64];

    own[0] = fdf; own[1] = fdd; own[2] = fdp[0]; own[3] = fdo; own[4] = fdod; own[5] = fdm;
    for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])) + 24; i++) {
        const char *n = names[0], *label;
        int at = i - (int)(sizeof(names) / sizeof(names[0]));

        if (at < 0) {
            n = label = names[i];
        } else {
            sprintf(p, "/proc/%s/fd/%d%s", at % 4 < 2 ? "self" : "1", own[at / 4], at % 2 ? "/" : "");
            sprintf(q, "/proc/%s/fd/<%s>%s", at % 4 < 2 ? "self" : "1", kinds[at / 4], at % 2 ? "/" : "");
            n = p; label = q;
        }
        printf("w %d '%s':", uid, label);
        for (k = 0; k < 4; k++) {
            int in = inotify_init1(IN_NONBLOCK), wd = inotify_add_watch(in, n, IN_MODIFY | masks[k].m), e = errno;

            printf("%s %d", masks[k].n, wd < 0 ? -e : wd);
            if (wd > 0) printf("+%d", inotify_add_watch(in, n, IN_ATTRIB | IN_MASK_CREATE | masks[k].m) < 0 ? -errno : 0);
            close(in);
        }
        printf("\n");
    }
}
static void odd(void)
{
    int in = inotify_init1(IN_NONBLOCK), f = open("/t/f", O_RDONLY);

    printf("odd: no event %d", inotify_add_watch(in, "/t/f", 0) < 0 ? -errno : 0);
    printf(" add+create %d", inotify_add_watch(in, "/t/f", IN_MODIFY | IN_MASK_ADD | IN_MASK_CREATE) < 0 ? -errno : 0);
    printf(" bad fd %d", inotify_add_watch(99, "/t/f", IN_MODIFY) < 0 ? -errno : 0);
    printf(" a file %d", inotify_add_watch(f, "/t/f", IN_MODIFY) < 0 ? -errno : 0);
    printf(" null %d", syscall(SYS_inotify_add_watch, in, 0, IN_MODIFY) < 0 ? -errno : 0);
    printf(" bad pointer %d", syscall(SYS_inotify_add_watch, in, (void *)8, IN_MODIFY) < 0 ? -errno : 0);
    printf(" bad fd and path %d", inotify_add_watch(99, "/t/absent", IN_MODIFY) < 0 ? -errno : 0);
    printf(" file and bad pointer %d\n", syscall(SYS_inotify_add_watch, f, (void *)8, IN_MODIFY) < 0 ? -errno : 0);
    close(f);
    close(in);
}
static void heard(const char *dir, const char *file, const char *link)
{
    int a = inotify_init1(IN_NONBLOCK), b = inotify_init1(IN_NONBLOCK), f, i;
    char w[64], c;

    inotify_add_watch(a, dir, IN_ALL_EVENTS);
    inotify_add_watch(b, file, IN_ALL_EVENTS);
    for (i = 0; i < 2; i++) {
        const char *n = i ? link : file;

        f = open(n, O_RDWR);
        write(f, "x", 1);
        read(f, &c, 1);
        fchmod(f, 0666);
        close(f);
        f = open(n, O_RDONLY);
        close(f);
        f = open(n, O_PATH);
        close(f);
        chmod(n, 0644);
        chown(n, 0, 0);
        sprintf(w, "%s dir by %s", dir, n);
        events(a, w);
        sprintf(w, "%s file by %s", dir, n);
        events(b, w);
    }
    close(a);
    close(b);
}
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void list(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char *n[512];
    int c = 0, i;

    printf("ls %s:", dir);
    if (!d) { printf(" %d\n", -errno); return; }
    while ((e = readdir(d)) && c < 512) {
        struct stat s;
        int same = fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW) == 0 && s.st_ino == e->d_ino;
        n[c] = malloc(300);
        sprintf(n[c++], " %s(%d%s)", e->d_name, e->d_type, same || e->d_name[0] == '.' ? "" : ",other inode");
    }
    closedir(d);
    qsort(n, c, sizeof(n[0]), by_name);
    for (i = 0; i < c; i++) { fputs(n[i], stdout); free(n[i]); }
    printf("\n");
}
static void look(const char *p)
{
    struct stat s, t;
    char b[64];
    int n = readlink(p, b, sizeof(b)), e = errno, f, r;

    r = lstat(p, &s) ? -errno : 0;
    printf("look %s: %d", p, r);
    if (r == 0) printf(" mode %o uid %d gid %d nlink %d size %d", s.st_mode, s.st_uid, s.st_gid, (int)s.st_nlink, S_ISLNK(s.st_mode) ? (int)s.st_size : 0);
    printf(" link %.*s%d", n > 0 ? n : 0, b, n < 0 ? -e : n);
    printf(" stat %d", stat(p, &t) ? -errno : (int)(t.st_mode >> 12));
    f = open(p, O_RDONLY | O_NONBLOCK); printf(" open %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    f = open(p, O_RDONLY | O_DIRECTORY); printf(" dir %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    f = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK); printf(" nofollow %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    f = open(p, O_PATH | O_NOFOLLOW); printf(" path %d", f < 0 ? -errno : 0);
    if (f >= 0) { sprintf(b, "/proc/self/fd/%d", f); n = readlink(b, line + 3000, 500); printf(" at %.*s", n > 0 ? n : 0, line + 3000); close(f); }
    f = open(p, O_RDWR); printf(" rw %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    f = open(p, O_RDONLY | O_CREAT, 0600); printf(" creat %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    f = open(p, O_RDONLY | O_CREAT | O_EXCL, 0600); printf(" excl %d", f < 0 ? -errno : 0); if (f >= 0) close(f);
    printf(" access %d %d %d", access(p, R_OK) ? -errno : 0, access(p, W_OK) ? -errno : 0, access(p, X_OK) ? -errno : 0);
    printf("\n");
}
#define R(x) printf("%s: %d\n", #x, (x) ? -errno : 0)
static void below(const char *d)
{
    int f = open(d, O_RDONLY | O_DIRECTORY), g = open(d, O_PATH);
    static const char *const n[] = {"in", "deep", "deep/..", "deep/../x", "..", ".", "x", "x/in", "nul", "up", "up/null", "../null", "absent", "../../t/f", "gone"};
    char b[200];
    int i;

    for (i = 0; i < 15; i++) {
        struct stat s;
        int r = fstatat(f, n[i], &s, 0) ? -errno : (int)(s.st_mode >> 12), h, k = fstatat(g, n[i], &s, AT_SYMLINK_NOFOLLOW) ? -errno : (int)(s.st_mode >> 12);

        printf("below %s %s: %d %d", d, n[i], r, k);
        h = openat(f, n[i], O_PATH);
        printf(" %d", h < 0 ? -errno : 0);
        if (h >= 0) { char p[64]; int m; sprintf(p, "/proc/self/fd/%d", h); m = readlink(p, b, sizeof(b)); printf(" at %.*s", m > 0 ? m : 0, b); close(h); }
        k = readlinkat(f, n[i], b, sizeof(b));
        printf(" link %d\n", k < 0 ? -errno : k);
    }
    close(f); close(g);
}
static void as_user(void (*fn)(void), int uid)
{
    fflush(stdout);
    if (fork() == 0) {
        if (uid) { setgroups(0, 0); setresgid(uid, uid, uid); setresuid(uid, uid, uid); }
        fn();
        fflush(stdout);
        _exit(0);
    }
    wait(0);
}
static void watch0(void) { watches(0); }
static void watch1(void) { watches(1000); }
static void user_part(void)
{
    static const char *const n[] = {"/dev/m", "/dev/m/shut", "/dev/m/shut/in", "/dev/m/mine", "/dev/m/x", "/dev/m/deep", "/dev/m/open", "/dev/m/open/hers"};
    int i;

    for (i = 0; i < 8; i++) look(n[i]);
    list("/dev/m/shut");
    list("/dev/m/mine");
    R(mkdir("/dev/m/mine/sub", 0755)); R(mkdir("/dev/m/no", 0755)); R(symlink("a", "/dev/m/shut/no")); R(symlink("a", "/dev/m/open/ok")); R(unlink("/dev/m/x"));
    R(unlink("/dev/m/open/hers")); R(rename("/dev/m/open/hers", "/dev/m/open/his")); R(rename("/dev/m/mine/sub", "/dev/m/open/sub"));
    R(chmod("/dev/m/mine", 02770)); R(chmod("/dev/m/shut", 0777)); R(chown("/dev/m/mine", 0, -1)); R(chown("/dev/m/mine", -1, 1000)); R(chown("/dev/m/mine", -1, 5));
    R(rmdir("/dev/m/open/sub"));
    look("/dev/m/open"); look("/dev/m/mine");
}
static void made_part(void)
{
    int f, i;

    list("/dev/m");
    look("/dev/m"); look("/dev/m/x"); look("/dev/m/deep"); look("/dev/m/nul"); look("/dev/m/gone"); look("/dev/m/up"); look("/dev/m/shut"); look("/dev/m/x/in"); look("/dev/m/nul/a");
    below("/dev/m"); below("/dev/m/deep");
    R(mkdir("/dev/m", 0755)); R(mkdir("/dev/m/x", 0755)); R(mkdir("/dev/null", 0755)); R(mkdir("/dev/m/a/b", 0755)); R(mkdir("/dev/m/x/b", 0755)); R(mkdir("/dev/m/nul/b", 0755)); R(mkdir("/dev/m/a/", 0755));
    R(symlink("t", "/dev/m/x")); R(symlink("t", "/dev/null")); R(symlink("t", "/dev/m/new/")); R(symlink("", "/dev/m/empty"));
    R(unlink("/dev/m/a")); R(unlink("/dev/m/a/")); R(unlink("/dev/m/x/")); R(unlink("/dev/m/absent")); R(unlink("/dev/m/absent/")); R(rmdir("/dev/m/x")); R(rmdir("/dev/m")); R(rmdir("/dev/m/a/.")); R(rmdir("/dev/m/a/")); R(rmdir("/dev/m/a"));
    R(mkdir("/dev/m/d1", 0755)); R(mkdir("/dev/m/d2", 01777)); R(mkdir("/dev/m/d2/in", 0755)); R(symlink("1", "/dev/m/s1")); R(symlink("22", "/dev/m/s2"));
    R(rename("/dev/m/d1", "/dev/m/d2")); R(rename("/dev/m/d2", "/dev/m/d1")); look("/dev/m/d1"); look("/dev/m/d1/in"); R(rename("/dev/m/d1", "/dev/m/d1/in/x")); R(rename("/dev/m/d1", "/dev/m/s1")); R(rename("/dev/m/s1", "/dev/m/d1"));
    R(rename("/dev/m/s1", "/dev/m/s2")); look("/dev/m/s1"); look("/dev/m/s2"); R(rename("/dev/m/s2/", "/dev/m/s3")); R(rename("/dev/m/s2", "/dev/m/s3/")); R(rename("/dev/m/d1/", "/dev/m/d3/")); R(rename("/dev/m/d3", "/dev/m/d3"));
    R(rename("/dev/m/absent", "/dev/m/s3")); R(rename("/dev/m/s2", "/dev/absent/s")); R(rename("/dev/m/s2", "/t/s2")); R(rename("/t/f", "/dev/m/f")); R(rename("/dev/m/s2", "/dev/m/d3/in/s")); look("/dev/m/d3/in/s");
    R(syscall(SYS_renameat2, AT_FDCWD, "/dev/m/x", AT_FDCWD, "/dev/m/nul", 1)); R(syscall(SYS_renameat2, AT_FDCWD, "/dev/m/x", AT_FDCWD, "/dev/m/x2", 1)); R(syscall(SYS_renameat2, AT_FDCWD, "/dev/m/x2", AT_FDCWD, "/dev/m/x", 1));
    R(rename("/dev/m/d3", "/dev/top")); look("/dev/top"); below("/dev/top"); R(rename("/dev/top", "/dev/m/d3"));
    R(chmod("/dev/m/d3", 0700)); R(chown("/dev/m/d3", 1000, 1000)); R(chown("/dev/m/x", 1000, 5)); R(lchown("/dev/m/x", 1000, 5)); look("/dev/m/d3"); look("/dev/m/x"); R(fchmodat(AT_FDCWD, "/dev/m/x", 0700, AT_SYMLINK_NOFOLLOW));
    f = open("/dev/m/d3", O_RDONLY); R(fchmod(f, 0750)); R(fchown(f, 5, 5)); look("/dev/m/d3"); R(fchdir(f)); look("in"); R(chdir("in")); look(".."); look("s"); R(unlink("s")); R(rmdir("../in")); look("."); look(".."); R(mkdir("sub", 0755)); R(chdir("/")); R(rmdir("/dev/m/d3")); look("/dev/m/d3");
    R(fchmod(f, 0700)); R(mkdirat(f, "x", 0755)); close(f);
    for (i = 0; i < 40; i++) { char p[40]; sprintf(p, "/dev/m/deep/n%02d", i); symlink(p, p); }
    list("/dev/m/deep");
    for (i = 0; i < 40; i++) { char p[40]; sprintf(p, "/dev/m/deep/n%02d", i); unlink(p); }
    list("/dev/m/deep"); list("/dev/m");
}
static void answers(void)
{
    int i;

    chdir("/t");
    watches(0);
    as_user(watch1, 1000);
    odd();
    heard("/t", "/t/f", "/t/l");
    heard("/e", "/e/f", "/e/l");
    heard("/dev", "/dev/null", "/dev/m/nul");
    heard("/dev/m", "/dev/m/x", "/dev/m/x");
    made_part();
    mkdir("/dev/m/mine", 0755); chown("/dev/m/mine", 1000, 1000); mkdir("/dev/m/open", 0777); chmod("/dev/m/open", 01777); symlink("her", "/dev/m/open/hers");
    as_user(user_part, 1000);
    list("/dev/m/open");
    for (i = 0; i < 1; i++) watch0();
}

/* Races. */

static volatile int stop;
static double secs;
static pthread_barrier_t gate;
static void nap(int us) { struct timespec t = {0, us * 1000L}; nanosleep(&t, 0); }

static volatile long lists, missing, twice, strange, churned;
static void *churn(void *a)
{
    int me = (int)(long)a, i;
    char p[64];

    while (!stop) {
        for (i = me; i < 40; i += 2) { sprintf(p, "/dev/l/gone%02d", i); unlink(p); sprintf(p, "/dev/l/gone%02d", i); symlink("t", p); __sync_fetch_and_add(&churned, 1); }
    }
    return 0;
}
static void *lister(void *a)
{
    char b[4096] __attribute__((aligned(8)));
    int size = (int)(long)a, i;

    while (!stop) {
        int d = open("/dev/l", O_RDONLY | O_DIRECTORY), n, seen[40] = {0};

        while ((n = syscall(SYS_getdents64, d, b, size)) > 0) {
            char *p = b;
            while (p < b + n) {
                struct { uint64_t ino; int64_t off; uint16_t len; uint8_t type; char name[]; } __attribute__((packed)) *e = (void *)p;
                if (!strncmp(e->name, "keep", 4) && strlen(e->name) == 6) seen[atoi(e->name + 4)]++;
                else if (strncmp(e->name, "gone", 4) && e->name[0] != '.') __sync_fetch_and_add(&strange, 1);
                p += e->len;
            }
        }
        close(d);
        __sync_fetch_and_add(&lists, 1);
        for (i = 0; i < 40; i++) { if (!seen[i]) __sync_fetch_and_add(&missing, 1); if (seen[i] > 1) __sync_fetch_and_add(&twice, 1); }
    }
    return 0;
}
static volatile long badstat, moves, badmove, reads, badread, opens, badopen, lasterr;
static void *mover(void *a)
{
    char t[64], p[64];
    long me = (long)a;

    sprintf(t, "/t/r%ld", me); sprintf(p, "/dev/r/tmp%ld", me);
    while (!stop) {
        if (symlink(t, p) || rename(p, "/dev/r/x")) { lasterr = errno; __sync_fetch_and_add(&badmove, 1); unlink(p); }
        __sync_fetch_and_add(&moves, 1);
    }
    return 0;
}
static void *mover_reader(void *a)
{
    char b[64], w[8];
    int n, f;

    (void)a;
    while (!stop) {
        n = readlink("/dev/r/x", b, 63);
        if (n != 5 || strncmp(b, "/t/r", 4)) __sync_fetch_and_add(&badread, 1);
        __sync_fetch_and_add(&reads, 1);
        { struct stat st; if (lstat("/dev/r/x", &st) || !S_ISLNK(st.st_mode) || st.st_size != 5) __sync_fetch_and_add(&badstat, 1); }
        f = open("/dev/r/x", O_RDONLY);
        if (f < 0 || read(f, w, 1) != 1) __sync_fetch_and_add(&badopen, 1);
        if (f >= 0) close(f);
        __sync_fetch_and_add(&opens, 1);
    }
    return 0;
}
static volatile long swaps, held, badheld, goneheld;
static int heldfd;
static void *swapper(void *a)
{
    (void)a;
    while (!stop) { rename("/dev/s/a", "/dev/s/c"); rename("/dev/s/b", "/dev/s/a"); rename("/dev/s/c", "/dev/s/b"); swaps++; }
    return 0;
}
static void *swap_reader(void *a)
{
    char b[64];

    while (!stop) {
        int n = (long)a ? readlinkat(heldfd, "sub/in", b, 63) : readlinkat(heldfd, "in", b, 63);
        if (n < 0) __sync_fetch_and_add(&goneheld, 1);
        else if (b[0] != 'A') __sync_fetch_and_add(&badheld, 1);
        __sync_fetch_and_add(&held, 1);
    }
    return 0;
}
static void crowd(void *(*w)(void *), int nw, void *(*r)(void *), int nr, long arg)
{
    pthread_t t[32];
    int i;

    stop = 0;
    for (i = 0; i < nw; i++) pthread_create(&t[i], 0, w, (void *)(long)i);
    for (i = 0; i < nr; i++) pthread_create(&t[nw + i], 0, r, arg < 0 ? (void *)(long)(i & 1) : (void *)arg);
    usleep(secs * 1e6);
    stop = 1;
    for (i = 0; i < nw + nr; i++) pthread_join(t[i], 0);
}
static void calls(const char *what)
{
    static char b[1 << 20];
    int f, n = 0, r;

    if (!word("calls")) return;
    if (what) {
        f = open("/sys/kernel/debug/bkl/calls", O_RDONLY);
        while ((r = read(f, b + n, sizeof(b) - 1 - n)) > 0) n += r;
        close(f);
        b[n] = 0;
        printf("[calls %s\n%s]\n", what, b);
    }
    f = open("/sys/kernel/debug/bkl/calls", O_WRONLY); write(f, "1", 1); close(f);
}
static void owners(void)
{
    volatile long *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    long rounds = 0, late = 0;
    double end = now() + secs;
    struct stat a, b;
    int i, kid[2];

    mkdir("/dev/o", 0755);
    fflush(stdout);
    for (i = 0; i < 2; i++) {
        if ((kid[i] = fork()) == 0) {
            setresuid(1000, 1000, 1000);
            while (!m[0]) { if (chmod("/dev/o", 0700 + (m[2 + i]++ & 077)) == 0) __sync_fetch_and_add(&m[1], 1); }
            _exit(0);
        }
    }
    while (now() < end) {
        chown("/dev/o", 1000, -1);
        for (i = 0; i < (int)(rounds % 200); i++) __asm__ volatile("pause");
        chown("/dev/o", 0, -1);
        stat("/dev/o", &a);
        nap(20);
        stat("/dev/o", &b);
        late += a.st_mode != b.st_mode;
        rounds++;
    }
    m[0] = 1;
    wait(0); wait(0);
    printf("owners: %ld rounds, %ld changes by the user, %ld after the directory was root's again\n", rounds, m[1], late);
}
static int in, wd, werr, ways;
static const char *wpath;
static void *adder(void *a)
{
    (void)a;
    for (;;) {
        pthread_barrier_wait(&gate);
        if (stop) return 0;
        wd = inotify_add_watch(in, wpath, IN_DELETE_SELF | IN_UNMOUNT);
        werr = errno;
        pthread_barrier_wait(&gate);
    }
}
static int ended(void)
{
    char b[4096] __attribute__((aligned(8)));
    int i, n;

    for (i = 0; i < 200; i++) {
        while ((n = read(in, b, sizeof(b))) > 0) {
            char *p = b;
            while (p < b + n) { struct inotify_event *e = (void *)p; if ((e->mask & IN_IGNORED) && e->wd == wd) return 1; p += sizeof(*e) + e->len; }
        }
        nap(1000);
    }
    return 0;
}
static void last_name(const char *path, int mnt)
{
    long rounds = 0, got = 0, none = 0, other = 0, stays = 0, err = 0;
    double end = now() + secs;
    pthread_t t;
    int i;

    in = inotify_init1(IN_NONBLOCK);
    wpath = path;
    stop = 0;
    pthread_barrier_init(&gate, 0, 2);
    pthread_create(&t, 0, adder, 0);
    while (now() < end) {
        if (mnt) mount("w", "/t/w", "tmpfs", 0, 0);
        put(path, "x", 0644);
        pthread_barrier_wait(&gate);
        for (i = 0; i < (int)(rounds % 300); i++) __asm__ volatile("pause");
        if (!mnt) unlink(path);
        else while (umount2("/t/w", rounds & 1 ? MNT_DETACH : 0) && errno == EBUSY) err++;
        pthread_barrier_wait(&gate);
        if (wd < 0) { if (werr == ENOENT) none++; else { other++; ways = werr; } }
        else if (ended()) got++;
        else stays++;
        rounds++;
    }
    stop = 1;
    pthread_barrier_wait(&gate);
    pthread_join(t, 0);
    close(in);
    printf("%s %s: %ld rounds, watch ended %ld, no file %ld, other error %ld (%d), watch left behind %ld, busy %ld\n", mnt ? "unmount" : "unlink", path, rounds, got, none, other, ways, stays, err);
}
static void races(void)
{
    char p[64];
    int i;

    mkdir("/dev/l", 0755);
    for (i = 0; i < 40; i++) { sprintf(p, "/dev/l/gone%02d", i); symlink("t", p); sprintf(p, "/dev/l/keep%02d", i); symlink("t", p); }
    crowd(churn, 2, lister, 2, 128);
    printf("list, two entries a call: %ld listings, %ld changes, missing %ld, twice %ld, strange %ld\n", lists, churned, missing, twice, strange);
    lists = churned = missing = twice = strange = 0;
    crowd(churn, 2, lister, 2, 4096);
    printf("list, whole: %ld listings, %ld changes, missing %ld, twice %ld, strange %ld\n", lists, churned, missing, twice, strange);
    mkdir("/dev/r", 0755);
    for (i = 0; i < 3; i++) { sprintf(p, "/t/r%d", i); put(p, "abc", 0644); }
    symlink("/t/r0", "/dev/r/x");
    crowd(mover, 3, mover_reader, 3, 0);
    printf("rename over a link: %ld moves, refused %ld (%ld), %ld readlinks, wrong %ld, %ld opens, failed %ld, lstats wrong %ld\n", moves, badmove, lasterr, reads, badread, opens, badopen, badstat);
    mkdir("/dev/s", 0755); mkdir("/dev/s/a", 0755); mkdir("/dev/s/b", 0755); mkdir("/dev/s/a/sub", 0755); mkdir("/dev/s/b/sub", 0755);
    symlink("A", "/dev/s/a/in"); symlink("B", "/dev/s/b/in"); symlink("A", "/dev/s/a/sub/in"); symlink("B", "/dev/s/b/sub/in");
    heldfd = open("/dev/s/a", O_RDONLY | O_DIRECTORY);
    calls(0);
    crowd(swapper, 1, swap_reader, 4, -1);
    calls("swap");
    printf("below a directory whose name passes to another: %ld swaps, %ld looks, the other's %ld, none %ld\n", swaps, held, badheld, goneheld);
    owners();
    mkdir("/t/w", 0755);
    last_name("/t/one", 0);
    last_name("/e/one", 0);
    last_name("/t/w/one", 1);
}

int main(void)
{
    static const char *const at[] = {"/t", "/e"};
    char p[64];
    int f, i;

    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    mkdir("/t", 0755); mkdir("/e", 0755); mkdir("/dev/pts", 0755);
    mount("pts", "/dev/pts", "devpts", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); read(f, line, sizeof(line) - 1); close(f);
    secs = number("secs=", 3);
    mount("t", "/t", "tmpfs", 0, 0);
    if (!freopen("/out", "w", stdout)) return 1;
    for (i = 0; i < 2; i++) {
        sprintf(p, "%s/f", at[i]); put(p, "text", 0644); sprintf(p, "%s/s", at[i]); put(p, "text", 0600);
        sprintf(p, "%s/d", at[i]); mkdir(p, 0755); sprintf(p, "%s/x7", at[i]); mkdir(p, 0711); sprintf(p, "%s/x7/in", at[i]); put(p, "x", 0644);
        chdir(at[i]); symlink("f", "l"); symlink("d", "ld"); symlink("absent", "gone"); symlink("loop", "loop"); mkfifo("p", 0644);
    }
    chdir("/");
    mkdir("/dev/m", 0755); mkdir("/dev/m/a", 0755); mkdir("/dev/m/a/b", 0755); mkdir("/dev/m/deep", 0755); symlink("../../t/f", "/dev/m/x"); symlink("../null", "/dev/m/nul"); symlink("absent", "/dev/m/gone"); symlink("..", "/dev/m/up");
    rmdir("/dev/m/a/b"); mkdir("/dev/m/shut", 0700); symlink("a", "/dev/m/shut/in");
    fdf = open("/t/f", O_RDONLY); fdd = open("/t/d", O_RDONLY); pipe(fdp); fdo = open("/t/f", O_PATH); fdod = open("/t/d", O_PATH); fdm = open("/dev/m", O_RDONLY);
    if (word("race")) races(); else answers();
    printf("done\n");
    fflush(stdout);
    if (word("show")) {
        char b[4096];
        int o = open("/dev/console", O_WRONLY), n;
        f = open("/out", O_RDONLY);
        while ((n = read(f, b, sizeof(b))) > 0) write(o, b, n);
        tcdrain(o);
        sleep(1);
    }
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
