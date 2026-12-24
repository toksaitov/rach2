/* dirs.c: the path of a working directory beside what rewrites it: process 1 of
 * a guest. In each round three processes, one of them two threads that share
 * their directories, enter a directory by chdir, fchdir or chroot while a
 * fourth moves the mount above it, exchanges it by pivot_root or renames it.
 * Once all have finished, getcwd must name the directory each stands in, or
 * fail: here a directory in the old root has no path after a pivot_root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { N = 3 };
#ifndef FROM
#define FROM 0
#endif
static struct { volatile int round, what, at[N + 1], over; volatile long in[3], out[3], wrong[3], lost[3], done[3]; char said[3][400]; } *s;
static const char *const place[] = {"/w/one/d/e", "/w/two/d/e", "/w/one/d", "/w/two/d", "/w/far/d/e", "/w/three/one/d/e"};

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int enter(unsigned i)
{
    const char *p = place[i % 6];
    int fd, rc;

    if (i / 6 % 3 == 0) return chdir(p);
    if ((fd = open(p, O_PATH | O_DIRECTORY)) < 0) return -1;
    rc = i / 6 % 3 == 1 ? fchdir(fd) : fchdir(fd) || chdir(i & 1 ? ".." : ".");
    close(fd);
    return rc;
}

static void *other(void *arg)
{
    int i;

    for (i = 0; i < 6; i++) enter((unsigned)(size_t)arg * 7 + i * 5);
    return NULL;
}

static void check(int w)
{
    char cwd[4200];
    struct stat a, b;
    long n = syscall(SYS_getcwd, cwd, sizeof cwd);

    if (stat(".", &a)) { s->wrong[w]++; return; }
    if (n < 0 || strstr(cwd, "(unreachable)")) {
        if (s->lost[w]++ < 6) {
            char rt[300] = "", me[300] = "";
            struct stat r;
            int e = errno, rs = stat("/", &r);

            if (readlink("/proc/self/root", rt, 299) < 0) snprintf(rt, 299, "%s", strerror(errno));
            if (readlink("/proc/self/cwd", me, 299) < 0) snprintf(me, 299, "%s", strerror(errno));
            printf("LOST round %d pid %d: getcwd %ld %s; '.' %lx:%lx; '/' %d %lx:%lx; root %s cwd %s; /w/one %d /old %d\n", s->round, getpid(), n, n < 0 ? strerror(e) : cwd,
                   (long)a.st_dev, (long)a.st_ino, rs, (long)r.st_dev, (long)r.st_ino, rt, me, access("/w/one", 0), access("/old", 0));
        }
        return;
    }
    if (stat(cwd, &b) || a.st_ino != b.st_ino || a.st_dev != b.st_dev)
        if (s->wrong[w]++ == 0) snprintf(s->said[w], sizeof s->said[w], "getcwd says %s: %s", cwd, stat(cwd, &b) ? strerror(errno) : "another directory");
}

static void walker(int me)
{
    int r = 0, i;
    unsigned at = me * 11;
    pthread_t t;

    for (;;) {
        while (s->round == r) if (s->over) _exit(0);
        r = s->round;
        if (me == 2) pthread_create(&t, NULL, other, (void *)(size_t)r);
        for (i = 0; i < 6; i++) if (enter(at++)) s->out[s->what]++; else s->in[s->what]++;
        if (me == 2) pthread_join(t, NULL);
        s->at[me] = r;
        while (s->at[N] != r) if (s->over) _exit(0);
        check(s->what);
        chdir("/");
        s->at[me] = -r;
    }
}

static int change(int what, int r)
{
    if (what == 0) {
        if (r & 1) return mount("/w/one", "/w/two", NULL, MS_MOVE, NULL);
        return mount("/w/two", "/w/one", NULL, MS_MOVE, NULL);
    }
    if (what == 1) return r & 1 ? rename("/w/one/d", "/w/one/x") || rename("/w/one/x", "/w/one/d") : rename("/w/far/d/e", "/w/far/e") || rename("/w/far/e", "/w/far/d/e");
    if (syscall(SYS_pivot_root, "/w/new", "/w/new/old")) return 1;
    if (syscall(SYS_pivot_root, "/old", "/old/w/new")) return 2;
    return 0;
}

int main(void)
{
    static const char *const names[] = {"a mount moved", "a rename above", "pivot_root and back"};
    int i, r = 0, w, bad;
    double t;

    setvbuf(stdout, NULL, _IOLBF, 0);
    s = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/w", 0755), mount("w", "/w", "tmpfs", 0, NULL), mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    mkdir("/w/one", 0755), mkdir("/w/two", 0755), mkdir("/w/far", 0755), mkdir("/w/three", 0755), mkdir("/w/new", 0755), mkdir("/w/far/d", 0755), mkdir("/w/far/d/e", 0755);
    mount("n", "/w/new", "tmpfs", 0, NULL), mkdir("/w/new/old", 0755);
    mount("m", "/w/one", "tmpfs", 0, NULL), mkdir("/w/one/d", 0755), mkdir("/w/one/d/e", 0755);
    for (i = 0; i < N; i++) if (!fork()) walker(i);
    for (w = FROM; w < 3; w++) {
        for (t = now(), bad = 0; now() - t < 2;) {
            s->what = w, r++, s->round = r;
            i = change(w, r);
            if (i && !bad++) printf("CHANGE %d: %d %s\n", w, i, strerror(errno));
            for (i = 0; i < N; i++) while (s->at[i] != r) ;
            s->at[N] = r;
            for (i = 0; i < N; i++) while (s->at[i] != -r) ;
            s->done[w]++;
        }
        if (w == 0 && (r & 1)) mount("/w/two", "/w/one", NULL, MS_MOVE, NULL);
        printf("ROW %s: %ld rounds; %ld entered, %ld not; %ld with a wrong path, %ld with none; %s\n", names[w], s->done[w], s->in[w], s->out[w], s->wrong[w], s->lost[w], s->said[w]);
    }
    s->over = 1;
    printf("DIRS DONE\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
