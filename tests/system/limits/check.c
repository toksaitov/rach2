/* Exercise the cgroup controllers in a disposable RAM boot and power off. */

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG  "/sys/fs/cgroup"
#define MIB (1024L * 1024L)

/* Counts the freezer's children keep in memory shared with process 1: two
 * loops' passes, the signals taken and the reads done. */
static volatile long *shared;

/* The write end of the pipe on which a child of the memory and cpu checks
 * says it is ready, or -1. */
static int ready_fd = -1;

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "LIMITS FAIL: %s: %s\n", what, strerror(error));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Write a whole record to a control file. Return 0 or the negative errno. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    int rc = 0;

    if (fd < 0) {
        return -errno;
    }
    if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
        rc = -errno;
    }
    close(fd);
    return rc;
}

/** Read a control file into buf. */
static void get(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    check(fd >= 0, path);
    n = read(fd, buf, cap - 1);
    check(n >= 0, path);
    buf[n] = 0;
    close(fd);
}

/** The number in a control file, or after "key " in it when key is given. */
static long long number(const char *path, const char *key)
{
    char buf[1024], *at = buf;

    get(path, buf, sizeof(buf));
    if (key) {
        size_t len = strlen(key);

        for (at = buf; at && strncmp(at, key, len) != 0;
             at = strchr(at, '\n'), at = at ? at + 1 : 0) {
        }
        check(at != NULL, key);
        at += len;
    }
    return strtoll(at, NULL, 10);
}

/** Make a group below the root. */
static void group(const char *path)
{
    check(mkdir(path, 0755) == 0, path);
}

/** Move the process pid into the group at path. */
static void move(const char *path, pid_t pid)
{
    char file[256], text[32];

    snprintf(file, sizeof(file), "%s/cgroup.procs", path);
    snprintf(text, sizeof(text), "%d\n", (int)pid);
    check(put(file, text) == 0, file);
}

/** Wait for a child and return its status. */
static int reap(pid_t pid)
{
    int status;

    check(waitpid(pid, &status, 0) == pid, "reap");
    return status;
}

/** Fork a child that waits on a pipe before running fn, moved into the group
 * at path first. */
static pid_t start_in(const char *path, void (*fn)(long), long arg)
{
    int go[2];
    pid_t pid;
    char c;

    check(pipe(go) == 0, "pipe");
    pid = fork();
    check(pid >= 0, "fork");
    if (pid == 0) {
        close(go[1]);
        if (read(go[0], &c, 1) != 1) {
            _exit(90);
        }
        close(go[0]);
        fn(arg);
        _exit(0);
    }
    close(go[0]);
    move(path, pid);
    check(write(go[1], "g", 1) == 1, "start");
    close(go[1]);
    return pid;
}

/** Say on ready_fd that this process is ready, by its process ID, and close
 * it; end the process with `status` when the pipe takes no ID. */
static void say_ready(int status)
{
    pid_t self = getpid();

    if (write(ready_fd, &self, sizeof(self)) != (ssize_t)sizeof(self)) {
        _exit(status);
    }
    close(ready_fd);
}

/** Read from `fd` the IDs of `count` children that say they are ready, as
 * say_ready writes them, into `ids`, and close it. A child that ends first
 * closes its end, so the read comes short once every other writer has
 * closed its own. */
static void wait_ready(int fd, pid_t *ids, int count, const char *what)
{
    size_t want = (size_t)count * sizeof(*ids), got = 0;
    ssize_t n = 1;

    while (got < want && n > 0) {
        n = read(fd, (char *)ids + got, want - got);
        got += n > 0 ? (size_t)n : 0;
    }
    close(fd);
    check(got == want, what);
}

/** Touch `mib` MiB of new anonymous memory, then wait for a signal. */
static void hold(long mib)
{
    long i;

    for (i = 0; i < mib; i++) {
        char *p = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            _exit(91);
        }
        memset(p, 1, MIB);
    }
    for (;;) {
        pause();
    }
}

