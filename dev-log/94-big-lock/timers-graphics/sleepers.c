/* sleepers: what one timed wake costs beside N threads asleep with a time of
 * their own: the lateness of a 200 us sleep and a byte's way between two
 * processors, as a program or as process 1. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static volatile int stop;
static int fd[4];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static void *asleep(void *a) { struct timespec t = {5000, 0}; t.tv_nsec = (long)a; nanosleep(&t, NULL); return NULL; }
static void *ticker(void *a) { struct timespec t = {0, 200000}; on(2 + (int)(long)a); while (!stop) nanosleep(&t, NULL); return NULL; }
static void *back(void *a) { char c; (void)a; on(1); while (read(fd[0], &c, 1) == 1 && c != 'q') (void)!write(fd[3], &c, 1); return NULL; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
static long word(const char *name)
{
    static char b[65536]; int f = open("/proc/stat", O_RDONLY); long n = 0, r; char *p;
    while (f >= 0 && (r = read(f, b + n, sizeof(b) - 1 - n)) > 0) n += r;
    if (f >= 0) close(f);
    b[n] = 0; p = strstr(b, name); return p ? atol(p + strlen(name)) : -1;
}
static double bytes(int n) { double t = now(); char c = 'x'; int i; for (i = 0; i < n; i++) { (void)!write(fd[1], &c, 1); (void)!read(fd[2], &c, 1); } return (now() - t) / n; }
int main(void)
{
    static const int want[] = {0, 250, 1000, 3000};
    static double late[1500];
    pthread_t t, tk[2]; pthread_attr_t at; int have = 0, k, i, p[2], q[2]; struct timespec s = {0, 200000};
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, NULL);
    (void)!pipe(p); (void)!pipe(q); fd[0] = p[0]; fd[1] = p[1]; fd[2] = q[0]; fd[3] = q[1];
    pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16384);
    on(0); pthread_create(&t, NULL, back, NULL);
    for (k = 0; k < 4; k++) {
        long st, pa; double quiet, beside;
        for (; have < want[k]; have++) if (pthread_create(&t, &at, asleep, (void *)(long)(have * 1000))) { printf("only %d threads\n", have); break; }
        usleep(300000);
        st = word("process_timer_steps "); pa = word("process_timer_passes ");
        for (i = 0; i < 1500; i++) { double a = now(); nanosleep(&s, NULL); late[i] = now() - a - 200; }
        st = word("process_timer_steps ") - st; pa = word("process_timer_passes ") - pa;
        qsort(late, 1500, sizeof(double), cmp);
        quiet = bytes(20000); stop = 0;
        pthread_create(&tk[0], NULL, ticker, (void *)0L); pthread_create(&tk[1], NULL, ticker, (void *)1L);
        beside = bytes(20000); stop = 1; pthread_join(tk[0], NULL); pthread_join(tk[1], NULL);
        printf("ROW asleep %d: a 200 us sleep late by %.1f us, of 100 the worst %.1f; steps a pass %ld; a byte there and back %.2f us, beside two sleepers of 200 us %.2f\n",
               have, late[750], late[1485], pa > 0 ? st / pa : -1, quiet, beside);
    }
    puts("sleepers: done"); fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    _exit(0);
}
