/**
 * nswaitmusl: time short waits beside namespaces made and dropped, and stop
 * at one that ends seconds past its limit, with the state of the machine.
 *
 * Usage: nswaitmusl [SECONDS]
 *
 * Waiter threads wait again and again in nanosleep, poll, ppoll and
 * epoll_wait, each on one of four things: the console, opened as systemd
 * opens it to ask the terminal its name (O_RDWR|O_NOCTTY|O_NONBLOCK), the
 * slave of a pseudo-terminal, the read end of a pipe nobody writes, or
 * nothing. Each limit is one of 1, 5, 20, 50, 100, 333 and 400 ms; nothing
 * is ever written, so every wait should end by its timer. Each wait is timed
 * by CLOCK_MONOTONIC against its limit. One more thread does what systemd's
 * `terminal_get_terminfo_by_dcs` does: echo off, the query written to the
 * console, polls until 333 ms after the write, the terminal restored.
 *
 * Beside them, churn processes make and drop the namespaces a service with
 * PrivateDevices, PrivateNetwork and PrivateTmp gets: a child unshares its
 * mount, network, IPC and UTS namespaces, makes its mounts slaves, mounts a
 * tmpfs with a /dev of its own, a new devpts instance, a proc and a
 * read-only bind, opens a pseudo-terminal in the new devpts, brings up its
 * loopback interface, unmounts part of it on odd rounds, and exits, so that
 * the rest goes with the namespace. A walker reads every /proc/N/fd link and
 * stats it, as `ls -l /proc/[0-9]*` / fd does, and an exec churner forks
 * children that execve /musl/hello with fifty inherited descriptors.
 *
 * A watchdog wakes every 100 ms. When a wait has gone two seconds past its
 * limit and still not returned, or a wait returns that late, the probe prints
 * the waiter's /proc task files (stat, wchan, syscall, its timed-wake record
 * and scheduler counters), the wchan of every thread of the machine, the
 * last 30 seconds of the processors' time and the time a fixed loop took,
 * and stops. A wait more than 250 ms late is printed as it ends. Every 10 s
 * it prints its progress; at the end, the lateness of each kind of wait.
 *
 * Prints "nswait: result: ok" when no wait ended two seconds late and
 * "nswait: result: late (DETAIL)" otherwise, then "NSWAIT END".
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define KINDS    4
#define TARGETS  4
#define COPIES   2
#define WAITERS  (KINDS * TARGETS * COPIES)
#define CHURNERS 4
#define BUCKETS  7
#define LATE_NS  2000000000LL
#define SHOW_NS  250000000LL
#define SHOW_MAX 200
#define HISTORY  30
#define CPUS     16
#define QUERY    "\033P+q6E616D65\033\\"
#define QUERY_NS 333000000LL

static const char *const kind_names[KINDS] = {"nanosleep", "poll", "ppoll", "epoll_wait"};
static const char *const target_names[TARGETS] = {"console", "pty", "pipe", "none"};
static const int limits_ms[] = {1, 5, 20, 50, 100, 333, 400};
/* Upper bounds of the lateness buckets, the last open. */
static const long long bucket_ns[BUCKETS - 1] = {1000000LL,   10000000LL,   100000000LL,
                                                 250000000LL, 1000000000LL, LATE_NS};
static const char *const bucket_names[BUCKETS] = {"<1ms", "<10ms", "<100ms", "<250ms",
                                                  "<1s",  "<2s",   ">=2s"};

struct waiter {
    pthread_t thread;
    int kind, target, fd, ep;
    pid_t tid;
    int in_wait;            /* 1 while inside the call, read by the watchdog */
    long long start, limit; /* ns, CLOCK_MONOTONIC, of the wait in progress */
    unsigned long waits, ready, intr;
    long long worst, worst_limit;
    unsigned long bucket[BUCKETS];
};

