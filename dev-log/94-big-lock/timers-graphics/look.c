/* look.c: what a timer under the big lock costs its processor while another
 * processor holds the lock 60 ms at a time (a test kernel's sched_yield of the
 * thread named holdbkl): the longest interrupt of each row of bkl/tick, and
 * the longest gaps in three threads that compute and in three that sleep. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static double worst[8]; static int over[8];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }

static void *hold(void *a)
{
    struct timespec nap = {0, 300000};
    (void)a; on(0); prctl(PR_SET_NAME, "holdbkl");
    while (!stop) { sched_yield(); nanosleep(&nap, NULL); }
    return NULL;
}
static void *spin(void *a)
{
    int c = (int)(long)a; double t, u;
    on(c);
    for (t = now(); !stop; t = u) { u = now(); if (u - t > worst[c]) worst[c] = u - t; if (u - t > 5000) over[c]++; }
    return NULL;
}
static void *traffic(void *a)
{
    struct sockaddr_in s; int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), d; socklen_t n = sizeof(s); char b[100]; struct timespec nap = {0, 7000000};
    (void)a; memset(&s, 0, sizeof(s)); s.sin_family = AF_INET; s.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (void *)&s, sizeof(s)) || listen(l, 1) || getsockname(l, (void *)&s, &n) || connect(c, (void *)&s, sizeof(s))) { perror("tcp"); return NULL; }
    d = accept(l, NULL, NULL);
    while (!stop) { if (write(c, b, 100) < 0 || read(d, b, 100) < 0) break; nanosleep(&nap, NULL); }
    return NULL;
}

int main(void)
{
    pthread_t t[8]; long c; char b[8192]; FILE *f; int n = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/mnt/d", 0755);
    if (mount("none", "/mnt", "debugfs", 0, NULL)) perror("debugfs");
    for (c = 1; c < 4; c++) pthread_create(&t[n++], NULL, spin, (void *)c);
    pthread_create(&t[n++], NULL, traffic, NULL);
    sleep(1);
    if (!(f = fopen("/mnt/bkl/tick", "w"))) { perror("bkl/tick"); return 1; }
    fputs("0\n", f); fclose(f);
    for (c = 1; c < 4; c++) worst[c] = over[c] = 0;
    pthread_create(&t[n++], NULL, hold, NULL);
    sleep(12); stop = 1;
    f = fopen("/mnt/bkl/tick", "r");
    while (fgets(b, sizeof(b), f)) printf("ROW %s", b);
    fclose(f);
    for (c = 1; c < 4; c++) printf("ROW processor %ld: a thread that computes stood %.0f us at the longest, %d times over 5 ms\n", c, worst[c], over[c]);
    return 0;
}
