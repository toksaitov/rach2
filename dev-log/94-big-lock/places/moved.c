/*
 * moved.c: process 1 that moves a mount, or renames a directory above one, while another thread enters a directory of
 * that mount by chdir, fchdir, chroot or a watch, once each round, and asks after the round whether the working
 * directory and the root have the path they have when the two run one after the other, in either order. Words: secs=N.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static char line[4096], first[300];
static volatile unsigned turn, ended, quit;
static unsigned long rounds, moved, entered, missed, wrong;
static double secs = 6;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void spin(unsigned n) { volatile unsigned i; for (i = 0; i < n; i++) ; }
/* The three mounts that move: a proc, a tmpfs and a bind of /sys; and the directories that are renamed above two more. */
static const char *from[] = {"/t/p0", "/t/t0", "/t/s0", "/t/r0", "/t/u0"}, *to[] = {"/t/p1", "/t/t1", "/t/s1", "/t/r1", "/t/u1"};
static const char *in[] = {"1/ns", "d/e", "kernel", "m/1/fd", "m/d/e"}, *top[] = {".", "d/e", ".", "m", "m/d/e"};
static int at[5], kind;
static char serial[5][3][2][2][200]; /* by kind, way, place after the round, and whether the entry was first */
static void *mover(void *a)
{
    unsigned seen = 0;
    while (!quit) {
        while (turn == seen && !quit) ;
        if (quit) break;
        seen = turn; spin(rand() % 20000);
        { const char *o = at[kind] ? to[kind] : from[kind], *n = at[kind] ? from[kind] : to[kind];
          if (kind < 3 ? mount(o, n, 0, MS_MOVE, 0) : rename(o, n)) { if (!first[0]) snprintf(first, 300, "move %s %d", o, errno); wrong++; } else { at[kind] ^= 1; moved++; } }
        __sync_synchronize(); ended = seen;
    }
    return 0;
}
int main(void)
{
    pthread_t th; double t = 0; int f, i, real, how; char path[200], want[200], got[300], link[300];
    mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0); mount("t", "/t", "tmpfs", 0, 0);
    f = open("/proc/cmdline", O_RDONLY); if (f >= 0) { read(f, line, sizeof(line) - 1); close(f); }
    if (strstr(line, "secs=")) secs = atof(strstr(line, "secs=") + 5);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    for (i = 0; i < 5; i++) mkdir(from[i], 0755), i < 3 ? mkdir(to[i], 0755) : 0;
    mkdir("/t/r0/m", 0755); mkdir("/t/u0/m", 0755);
    if (mount("p", "/t/p0", "proc", 0, 0) | mount("t", "/t/t0", "tmpfs", 0, 0) | mount("/sys", "/t/s0", 0, MS_BIND, 0) | mount("p", "/t/r0/m", "proc", 0, 0) | mount("t", "/t/u0/m", "tmpfs", 0, 0)) printf("mounts %d\n", errno);
    mkdir("/t/t0/d", 0755); mkdir("/t/t0/d/e", 0755); mkdir("/t/u0/m/d", 0755); mkdir("/t/u0/m/d/e", 0755);
    real = open("/", O_RDONLY | O_DIRECTORY);
    pthread_create(&th, 0, mover, 0); unshare(CLONE_FS);
    for (i = 0; i < 120 + 1000000000 && (i <= 120 || now() < t); i++) {
        int rc, k = i % 5, d = -1, calm = i < 120, before = i / 60, was; how = i / 5 % 3; kind = k; was = at[k];
        if (i == 120) t = now() + secs;
        snprintf(path, 200, "%s/%s", (calm ? (before ? at[k] : !at[k]) : (rand() & 1 ? at[k] : !at[k])) ? to[k] : from[k], how == 2 ? top[k] : in[k]);
        if (how == 1) { snprintf(path, 200, "%s/%s", at[k] ? to[k] : from[k], how == 2 ? top[k] : in[k]); d = open(path, O_PATH); }
        if (!calm) rounds++;
        __sync_synchronize();
        if (!calm) spin(0); else if (!before) { turn++; while (ended != turn) ; }
        if (!calm) { turn++; spin(rand() % 20000); }
        rc = how == 0 ? chdir(path) : how == 1 ? fchdir(d) : chroot(path); rc = rc ? errno : 0;
        if (calm && before) turn++;
        while (ended != turn) ;
        if (how == 1) close(d);
        got[0] = 0;
        if (rc) { missed++; if (rc != ENOENT || calm) { wrong++; if (!first[0]) snprintf(first, 300, "call %d %s %d", how, path, rc); } continue; }
        if (how < 2) { if (!getcwd(got, 199)) snprintf(got, 200, "errno %d", errno); }
        else {
            char self[64]; int n; struct stat a, b; snprintf(self, 64, "proc/1/task/%d/root", gettid());
            n = readlinkat(real, self, link, 199); link[n < 0 ? 0 : n] = 0; fstatat(real, self, &a, 0); stat("/", &b);
            fchdir(real); chroot(".");
            snprintf(got, 200, "%s %d", link, a.st_ino == b.st_ino);
        }
        if (calm) strcpy(serial[k][how][at[k]][before], got);
        else { entered++; if (strcmp(got, serial[k][how][at[k]][0]) && strcmp(got, serial[k][how][at[k]][1])) { wrong++; if (!first[0]) snprintf(first, 300, "kind %d way %d: %s for %s or %s", k, how, got, serial[k][how][at[k]][0], serial[k][how][at[k]][1]); } }
        chdir("/t"); (void)was;
    }
    if (strstr(line, "show")) for (i = 0; i < 30; i++) printf("kind %d way %d at %d: %s | %s\n", i / 6, i / 2 % 3, i & 1, serial[i / 6][i / 2 % 3][i & 1][0], serial[i / 6][i / 2 % 3][i & 1][1]);
    quit = 1; pthread_join(th, 0);
    printf("moved: rounds=%lu moved=%lu entered=%lu missed=%lu wrong=%lu %s\nend\n", rounds, moved, entered, missed, wrong, first);
    fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}