struct second {
    long long at;              /* ns since the probe began */
    unsigned long long cpu[8]; /* user nice system idle iowait irq softirq steal, ticks */
    long long spin;            /* ns the fixed loop took */
    unsigned long churn, walks, execs;
};

static struct waiter waiters[WAITERS];
static pthread_t churn_threads[CHURNERS], walker_thread, exec_thread, query_thread;
static int stopped;
static int shown;
static long long begin;
static unsigned long churn_rounds, churn_fail, walk_rounds, exec_rounds, query_rounds;
static long long query_worst;
static int churn_errno, churn_step;
static struct second history[HISTORY];
static int history_n;
static char late_detail[256];
static pthread_mutex_t print_lock = PTHREAD_MUTEX_INITIALIZER;
static int console_fd = -1;

/** The monotonic clock in nanoseconds. */
static long long now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/** Whether the probe has been told to stop. */
static int is_stopped(void)
{
    return __atomic_load_n(&stopped, __ATOMIC_ACQUIRE);
}

/** Tell every thread to stop. */
static void stop_all(void)
{
    __atomic_store_n(&stopped, 1, __ATOMIC_RELEASE);
}

/** Print one line under the print lock, with the time since the start. */
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Print, as printf, one line under the print lock after the seconds since
 * the start. */
static void say(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&print_lock);
    printf("nswait: %8.3f ", (double)(now_ns() - begin) / 1e9);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    pthread_mutex_unlock(&print_lock);
}

/** Copy the file `path` to stdout, each line after `prefix`, or say that it
 * cannot be read. Lines that do not begin with one of the `keep` words are
 * left out when `keep` is not NULL. */
static void dump_file(const char *prefix, const char *path, const char *const *keep)
{
    char line[512];
    FILE *f = fopen(path, "r");

    if (!f) {
        printf("%s%s: %s\n", prefix, path, strerror(errno));
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        const char *const *k;
        int want = keep == NULL;

        for (k = keep; k && *k; k++)
            want |= strncmp(line, *k, strlen(*k)) == 0;
        if (!want)
            continue;
        if (n && line[n - 1] == '\n')
            line[n - 1] = '\0';
        printf("%s%s\n", prefix, line);
    }
    fclose(f);
}

/** Print the files of thread `tid` of this process that say where it is. */
static void dump_task(pid_t tid)
{
    static const char *const status_keep[] = {"State", "TimedWake", "voluntary", "nonvoluntary",
                                              NULL};
    static const char *const sched_keep[] = {"se.sum_exec_runtime",
                                             "se.statistics",
                                             "se.nr_migrations",
                                             "nr_switches",
                                             "nr_voluntary",
                                             "nr_involuntary",
                                             "wait_",
                                             "sum_sleep",
                                             "sum_block",
                                             "exec_max",
                                             "slice_max",
                                             "policy",
                                             NULL};
    char path[96], prefix[48];

    snprintf(prefix, sizeof(prefix), "nswait: task %d: ", (int)tid);
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)tid);
    dump_file(prefix, path, NULL);
    snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", (int)tid);
    dump_file(prefix, path, NULL);
    printf("\n");
    snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", (int)tid);
    dump_file(prefix, path, NULL);
    snprintf(path, sizeof(path), "/proc/self/task/%d/status", (int)tid);
    dump_file(prefix, path, status_keep);
    snprintf(path, sizeof(path), "/proc/self/task/%d/sched", (int)tid);
    dump_file(prefix, path, sched_keep);
}

