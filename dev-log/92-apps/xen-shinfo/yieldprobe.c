/*
 * yieldprobe: read the run delay that sched_yield accrues on one processor,
 * as KVM's xen_shinfo_test waits for it, alone and beside a busy thread.
 *
 *   yieldprobe probe SECONDS CPU
 *   yieldprobe run CPU SECONDS PROGRAM [ARG...]
 *
 * probe yields on CPU for SECONDS, reading /proc/TID/schedstat after each
 * yield as the selftest's get_run_delay does, first alone and then with a
 * spinning thread on the same processor, and prints the yields, the growth
 * of run_delay and when it first grew by 50 us. run starts PROGRAM pinned
 * to CPU, or unpinned for -1, from another processor where it sleeps but
 * every 10 s, and then prints PROGRAM's run_delay and switches, each of its
 * threads' state, wait channel, system call and kernel stack, and on Linux
 * KVM's counters of its VM from debugfs; it kills PROGRAM after SECONDS.
 * As process 1, Rach2's /sbin/init, it runs `probe 10 LAST`, LAST the last
 * processor, then /sbin/xenpoll three times when it exists, then /sbin/xen
 * -v when it exists ten times on LAST and twenty unpinned, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int stop_spin;

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Fields 1 to 3 of /proc/ID/schedstat: run time, run delay, switches. */
static int schedstat(long id, long v[3])
{
    char path[64];
    FILE *f;
    int n;

    snprintf(path, sizeof(path), "/proc/%ld/schedstat", id);
    f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    n = fscanf(f, "%ld %ld %ld", &v[0], &v[1], &v[2]);
    fclose(f);
    return n == 3 ? 0 : -1;
}

static long tid(void)
{
    return syscall(SYS_gettid);
}

static void pin(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0) {
        printf("yieldprobe: sched_setaffinity %d: %s\n", cpu, strerror(errno));
        exit(1);
    }
}

static void *spin(void *arg)
{
    (void)arg;
    while (!stop_spin) {
    }
    return NULL;
}

static void phase(const char *name, int cpu, int busy, double secs)
{
    long a[3], b[3], c[3];
    double t0, t, t50 = -1;
    long n = 0;
    pthread_t th;

    pin(cpu);
    stop_spin = 0;
    if (busy && pthread_create(&th, NULL, spin, NULL) != 0) {
        printf("yieldprobe: pthread_create failed\n");
        exit(1);
    }
    if (schedstat(tid(), a) != 0) {
        printf("yieldprobe: no /proc/%ld/schedstat\n", tid());
        exit(1);
    }
    t0 = now();
    do {
        sched_yield();
        n++;
        schedstat(tid(), c);
        t = now() - t0;
        if (t50 < 0 && c[1] - a[1] >= 50000) {
            t50 = t;
        }
    } while (t < secs);
    schedstat(tid(), b);
    if (busy) {
        stop_spin = 1;
        pthread_join(th, NULL);
    }
    printf("yieldprobe: %s: cpu %d: %ld yields in %.1f s, run_delay +%ld ns, switches +%ld, ", name, cpu,
           n, t, b[1] - a[1], b[2] - a[2]);
    if (t50 < 0) {
        printf("never +50 us\n");
    } else {
        printf("+50 us after %.3f s\n", t50);
    }
    fflush(stdout);
}

static void probe(double secs, int cpu)
{
    phase("alone", cpu, 0, secs);
    phase("busy", cpu, 1, secs);
}

/* Print one line of each thread of pid: its state, wait channel, system
 * call and schedstat. */
