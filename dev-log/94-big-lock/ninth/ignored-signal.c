/*
 * ignored-signal.c: sleeps beside a signal that the process ignores. As process 1: its
 * first thread blocks SIGUSR1, which the process ignores, six threads sleep
 * 50 us at a time, and a timer of 150 us sends it; three children have timers
 * of their own. It counts for six seconds; a sleep that ends early is a fault.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

static volatile int over;
static volatile long slept[6], early;

static long long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void every(int us)
{
    struct sigevent e;
    struct itimerspec i = {{0, 0}, {0, 0}};
    timer_t t;

    memset(&e, 0, sizeof(e));
    e.sigev_notify = SIGEV_SIGNAL;
    e.sigev_signo = SIGUSR1;
    i.it_interval.tv_nsec = i.it_value.tv_nsec = us * 1000L;
    timer_create(CLOCK_MONOTONIC, &e, &t);
    timer_settime(t, 0, &i, NULL);
}

static void *sleeper(void *arg)
{
    struct timespec t = {0, 50000};
    long n = (long)arg;

    while (!over) {
        long long from = now();

        if (nanosleep(&t, NULL) != 0 || now() - from < 50000) {
            __sync_fetch_and_add(&early, 1);
        }
        slept[n]++;
    }
    return NULL;
}

int main(void)
{
    pthread_t t[6];
    sigset_t s;
    long i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGUSR1, SIG_IGN);
    for (i = 0; i < 3; i++) {
        if (fork() == 0) {
            every(170 + 20 * (int)i);
            for (;;) {
                usleep(300);
            }
        }
    }
    for (i = 0; i < 6; i++) {
        pthread_create(&t[i], NULL, sleeper, (void *)i);
    }
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
    every(150);
    for (i = 1; i <= 6; i++) {
        struct timespec w = {1, 0};

        nanosleep(&w, NULL);
        printf("ign: %ld s: slept %ld %ld, early %ld\n", i, slept[0], slept[5], early);
    }
    over = 1;
    for (i = 0; i < 6; i++) {
        pthread_join(t[i], NULL);
    }
    printf("ign: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