/** Print the wchan and state of every thread of every process. */
static void dump_all_tasks(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;

    if (!d) {
        printf("nswait: /proc: %s\n", strerror(errno));
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char path[600], wchan[96], stat[256];
        DIR *t;
        struct dirent *te;

        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        snprintf(path, sizeof(path), "/proc/%s/task", e->d_name);
        t = opendir(path);
        if (!t)
            continue;
        while ((te = readdir(t)) != NULL) {
            FILE *f;

            if (te->d_name[0] < '0' || te->d_name[0] > '9')
                continue;
            wchan[0] = stat[0] = '\0';
            snprintf(path, sizeof(path), "/proc/%s/task/%s/wchan", e->d_name, te->d_name);
            if ((f = fopen(path, "r")) != NULL) {
                if (!fgets(wchan, sizeof(wchan), f))
                    wchan[0] = '\0';
                fclose(f);
            }
            snprintf(path, sizeof(path), "/proc/%s/task/%s/stat", e->d_name, te->d_name);
            if ((f = fopen(path, "r")) != NULL) {
                if (!fgets(stat, sizeof(stat), f))
                    stat[0] = '\0';
                fclose(f);
            }
            strtok(wchan, "\n");
            strtok(stat, "\n");
            printf("nswait: all: %s/%s wchan=%s stat=%s\n", e->d_name, te->d_name, wchan, stat);
        }
        closedir(t);
    }
    closedir(d);
}

/** Print the seconds of history kept, oldest first. */
static void dump_history(void)
{
    int i, n = history_n < HISTORY ? history_n : HISTORY;

    printf("nswait: history: at user nice system idle iowait irq softirq steal spin_us churn walks "
           "execs\n");
    for (i = history_n - n; i < history_n; i++) {
        const struct second *s = &history[i % HISTORY];
        const struct second *p = i > history_n - n ? &history[(i - 1) % HISTORY] : NULL;
        unsigned long long d[8];
        int j;

        for (j = 0; j < 8; j++)
            d[j] = p ? s->cpu[j] - p->cpu[j] : 0;
        printf("nswait: history: %.1f %llu %llu %llu %llu %llu %llu %llu %llu %lld %lu %lu %lu\n",
               (double)s->at / 1e9, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], s->spin / 1000,
               p ? s->churn - p->churn : 0, p ? s->walks - p->walks : 0,
               p ? s->execs - p->execs : 0);
    }
}

/** Stop the probe for the wait of `w`, `late` ns past its limit, printing
 * the state of the machine once. `still` says whether the wait has not yet
 * returned. */
static void report_late(struct waiter *w, long long late, int still)
{
    if (__atomic_exchange_n(&shown, 1, __ATOMIC_ACQ_REL))
        return;
    snprintf(late_detail, sizeof(late_detail), "%s on %s, limit %lld ms, %lld ms late%s",
             kind_names[w->kind], target_names[w->target], w->limit / 1000000, late / 1000000,
             still ? " and still waiting" : "");
    pthread_mutex_lock(&print_lock);
    printf("nswait: %8.3f LATE: tid %d %s\n", (double)(now_ns() - begin) / 1e9, (int)w->tid,
           late_detail);
    dump_task(w->tid);
    dump_file("nswait: loadavg: ", "/proc/loadavg", NULL);
    dump_history();
    dump_all_tasks();
    fflush(stdout);
    pthread_mutex_unlock(&print_lock);
    stop_all();
}

/** Wait once on `w`'s thing for `ms` milliseconds; return the call's
 * result. */
static int wait_once(struct waiter *w, int ms)
{
    struct pollfd p;
    struct timespec ts;
    struct epoll_event ev;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    p.fd = w->fd;
    p.events = POLLIN;
    p.revents = 0;
    switch (w->kind) {
    case 0:
        /* interval: the timed wait, whose lateness is measured */
        return nanosleep(&ts, NULL);
    case 1:
        return poll(&p, w->fd >= 0 ? 1 : 0, ms);
    case 2:
        return ppoll(&p, w->fd >= 0 ? 1 : 0, &ts, NULL);
    default:
        return epoll_wait(w->ep, &ev, 1, ms);
    }
}

