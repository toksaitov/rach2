/*
 * slices.c: what the timer's interrupts and the ends of the slices take from
 * programs that only compute, as process 1 of a guest or by hand.
 *
 * Usage: slices [SECONDS]
 *
 * Threads that sum in registers run for SECONDS, 1 by default: one on each
 * processor, two, and four. Each row has the sums a second of all of them,
 * and what /proc/interrupts and /proc/stat counted meanwhile, a second and a
 * processor: the timer's interrupts and the switches. Without interrupts the
 * sums would be equal in all rows.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MOST 64
#define STEP 10000

static atomic_int stop;
static volatile unsigned long sink;
static long done[MOST][8]; /* a line each */

/** The monotonic clock in seconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Sum until the end, counting the steps for thread `arg`. */
static void *sum(void *arg)
{
    unsigned long s = 1;
    long i, n = 0;

    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (i = 0; i < STEP; i++) {
            s = s * 6364136223846793005ul + (unsigned long)i;
        }
        n++;
    }
    done[(long)arg][0] = n;
    sink += s;
    return NULL;
}

/** The timer's interrupts so far on all processors, and the switches. */
static void counts(double *timer, double *switches)
{
    char line[4096], *p;
    FILE *f = fopen("/proc/interrupts", "r");

    *timer = *switches = 0;
    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "LOC:") || strstr(line, "timer")) {
            p = strchr(line, ':');
            while (p && *++p) {
                char *end;
                double v = strtod(p, &end);

                if (end == p) {
                    break;
                }
                *timer += v;
                p = end - 1;
                if (*end == '\n') {
                    break;
                }
            }
        }
    }
    if (f) {
        fclose(f);
    }
    f = fopen("/proc/stat", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "ctxt ", 5)) {
            *switches = atof(line + 5);
        }
    }
    if (f) {
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), each, i, n;
    double seconds = argc > 1 && getpid() != 1 ? atof(argv[1]) : 1;
    double t, timer[2], switches[2], total;
    pthread_t threads[MOST];

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) {
        mkdir("/proc", 0755);
        (void)mount("proc", "/proc", "proc", 0, "");
    }
    for (each = 1; each <= 4; each *= 2) {
        n = each * cpus > MOST ? MOST : each * cpus;
        atomic_store(&stop, 0);
        for (i = 0; i < n; i++) {
            pthread_create(&threads[i], NULL, sum, (void *)(long)i);
        }
        counts(&timer[0], &switches[0]);
        t = now();
        usleep((useconds_t)(seconds * 1e6));
        counts(&timer[1], &switches[1]);
        t = now() - t;
        atomic_store(&stop, 1);
        total = 0;
        for (i = 0; i < n; i++) {
            pthread_join(threads[i], NULL);
            total += done[i][0];
        }
        printf("ROW sums %dx%d least %6.0f middle %6.0f\n", cpus, each, total / t / 1000, total / t / 1000);
        printf("ROW timer %dx%d least %6.0f middle %6.0f\n", cpus, each, (timer[1] - timer[0]) / t / cpus,
               (timer[1] - timer[0]) / t / cpus);
        printf("ROW switch %dx%d least %6.0f middle %6.0f\n", cpus, each, (switches[1] - switches[0]) / t / cpus,
               (switches[1] - switches[0]) / t / cpus);
    }
    printf("slices: done\n");
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
