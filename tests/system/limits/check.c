/* Exercise the cgroup controllers in a disposable RAM boot and power off. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG  "/sys/fs/cgroup"
#define MIB (1024L * 1024L)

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

/** Fork once with the memory held, so that both share its pages, and wait. */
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
    for (;;) {
        pause();
    }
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

    pid = start_in(g, share, 8);
    for (current = 0; current < 8 * MIB;) {
        usleep(10000);
        current = number(CG "/mem/memory.current", NULL);
    }
    usleep(100000);
    check(number(CG "/mem/memory.current", NULL) < 12 * MIB, "pages shared by a fork count once");
    check(put(CG "/mem/cgroup.kill", "1\n") == 0, "end the sharers");
    reap(pid);
    drain(g);
    reap_orphans();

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
    check(put(CG "/cgroup.subtree_control", "+pids +memory\n") == 0, "enable the controllers");
    check_pids();
    dprintf(1, "limits: pids passed\n");
    check_memory();
    dprintf(1, "limits: memory passed\n");
    dprintf(1, "LIMITS OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