/** Touch new anonymous memory a MiB at a time without end. */
static void grow(long unused)
{
    (void)unused;
    hold(1L << 20);
}

/** Wait until the group at path holds no process. */
static void drain(const char *path)
{
    char file[256], buf[256];

    snprintf(file, sizeof(file), "%s/cgroup.events", path);
    for (;;) {
        get(file, buf, sizeof(buf));
        if (strstr(buf, "populated 0")) {
            return;
        }
        usleep(10000);
    }
}

/** Fork children that pause until a fork fails. Return how many were made,
 * with the failing errno in *error. */
static int fork_until_refused(int *error)
{
    int n = 0;

    for (;;) {
        pid_t pid = fork();

        if (pid < 0) {
            *error = errno;
            return n;
        }
        if (pid == 0) {
            for (;;) {
                pause();
            }
        }
        n++;
    }
}

/** A thread that waits for a signal. */
static void *idle(void *unused)
{
    (void)unused;
    for (;;) {
        pause();
    }
    return NULL;
}

/** Reap the orphans that process 1 has been given. */
static void reap_orphans(void)
{
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
}

/** A child's body for the process limit: fork until refused and report the
 * count, then a thread past the limit, in the exit status. */
static void pids_child(long unused)
{
    pthread_t t;
    int error = 0, n;

    (void)unused;
    n = fork_until_refused(&error);
    if (error != EAGAIN) {
        _exit(92);
    }
    if (pthread_create(&t, NULL, idle, NULL) != EAGAIN) {
        _exit(93);
    }
    _exit(n);
}

/** pids.max refuses a fork and a thread past it, counts the refusals, and
 * takes a new limit at once. */
static void check_pids(void)
{
    const char *g = CG "/pids";
    pid_t pid;
    int status;

    group(g);
    {
        char buf[16];

        get(CG "/pids/pids.max", buf, sizeof(buf));
        check(strcmp(buf, "max\n") == 0, "pids.max starts at max");
    }
    check(put(CG "/pids/pids.max", "4\n") == 0, "set pids.max");
    pid = start_in(g, pids_child, 0);
    status = reap(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 3, "three forks under a limit of four");
    check(number(CG "/pids/pids.current", NULL) == 3, "the paused children count");
    check(number(CG "/pids/pids.events", "max ") >= 2, "the refusals count");
    check(number(CG "/pids/pids.peak", NULL) == 4, "the peak is the limit");
    check(put(CG "/pids/pids.max", "6\n") == 0, "raise pids.max");
    pid = start_in(g, pids_child, 0);
    status = reap(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 2, "two more forks under the new limit");
    check(put(CG "/pids/pids.max", "max\n") == 0, "lift pids.max");
    check(put(CG "/pids/cgroup.kill", "1\n") == 0, "kill the children");
    drain(g);
    check(number(CG "/pids/pids.current", NULL) == 0, "the count returns to 0");
    check(rmdir(g) == 0, "remove the pids group");
}

/** Fork once with the memory held, so that both share its pages; each says
 * it is ready and waits. */
static void share(long mib)
{
    long i;

    for (i = 0; i < mib; i++) {
        char *p = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            _exit(94);
        }
        memset(p, 1, MIB);
    }
    if (fork() < 0) {
        _exit(95);
    }
    say_ready(98);
    for (;;) {
        pause();
    }
}

/** Pages shared by a fork count once: both sharers say they are ready, the
 * charge is then between the 8 MiB they share and 12 MiB, and both live
 * until cgroup.kill ends them. */
static void check_shared_charge(const char *g)
{
    long long current;
    pid_t pid, ids[2], other;
    int ready[2], status;

    check(pipe(ready) == 0, "a pipe for the sharers");
    ready_fd = ready[1];
    pid = start_in(g, share, 8);
    close(ready[1]);
    ready_fd = -1;
    wait_ready(ready[0], ids, 2, "both sharers say they are ready");
    check((ids[0] == pid) != (ids[1] == pid), "the sharers are the child and its own");
    other = ids[0] == pid ? ids[1] : ids[0];
    current = number(CG "/mem/memory.current", NULL);
    check(current >= 8 * MIB && current < 12 * MIB, "pages shared by a fork count once");
    check(put(CG "/mem/cgroup.kill", "1\n") == 0, "end the sharers");
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the first sharer lives to the kill");
    status = reap(other);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the second sharer lives to the kill");
    drain(g);
}

