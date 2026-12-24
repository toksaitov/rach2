/* load: a short load on every path that takes a thread's own lock: timed
 * waits, wakes, signals, stops under a tracer, changes of policy, nice value,
 * affinity, session and cgroup, priority inheritance, a step of the clock and
 * ends. As process 1; it ends with the lock checker's counts, if it has any. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex
#define SYS_futex SYS_futex_time64
#endif

static volatile int stop, caught;
static volatile uint32_t word;
static int pipes[2], failures;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(int us)
{
    struct timespec t = {0, us * 1000};

    nanosleep(&t, NULL);
}

static void part(const char *name, int ok)
{
    printf("load: %-28s %s\n", name, ok ? "ok" : "FAILS");
    failures += !ok;
}

static void on_signal(int s)
{
    (void)s;
    caught++;
}

/* Sleeps, polls and waits on a futex with timeouts, until `stop`. */
static void *sleeps(void *arg)
{
    struct pollfd p = {pipes[0], POLLIN, 0};
    struct timespec t;
    long n = 0;
    char c;

    while (!stop) {
        nap(50);
        t.tv_sec = 0;
        t.tv_nsec = 80000;
        if (ppoll(&p, 1, &t, NULL) == 1) {
            (void)!read(pipes[0], &c, 1);
        }
        t.tv_sec = 0;
        t.tv_nsec = 70000;
        syscall(SYS_futex, &word, 128, 0, &t, NULL, 0);
        n++;
    }
    *(long *)arg = n;
    return NULL;
}

/* Wakes the others by the pipe, the futex and signals. */
static void *wakes(void *arg)
{
    long n = 0;

    while (!stop) {
        (void)!write(pipes[1], "x", 1);
        syscall(SYS_futex, &word, 129, 1, NULL, NULL, 0);
        syscall(SYS_kill, getpid(), SIGUSR1);
        nap(30);
        n++;
    }
    *(long *)arg = n;
    return NULL;
}

static void waits_part(void)
{
    pthread_t th[6];
    long n[6] = {0};
    int i, all = 1;
    double begun = now();

    (void)!pipe2(pipes, O_NONBLOCK);
    for (i = 0; i < 6; i++) {
        pthread_create(&th[i], NULL, i < 4 ? sleeps : wakes, &n[i]);
    }
    for (i = 0; now() - begun < 0.4; i++) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET(i & 3, &set);
        CPU_SET((i >> 2) & 3, &set);
        pthread_setaffinity_np(th[i % 6], sizeof(set), &set);
        nap(5000);
    }
    stop = 1;
    for (i = 0; i < 6; i++) {
        pthread_join(th[i], NULL);
        all &= n[i] > 100;
    }
    stop = 0;
    printf("load: rounds %ld %ld %ld %ld, wakes %ld %ld, signals %d, %.0f ms\n", n[0], n[1], n[2],
           n[3], n[4], n[5], caught, (now() - begun) * 1e3);
    part("timed waits and wakes", all && caught > 0);
}

static void policy_part(void)
{
    struct sched_param fifo = {10}, none = {0};
    int i, st, ok = 1;
    pid_t pid = fork();

    if (pid == 0) {
        setsid();
        for (;;) {
            nap(100);
        }
    }
    for (i = 0; i < 200; i++) {
        ok &= syscall(SYS_sched_setscheduler, pid, SCHED_FIFO, &fifo) == 0;
        nap(50);
        ok &= syscall(SYS_sched_setscheduler, pid, SCHED_IDLE, &none) == 0;
        ok &= setpriority(PRIO_PROCESS, pid, i % 20) == 0;
        nap(50);
        ok &= syscall(SYS_sched_setscheduler, pid, SCHED_OTHER, &none) == 0;
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    part("policies and nice values", ok);
}

static pthread_mutex_t pi;

static void *pi_waiter(void *arg)
{
    int i;

    for (i = 0; i < 100; i++) {
        pthread_mutex_lock(&pi);
        nap(20);
        pthread_mutex_unlock(&pi);
    }
    return arg;
}

static void pi_part(void)
{
    struct sched_param high = {20};
    pthread_mutexattr_t a;
    pthread_t th[3];
    int i, rc;

    pthread_mutexattr_init(&a);
    rc = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&pi, &a);
    for (i = 0; i < 3; i++) {
        pthread_create(&th[i], NULL, pi_waiter, NULL);
    }
    pthread_setschedparam(th[1], SCHED_FIFO, &high);
    for (i = 0; i < 3; i++) {
        pthread_join(th[i], NULL);
    }
    part("priority inheritance", rc == 0);
}