/** A waiter thread: wait, time the wait, and judge it, until stopped. */
static void *waiter_main(void *arg)
{
    struct waiter *w = arg;
    unsigned int seed = (unsigned int)(w - waiters) * 2654435761u + 1u;

    w->tid = (pid_t)syscall(SYS_gettid);
    while (!is_stopped()) {
        int ms, rc, b;
        long long end, late;

        seed = seed * 1103515245u + 12345u;
        ms = limits_ms[(seed >> 16) % (sizeof(limits_ms) / sizeof(limits_ms[0]))];
        w->limit = (long long)ms * 1000000LL;
        w->start = now_ns();
        __atomic_store_n(&w->in_wait, 1, __ATOMIC_RELEASE);
        rc = wait_once(w, ms);
        end = now_ns();
        __atomic_store_n(&w->in_wait, 0, __ATOMIC_RELEASE);
        if (rc < 0 && errno == EINTR) {
            w->intr++;
            continue;
        }
        if (rc > 0) {
            char buf[64];

            w->ready++;
            if (w->fd >= 0 && read(w->fd, buf, sizeof(buf)) < 0 && errno != EAGAIN)
                say("read of %s: %s\n", target_names[w->target], strerror(errno));
            continue;
        }
        w->waits++;
        late = end - w->start - w->limit;
        for (b = 0; b < BUCKETS - 1 && late >= bucket_ns[b]; b++)
            ;
        w->bucket[b]++;
        if (late > w->worst) {
            w->worst = late;
            w->worst_limit = w->limit;
        }
        if (late >= LATE_NS) {
            report_late(w, late, 0);
            break;
        }
        if (late >= SHOW_NS && __atomic_fetch_add(&shown, 0, __ATOMIC_ACQUIRE) == 0) {
            static int lines;

            if (__atomic_fetch_add(&lines, 1, __ATOMIC_ACQ_REL) < SHOW_MAX)
                say("late: tid %d %s on %s, limit %d ms, %lld ms late\n", (int)w->tid,
                    kind_names[w->kind], target_names[w->target], ms, late / 1000000);
        }
    }
    return NULL;
}

/** systemd's query of the console's name, again and again: echo off, the
 * query written, polls until 333 ms after the write, the terminal
 * restored. A round that ends two seconds late stops the probe. */
static void *query_main(void *arg)
{
    struct waiter q;

    (void)arg;
    memset(&q, 0, sizeof(q));
    q.kind = 2;
    q.target = 0;
    q.tid = (pid_t)syscall(SYS_gettid);
    while (!is_stopped()) {
        struct termios old, quiet;
        long long start, end, late;
        int have = tcgetattr(console_fd, &old) == 0;

        if (have) {
            quiet = old;
            quiet.c_lflag &= ~(tcflag_t)(ECHO | ICANON);
            tcsetattr(console_fd, TCSANOW, &quiet);
        }
        if (write(console_fd, QUERY, sizeof(QUERY) - 1) < 0)
            say("query write: %s\n", strerror(errno));
        start = now_ns();
        q.start = start;
        q.limit = QUERY_NS;
        for (;;) {
            struct pollfd p;
            struct timespec ts;
            long long n = now_ns(), left = start + QUERY_NS - n;
            char c;
            int rc;

            if (left <= 0)
                break;
            ts.tv_sec = (time_t)(left / 1000000000LL);
            ts.tv_nsec = (long)(left % 1000000000LL);
            p.fd = console_fd;
            p.events = POLLIN;
            p.revents = 0;
            rc = ppoll(&p, 1, &ts, NULL);
            if (rc <= 0)
                break;
            if (read(console_fd, &c, 1) < 0 && errno != EAGAIN)
                break;
        }
        end = now_ns();
        if (have)
            tcsetattr(console_fd, TCSANOW, &old);
        late = end - start - QUERY_NS;
        if (late > query_worst)
            query_worst = late;
        query_rounds++;
        if (late >= LATE_NS) {
            report_late(&q, late, 0);
            break;
        }
        /* interval: the console is asked again after 50 ms */
        usleep(50000);
    }
    return NULL;
}

/** Make the path `base/name` in `out`. */
static void join(char *out, size_t size, const char *base, const char *name)
{
    snprintf(out, size, "%s/%s", base, name);
}