/** The memory controller charges a group its frames once, ends a victim
 * inside the group at memory.max, and takes a lower limit at once. */
static void check_memory(void)
{
    const char *g = CG "/mem";
    long long current, before;
    pid_t pid, other;
    int status, notify, watch;
    char ev[256];

    group(g);
    before = number(CG "/mem/memory.current", NULL);
    pid = start_in(g, hold, 8);
    for (current = 0; current < 8 * MIB;) {
        usleep(10000);
        current = number(CG "/mem/memory.current", NULL);
    }
    kill(pid, SIGKILL);
    reap(pid);
    check(number(CG "/mem/memory.current", NULL) <= before, "the charge goes with the process");

    check_shared_charge(g);

    notify = inotify_init1(IN_NONBLOCK);
    check(notify >= 0, "inotify");
    watch = inotify_add_watch(notify, CG "/mem/memory.events", IN_MODIFY);
    check(watch >= 0, "watch memory.events");
    check(put(CG "/mem/memory.max", "16M\n") == 0, "set memory.max");
    check(number(CG "/mem/memory.max", NULL) == 16 * MIB, "read memory.max");
    other = start_in(CG, hold, 4);
    pid = start_in(g, grow, 0);
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the group's process is killed");
    check(number(CG "/mem/memory.events", "oom_kill ") == 1, "memory.events counts the kill");
    check(number(CG "/mem/memory.events", "max ") >= 1, "memory.events counts the limit");
    check(number(CG "/mem/memory.peak", NULL) <= 16 * MIB, "the peak stays under the limit");
    check(read(notify, ev, sizeof(ev)) > 0, "memory.events posts a change");
    check(waitpid(other, &status, WNOHANG) == 0, "a process outside the group lives");
    kill(other, SIGKILL);
    reap(other);

    pid = start_in(g, hold, 8);
    for (current = 0; current < 8 * MIB;) {
        usleep(10000);
        current = number(CG "/mem/memory.current", NULL);
    }
    check(put(CG "/mem/memory.max", "4M\n") == 0, "lower memory.max under the charge");
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "a lower limit kills");
    check(number(CG "/mem/memory.events", "oom_kill ") == 2, "the second kill counts");

    check(put(CG "/mem/memory.max", "16M\n") == 0, "restore memory.max");
    check(put(CG "/mem/memory.oom.group", "1\n") == 0, "set memory.oom.group");
    other = start_in(g, hold, 1);
    pid = start_in(g, grow, 0);
    status = reap(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the growing process is killed");
    status = reap(other);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "memory.oom.group kills the rest");
    check(number(CG "/mem/memory.events", "oom_group_kill ") == 1, "the group kill counts");
    close(notify);
    drain(g);
    check(rmdir(g) == 0, "remove the memory group");
}

/** The number after "usage_usec " in the group's cpu.stat. */
static long long usage(const char *path)
{
    char file[256];

    snprintf(file, sizeof(file), "%s/cpu.stat", path);
    return number(file, "usage_usec ");
}

/** Spin without end, on processor `cpu` alone when it is not negative,
 * once placed there and said so on ready_fd. */
static void burn(long cpu)
{
    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET((int)cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            _exit(96);
        }
    }
    say_ready(99);
    for (;;) {
    }
}

/** Make a group with the control file `file` set to `value`. */
static void group_with(const char *path, const char *file, const char *value)
{
    char name[256];

    group(path);
    if (file) {
        snprintf(name, sizeof(name), "%s/%s", path, file);
        check(put(name, value) == 0, name);
    }
}

