/* late: a sleeper the boot processor armed, whose time comes while that
 * processor stands with interrupts off and another one's kernel timer runs
 * every 3 ms: how late it wakes. Needs the test kernel that stands. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
static volatile int tid; static volatile double slept;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void on(int who, int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); if (sched_setaffinity(who, sizeof(s), &s)) perror("affinity"); }
static void *sleeper(void *a)
{
    struct timespec t = {0, 300000000}; struct sched_param p = {10}; double at;
    (void)a; on(0, 0); sched_setscheduler(0, SCHED_FIFO, &p); at = now(); tid = gettid();
    nanosleep(&t, NULL); slept = now() - at; return NULL;
}
int main(void)
{
    pthread_t t; pid_t pid; double at;
    setvbuf(stdout, NULL, _IONBF, 0); on(0, 1);
    pthread_create(&t, NULL, sleeper, NULL);
    while (!tid) usleep(1000);
    usleep(50000); on(tid, 1);
    pid = fork();
    if (pid == 0) { on(0, 0); prctl(PR_SET_NAME, "stand"); for (;;) ; }
    at = now(); while (now() - at < 1600) ;
    kill(pid, SIGKILL); waitpid(pid, NULL, 0); pthread_join(t, NULL);
    printf("ROW a sleep of 300 ms ended %.1f ms late\n", slept - 300);
    return 0;
}