static void stop_part(void)
{
    int i, st, ok = 1;
    pid_t pid = fork();

    if (pid == 0) {
        for (;;) {
            nap(100);
            getppid();
        }
    }
    for (i = 0; i < 50; i++) {
        kill(pid, SIGSTOP);
        ok &= waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st);
        kill(pid, SIGCONT);
        ok &= waitpid(pid, &st, WCONTINUED) == pid && WIFCONTINUED(st);
    }
    part("stops and continues", ok);
    for (i = 0; i < 50; i++) {
        int k;

        ok &= ptrace(PTRACE_ATTACH, pid, 0, 0) == 0 && waitpid(pid, &st, 0) == pid;
        for (k = 0; k < 4; k++) {
            ok &= ptrace(PTRACE_SYSCALL, pid, 0, 0) == 0 && waitpid(pid, &st, 0) == pid;
        }
        ok &= ptrace(PTRACE_DETACH, pid, 0, 0) == 0;
        ok &= ptrace(PTRACE_SEIZE, pid, 0, 0) == 0 && ptrace(PTRACE_INTERRUPT, pid, 0, 0) == 0 &&
              waitpid(pid, &st, 0) == pid;
        ok &= ptrace(PTRACE_LISTEN, pid, 0, 0) == 0 || errno == EIO;
        kill(pid, SIGCONT);
        ptrace(PTRACE_INTERRUPT, pid, 0, 0);
        ok &= waitpid(pid, &st, 0) == pid;
        ptrace(PTRACE_DETACH, pid, 0, 0);
    }
    kill(pid, SIGSTOP);
    waitpid(pid, &st, WUNTRACED);
    kill(pid, SIGKILL);
    ok &= waitpid(pid, &st, 0) == pid && WIFSIGNALED(st);
    part("stops under a tracer, a kill", ok);
}

static void *reads_timer(void *arg)
{
    uint64_t n;
    int i;

    for (i = 0; i < 100; i++) {
        (void)!read(*(int *)arg, &n, sizeof(n));
    }
    return NULL;
}

static void timers_part(void)
{
    struct itimerspec every = {{0, 200000}, {0, 200000}};
    struct sigevent ev;
    struct epoll_event e = {EPOLLIN, {0}};
    int fd = timerfd_create(CLOCK_MONOTONIC, 0), ep = epoll_create1(0), i, ok = 1;
    timer_t id;
    pthread_t th;

    timerfd_settime(fd, 0, &every, NULL);
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
    pthread_create(&th, NULL, reads_timer, &fd);
    for (i = 0; i < 100; i++) {
        ok &= epoll_wait(ep, &e, 1, 1000) >= 0;
    }
    pthread_join(th, NULL);
    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR2;
    ok &= timer_create(CLOCK_MONOTONIC, &ev, &id) == 0 && timer_settime(id, 0, &every, NULL) == 0;
    caught = 0;
    for (i = 0; i < 100; i++) {
        nap(1000);
    }
    timer_delete(id);
    part("a timerfd and a timer", ok && caught > 0);
}

static void *sleeps_to(void *arg)
{
    (void)arg;
    clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, arg, NULL);
    return NULL;
}

static void clock_part(void)
{
    struct timespec t, at;
    pthread_t th;
    double begun = now();

    clock_gettime(CLOCK_REALTIME, &t);
    at = t;
    at.tv_sec += 100;
    pthread_create(&th, NULL, sleeps_to, &at);
    nap(20000);
    t.tv_sec += 200;
    clock_settime(CLOCK_REALTIME, &t);
    pthread_join(th, NULL);
    part("a step of the clock", now() - begun < 5);
}

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), n;

    if (fd < 0) {
        return 0;
    }
    n = write(fd, text, strlen(text));
    close(fd);
    return n > 0;
}

static void group_part(void)
{
    char text[16];
    int i, st, ok = 1;
    pid_t pid;

    mkdir("/sys", 0755);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("none", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    ok &= put("/sys/fs/cgroup/cgroup.subtree_control", "+cpu");
    ok &= mkdir("/sys/fs/cgroup/a", 0755) == 0;
    pid = fork();
    if (pid == 0) {
        for (;;) {
            nap(100);
        }
    }
    snprintf(text, sizeof(text), "%d", pid);
    for (i = 0; i < 100; i++) {
        ok &= put("/sys/fs/cgroup/a/cgroup.procs", text);
        nap(100);
        ok &= put("/sys/fs/cgroup/cgroup.procs", text);
        nap(100);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    part("moves between cgroups", ok);
}

static void ends_part(void)
{
    int i, st, ok = 1;

    for (i = 0; i < 200; i++) {
        pid_t pid = fork();

        if (pid == 0) {
            nap(i);
            _exit(i & 63);
        }
        ok &= waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == (i & 63);
    }
    part("ends and waits for them", ok);
}

int main(void)
{
    static char text[8192];
    struct sigaction sa;
    int fd, n;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    waits_part();
    policy_part();
    pi_part();
    stop_part();
    timers_part();
    clock_part();
    group_part();
    ends_part();
    fd = open("/proc/lockdep_stats", O_RDONLY);
    if (fd >= 0) {
        n = read(fd, text, sizeof(text) - 1);
        text[n > 0 ? n : 0] = 0;
        printf("%s", text);
    }
    printf("load: done, %d parts fail\n", failures);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
