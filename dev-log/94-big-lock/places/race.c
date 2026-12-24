/*
 * race.c: process 1 whose processes open files on ext2, tmpfs and overlays
 * while others make, rename, remove and cover the same names, and that checks
 * what each open answered: one winner of O_CREAT|O_EXCL, the file of the name
 * and no other, no error that no order of the calls gives. At the end every
 * mount goes, which a hold too many would refuse. Words: secs=N a phase.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif
struct how { unsigned long long flags, mode, resolve; };
static struct shared { volatile unsigned long ok[16], none[16], wrong; volatile int stop, round, ready, won; char first[200]; pthread_barrier_t bar; } *sh;
static double secs = 1;
static int kinds = 7;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void bad(const char *w, long a, long b) { if (__sync_fetch_and_add(&sh->wrong, 1) == 0) snprintf(sh->first, 200, "first: %s %ld %ld", w, a, b); }
#define OK(i) __sync_fetch_and_add(&sh->ok[i], 1)
#define NONE(i) __sync_fetch_and_add(&sh->none[i], 1)
static const char *dirs[] = {"/e/w", "/t/w", "/o/w", "/p/w"};
static int beneath(int dir, const char *n, int flags, int mode)
{
    struct how h = {flags, mode, 8};
    return syscall(SYS_openat2, dir, n, &h, sizeof(h));
}
/* An open of the name in one of four ways. */
static int way(int i, const char *d, int dfd, const char *leaf, int flags, int mode)
{
    char p[200];
    switch (i & 3) {
    case 0: snprintf(p, 200, "%s/%s", d, leaf); return open(p, flags, mode);
    case 1: return openat(dfd, leaf, flags, mode);
    case 2: return beneath(dfd, leaf, flags, flags & O_CREAT ? mode : 0);
    default: snprintf(p, 200, "%s/../w/./%s", d, leaf); return open(p, flags, mode);
    }
}
static void run(int men, void (*f)(int me, const char *d, int dfd, int k), const char *name, int slot)
{
    pid_t kid[64]; int d, i, n = 0;
    unsigned long w = sh->wrong; double t0 = now();
    sh->stop = 0;
    for (d = 0; d < 4; d++) for (i = 0; i < men; i++) {
        if (!(kid[n++] = fork())) {
            int dfd = open(dirs[d], O_PATH | O_DIRECTORY);
            srand(d * 100 + i);
            while (!sh->stop) f(i, dirs[d], dfd, slot + d);
            _exit(0);
        }
    }
    while (now() < t0 + secs) usleep(20000);
    sh->stop = 1;
    for (i = 0; i < n; i++) { int st; waitpid(kid[i], &st, 0); if (st) bad("child", st, 0); }
    printf("%s: ok %lu %lu %lu %lu none %lu %lu %lu %lu wrong %lu\n", name, sh->ok[slot], sh->ok[slot + 1], sh->ok[slot + 2], sh->ok[slot + 3], sh->none[slot], sh->none[slot + 1], sh->none[slot + 2], sh->none[slot + 3], sh->wrong - w);
    for (i = 0; i < 16; i++) sh->ok[i] = sh->none[i] = 0;
}
/* Three makers of one name: who wins writes its number, reads it back alone and removes it. */
static void makers(int me, const char *d, int dfd, int k)
{
    char b[8] = "", c = 'a' + me; int r;
    int fd = way(rand(), d, dfd, "one", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) { if (errno != EEXIST) bad("excl", errno, k); else NONE(k); return; }
    OK(k);
    if (write(fd, &c, 1) != 1) bad("write", errno, k);
    sched_yield();
    r = pread(fd, b, 8, 0);
    if (r != 1 || b[0] != c) bad("two winners", r, b[0]);
    close(fd);
    if (unlinkat(dfd, "one", 0)) bad("unlink one", errno, k);
}
/* One removes the name, two make it when it is not there: no open fails. */
static void remade(int me, const char *d, int dfd, int k)
{
    int fd;
    if (!me) { if (unlinkat(dfd, "two", 0) && errno != ENOENT) bad("unlink two", errno, k); return; }
    fd = way(rand(), d, dfd, "two", O_CREAT | O_RDWR | (rand() & 1 ? O_TRUNC : 0), 0600);
    if (fd < 0) bad("creat", errno, k); else OK(k);
    close(fd);
}
/* Two directories change places; each file says where it was made, x or y, and an open for a cut cuts nothing but "c". */
static void places(int me, const char *d, int dfd, int k)
{
    char a[200], b[200], t[8] = ""; int fd, r;
    if (!me) { snprintf(a, 200, "%s/x", d); snprintf(b, 200, "%s/y", d); if (syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE)) { if (errno == EINVAL) { rename(a, "/none"); } else bad("exchange", errno, k); } return; }
    r = rand();
    fd = way(r, d, dfd, r & 16 ? "x/f" : "y/f", O_RDONLY, 0);
    if (fd < 0) { bad("place", errno, k); return; }
    r = read(fd, t, 8);
    if (r != 1 || (t[0] != 'x' && t[0] != 'y')) bad("place read", r, t[0]);
    close(fd);
    fd = way(rand(), d, dfd, "x/c", O_WRONLY | O_TRUNC | O_CREAT, 0600);
    if (fd < 0) bad("cut", errno, k); else OK(k);
    close(fd);
    fd = way(rand(), d, dfd, "x/new", O_WRONLY | O_CREAT, 0600);
    if (fd < 0) bad("new", errno, k);
    close(fd);
    if (unlinkat(dfd, "x/new", 0) && unlinkat(dfd, "y/new", 0) && errno != ENOENT) bad("unlink new", errno, k);
}
/* A tmpfs comes over a directory and goes: the file below says b, the one above a. */
static void covered(int me, const char *d, int dfd, int k)
{
    char p[200], t[8] = ""; int fd, r, tries = 0;
    snprintf(p, 200, "%s/m", d);
    if (!me) {
        if (mount("c", p, "tmpfs", 0, "")) { bad("cover", errno, k); return; }
        strcat(p, "/f"); fd = open(p, O_CREAT | O_WRONLY, 0600); write(fd, "a", 1); close(fd); *strrchr(p, '/') = 0;
        while (umount(p)) { if (errno != EBUSY || ++tries > 100000) { bad("uncover", errno, k); return; } sched_yield(); }
        OK(k);
        return;
    }
    fd = way(rand(), d, dfd, "m/f", O_RDONLY, 0);
    if (fd < 0) { if (errno == ENOENT) NONE(k); else if (errno != EXDEV) bad("covered", errno, k); return; }
    r = read(fd, t, 8);
    if (r != 0 && t[0] != 'a' && t[0] != 'b') bad("covered read", r, t[0]);
    close(fd);
}
/* A thread changes what descriptor 100 is while another opens it through /proc. */
static volatile int swapping;
static int two[2];
static void *swaps(void *a) { while (swapping) { dup2(two[rand() & 1], 100); if (!(rand() & 3)) close(100); } return 0; }
static void linked(int me, const char *d, int dfd, int k)
{
    pthread_t th; char t[8]; int fd, i, r; struct stat st;
    two[0] = openat(dfd, "x/f", O_RDONLY); two[1] = me ? openat(dfd, "fifo", O_RDWR | O_NONBLOCK) : openat(dfd, "null", O_RDWR);
    swapping = 1;
    pthread_create(&th, 0, swaps, 0);
    for (i = 0; i < 300; i++) {
        r = rand();
        fd = open(r & 1 ? "/proc/self/fd/100" : "/dev/fd/100", (r & 6) == 2 ? O_PATH : (r & 6) == 4 ? O_RDONLY | O_NONBLOCK | O_CLOEXEC : O_RDONLY | O_NONBLOCK);
        if (fd < 0) { if (errno != ENOENT) bad("linked", errno, k); else NONE(k); continue; }
        if (fstat(fd, &st)) bad("fstat", errno, k);
        if ((r & 6) != 2 && S_ISREG(st.st_mode) && (read(fd, t, 8) != 1 || (t[0] != 'x' && t[0] != 'y'))) bad("linked read", errno, t[0]);
        OK(k);
        close(fd);
    }
    swapping = 0; pthread_join(th, 0); close(100); close(two[0]); close(two[1]);
}
/* FIFOs, a device's node that comes and goes, a socket's file, and files with no name that get one. */
static void special(int me, const char *d, int dfd, int k)
{
    char p[200], q[200], t[8] = "", c = 'q'; int fd, r; struct pollfd pf;
    if (me < 2) {
        if (!(kinds & 1)) { usleep(1000); return; }
        fd = way(rand(), d, dfd, me ? "meet" : "meet", me ? O_RDONLY : O_WRONLY, 0);
        if (fd < 0) { bad("fifo", errno, k); return; }
        if (me) { while ((r = read(fd, t, 1)) > 0) if (t[0] != 'q') bad("fifo read", r, t[0]); OK(k); }
        else { signal(13, SIG_IGN); (void)write(fd, &c, 1); }
        close(fd);
        if (sh->stop) { fd = openat(dfd, "meet", O_RDWR); usleep(100000); close(fd); }
        return;
    }
    if (!(kinds & 2)) goto nameless;
    fd = way(rand(), d, dfd, "dev", O_RDWR, 0);
    if (fd < 0) { if (errno != ENOENT) bad("dev", errno, k); else NONE(k); } else { if (write(fd, "x", 1) != 1 || read(fd, t, 1) != 0) bad("null", errno, k); close(fd); }
    if (rand() & 1) { if (unlinkat(dfd, "dev", 0) && errno != ENOENT) bad("undev", errno, k); }
    else if (mknodat(dfd, "dev", S_IFCHR | 0666, makedev(1, 3)) && errno != EEXIST) bad("mknod", errno, k);
nameless:
    if (!(kinds & 4)) return;
    fd = open(d, O_TMPFILE | O_RDWR, 0600);
    if (fd < 0) { if (errno != EOPNOTSUPP) bad("tmpfile", errno, k); return; }
    snprintf(p, 200, "/proc/self/fd/%d", fd); snprintf(q, 200, "%s/given%d", d, me);
    if (write(fd, "g", 1) != 1 || linkat(AT_FDCWD, p, AT_FDCWD, q, AT_SYMLINK_FOLLOW)) bad("linkat", errno, k);
    close(fd);
    fd = open(q, O_RDONLY); if (read(fd, t, 8) != 1 || t[0] != 'g') bad("given", errno, t[0]); close(fd);
    unlink(q);
}
static void put(const char *d, const char *n, const char *s)
{
    char p[200]; int fd; snprintf(p, 200, "%s/%s", d, n); fd = open(p, O_CREAT | O_WRONLY, 0600); write(fd, s, strlen(s)); close(fd);
}
int main(void)
{
    static char line[4096]; int f, i;
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0); mount("t", "/t", "tmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    if (strstr(line, "kinds=")) kinds = atoi(strstr(line, "kinds=") + 6);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2); setvbuf(stdout, 0, _IOLBF, 0);
    sh = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/e", 0755), mkdir("/o", 0755), mkdir("/p", 0755);
    if (mount("/dev/disk1", "/e", "ext2", 0, "")) printf("ext2 %d\n", errno);
    mkdir("/e/low", 0755), mkdir("/e/up", 0755), mkdir("/e/wk", 0755), mkdir("/t/up", 0755), mkdir("/t/wk", 0755), mkdir("/t/low", 0755);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/wk") || mount("o", "/p", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/wk")) printf("overlay %d\n", errno);
    for (i = 0; i < 4; i++) {
        char p[200]; const char *d = dirs[i];
        mkdir(d, 0755); snprintf(p, 200, "%s/x", d), mkdir(p, 0755); snprintf(p, 200, "%s/y", d), mkdir(p, 0755); snprintf(p, 200, "%s/m", d), mkdir(p, 0755);
        put(d, "x/f", "x"), put(d, "y/f", "y"), put(d, "x/c", "cc"), put(d, "y/c", "cc"), put(d, "m/f", "b");
        snprintf(p, 200, "%s/fifo", d), mkfifo(p, 0600); snprintf(p, 200, "%s/meet", d), mkfifo(p, 0600); snprintf(p, 200, "%s/null", d), mknod(p, S_IFCHR | 0666, makedev(1, 3));
    }
    #define PHASE(n, c, f) if (!strstr(line, "only=") || strstr(line, "only=" #f)) run(n, f, #f, 0)
    PHASE(3, 0, makers); PHASE(3, 0, remade); PHASE(3, 0, places); PHASE(3, 0, covered); PHASE(2, 0, linked); PHASE(4, 0, special);
    for (i = 0; i < 4; i++) {
        static const char *m[] = {"/o", "/p", "/e", "/t"}; int n = 0, e;
        while ((e = umount(m[i]) ? errno : 0) == EBUSY && n < 200) { usleep(10000); n++; }
        printf("umount %s: %d after %d\n", m[i], e, n);
        if (e) bad("last umount", e, i);
    }
    printf("race: wrong=%lu %s\nend\n", sh->wrong, sh->first);
    fflush(stdout); sync();
    reboot(RB_POWER_OFF);
    return 0;
}
