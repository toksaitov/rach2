/* cgroup2_guest.c: process 1 of the cgroup2 suite, which checks the groups. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG                     "/sys/fs/cgroup"
#define SERVICE                CG "/service"
#define LEAF                   SERVICE "/leaf"
#define OTHER                  CG "/other"
#define MOVED                  SERVICE "/moved"
#define CLONE_INTO_CGROUP_FLAG (1ull << 33)
#define DOOMED_BYTES           (16u << 20)

/** Print the first error and stop the machine, or fail a child. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "CGROUP2 FAIL: %s: %s\n", what, strerror(error));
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

/** Write a complete control record. Return its negative errno or byte count. */
static int write_control(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_TRUNC);
    int n;

    if (fd < 0) {
        return -errno;
    }
    n = (int)write(fd, text, strlen(text));
    if (n < 0) {
        n = -errno;
    }
    close(fd);
    return n;
}

/** Move a process into the cgroup named by its membership file. */
static int move(const char *path, pid_t pid)
{
    char number[24];

    snprintf(number, sizeof(number), "%ld\n", (long)pid);
    return write_control(path, number);
}

/** Read one complete short control file for an assertion. */
static void read_control(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    check(fd >= 0, path);
    n = read(fd, buf, cap - 1);
    check(n >= 0 && (size_t)n < cap - 1, path);
    buf[n] = 0;
    close(fd);
}

/** Search a list of process or thread IDs without matching part of a number. */
static int contains_id(const char *list, pid_t id)
{
    char value[24];
    size_t len;
    const char *line;

    snprintf(value, sizeof(value), "%ld\n", (long)id);
    len = strlen(value);
    for (line = list; *line; line = strchr(line, '\n') + 1) {
        if (strncmp(line, value, len) == 0) {
            return 1;
        }
        if (!strchr(line, '\n')) {
            break;
        }
    }
    return 0;
}

/** Reap the named child and return the unprocessed wait status. */
static int reap(pid_t pid)
{
    int status;

    check(waitpid(pid, &status, 0) == pid, "waitpid");
    return status;
}

/** Wait for one event of the watched file, which the kernel tells from a thread
 * of its own, and validate it. */
static void event(int fd, int wd)
{
    union {
        struct inotify_event record;
        char buf[256];
    } events;
    struct pollfd p;
    ssize_t n;

    p.fd = fd;
    p.events = POLLIN;
    check(poll(&p, 1, -1) == 1, "poll the watch");
    n = read(fd, events.buf, sizeof(events.buf));
    check(n >= (ssize_t)sizeof(events.record) && events.record.wd == wd &&
              (events.record.mask & IN_MODIFY),
          "population event");
}

/** Read the next event of the instance `fd`, which is of `wd` with `mask` and
 * the name `name`, "" for none; with `wd` negative the instance has none. */
static void next_event(int fd, int wd, uint32_t mask, const char *name)
{
    union {
        struct inotify_event record;
        char buf[sizeof(struct inotify_event) + 16]; /* the name of cgroup.procs, padded */
    } events;
    ssize_t n = read(fd, events.buf, sizeof(events.buf));

    if (wd < 0) {
        check(n < 0 && errno == EAGAIN, "no event of a removed group");
        return;
    }
    check(n == (ssize_t)(sizeof(events.record) + events.record.len) && events.record.wd == wd &&
              events.record.mask == mask,
          "the event of a removed group");
    check(strcmp(events.record.len ? events.record.name : "", name) == 0,
          "the name in the event of a removed group");
}

/** Remove a watched group whose directory and `cgroup.procs` are open. As on
 * Linux the removal ends neither watch, and they hear of the two closes. */
static void check_removed_watch(void)
{
    char entries[256];
    int fd = inotify_init1(IN_NONBLOCK);
    int dir, list, on_dir, on_list;

    check(fd >= 0 && mkdir(MOVED, 0755) == 0, "make a group to watch");
    dir = open(MOVED, O_RDONLY | O_DIRECTORY);
    list = open(MOVED "/cgroup.procs", O_RDONLY);
    check(dir >= 0 && list >= 0, "open the group and its list");
    on_dir = inotify_add_watch(fd, MOVED, IN_ALL_EVENTS);
    on_list = inotify_add_watch(fd, MOVED "/cgroup.procs", IN_ALL_EVENTS);
    check(on_dir >= 0 && on_list >= 0, "watch the group and its list");
    check(rmdir(MOVED) == 0, "remove the watched group");
    next_event(fd, -1, 0, "");
    check(syscall(SYS_getdents64, dir, entries, sizeof(entries)) < 0 && errno == ENOENT,
          "list the removed group");
    next_event(fd, -1, 0, "");
    close(list);
    next_event(fd, on_dir, IN_CLOSE_NOWRITE, "cgroup.procs");
    next_event(fd, on_list, IN_CLOSE_NOWRITE, "");
    close(dir);
    next_event(fd, on_dir, IN_CLOSE_NOWRITE | IN_ISDIR, "");
    next_event(fd, -1, 0, "");
    close(fd);
}

