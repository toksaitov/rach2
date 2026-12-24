/* idle-wakes: the timer's interrupts and the threads' wakes and running time, 5 s
 * a phase: idle; a listener for the network's changes; a program that sleeps
 * 20 ms at a time; then how long half a second's sleep takes, in this program
 * and as a program started for it. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static char b[16384];
struct nl { unsigned short family, pad; unsigned pid, groups; };
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void nap(long us) { struct timespec t = {us / 1000000, us % 1000000 * 1000}; nanosleep(&t, 0); }
static void get(const char *p, char *o, int n) { int f = open(p, O_RDONLY), k = 0, r; while (f >= 0 && k < n - 1 && (r = read(f, o + k, n - 1 - k)) > 0) k += r; o[k] = 0; if (f >= 0) close(f); }
struct th { int pid; char name[32]; unsigned long long run, wait, n; }; static struct th t0[256], t1[256];
static int threads(struct th *t) { DIR *d = opendir("/proc"); struct dirent *e; int n = 0; char p[64];
    while (d && (e = readdir(d)) && n < 256) { if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        snprintf(p, sizeof p, "/proc/%s/comm", e->d_name); get(p, b, sizeof b); b[strcspn(b, "\n")] = 0; snprintf(t[n].name, 32, "%s", b); t[n].pid = atoi(e->d_name);
        snprintf(p, sizeof p, "/proc/%s/schedstat", e->d_name); get(p, b, sizeof b); sscanf(b, "%llu %llu %llu", &t[n].run, &t[n].wait, &t[n].n); n++; }
    if (d) closedir(d); return n; }
static void mark(void) { int f = open("/sys/kernel/debug/bkl/tick", O_WRONLY); if (f < 0 || write(f, "0", 1) != 1) printf("idle-wakes: no table\n"); close(f); }
static void phase(const char *what, long every) { int i, j, n, m; double end; n = threads(t0); mark(); end = now() + 5000;
    if (every) while (now() < end) nap(every); else nap(5000000);
    printf("== %s\n", what); fflush(stdout); mark(); get("/sys/kernel/debug/bkl/tick", b, 1); m = threads(t1);
    for (i = 0; i < m; i++) for (j = 0; j < n; j++) if (t0[j].pid == t1[i].pid && t1[i].n != t0[j].n) printf("idle-wakes: %s: thread %d %s ran %llu times, %llu us in all\n", what, t1[i].pid, t1[i].name, t1[i].n - t0[j].n, (t1[i].run - t0[j].run) / 1000); }
int main(int argc, char **argv) {
    int i, s; double t; struct nl a = {16, 0, 0, 1 | 0x10 | 0x40}; pid_t p;
    if (argc > 1 && !strcmp(argv[1], "nap")) { nap(500000); return 0; }
    if (argc > 1 && !strcmp(argv[1], "none")) return 0;
    mount("proc", "/proc", "proc", 0, 0); mount("sys", "/sys", "sysfs", 0, 0); mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    nap(3000000); phase("idle", 0);
    phase("a program that sleeps 20 ms at a time", 20000);
    s = socket(16, SOCK_RAW, 0); if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a)) perror("idle-wakes: netlink"); phase("a listener", 0); close(s);
    for (i = 0; i < 4; i++) { t = now(); nap(500000); printf("idle-wakes: a sleep of 500 ms took %.3f ms\n", now() - t); }
    for (i = 0; i < 4; i++) { t = now(); if (!(p = vfork())) { execl("/sbin/prog", "prog", i & 1 ? "none" : "nap", (char *)0); _exit(1); } waitpid(p, 0, 0); printf("idle-wakes: a program that %s took %.3f ms\n", i & 1 ? "does nothing" : "sleeps 500 ms", now() - t); }
    fflush(stdout); return 0; }
