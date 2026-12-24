/*
 * kinds.c: process 1 that races walks with the ends of the nodes they find, on the
 * four file systems whose nodes have locks of their own: message queues, debugfs,
 * pstore and the namespaces' files. Words: secs=N for each race, only-NAME, bare for
 * a kernel without debugfs's file g8.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static char line[4096], first[160];
static double secs = 1;
static volatile int stop;
static volatile unsigned long calls, found, wrong, made;
static int word(const char *w) { return strstr(line, w) != 0; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void bad(const char *what, long v) { if (__sync_fetch_and_add(&wrong, 1) == 0) snprintf(first, sizeof(first), "first: %s %ld", what, v); }
static int ret(int r) { return r < 0 ? -errno : r; }
/* A call on a name that comes and goes: done, or the name is not there. */
static int may(const char *what, int r)
{
    __sync_fetch_and_add(&calls, 1);
    if (r >= 0) __sync_fetch_and_add(&found, 1);
    else if (r != -ENOENT) bad(what, r);
    return r;
}
static void mode_is(const char *what, const struct stat *st, unsigned a, unsigned b)
{
    if (st->st_mode != a && st->st_mode != b) bad(what, st->st_mode);
}
/* The names of the race: the file, the directory it is in, a link to it or NULL, its
 * two modes and its text. */
