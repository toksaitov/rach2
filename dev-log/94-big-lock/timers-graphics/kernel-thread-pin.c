/* kernel-thread-pin: how late a sleep of 1 ms ends on processor 1 beside the
 * held big lock (the thread named holdbkl, on the test kernel that look.c
 * needs), with every kernel thread kept off that processor and with one of
 * them kept on it. */
#define _GNU_SOURCE
#include <dirent.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
static volatile int stop;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int on(int pid, unsigned mask) { cpu_set_t s; int c; CPU_ZERO(&s); for (c = 0; c < 4; c++) if (mask >> c & 1) CPU_SET(c, &s); return sched_setaffinity(pid, sizeof(s), &s); }
static void *hold(void *a) { struct timespec nap = {0, 300000}; (void)a; on(0, 1); prctl(PR_SET_NAME, "holdbkl"); while (!stop) { sched_yield(); syscall(SYS_futex, &stop, FUTEX_WAIT, 0, &nap, 0, 0); } return 0; }
static void kthreads(const char *name, unsigned mask, int show) { DIR *d = opendir("/proc"); struct dirent *e; char p[64], c[64], x[64]; FILE *f; int pid;
    while (d && (e = readdir(d))) { if ((pid = atoi(e->d_name)) < 1) continue; snprintf(p, sizeof p, "/proc/%d/comm", pid); if (!(f = fopen(p, "r"))) continue; if (!fgets(c, sizeof c, f)) c[0] = 0; fclose(f); c[strcspn(c, "\n")] = 0;
        snprintf(p, sizeof p, "/proc/%d/exe", pid); if (readlink(p, x, sizeof x) > 0 || pid == 1) continue; if (name && strcmp(name, c)) continue; { int rc = on(pid, mask); if (show) printf("pin: %d %s: %s\n", pid, c, rc ? "refused" : "set"); } }
    if (d) closedir(d); }
static void late(const char *what) { double t, m = 0, sum = 0, end = now() + 5e6; int i = 0, w = 0, n5 = 0; while (now() < end) { struct timespec q = {0, 1000000}; t = now(); syscall(SYS_futex, &w, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &q, 0, 0); t = now() - t - 1000; sum += t; if (t > m) m = t; n5 += t > 5000; i++; }
    printf("pin: %s: %d sleeps, mean %.0f us, longest %.0f, %d over 5 ms\n", what, i, sum / i, m, n5); }
int main(void) { pthread_t t; setvbuf(stdout, 0, _IOLBF, 0); mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, 0); on(0, 2); kthreads(0, 0xd, 1);
    pthread_create(&t, 0, hold, 0); usleep(100000);
    late("kernel threads kept off processor 1"); kthreads("kueventd", 2, 0); late("kueventd kept on it"); kthreads("kueventd", 0xd, 0); late("off it again"); stop = 1; return 0; }