/** Report the live thread ID, then wait for the group kill. */
static void *service_thread(void *arg)
{
    pid_t tid = (pid_t)syscall(SYS_gettid);

    check(write(*(int *)arg, &tid, sizeof(tid)) == sizeof(tid), "report thread ID");
    for (;;) {
        pause();
    }
    return NULL;
}

/** Start a service with clone3, leaving its forked worker for a new manager. */
static pid_t launch_service(pid_t *tid)
{
    uint64_t args[11] = {0};
    pid_t supervisor, worker;
    int channel[2], dest = open(LEAF, O_PATH | O_DIRECTORY);
    char path[64];

    check(dest >= 0, "open cgroup directory");
    check(pipe(channel) == 0, "service pipe");
    args[0] = CLONE_INTO_CGROUP_FLAG;
    args[4] = SIGCHLD;
    args[10] = (unsigned int)dest;
    supervisor = (pid_t)syscall(SYS_clone3, args, sizeof(args));
    check(supervisor >= 0, "clone3 into cgroup");
    if (supervisor == 0) {
        pthread_t thread;

        read_control("/proc/self/cgroup", path, sizeof(path));
        check(strcmp(path, "0::/service/leaf\n") == 0, "initial membership");
        worker = fork();
        check(worker >= 0, "service fork");
        if (worker != 0) {
            _exit(0);
        }
        worker = getpid();
        check(write(channel[1], &worker, sizeof(worker)) == sizeof(worker), "report worker PID");
        check(pthread_create(&thread, NULL, service_thread, &channel[1]) == 0, "create thread");
        for (;;) {
            pause();
        }
    }
    close(dest);
    close(channel[1]);
    check(read(channel[0], &worker, sizeof(worker)) == sizeof(worker), "read worker PID");
    check(read(channel[0], tid, sizeof(*tid)) == sizeof(*tid), "read worker TID");
    close(channel[0]);
    check(reap(supervisor) == 0, "service manager exited");
    return worker;
}

/** Read both membership views after the launcher has exited. */
static void check_members(pid_t worker, pid_t tid)
{
    char list[256];

    read_control(LEAF "/cgroup.procs", list, sizeof(list));
    check(contains_id(list, worker) && !contains_id(list, tid), "process membership");
    read_control(LEAF "/cgroup.threads", list, sizeof(list));
    check(contains_id(list, worker) && contains_id(list, tid), "thread membership");
    read_control(SERVICE "/cgroup.events", list, sizeof(list));
    check(strstr(list, "populated 1\n") != NULL, "populated parent");
}

/** Move a threaded process by its TID and check both views afterward. */
static void check_migration(pid_t worker, pid_t tid)
{
    char list[256];

    check(mkdir(MOVED, 0755) == 0, "make migration destination");
    check(move(MOVED "/cgroup.threads", tid) == -EOPNOTSUPP, "reject a cross-domain thread move");
    check(move(MOVED "/cgroup.procs", tid) > 0, "migrate the process by a thread ID");
    read_control(MOVED "/cgroup.procs", list, sizeof(list));
    check(contains_id(list, worker), "migrated process membership");
    read_control(MOVED "/cgroup.threads", list, sizeof(list));
    check(contains_id(list, worker) && contains_id(list, tid), "migrated thread membership");
    read_control(LEAF "/cgroup.procs", list, sizeof(list));
    check(!*list, "old membership is empty");
    check(move(LEAF "/cgroup.procs", worker) > 0, "return the process to its service cgroup");
    check(rmdir(MOVED) == 0, "remove migration destination");
}

/** Wait for the group kill. */
static void *waiting_thread(void *arg)
{
    for (;;) {
        pause();
    }
    return arg;
}

/** Fill memory whose release takes a while, start `threads` threads, say so on
 * `ready` and wait for the kill. When there are other threads the first ends
 * before them. */
static void doomed(int threads, int ready)
{
    size_t i;
    char *memory =
        mmap(NULL, DOOMED_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t thread;

    if (memory == MAP_FAILED) {
        _exit(1);
    }
    for (i = 0; i < DOOMED_BYTES; i += 4096) {
        memory[i] = 1;
    }
    for (i = 0; i < (size_t)threads; i++) {
        if (pthread_create(&thread, NULL, waiting_thread, NULL) != 0) {
            _exit(1);
        }
    }
    if (write(ready, "r", 1) != 1) {
        _exit(1);
    }
    if (threads) {
        pthread_exit(NULL);
    }
    (void)waiting_thread(NULL);
}

/** Kill a group, read its list `file` until it is empty and remove it at once,
 * as Nix does after each build: the removal must not find a thread that the
 * list no longer shows. A process that has ended and is not yet reaped may be
 * written to another group, which moves nothing. */
static void check_removal(int threads, const char *file)
{
    char list[256], path[64];
    int round, ready[2];
    siginfo_t info;
    pid_t pid;

    snprintf(path, sizeof(path), MOVED "/%s", file);
    for (round = 0; round < 20; round++) {
        check(mkdir(MOVED, 0755) == 0 && pipe(ready) == 0, "make a group to empty");
        pid = fork();
        check(pid >= 0, "fork a process to end");
        if (pid == 0) {
            doomed(threads, ready[1]);
        }
        close(ready[1]);
        check(read(ready[0], list, 1) == 1, "the process to end is ready");
        close(ready[0]);
        check(move(MOVED "/cgroup.procs", pid) > 0, "move the process to end");
        check(write_control(MOVED "/cgroup.kill", "1\n") == 2, "kill the group");
        do {
            read_control(path, list, sizeof(list));
        } while (*list);
        check(rmdir(MOVED) == 0, "remove the group whose list is empty");
        check(waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT) == 0, "wait for the end");
        check(move(OTHER "/cgroup.procs", pid) > 0, "write the id of an ended process");
        read_control(OTHER "/cgroup.procs", list, sizeof(list));
        check(!*list, "an ended process is moved nowhere");
        (void)reap(pid);
    }
}