/** End the processes of the group at path and remove it. */
static void retire(const char *path)
{
    char file[256];

    snprintf(file, sizeof(file), "%s/cgroup.kill", path);
    check(put(file, "1\n") == 0, file);
    drain(path);
    reap_orphans();
    check(rmdir(path) == 0, path);
}

/** Run a spinner in each of two groups, once both say they are placed,
 * until the second has run `usec` by the kernel's count, and return the
 * first's run time then; both must spin until the SIGKILL that ends them. */
static long long race(const char *a, long cpu_a, const char *b, long cpu_b, long long usec)
{
    pid_t pa, pb, ids[2];
    long long ua;
    int ready[2], status;

    check(pipe(ready) == 0, "a pipe for the spinners");
    ready_fd = ready[1];
    pa = start_in(a, burn, cpu_a);
    pb = start_in(b, burn, cpu_b);
    close(ready[1]);
    ready_fd = -1;
    wait_ready(ready[0], ids, 2, "both spinners say they are placed");
    while (usage(b) < usec) {
        usleep(20000);
    }
    ua = usage(a);
    kill(pa, SIGKILL);
    kill(pb, SIGKILL);
    status = reap(pa);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the first spinner lives to the kill");
    status = reap(pb);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
          "the second spinner lives to the kill");
    return ua;
}

/** The CPU controller takes its settings, shares a processor by
 * cpu.weight and cpu.idle, and caps a group's time by cpu.max. */
static void check_cpu(void)
{
    char buf[64];
    long long a, b;

    group(CG "/c1");
    get(CG "/c1/cpu.weight", buf, sizeof(buf));
    check(strcmp(buf, "100\n") == 0, "cpu.weight starts at 100");
    get(CG "/c1/cpu.max", buf, sizeof(buf));
    check(strcmp(buf, "max 100000\n") == 0, "cpu.max starts at max 100000");
    get(CG "/c1/cpu.weight.nice", buf, sizeof(buf));
    check(strcmp(buf, "0\n") == 0, "cpu.weight.nice starts at 0");
    check(put(CG "/c1/cpu.weight", "0\n") == -EINVAL, "cpu.weight refuses 0");
    check(put(CG "/c1/cpu.weight", "10001\n") == -EINVAL, "cpu.weight refuses 10001");
    check(put(CG "/c1/cpu.max", "500 100000\n") == -EINVAL, "cpu.max refuses a short quota");
    check(put(CG "/c1/cpu.max", "max 2000000\n") == -EINVAL, "cpu.max refuses a long period");
    check(put(CG "/c1/cpu.weight.nice", "-5\n") == 0, "set cpu.weight.nice");
    check(number(CG "/c1/cpu.weight", NULL) == 305, "nice -5 is weight 305");
    check(put(CG "/c1/cpu.max", "50000\n") == 0, "set cpu.max without a period");
    get(CG "/c1/cpu.max", buf, sizeof(buf));
    check(strcmp(buf, "50000 100000\n") == 0, "cpu.max keeps its period");
    check(rmdir(CG "/c1") == 0, "remove the first cpu group");

    group_with(CG "/w1", "cpu.weight", "100\n");
    group_with(CG "/w3", "cpu.weight", "300\n");
    a = race(CG "/w1", 0, CG "/w3", 0, 1500000);
    b = usage(CG "/w3");
    check(a * 2 < b && a * 9 > b * 2, "weight 300 runs three times as long as weight 100");
    retire(CG "/w1");
    retire(CG "/w3");
    dprintf(1, "limits: cpu.weight %lld:%lld\n", a, b);

    group_with(CG "/idle", "cpu.idle", "1\n");
    group(CG "/busy");
    a = race(CG "/idle", 0, CG "/busy", 0, 1000000);
    b = usage(CG "/busy");
    check(a * 10 < b, "an idle group yields the processor");
    retire(CG "/idle");
    retire(CG "/busy");
    dprintf(1, "limits: cpu.idle %lld:%lld\n", a, b);

    group_with(CG "/cap", "cpu.max", "20000 100000\n");
    group(CG "/free");
    a = race(CG "/cap", -1, CG "/free", -1, 1000000);
    b = usage(CG "/free");
    check(a * 10 < b * 4 && a * 10 > b, "cpu.max holds a group to a fifth of a processor");
    retire(CG "/cap");
    retire(CG "/free");
    dprintf(1, "limits: cpu.max %lld:%lld\n", a, b);
}

