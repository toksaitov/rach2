/* timerfd-read: a timerfd's read without the big lock.
 * late: how late a blocking read of a timer of 1 ms returns, alone and while
 *   another processor holds the big lock 60 ms at a time (holdbkl);
 * share: two readers and a poller of one periodic timer of 100 us take each
 *   expiration once: the sum of the counts is the time over the interval;
 * set: three threads set one timer, each time to an interval of its own, and
 *   each setting is reported as the old one once, by the setting after it;
 * race: two readers, a setter and a closer on a table of descriptors, whose
 *   timers are set, asked, closed and made anew under the reads. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#define N 1500
static volatile int stop, bad;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof(s), &s); }
static void *hold(void *a) { struct timespec nap = {0, 300000}; (void)a; on(0); prctl(PR_SET_NAME, "holdbkl"); while (!stop) { sched_yield(); syscall(SYS_futex, &stop, FUTEX_WAIT, 0, &nap, 0, 0); } return 0; }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }
static void set(int fd, long ns, long ins) { struct itimerspec s; memset(&s, 0, sizeof s); s.it_value.tv_nsec = ns; s.it_interval.tv_nsec = ins; timerfd_settime(fd, 0, &s, 0); }
static void late(const char *what) {
    static double v[N]; double sum = 0, end = now() + 4e6, t0, call, calls = 0, most = 0; int i, fd = timerfd_create(CLOCK_MONOTONIC, 0); struct itimerspec s; uint64_t n;
    memset(&s, 0, sizeof s);
    for (i = 0; i < N && now() < end; i++) {
        t0 = now() + 65000; s.it_value.tv_sec = (time_t)(t0 / 1e6); s.it_value.tv_nsec = (long)((t0 - s.it_value.tv_sec * 1e6) * 1e3);
        if (strcmp(what, "alone") == 0) { t0 = now() + 1000; s.it_value.tv_sec = (time_t)(t0 / 1e6); s.it_value.tv_nsec = (long)((t0 - s.it_value.tv_sec * 1e6) * 1e3); }
        call = now(); timerfd_settime(fd, TFD_TIMER_ABSTIME, &s, 0); call = now() - call; calls += call; if (call > most) most = call;
        if (read(fd, &n, 8) != 8) { bad++; }
        v[i] = now() - t0; if (v[i] < 0) { bad++; } sum += v[i]; }
    close(fd); qsort(v, i, sizeof v[0], cmp);
    printf("timerfd-read: late: %s: %d reads, us: mean %.0f, median %.0f, 99 of 100 %.0f, longest %.0f; the call that sets it: mean %.0f, longest %.0f\n", what, i, sum / i, v[i / 2], v[i * 99 / 100], v[i - 1], calls / i, most); }
static int sfd; static volatile uint64_t sum;
static void *taker(void *a) { uint64_t n; (void)a; while (!stop) { if (a) { struct pollfd p; p.fd = sfd; p.events = POLLIN; poll(&p, 1, 100); } if (read(sfd, &n, 8) == 8) __sync_fetch_and_add(&sum, n); else if (errno != EAGAIN) bad++; } return 0; }
static void share(void) { pthread_t t[3]; double a, b; int i; uint64_t n = 0, want; stop = 0; sum = 0; sfd = timerfd_create(CLOCK_MONOTONIC, 0);
    a = now(); set(sfd, 100000, 100000); for (i = 0; i < 3; i++) pthread_create(&t[i], 0, taker, i == 2 ? &sfd : 0);
    sleep(4); stop = 1; for (i = 0; i < 3; i++) pthread_join(t[i], 0); if (read(sfd, &n, 8) == 8) sum += n; b = now(); close(sfd);
    want = (uint64_t)((b - a) / 100); printf("timerfd-read: share: %llu expirations read, %llu passed: %s\n", (unsigned long long)sum, (unsigned long long)want, sum <= want && sum + 5 >= want ? "ok" : "WRONG"); if (!(sum <= want && sum + 5 >= want)) bad++; }
#define SETS 100000
static unsigned char told[3 * SETS + 1];
static void *chain(void *a) { int i, id; struct itimerspec s, o; for (i = 0; i < SETS; i++) { memset(&s, 0, sizeof s); id = (int)(uintptr_t)a * SETS + i + 1; s.it_value.tv_sec = 1000; s.it_interval.tv_nsec = id; if (timerfd_settime(sfd, 0, &s, &o)) bad++; __sync_fetch_and_add(&told[o.it_interval.tv_nsec], 1); } return 0; }
static void chains(void) { pthread_t t[3]; int i, twice = 0, never = 0; sfd = timerfd_create(CLOCK_MONOTONIC, 0); for (i = 0; i < 3; i++) pthread_create(&t[i], 0, chain, (void *)(uintptr_t)i); for (i = 0; i < 3; i++) pthread_join(t[i], 0); close(sfd);
    for (i = 1; i <= 3 * SETS; i++) { twice += told[i] > 1; never += told[i] == 0; } printf("timerfd-read: set: %d settings, %d told twice, %d never, the last one among them: %s\n", 3 * SETS, twice, never, twice == 0 && never == 1 ? "ok" : "WRONG"); if (twice || never != 1) bad++; }
#define K 4
static int tab[K]; static volatile unsigned long reads, sets, closes, badf;
static void *reader(void *a) { unsigned r = (unsigned)(uintptr_t)a; uint64_t n; while (!stop) { long rc = read(tab[(r = r * 1103515245u + 12345u) >> 16 & (K - 1)], &n, 8);
    if (rc == 8) { if (n == 0 || n > 100000000) bad++; __sync_fetch_and_add(&reads, 1); } else if (rc < 0 && errno == EBADF) __sync_fetch_and_add(&badf, 1); else if (!(rc < 0 && (errno == EAGAIN || errno == EINTR || errno == ECANCELED))) bad++; } return 0; }
static void *setter(void *a) { unsigned r = 7; struct itimerspec s; (void)a; while (!stop) { int fd = tab[(r = r * 1103515245u + 12345u) >> 16 & (K - 1)]; long ns = 1000 + (long)(r >> 8 & 0xffff); set(fd, ns, ns); timerfd_gettime(fd, &s); sets++; } return 0; }
static void *closer(void *a) { unsigned r = 99; (void)a; while (!stop) { int i = (r = r * 1103515245u + 12345u) >> 16 & (K - 1), fd = timerfd_create(CLOCK_MONOTONIC, r & 0x100000 ? TFD_NONBLOCK : 0); if (fd < 0) { bad++; break; } set(fd, 20000, 20000); if (dup2(fd, tab[i]) < 0) bad++; close(fd); closes++; if (r & 0x200000) { close(tab[i]); fd = timerfd_create(CLOCK_MONOTONIC, 0); set(fd, 5000, 30000); if (fd != tab[i]) { dup2(fd, tab[i]); close(fd); } } } return 0; }
static void race(int secs) { pthread_t t[4]; int i; stop = 0; for (i = 0; i < K; i++) { int fd = timerfd_create(CLOCK_MONOTONIC, 0); tab[i] = 100 + i; dup2(fd, tab[i]); close(fd); set(tab[i], 10000, 10000); }
    pthread_create(&t[0], 0, reader, (void *)1); pthread_create(&t[1], 0, reader, (void *)2); pthread_create(&t[2], 0, setter, 0); pthread_create(&t[3], 0, closer, 0);
    for (i = 0; i < secs; i++) { unsigned long was = reads; sleep(1); if (reads == was) { printf("timerfd-read: race: no read in a second\n"); bad++; } }
    stop = 1; pthread_join(t[2], 0); pthread_join(t[3], 0); for (i = 0; i < K; i++) set(tab[i], 1000, 1000000); pthread_join(t[0], 0); pthread_join(t[1], 0); for (i = 0; i < K; i++) close(tab[i]);
    printf("timerfd-read: race: %lu reads, %lu settings, %lu closes, %lu reads of a closed one\n", reads, sets, closes, badf); }
int main(void) { pthread_t t; setvbuf(stdout, 0, _IOLBF, 0);
    on(1); late("alone"); pthread_create(&t, 0, hold, 0); usleep(100000); late("beside a held big lock"); stop = 1; pthread_join(t, 0);
    { cpu_set_t s; int i; CPU_ZERO(&s); for (i = 0; i < 4; i++) CPU_SET(i, &s); sched_setaffinity(0, sizeof s, &s); }
    share(); chains(); race(8); printf("timerfd-read: %d wrong: done\n", bad); return bad != 0; }