static const struct names { const char *file[2], *dir[2], *link[2]; unsigned mode[2]; const char *text; } *N;
static void *look(void *a)
{
    unsigned seed = (unsigned)(uintptr_t)a * 7919 + 1;
    char b[200];
    struct stat st;
    int f, g, i, n;

    while (!stop) {
        i = rand_r(&seed) & 1;
        switch (rand_r(&seed) % 9) {
        case 0: if (may("stat", ret(stat(N->file[i], &st))) == 0) mode_is("stat mode", &st, N->mode[0], N->mode[1]); break;
        case 1: f = may("open", ret(open(N->file[i], O_RDONLY | O_CLOEXEC)));
            if (f < 0) break;
            if (fstat(f, &st)) bad("fstat", -errno); else mode_is("fstat mode", &st, N->mode[0], N->mode[1]);
            if (N->text) { n = ret(read(f, b, sizeof(b) - 1)); if (n < 0) bad("read", n); else if (n < (int)strlen(N->text) || memcmp(b, N->text, strlen(N->text))) bad("text", n); }
            close(f); break;
        case 2: f = may("open path", ret(open(N->file[i], O_PATH | O_CLOEXEC)));
            if (f < 0) break;
            if (fstat(f, &st)) bad("fstat path", -errno); else mode_is("path mode", &st, N->mode[0], N->mode[1]);
            sprintf(b, "/proc/self/fd/%d", f); if (readlink(b, b, sizeof(b)) < 0) bad("readlink fd", -errno);
            close(f); break;
        case 3: may("access", ret(access(N->file[i], R_OK))); break;
        case 4: if (N->mode[0] != N->mode[1]) may("chmod", ret(chmod(N->file[i], N->mode[rand_r(&seed) & 1] & 07777))); break;
        case 5: if (N->mode[0] != N->mode[1]) may("chown", ret(lchown(N->file[i], 0, 0))); break;
        case 6: if (!N->link[i]) break;
            n = may("readlink", ret(readlink(N->link[i], b, sizeof(b)))); if (n >= 0 && (n != 3 || memcmp(b, "a/b", 3))) bad("target", n);
            if (may("stat link", ret(stat(N->link[i], &st))) == 0) mode_is("link mode", &st, N->mode[0], N->mode[1]); break;
        case 7: f = may("open dir", ret(open(N->dir[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
            if (f < 0) break;
            g = ret(openat(f, "..", O_PATH | O_CLOEXEC)); if (g >= 0) close(g); else may("..", g);
            for (n = 1; n > 0;) { n = ret(syscall(SYS_getdents64, f, b, sizeof(b))); }
            may("getdents", n); close(f); break;
        case 8: f = may("dir path", ret(open(N->dir[i], O_PATH | O_DIRECTORY | O_CLOEXEC)));
            if (f < 0) break;
            may("below", ret(fstatat(f, strrchr(N->file[i], '/') + 1, &st, 0)));
            close(f); break;
        }
    }
    return 0;
}
static int mask;
static void *maker(void *(*f)(void *), void *a) { (void)f; (void)a; return 0; }
static void *queues(void *a)
{
    int i = (int)(uintptr_t)a, f;
    unsigned n = 0;
    char q[8];

    sprintf(q, "/q%d", i);
    while (!stop) {
        if (n++ & 1) { f = mq_open(q, O_RDWR | O_CREAT | O_EXCL, 0600, NULL); if (f < 0) bad("mq_open", -errno); }
        else { f = open(N->file[i], O_RDWR | O_CREAT | O_EXCL, 0600); if (f < 0) bad("open creat", -errno); }
        if (n % 3 == 0 && f >= 0) { close(f); f = -1; }
        if (n % 5 < 2 ? mq_unlink(q) : unlink(N->file[i])) bad("unlink", -errno);
        if (f >= 0) close(f);
        __sync_fetch_and_add(&made, 1);
    }
    return 0;
}
static void *trees(void *a)
{
    int f = open("/sys/kernel/debug/g8", O_WRONLY);
    while (!stop) { if (pwrite(f, (uintptr_t)a ? "1" : "0", 1, 0) != 1) bad("g8", -errno); __sync_fetch_and_add(&made, 40); }
    close(f);
    return 0;
}
static void *records(void *a)
{
    int f = open("/sys/kernel/debug/g8", O_WRONLY), i = 0;
    if (a) return 0;
    while (!stop) {
        if (pwrite(f, "p", 1, 0) != 1) bad("record", -errno);
        usleep(i & 1 ? 0 : 30);
        if (unlink(N->file[i & 1]) && errno != ENOENT) bad("unlink", -errno);
        if (unlink("/t/ps/dmesg-ramoops-2") && errno != ENOENT) bad("unlink", -errno);
        if (unlink("/t/ps/dmesg-ramoops-3") && errno != ENOENT) bad("unlink", -errno);
        i++; __sync_fetch_and_add(&made, 1);
    }
    for (i = 0; i < 4; i++) { char p[40]; sprintf(p, "/t/ps/dmesg-ramoops-%d", i); while (unlink(p) == 0) ; }
    close(f);
    return 0;
}
static void *spaces(void *a)
{
    static const struct { const char *name; int flag; } K[] = {{"uts", 0x04000000}, {"ipc", 0x08000000}, {"net", 0x40000000}, {"cgroup", 0x02000000}};
    int i = (int)(uintptr_t)a;
    unsigned n = 0;
    char p[64];

    while (!stop) {
        int k = n++ % 4;
        if (unshare(K[k].flag)) { bad("unshare", -errno); break; }
        sprintf(p, "/proc/self/task/%d/ns/%s", (int)syscall(SYS_gettid), K[k].name);
        if (mount(p, N->file[i], 0, MS_BIND, 0)) { bad("bind", -errno); break; }
        if (unshare(K[k].flag)) bad("unshare", -errno);
        if (n % 7 == 0) usleep(50);
        if (umount2(N->file[i], MNT_DETACH)) bad("umount", -errno);
        __sync_fetch_and_add(&made, 1);
    }
    return 0;
}
static void counts(char *b, int cap)
{
    int f = open("/sys/kernel/debug/g8", O_RDONLY), n = f < 0 ? -1 : read(f, b, cap - 1);
    close(f); b[n > 0 ? n - 1 : 0] = 0;
}
static void run(const char *name, const struct names *names, void *(*make)(void *))
{
    pthread_t th[7];
    char w[32], before[160], after[160];
    int i;

    sprintf(w, "only-%s", name);
    if (word("only-") && !word(w)) return;
    N = names; stop = 0; calls = found = wrong = made = 0; first[0] = 0;
    counts(before, sizeof(before));
    for (i = 0; i < 7; i++) pthread_create(&th[i], 0, i < 2 ? make : look, (void *)(uintptr_t)i);
    { double t = now() + secs; while (now() < t) usleep(10000); }
    stop = 1;
    for (i = 0; i < 7; i++) pthread_join(th[i], 0);
    for (i = 0; i < 100; i++) { usleep(20000); counts(after, sizeof(after)); if (!strcmp(before, after)) break; }
    if (strcmp(before, after)) bad("nodes left", i);
    printf("%s: made=%lu calls=%lu found=%lu wrong=%lu %s | %s | %s\n", name, made, calls, found, wrong, first, before, after);
    fflush(stdout);
}
int main(void)
{
    static const struct names mq = {{"/t/mq/q0", "/t/mq/q1"}, {"/t/mq", "/t/mq"}, {0, 0}, {0100600, 0100640}, "QSIZE:"};
    static const struct names db = {{"/sys/kernel/debug/g8d0/a/b", "/sys/kernel/debug/g8d1/a/b"}, {"/sys/kernel/debug/g8d0/a", "/sys/kernel/debug/g8d1/a"}, {"/sys/kernel/debug/g8d0/l", "/sys/kernel/debug/g8d1/l"}, {0100644, 0100600}, "text"};
    static const struct names ps = {{"/t/ps/dmesg-ramoops-0", "/t/ps/dmesg-ramoops-1"}, {"/t/ps", "/t/ps"}, {0, 0}, {0100444, 0100400}, "record\n"};
    static const struct names ns = {{"/t/n0", "/t/n1"}, {"/t", "/t"}, {0, 0}, {0100444, 0100444}, 0};
    int f;

    (void)mask; (void)maker;
    mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    mount("d", "/sys/kernel/debug", "debugfs", 0, 0);
    umask(0);
    if (mount("t", "/t", "tmpfs", 0, "")) printf("tmpfs %d\n", errno);
    mkdir("/t/mq", 0755); mkdir("/t/ps", 0755); close(open("/t/n0", O_CREAT | O_WRONLY, 0444)); close(open("/t/n1", O_CREAT | O_WRONLY, 0444));
    if (mount("q", "/t/mq", "mqueue", 0, 0)) printf("mqueue %d\n", errno);
    if (mount("p", "/t/ps", "pstore", 0, 0)) printf("pstore %d\n", errno);
    run("mq", &mq, queues);
    if (!word("bare")) { run("dbg", &db, trees); run("ps", &ps, records); }
    run("ns", &ns, spaces);
    printf("umounts %d %d\n", umount("/t/mq") ? errno : 0, umount("/t/ps") ? errno : 0);
    printf("again %d %d\n", mount("q", "/t/mq", "mqueue", 0, 0) ? errno : 0, mount("p", "/t/ps", "pstore", MS_RDONLY, 0) ? errno : 0);
    printf("umounts %d %d\n", umount("/t/mq") ? errno : 0, umount("/t/ps") ? errno : 0);
    if (umount2("/t", 0)) printf("umount /t: %d\n", errno); else printf("umount /t: 0\n");
    printf("end\n"); fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