/** In a child: make and use the namespaces of one round under `base`, and
 * exit with the step that failed, or 0. */
static void churn_child(const char *base, unsigned long round)
{
    char dev[128], pts[128], proc[128], run[128], null[128], ptmx[128];
    struct ifreq ifr;
    int fd, s, m;

    join(dev, sizeof(dev), base, "dev");
    join(pts, sizeof(pts), base, "dev/pts");
    join(proc, sizeof(proc), base, "proc");
    join(run, sizeof(run), base, "run");
    join(null, sizeof(null), base, "dev/null");
    join(ptmx, sizeof(ptmx), base, "dev/pts/ptmx");
    if (unshare(CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS) != 0)
        _exit(1);
    if (mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) != 0)
        _exit(2);
    if (mount("tmpfs", base, "tmpfs", MS_NOSUID | MS_NODEV, "mode=755") != 0)
        _exit(3);
    if (mkdir(dev, 0755) != 0 || mkdir(proc, 0755) != 0 || mkdir(run, 0755) != 0)
        _exit(4);
    if (mount("tmpfs", dev, "tmpfs", MS_NOSUID | MS_NOEXEC, "mode=755") != 0)
        _exit(5);
    if (mkdir(pts, 0755) != 0)
        _exit(6);
    if (mount("devpts", pts, "devpts", MS_NOSUID | MS_NOEXEC,
              "newinstance,ptmxmode=0666,mode=620") != 0)
        _exit(7);
    if (mknod(null, S_IFCHR | 0666, makedev(1, 3)) != 0)
        _exit(8);
    if (mount("proc", proc, "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
        _exit(9);
    if (mount("/tmp", run, NULL, MS_BIND | MS_REC, NULL) != 0)
        _exit(10);
    if (mount(NULL, run, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) != 0)
        _exit(11);
    m = open(ptmx, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (m < 0)
        _exit(12);
    {
        int unlock = 0;
        int n;
        char name[160];

        if (ioctl(m, TIOCSPTLCK, &unlock) != 0 || ioctl(m, TIOCGPTN, &n) != 0)
            _exit(13);
        snprintf(name, sizeof(name), "%s/%d", pts, n);
        fd = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd < 0)
            _exit(14);
        close(fd);
    }
    close(m);
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        _exit(15);
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "lo");
    if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0)
        _exit(16);
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) != 0)
        _exit(17);
    close(s);
    if (sethostname("nswait", 6) != 0)
        _exit(18);
    if (round & 1) {
        if (umount2(proc, MNT_DETACH) != 0 || umount2(pts, MNT_DETACH) != 0)
            _exit(19);
    }
    _exit(0);
}

/** A churn thread: fork a child that makes and drops namespaces, again and
 * again, under its own directory. */
static void *churn_main(void *arg)
{
    char base[64];
    unsigned long round = 0;

    snprintf(base, sizeof(base), "/tmp/nswait/%d", (int)(intptr_t)arg);
    mkdir(base, 0755);
    while (!is_stopped()) {
        pid_t pid = fork();
        int status;

        if (pid == 0)
            churn_child(base, round);
        if (pid < 0) {
            say("fork: %s\n", strerror(errno));
            /* interval: a failed fork or open is tried again after 100 ms */
            usleep(100000);
            continue;
        }
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
        round++;
        __atomic_fetch_add(&churn_rounds, 1, __ATOMIC_RELAXED);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (__atomic_fetch_add(&churn_fail, 1, __ATOMIC_RELAXED) == 0) {
                churn_step = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
                say("churn: first failure at step %d\n", churn_step);
            }
        }
    }
    return NULL;
}