/** Check which migrations a delegated user can make. */
static void check_delegation(pid_t other_user)
{
    pid_t delegate;
    int gate[2];
    char byte;

    check(pipe(gate) == 0, "delegate pipe");
    check(chown(SERVICE, 1001, 1001) == 0, "delegate directory");
    check(chown(SERVICE "/cgroup.procs", 1001, 1001) == 0, "delegate membership");
    delegate = fork();
    check(delegate >= 0, "fork delegate");
    if (delegate == 0) {
        close(gate[1]);
        check(read(gate[0], &byte, 1) == 1, "start delegate");
        close(gate[0]);
        check(setgid(1001) == 0 && setuid(1001) == 0, "drop credentials");
        check(mkdir(SERVICE "/private", 0755) == 0, "make delegated child");
        check(move(SERVICE "/private/cgroup.procs", 0) > 0, "move self inside subtree");
        check(move(SERVICE "/private/cgroup.procs", other_user) == -EACCES,
              "reject another user's process inside subtree");
        check(move(CG "/cgroup.procs", 0) == -EACCES, "reject move out of subtree");
        _exit(0);
    }
    close(gate[0]);
    check(move(SERVICE "/cgroup.procs", delegate) > 0, "seed the delegation");
    check(write(gate[1], "x", 1) == 1, "release delegate");
    close(gate[1]);
    check(reap(delegate) == 0, "delegation checks");
    check(rmdir(SERVICE "/private") == 0, "remove delegated child");
}

/** Verify migration, filesystem identity, watches and cleanup as process 1. */
int main(void)
{
    struct statfs st;
    char list[256];
    pid_t worker, tid, sibling;
    int notify, watch, status, fd;

    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    check(mount("none", CG, "cgroup2", 0, "nsdelegate") == 0, "mount cgroup2");
    check(statfs(CG, &st) == 0 && st.f_type == 0x63677270, "cgroup2 magic");
    check(mkdir(SERVICE, 0755) == 0 && mkdir(LEAF, 0755) == 0, "make service groups");
    check(mkdir(OTHER, 0755) == 0, "make sibling group");
    notify = inotify_init1(IN_NONBLOCK);
    check(notify >= 0, "inotify instance");
    watch = inotify_add_watch(notify, SERVICE "/cgroup.events", IN_MODIFY);
    check(watch >= 0, "watch cgroup.events");

    worker = launch_service(&tid);
    event(notify, watch);
    check_members(worker, tid);
    check_migration(worker, tid);
    errno = 0;
    check(rmdir(LEAF) < 0 && errno == EBUSY, "refuse removal of populated group");
    check_removal(0, "cgroup.procs");
    check_removal(2, "cgroup.procs");
    check_removal(2, "cgroup.threads");
    check_removed_watch();
    dprintf(1, "cgroup2: membership and manager restart passed\n");

    sibling = fork();
    check(sibling >= 0, "fork sibling");
    if (sibling == 0) {
        for (;;) {
            pause();
        }
    }
    check(move(OTHER "/cgroup.procs", sibling) > 0, "migrate sibling");
    check_delegation(worker);
    dprintf(1, "cgroup2: delegation passed\n");

    check(write_control(SERVICE "/cgroup.kill", "1\n") == 2, "kill service");
    status = reap(worker);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "service died from SIGKILL");
    event(notify, watch);
    read_control(SERVICE "/cgroup.events", list, sizeof(list));
    check(strstr(list, "populated 0\n") != NULL, "emptied parent");
    check(waitpid(sibling, &status, WNOHANG) == 0, "sibling survived");
    check(write_control(OTHER "/cgroup.kill", "1\n") == 2, "stop sibling");
    (void)reap(sibling);
    close(notify);
    check(rmdir(LEAF) == 0 && rmdir(SERVICE) == 0 && rmdir(OTHER) == 0, "remove empty groups");
    check(umount(CG) == 0, "unmount cgroup2");
    dprintf(1, "CGROUP2 OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
