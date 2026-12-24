/* race.c: process 1 of a guest whose kernel has the windows of windows.py. The
 * words race.walk, race.two and race.end on its line name the load, which runs
 * some seconds and counts what a program may never see. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static struct { volatile int stop, pid, go, done; volatile long n, ok, bad, none; } *s;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int table(char *b) { int fd = open("/proc/self/mountinfo", O_RDONLY), n = 0, r; while ((r = read(fd, b + n, 65535 - n)) > 0) n += r; b[n] = 0; close(fd); return n; }

/* A walk beside an unmount: a file on a tmpfs that comes and goes is there with its text, or is not there. */
static void walk(double end)
{
    int i, st;
    mkdir("/t", 0755);
    for (i = 0; i < 2; i++) if (!fork()) { char b[8]; while (!s->stop) { int fd = open("/t/f", O_RDONLY), n; struct stat x; if (fd < 0) { if (errno == ENOENT) s->none++; else { s->bad++; } continue; } n = read(fd, b, 8); if (n != 4 && n != 0) s->bad++; else s->ok++; if (fstat(fd, &x) || !S_ISREG(x.st_mode)) s->bad++; close(fd); if (stat("/t", &x) || !S_ISDIR(x.st_mode)) s->bad++; } _exit(0); }
    while (now() < end) { int fd; if (mount("t", "/t", "tmpfs", 0, NULL)) { s->bad++; continue; } fd = open("/t/f", O_CREAT | O_WRONLY, 0644); write(fd, "text", 4); close(fd); while (umount("/t") && errno == EBUSY) ; s->n++; }
    s->stop = 1; while (wait(&st) > 0) if (st) s->bad++;
    printf("RACE walk: %ld mounts, %ld opens found the file, %ld did not, %ld wrong\n", s->n, s->ok, s->none, s->bad);
}

/* Two mounts at one place: one is over the other, so no two of one place have the same parent. */
static void two(double end)
{
    static char b[65536]; char *l, *save; int i, st, last = 0;
    mkdir("/t", 0755);
    while (now() < end) {
        int par[8], n = 0; s->go = 0;
        for (i = 0; i < 2; i++) if (!fork()) { __sync_fetch_and_add(&s->go, 1); while (s->go < 2) ; _exit(mount("t", "/t", "tmpfs", 0, NULL) != 0); }
        for (i = 0; i < 2; i++) { wait(&st); if (st) s->none++; }
        table(b); for (l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) { int id, p; char at[100]; if (sscanf(l, "%d %d %*s %*s %99s", &id, &p, at) == 3 && !strcmp(at, "/t") && n < 8) par[n++] = p; }
        last = n; if (n == 2 && par[0] == par[1]) s->bad++; else if (n == 2) s->ok++;
        while (!umount2("/t", MNT_DETACH)) ; s->n++;
    }
    printf("RACE two: table %d; %ld rounds, %ld with one mount over the other, %ld with both on one parent, %ld refused\n", last, s->n, s->ok, s->bad, s->none);
}

/* A namespace's end beside a setns into it: who joins it finds its mounts. */
static void ends(double end)
{
    static char b[65536]; int st, p, q;
    mkdir("/t", 0755); s->bad = 0;
    while (now() < end) {
        s->go = 0; p = fork();
        if (!p) { if (unshare(CLONE_NEWNS) || mount("t", "/t", "tmpfs", 0, NULL) || mkdir("/t/in", 0755)) _exit(3); s->go = 1; while (s->go == 1) ; _exit(0); }
        while (!s->go) ;
        q = fork();
        if (!q) { char f[60]; int fd; struct stat x; sprintf(f, "/proc/%d/ns/mnt", p); s->go = 2; fd = open(f, O_RDONLY); if (fd < 0) _exit(1); if (setns(fd, CLONE_NEWNS)) _exit(4); if (stat("/t/in", &x) || !table(b) || !strstr(b, " /t ")) _exit(5); _exit(0); }
        waitpid(p, &st, 0); waitpid(q, &st, 0); s->n++;
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) s->ok++; else if (WIFEXITED(st) && WEXITSTATUS(st) == 1) s->none++; else s->bad++;
    }
    printf("RACE end: %ld rounds, %ld joined it and found its mounts, %ld came too late, %ld wrong\n", s->n, s->ok, s->none, s->bad);
}

int main(void)
{
    static char w[4096]; int c, q;
    mount("proc", "/proc", "proc", 0, NULL); mount("dev", "/dev", "devtmpfs", 0, NULL);
    c = open("/dev/console", O_RDWR); if (c >= 0) { dup2(c, 0); dup2(c, 1); dup2(c, 2); }
    q = open("/proc/cmdline", O_RDONLY); read(q, w, sizeof w - 1); close(q); setvbuf(stdout, NULL, _IOLBF, 0);
    s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (strstr(w, "race.walk")) walk(now() + 5); if (strstr(w, "race.two")) two(now() + 5); if (strstr(w, "race.end")) ends(now() + 5);
    puts("RACE DONE"); sync(); reboot(RB_POWER_OFF); return 0;
}