/** The walker: read and stat every /proc/N/fd link, again and again. */
static void *walker_main(void *arg)
{
    (void)arg;
    while (!is_stopped()) {
        DIR *d = opendir("/proc");
        struct dirent *e;

        if (!d) {
            /* interval: a failed fork or open is tried again after 100 ms */
            usleep(100000);
            continue;
        }
        while ((e = readdir(d)) != NULL && !is_stopped()) {
            char path[272], link[544], target[256];
            DIR *f;
            struct dirent *fe;

            if (e->d_name[0] < '0' || e->d_name[0] > '9')
                continue;
            snprintf(path, sizeof(path), "/proc/%s/fd", e->d_name);
            f = opendir(path);
            if (!f)
                continue;
            while ((fe = readdir(f)) != NULL) {
                struct stat st;

                if (fe->d_name[0] == '.')
                    continue;
                snprintf(link, sizeof(link), "%s/%s", path, fe->d_name);
                (void)readlink(link, target, sizeof(target));
                (void)lstat(link, &st);
                (void)stat(link, &st);
            }
            closedir(f);
        }
        closedir(d);
        __atomic_fetch_add(&walk_rounds, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

/** The exec churner: fork children that execve /musl/hello with fifty
 * inherited descriptors and output to /dev/null. */
static void *exec_main(void *arg)
{
    (void)arg;
    while (!is_stopped()) {
        pid_t pid = fork();
        int status;

        if (pid == 0) {
            char *argv[] = {"hello", NULL};
            char *envp[] = {NULL};
            int null = open("/dev/null", O_RDWR), i;

            if (null >= 0) {
                dup2(null, 1);
                dup2(null, 2);
            }
            for (i = 0; i < 50; i++)
                (void)dup(null);
            execve("/musl/hello", argv, envp);
            _exit(127);
        }
        if (pid < 0) {
            /* interval: a failed fork or open is tried again after 100 ms */
            usleep(100000);
            continue;
        }
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
        __atomic_fetch_add(&exec_rounds, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

/** Read the machine's processor times, summed over the processors. */
static void read_cpu(unsigned long long cpu[8])
{
    FILE *f = fopen("/proc/stat", "r");

    memset(cpu, 0, 8 * sizeof(cpu[0]));
    if (!f)
        return;
    if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &cpu[0], &cpu[1], &cpu[2], &cpu[3],
               &cpu[4], &cpu[5], &cpu[6], &cpu[7]) != 8)
        memset(cpu, 0, 8 * sizeof(cpu[0]));
    fclose(f);
}

/** The time in ns a fixed loop takes, which grows when the host takes the
 * processor or slows it. */
static long long spin(void)
{
    volatile unsigned long x = 0;
    long long t0 = now_ns();
    unsigned long i;

    for (i = 0; i < 2000000UL; i++)
        x += i ^ (x >> 3);
    return now_ns() - t0;
}

/** Print what the waits of each kind and thing came to. */
static void summary(void)
{
    int k, t, b, i;

    printf("nswait: summary: kind target waits ready intr worst_ms worst_limit_ms");
    for (b = 0; b < BUCKETS; b++)
        printf(" %s", bucket_names[b]);
    printf("\n");
    for (k = 0; k < KINDS; k++) {
        for (t = 0; t < TARGETS; t++) {
            unsigned long waits = 0, ready = 0, intr = 0, bucket[BUCKETS];
            long long worst = 0, worst_limit = 0;

            memset(bucket, 0, sizeof(bucket));
            for (i = 0; i < WAITERS; i++) {
                struct waiter *w = &waiters[i];

                if (w->kind != k || w->target != t)
                    continue;
                waits += w->waits;
                ready += w->ready;
                intr += w->intr;
                if (w->worst > worst) {
                    worst = w->worst;
                    worst_limit = w->worst_limit;
                }
                for (b = 0; b < BUCKETS; b++)
                    bucket[b] += w->bucket[b];
            }
            printf("nswait: summary: %s %s %lu %lu %lu %.1f %lld", kind_names[k], target_names[t],
                   waits, ready, intr, (double)worst / 1e6, worst_limit / 1000000);
            for (b = 0; b < BUCKETS; b++)
                printf(" %lu", bucket[b]);
            printf("\n");
        }
    }
    printf("nswait: summary: query rounds %lu worst %.1f ms late\n", query_rounds,
           (double)query_worst / 1e6);
    printf(
        "nswait: summary: churn %lu rounds, %lu failed (first at step %d), walks %lu, execs %lu\n",
        churn_rounds, churn_fail, churn_step, walk_rounds, exec_rounds);
}

/** Open what waiter `w` waits on. Returns 0, or -1 with a message. */
static int open_target(struct waiter *w)
{
    int p[2];

    w->fd = -1;
    switch (w->target) {
    case 0:
        w->fd = open("/dev/console", O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
        break;
    case 1: {
        int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        char *name;

        if (m < 0 || grantpt(m) != 0 || unlockpt(m) != 0 || (name = ptsname(m)) == NULL)
            break;
        w->fd = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
        /* the master stays open, unread and unwritten, for the probe's life */
        break;
    }
    case 2:
        if (pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0)
            w->fd = p[0];
        break;
    default:
        break;
    }
    if (w->target != 3 && w->fd < 0) {
        printf("nswait: open %s: %s\n", target_names[w->target], strerror(errno));
        return -1;
    }
    w->ep = -1;
    if (w->kind == 3) {
        struct epoll_event ev;

        w->ep = epoll_create1(EPOLL_CLOEXEC);
        if (w->ep < 0) {
            printf("nswait: epoll_create1: %s\n", strerror(errno));
            return -1;
        }
        ev.events = EPOLLIN;
        ev.data.u32 = 0;
        if (w->fd >= 0 && epoll_ctl(w->ep, EPOLL_CTL_ADD, w->fd, &ev) != 0) {
            printf("nswait: epoll_ctl %s: %s\n", target_names[w->target], strerror(errno));
            return -1;
        }
    }
    return 0;
}

/** Mount a tmpfs on /tmp and open the console and each waiter's target.
 * Returns 0, or -1 after printing the result line of a failed setup. */
static int setup(void)
{
    int i;

    if (mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777") != 0)
        printf("nswait: mount /tmp: %s, going on with what is there\n", strerror(errno));
    mkdir("/tmp/nswait", 0755);
    console_fd = open("/dev/console", O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (console_fd < 0) {
        printf("nswait: open /dev/console: %s\n", strerror(errno));
        printf("nswait: result: setup failed\nNSWAIT END\n");
        return -1;
    }
    for (i = 0; i < WAITERS; i++) {
        waiters[i].kind = i % KINDS;
        waiters[i].target = (i / KINDS) % TARGETS;
        if (waiters[i].kind == 0)
            waiters[i].target = 3;
        if (open_target(&waiters[i]) != 0) {
            printf("nswait: result: setup failed\nNSWAIT END\n");
            return -1;
        }
    }
    return 0;
}

/** Start the waiters, the churners, the walker, the exec churner and the
 * query. Returns 0, or -1 when a waiter could not be started. */
static int start_threads(void)
{
    int i, rc;

    for (i = 0; i < WAITERS; i++) {
        rc = pthread_create(&waiters[i].thread, NULL, waiter_main, &waiters[i]);
        if (rc != 0) {
            printf("nswait: pthread_create: %s\n", strerror(rc));
            return -1;
        }
    }
    for (i = 0; i < CHURNERS; i++)
        pthread_create(&churn_threads[i], NULL, churn_main, (void *)(intptr_t)i);
    pthread_create(&walker_thread, NULL, walker_main, NULL);
    pthread_create(&exec_thread, NULL, exec_main, NULL);
    pthread_create(&query_thread, NULL, query_main, NULL);
    return 0;
}

/** Report the first waiter that is still in a wait two seconds past its
 * limit at the time `t1`, which stops the run. */
static void check_waiters(long long t1)
{
    int i;

    for (i = 0; i < WAITERS; i++) {
        struct waiter *w = &waiters[i];

        if (__atomic_load_n(&w->in_wait, __ATOMIC_ACQUIRE)) {
            long long over = t1 - w->start - w->limit;

            if (over >= LATE_NS && __atomic_load_n(&w->in_wait, __ATOMIC_ACQUIRE)) {
                report_late(w, over, 1);
                return;
            }
        }
    }
}

/** Keep one second's processors' time, spin time and counts at `t1` in the
 * history, and move `*next` to the next whole second. */
static void note_second(long long t1, long long *next)
{
    struct second *s = &history[history_n % HISTORY];

    s->at = t1 - begin;
    read_cpu(s->cpu);
    s->spin = spin();
    s->churn = churn_rounds;
    s->walks = walk_rounds;
    s->execs = exec_rounds;
    history_n++;
    *next += 1000000000LL;
    if (*next < t1)
        *next = t1 + 1000000000LL;
}

/** Print the waits so far, the worst lateness and the churn's counts. */
static void progress(void)
{
    unsigned long waits = 0;
    long long worst = 0;
    int i;

    for (i = 0; i < WAITERS; i++) {
        waits += waiters[i].waits;
        if (waiters[i].worst > worst)
            worst = waiters[i].worst;
    }
    say("progress: %lu waits, worst %.1f ms late, query %lu worst %.1f ms, churn %lu "
        "(%lu failed), walks %lu, execs %lu, spin %lld us\n",
        waits, (double)worst / 1e6, query_rounds, (double)query_worst / 1e6, churn_rounds,
        churn_fail, walk_rounds, exec_rounds,
        history_n ? history[(history_n - 1) % HISTORY].spin / 1000 : 0);
}

/** Wait up to 30 s for every waiter to leave its wait after the stop. A
 * thread still stuck there is not joined: the exit ends it. */
static void drain(void)
{
    int i;

    for (i = 0; i < 300; i++) {
        int j, busy = 0;
        struct timespec ts = {0, 100000000L};

        for (j = 0; j < WAITERS; j++)
            busy |= __atomic_load_n(&waiters[j].in_wait, __ATOMIC_ACQUIRE);
        if (!busy)
            return;
        /* interval: the waiters are looked at every 100 ms */
        nanosleep(&ts, NULL);
    }
    say("a waiter is still in its wait 30 s after the stop\n");
}

/** Run the waiters, the console query and the churn for SECONDS, 600 by
 * default, or until a wait is two seconds late. Exits 0 when no wait was
 * that late, and 1 when one was or the setup failed. */
int main(int argc, char **argv)
{
    long long seconds = argc > 1 ? atoll(argv[1]) : 600;
    long long next_second, next_progress;

    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    begin = now_ns();
    signal(SIGPIPE, SIG_IGN);
    if (setup() != 0)
        return 1;
    say("start: %d waiters, %d churners, a walker, an exec churner and the query, %lld s\n",
        WAITERS, CHURNERS, seconds);
    if (start_threads() != 0)
        return 1;
    next_second = now_ns();
    next_progress = next_second + 10000000000LL;
    while (!is_stopped()) {
        struct timespec ts = {0, 100000000L};
        long long t0 = now_ns(), t1, late;

        /* interval: the watchdog wakes every 100 ms */
        nanosleep(&ts, NULL);
        t1 = now_ns();
        late = t1 - t0 - 100000000LL;
        if (late >= LATE_NS)
            say("watchdog woke %lld ms late\n", late / 1000000);
        check_waiters(t1);
        if (t1 >= next_second)
            note_second(t1, &next_second);
        if (t1 >= next_progress) {
            progress();
            next_progress += 10000000000LL;
        }
        if (t1 - begin >= seconds * 1000000000LL)
            stop_all();
    }
    drain();
    pthread_mutex_lock(&print_lock);
    summary();
    if (shown)
        printf("nswait: result: late (%s)\n", late_detail);
    else
        printf("nswait: result: ok\n");
    printf("NSWAIT END\n");
    fflush(stdout);
    _exit(shown ? 1 : 0);
}