/** Take a signal: count it. */
static void on_usr1(int signo)
{
    (void)signo;
    shared[2]++;
}

/** Count passes of a loop in shared slot `slot`, taking SIGUSR1. */
static void count_loop(long slot)
{
    signal(SIGUSR1, on_usr1);
    for (;;) {
        shared[slot]++;
    }
}

/** Block in a read of the descriptor `fd`, then mark the read done. */
static void reader(long fd)
{
    char c;

    if (read((int)fd, &c, 1) != 1) {
        _exit(97);
    }
    shared[3] = 1;
    for (;;) {
        pause();
    }
}

/** Wait until the control file at path holds `text`. */
static void wait_for(const char *path, const char *text)
{
    char buf[256];

    for (;;) {
        get(path, buf, sizeof(buf));
        if (strstr(buf, text)) {
            return;
        }
        usleep(10000);
    }
}

/** Wait until shared slot `slot` passes `than`. */
static void wait_past(int slot, long than)
{
    while (shared[slot] <= than) {
        usleep(10000);
    }
}

/** The run time in ns and the times switched onto a processor of process
 * `pid`, by /proc/PID/schedstat. */
static void sched_counts(pid_t pid, long long *ns, long long *switches)
{
    char path[64], buf[128];

    snprintf(path, sizeof(path), "/proc/%d/schedstat", (int)pid);
    get(path, buf, sizeof(buf));
    check(sscanf(buf, "%lld %*d %lld", ns, switches) == 2, path);
}

/** Whether process `pid` sleeps in the wait `name`, by /proc/PID/wchan. */
static int sleeps_in(pid_t pid, const char *name)
{
    char path[64], buf[64];

    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    get(path, buf, sizeof(buf));
    return strcmp(buf, name) == 0;
}

/** Wait until the child `pid` sleeps in the wait `name`; fail as `what`
 * when it ends first, with its exit status as the error. */
static void wait_asleep(pid_t pid, const char *name, const char *what)
{
    int status;
    pid_t got;

    while (!sleeps_in(pid, name)) {
        got = waitpid(pid, &status, WNOHANG);
        if (got != 0) {
            errno = got == pid && WIFEXITED(status) ? WEXITSTATUS(status) : errno;
            fail(what);
        }
        usleep(1000);
    }
}

/** Check that the processes `pids` stay parked by the freezer over 50 ms,
 * judged by what the scheduler counts: each sleeps in do_freezer_trap at
 * both ends, and its run time and its switches onto a processor do not
 * change. A process that is ready but has not yet run sleeps in no wait. A
 * signal may wake a parked process once to park again, so the interval
 * starts once each sleeps there. */
static void stays_frozen(const pid_t *pids, int n, const char *what)
{
    long long ns[3], switches[3], ns_after, switches_after;
    int i;

    for (i = 0; i < n; i++) {
        wait_asleep(pids[i], "do_freezer_trap", what);
        sched_counts(pids[i], &ns[i], &switches[i]);
    }
    usleep(50000);
    for (i = 0; i < n; i++) {
        sched_counts(pids[i], &ns_after, &switches_after);
        check(sleeps_in(pids[i], "do_freezer_trap") && ns_after == ns[i] &&
                  switches_after == switches[i],
              what);
    }
}

/** cgroup.freeze keeps a group's threads out of user mode, a running one
 * and one asleep in a read, holds their signals and reads until the thaw,
 * takes a process moved in, lets SIGKILL end one, and reports the frozen
 * state in cgroup.events, with an inotify change. */