static void threads(pid_t pid)
{
    char path[96], buf[256], *p;
    struct dirent *e;
    DIR *d;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    d = opendir(path);
    if (!d) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char state = '?', wchan[64] = "", sc[128] = "", st[96] = "";

        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%d/task/%s/stat", (int)pid, e->d_name);
        if ((f = fopen(path, "r")) != NULL) {
            if (fgets(buf, sizeof(buf), f) && (p = strrchr(buf, ')')) != NULL && p[1]) {
                state = p[2];
            }
            fclose(f);
        }
        snprintf(path, sizeof(path), "/proc/%d/task/%s/wchan", (int)pid, e->d_name);
        if ((f = fopen(path, "r")) != NULL) {
            if (!fgets(wchan, sizeof(wchan), f)) {
                wchan[0] = 0;
            }
            fclose(f);
        }
        snprintf(path, sizeof(path), "/proc/%d/task/%s/syscall", (int)pid, e->d_name);
        if ((f = fopen(path, "r")) != NULL) {
            if (!fgets(sc, sizeof(sc), f)) {
                sc[0] = 0;
            }
            fclose(f);
        }
        snprintf(path, sizeof(path), "/proc/%d/task/%s/schedstat", (int)pid, e->d_name);
        if ((f = fopen(path, "r")) != NULL) {
            if (!fgets(st, sizeof(st), f)) {
                st[0] = 0;
            }
            fclose(f);
        }
        sc[strcspn(sc, "\n")] = 0;
        st[strcspn(st, "\n")] = 0;
        wchan[strcspn(wchan, "\n")] = 0;
        printf("yieldprobe: run:   thread %s: %c wchan %s syscall %s schedstat %s\n", e->d_name, state, wchan, sc,
               st);
        snprintf(path, sizeof(path), "/proc/%d/task/%s/stack", (int)pid, e->d_name);
        if ((f = fopen(path, "r")) != NULL) {
            int n = 0;

            while (n < 4 && fgets(buf, sizeof(buf), f)) {
                buf[strcspn(buf, "\n")] = 0;
                printf("yieldprobe: run:     stack %s\n", buf);
                n++;
            }
            fclose(f);
        }
    }
    closedir(d);
    /* Linux's KVM counters of the VM, in debugfs as PID-FD. */
    d = opendir("/sys/kernel/debug/kvm");
    if (!d) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        static const char *const names[] = {"exits", "halt_wakeup", "halt_exits", "hypercalls", "io_exits"};
        unsigned i;

        if (atoi(e->d_name) != (int)pid) {
            continue;
        }
        printf("yieldprobe: run:   kvm");
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            snprintf(path, sizeof(path), "/sys/kernel/debug/kvm/%s/%s", e->d_name, names[i]);
            if ((f = fopen(path, "r")) != NULL) {
                if (fgets(buf, sizeof(buf), f)) {
                    buf[strcspn(buf, "\n")] = 0;
                    printf(" %s %s", names[i], buf);
                }
                fclose(f);
            }
        }
        printf("\n");
    }
    closedir(d);
}

static void on_alarm(int sig)
{
    (void)sig;
}

/* Run argv pinned to cpu, or unpinned when cpu < 0, with this process on
 * another processor and asleep but every 10 s, so that it gives the child
 * no wait. */
static int run(int cpu, double secs, char **argv)
{
    struct sigaction sa;
    long v[3], last = -1;
    double t0, t;
    pid_t pid;
    int st;

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        if (cpu >= 0) {
            pin(cpu);
        }
        execv(argv[0], argv);
        printf("yieldprobe: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    if (sysconf(_SC_NPROCESSORS_ONLN) > 1) {
        pin(cpu == 0 ? 1 : 0);
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    t0 = now();
    for (;;) {
        alarm(10);
        if (waitpid(pid, &st, 0) == pid) {
            alarm(0);
            printf("yieldprobe: run: %s ended, status 0x%x, after %.1f s\n", argv[0], st, now() - t0);
            return st;
        }
        t = now() - t0;
        if (schedstat(pid, v) == 0) {
            printf("yieldprobe: run: %.0f s: run time %ld ns, run_delay %ld ns (+%ld), switches %ld\n", t, v[0], v[1],
                   last < 0 ? 0 : v[1] - last, v[2]);
            last = v[1];
        }
        threads(pid);
        if (t >= secs) {
            printf("yieldprobe: run: %s still running after %.0f s; killed\n", argv[0], t);
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            return -1;
        }
    }
}

static int last_cpu(void)
{
    cpu_set_t s;
    int c, last = 0;

    sched_getaffinity(0, sizeof(s), &s);
    for (c = 0; c < CPU_SETSIZE; c++) {
        if (CPU_ISSET(c, &s)) {
            last = c;
        }
    }
    return last;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() == 1) {
        int cpu = last_cpu(), i;
        char *xen[] = {"/sbin/xen", "-v", NULL};
        char *xenpoll[] = {"/sbin/xenpoll", NULL};
        pid_t pid;

        printf("yieldprobe: init: %ld processors, probing cpu %d\n", sysconf(_SC_NPROCESSORS_ONLN), cpu);
        pid = fork();
        if (pid == 0) {
            probe(10, cpu);
            _exit(0);
        }
        waitpid(pid, NULL, 0);
        for (i = 0; i < 3 && access("/sbin/xenpoll", X_OK) == 0; i++) {
            run(-1, 30, xenpoll);
        }
        if (access("/sbin/xen", X_OK) == 0) {
            for (i = 0; i < 10; i++) {
                printf("yieldprobe: xen pinned to cpu %d\n", cpu);
                run(cpu, 60, xen);
            }
            for (i = 0; i < 20; i++) {
                printf("yieldprobe: xen unpinned\n");
                run(-1, 60, xen);
            }
        }
        printf("yieldprobe: done\n");
        sync();
        reboot(RB_POWER_OFF);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "probe")) {
        probe(atof(argv[2]), atoi(argv[3]));
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "run")) {
        return run(atoi(argv[2]), atof(argv[3]), argv + 4) == 0 ? 0 : 1;
    }
    fprintf(stderr, "usage: yieldprobe probe SECONDS CPU | run CPU SECONDS PROGRAM [ARG...]\n");
    return 2;
}