static void check_freezer(void)
{
    const char *g = CG "/frz", *ev = CG "/frz/cgroup.events";
    pid_t loop, rd, late, pids[3];
    int pipefd[2], notify, status, queued;
    char buf[256];
    long c;

    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED, "shared memory");
    group(g);
    wait_for(ev, "frozen 0");
    check(pipe(pipefd) == 0, "pipe");
    loop = start_in(g, count_loop, 0);
    rd = start_in(g, reader, pipefd[0]);
    wait_past(0, 0);
    wait_asleep(rd, "pipe_read", "the reader sleeps in its read before the freeze");
    notify = inotify_init1(IN_NONBLOCK);
    check(notify >= 0, "inotify");
    check(inotify_add_watch(notify, ev, IN_MODIFY) >= 0, "watch cgroup.events");

    check(put(CG "/frz/cgroup.freeze", "1\n") == 0, "freeze");
    wait_for(ev, "frozen 1");
    check(read(notify, buf, sizeof(buf)) > 0, "cgroup.events posts the freeze");
    pids[0] = loop;
    pids[1] = rd;
    c = shared[0];
    stays_frozen(pids, 2, "a frozen process does not run");
    check(shared[0] == c, "a frozen process counts no pass");
    check(kill(loop, SIGUSR1) == 0, "signal the frozen process");
    check(write(pipefd[1], "x", 1) == 1, "feed the frozen reader");
    stays_frozen(pids, 2, "a frozen process stays parked with a signal and data");
    check(shared[2] == 0, "a frozen process takes no signal");
    check(shared[3] == 0 && ioctl(pipefd[0], FIONREAD, &queued) == 0 && queued == 1,
          "a frozen read does not return or take its data");
    check(waitpid(loop, &status, WNOHANG) == 0, "a frozen process is no event to wait for");
    late = start_in(CG, count_loop, 1);
    wait_past(1, 0);
    move(g, late);
    wait_for(ev, "frozen 1");
    pids[2] = late;
    c = shared[1];
    stays_frozen(pids, 3, "a process moved in freezes");
    check(shared[1] == c, "a process moved in counts no pass");

    check(put(CG "/frz/cgroup.freeze", "0\n") == 0, "thaw");
    wait_for(ev, "frozen 0");
    wait_past(2, 0);
    wait_past(3, 0);
    wait_past(0, shared[0]);
    wait_past(1, shared[1]);

    check(put(CG "/frz/cgroup.freeze", "1\n") == 0, "freeze again");
    wait_for(ev, "frozen 1");
    check(kill(loop, SIGKILL) == 0, "kill a frozen process");
    status = reap(loop);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL ends a frozen process");
    wait_for(ev, "frozen 1");
    group(CG "/frz/sub");
    wait_for(CG "/frz/sub/cgroup.events", "frozen 1");
    kill(rd, SIGKILL);
    kill(late, SIGKILL);
    reap(rd);
    reap(late);
    drain(g);
    wait_for(ev, "frozen 1");
    check(put(CG "/frz/cgroup.freeze", "0\n") == 0, "thaw the empty group");
    wait_for(CG "/frz/sub/cgroup.events", "frozen 0");
    check(rmdir(CG "/frz/sub") == 0, "remove the frozen subgroup");
    check(rmdir(g) == 0, "remove the freezer group");
    close(notify);
    close(pipefd[0]);
    close(pipefd[1]);
}

/** Exercise the cgroup controllers, report to the console and power off.
 * Exits with failure when a check or the power-off fails. */
int main(void)
{
    int fd = open("/dev/console", O_RDWR);

    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    check(put(CG "/cgroup.subtree_control", "+cpu +memory +pids\n") == 0, "enable the controllers");
    check_pids();
    dprintf(1, "limits: pids passed\n");
    check_memory();
    dprintf(1, "limits: memory passed\n");
    check_cpu();
    dprintf(1, "limits: cpu passed\n");
    check_freezer();
    dprintf(1, "limits: freezer passed\n");
    dprintf(1, "LIMITS OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
