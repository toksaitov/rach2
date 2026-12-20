/**
 * inotifyclosemusl: a manual check that inotify's last closes hold the big
 * lock briefly on a machine of many watches: a process's last close of a
 * watched file finds the file's watches without a walk of every watch, and
 * the last close of an instance frees its own watches and lets go of the
 * lock between batches of them (rach2/sys/io/inotify.c).
 *
 * Usage: inotifyclosemusl [DIR [FILES]]
 *
 * DIR, /dev/shm/inotifyclosemusl when not given, is made on a tmpfs and
 * filled with FILES empty files, 50000 when not given, in directories of
 * 1000. The check raises fs.inotify.max_user_watches past twice FILES for its
 * run and sets it back at the end. A child forked first calls uname(2), which
 * takes the big lock, in a loop, so that another processor waits for the
 * lock throughout. Two instances each watch every file, twice FILES watches
 * in all, and their time is printed. Each instance's watch descriptors must
 * count up from 1, a second watch of a file must return the first one's
 * descriptor, and inotify_rm_watch of a watch must queue IN_IGNORED and then
 * fail with EINVAL.
 *
 * Where the holds of the big lock are timed, by a calibrated invariant
 * counter, which `bkl_hold_max_us` of /proc/stat shows, the kernel's record
 * of long holds (`bkl/long`, debugfs(5)) is emptied before each of the steps
 * below, and must have no record of the process that runs the step after
 * it: no hold of 16 ms or more.
 *
 * * exit: a child opens EXIT_OPENS of the watched files and exits, so that
 *   its exit makes the last close of each, and each tells the file's
 *   watches, under one hold of the lock.
 * * close: the kernel counts the big lock's holds of the checker alone
 *   (`bkl/calls`), and an instance with no watch is closed, then the first
 *   instance. The close of the first must take the lock more times than the
 *   close of the empty one, since it gives way after every 256 watches while
 *   the spinner waits. The second instance must then still report the
 *   IN_ATTRIB of a file whose mode changes, and is closed and judged as the
 *   first was.
 *
 * Prints the time of each step and the holds of each close, for the record.
 * Prints INOTIFYCLOSEMUSL OK and exits 0 when every check held, or
 * INOTIFYCLOSEMUSL FAIL (detail) and exits 1. Run it as root on a machine of
 * two processors or more and 512 MiB, from the debug shell, under KVM, since
 * QEMU's emulator times no hold:
 *
 *     exec /musl/inotifyclosemusl
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The files in each directory, the files the exiting child opens, and the
 * system call entry's vector in a record of `bkl/long`. */
#define PER_DIR        1000
#define EXIT_OPENS     1000
#define VECTOR_SYSCALL 128

static const char *dir_path = "/dev/shm/inotifyclosemusl";
static long nfiles = 50000;
static long saved_watches = -1; /* fs.inotify.max_user_watches before the run */
static pid_t spinner = -1;

/* `bkl/long`'s ring of 32 records and its profile, `bkl/calls` and
 * /proc/stat fit. */
static char text[1 << 17];

/** The path of file `i` of the run, in a static buffer. */
static const char *file_path(long i)
{
    static char path[PATH_MAX];

    snprintf(path, sizeof(path), "%s/d%ld/f%ld", dir_path, i / PER_DIR, i);
    return path;
}

/** Remove what the run made, ending the spinner and setting the watch limit
 * and the count of `bkl/calls` back. Called on every exit path. */
static void cleanup(void)
{
    char path[PATH_MAX];
    FILE *f;
    long i;
    int fd;

    if (spinner > 0) {
        kill(spinner, SIGKILL);
        waitpid(spinner, NULL, 0);
        spinner = -1;
    }
    for (i = 0; i < nfiles; i++) {
        (void)unlink(file_path(i));
        if (i % PER_DIR == PER_DIR - 1 || i == nfiles - 1) {
            snprintf(path, sizeof(path), "%s/d%ld", dir_path, i / PER_DIR);
            rmdir(path);
        }
    }
    rmdir(dir_path);
    if (saved_watches >= 0 && (f = fopen("/proc/sys/fs/inotify/max_user_watches", "w"))) {
        fprintf(f, "%ld\n", saved_watches);
        fclose(f);
        saved_watches = -1;
    }
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    if (fd >= 0) {
        (void)write(fd, "0\n", 2);
        close(fd);
    }
}

/** Print the failure `what`, with errno's text when it is set, clean up and
 * exit 1. */
static void fail(const char *what)
{
    int err = errno;

    if (err) {
        printf("INOTIFYCLOSEMUSL FAIL (%s: %s)\n", what, strerror(err));
    } else {
        printf("INOTIFYCLOSEMUSL FAIL (%s)\n", what);
    }
    fflush(stdout);
    cleanup();
    exit(1);
}

/** The monotonic clock in microseconds. */
static long long now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/** Read the file `path` into `text`, as much as fits, ended by a NUL: its
 * length, or -1 when it cannot be opened. */
static long read_text(const char *path)
{
    int fd = open(path, O_RDONLY);
    long n = 0;
    ssize_t got;

    if (fd < 0) {
        return -1;
    }
    while (n < (long)sizeof(text) - 1 && (got = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    close(fd);
    text[n] = 0;
    return n;
}

/** Write `what` to the debugfs file `path`, or fail with `why`. */
static void debug_write(const char *path, const char *what, const char *why)
{
    int fd = open(path, O_WRONLY);
    size_t n = strlen(what);

    errno = 0;
    if (fd < 0 || write(fd, what, n) != (ssize_t)n) {
        fail(why);
    }
    close(fd);
}

/** Whether the holds of the big lock are timed: `bkl_hold_max_us` of
 * /proc/stat is past 0, as it is from the boot's holds when a calibrated
 * invariant counter times them. */
static int holds_timed(void)
{
    const char *p;

    if (read_text("/proc/stat") < 0 || !(p = strstr(text, "\nbkl_hold_max_us "))) {
        return 0;
    }
    return atol(p + 17) > 0;
}

/** The holds of the big lock that `bkl/calls` charges to system call `nr`
 * and their time in `*held_us`: the fields of its line `syscall NR calls
 * wall_us holds held_us wait_us`, or 0 when it has none. */
static long call_holds(long nr, long *held_us)
{
    const char *p = text;
    long n, calls, wall, holds;

    *held_us = 0;
    errno = 0;
    if (read_text("/sys/kernel/debug/bkl/calls") < 0) {
        fail("bkl/calls cannot be read");
    }
    while ((p = strstr(p, "syscall ")) != NULL) {
        if ((p == text || p[-1] == '\n') &&
            sscanf(p, "syscall %ld %ld %ld %ld %ld", &n, &calls, &wall, &holds, held_us) == 5 &&
            n == nr) {
            return holds;
        }
        p += 8;
    }
    *held_us = 0;
    return 0;
}

/** Print each record of `bkl/long` and return how many were holds of the
 * process `pid`, and when `nr` is not -1, of its system call `nr` alone:
 * each record line is `clock_us age_us steal_us gap_us cpu pid comm vector
 * syscall pc[8]`, after a header, and the ring ends at the line `ticks N
 * lost M`. */
static int long_holds(long pid, long nr)
{
    char *line, *end;
    int found = 0;

    errno = 0;
    if (read_text("/sys/kernel/debug/bkl/long") < 0) {
        fail("bkl/long cannot be read");
    }
    line = strchr(text, '\n');
    while (line && line[1] != 0 && line[1] != 't') {
        long clock_us, age_us, steal_us, gap_us, cpu, who, vector, call;
        char comm[32];

        line++;
        end = strchr(line, '\n');
        if (end) {
            *end = 0;
        }
        printf("inotifyclosemusl: bkl/long: %s\n", line);
        if (sscanf(line, "%ld %ld %ld %ld %ld %ld %31s %ld %ld", &clock_us, &age_us, &steal_us,
                   &gap_us, &cpu, &who, comm, &vector, &call) == 9 &&
            who == pid && (nr == -1 || (vector == VECTOR_SYSCALL && call == nr))) {
            found++;
        }
        line = end;
    }
    return found;
}

/** Make DIR and its FILES files. */
static void make_files(void)
{
    char path[PATH_MAX];
    long i;
    int fd;

    errno = 0;
    if (mkdir(dir_path, 0755) != 0) {
        fail("mkdir of the directory");
    }
    for (i = 0; i < nfiles; i++) {
        if (i % PER_DIR == 0) {
            snprintf(path, sizeof(path), "%s/d%ld", dir_path, i / PER_DIR);
            if (mkdir(path, 0755) != 0) {
                fail("mkdir of a directory of files");
            }
        }
        fd = open(file_path(i), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            fail("create a file");
        }
        close(fd);
    }
}

/** Raise fs.inotify.max_user_watches past twice FILES, keeping what it was
 * for `cleanup`. */
static void raise_limit(void)
{
    FILE *f = fopen("/proc/sys/fs/inotify/max_user_watches", "r");
    long want = 2 * nfiles + 1024, was;

    errno = 0;
    if (!f || fscanf(f, "%ld", &was) != 1) {
        fail("read fs.inotify.max_user_watches");
    }
    fclose(f);
    if (was >= want) {
        return;
    }
    f = fopen("/proc/sys/fs/inotify/max_user_watches", "w");
    if (!f) {
        fail("open fs.inotify.max_user_watches");
    }
    saved_watches = was;
    if (fprintf(f, "%ld\n", want) < 0 || fclose(f) != 0) {
        fail("raise fs.inotify.max_user_watches");
    }
}

/** Watch every file from the instance `in`; each descriptor must be one
 * past the last, from 1. */
static void watch_all(int in, const char *name)
{
    char why[96];
    long i;
    int wd;

    for (i = 0; i < nfiles; i++) {
        errno = 0;
        wd = inotify_add_watch(in, file_path(i), IN_ATTRIB | IN_MODIFY);
        if (wd != i + 1) {
            snprintf(why, sizeof(why), "instance %s: watch %ld of a file: %d", name, i + 1, wd);
            fail(why);
        }
    }
}

/** Read the next event of the instance `in`, which must be `mask` of the
 * watch `wd`, or fail with `why`. */
static void expect_event(int in, int wd, unsigned mask, const char *why)
{
    char buf[sizeof(struct inotify_event) + NAME_MAX + 1];
    struct inotify_event ev;

    errno = 0;
    if (read(in, buf, sizeof(buf)) < (ssize_t)sizeof(ev)) {
        fail(why);
    }
    memcpy(&ev, buf, sizeof(ev));
    if (ev.wd != wd || ev.mask != mask) {
        fail(why);
    }
}

/** Fork the child that calls uname(2) in a loop until it is killed, and
 * wait for its first call. */
static void start_spinner(void)
{
    struct utsname u;
    int ready[2];
    char c;

    errno = 0;
    if (pipe(ready) != 0) {
        fail("pipe");
    }
    spinner = fork();
    if (spinner < 0) {
        fail("fork the spinner");
    }
    if (spinner == 0) {
        uname(&u);
        (void)write(ready[1], "1", 1);
        for (;;) {
            uname(&u);
        }
    }
    close(ready[1]);
    if (read(ready[0], &c, 1) != 1) {
        fail("the spinner did not start");
    }
    close(ready[0]);
}

/** The exit step of the opening comment; `timed` is `holds_timed`'s
 * answer. */
static void exit_and_judge(int timed)
{
    struct rlimit lim = {EXIT_OPENS + 64, EXIT_OPENS + 64};
    int ready[2], go[2], status, records;
    long long t0, took;
    pid_t child;
    char c, why[96];
    long i;

    errno = 0;
    if (pipe(ready) != 0 || pipe(go) != 0) {
        fail("pipe");
    }
    child = fork();
    if (child < 0) {
        fail("fork the child that exits");
    }
    if (child == 0) {
        close(ready[0]);
        close(go[1]);
        if (setrlimit(RLIMIT_NOFILE, &lim) != 0) {
            _exit(2);
        }
        for (i = 0; i < EXIT_OPENS; i++) {
            if (open(file_path(i * (nfiles / EXIT_OPENS)), O_RDONLY) < 0) {
                _exit(3);
            }
        }
        (void)write(ready[1], "1", 1);
        (void)read(go[0], &c, 1);
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    if (read(ready[0], &c, 1) != 1) {
        waitpid(child, &status, 0);
        snprintf(why, sizeof(why), "the child that exits did not open its files: status %d",
                 status);
        fail(why);
    }
    close(ready[0]);
    if (timed) {
        debug_write("/sys/kernel/debug/bkl/long", "0\n", "bkl/long cannot be emptied");
    }
    t0 = now_us();
    close(go[1]);
    errno = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fail("the child that exits");
    }
    took = now_us() - t0;
    printf("inotifyclosemusl: exit with %d watched files open took %lld us\n", EXIT_OPENS, took);
    if (!timed) {
        return;
    }
    records = long_holds((long)child, -1);
    if (records != 0) {
        snprintf(why, sizeof(why),
                 "the exit's last closes held the big lock 16 ms or more, %d times", records);
        fail(why);
    }
}

/** Close the instance `in`, which has `watches` watches, and return the
 * holds of the big lock that `bkl/calls` charged to the close, printing
 * them; with `timed` set, fail when `bkl/long` has a record of the close. */
static long close_counted(int in, const char *name, long watches, int timed)
{
    char filter[32], why[96];
    long long t0, took;
    long holds, held_us;
    int records;

    snprintf(filter, sizeof(filter), "thread %ld\n", (long)getpid());
    debug_write("/sys/kernel/debug/bkl/calls", filter, "bkl/calls cannot count this thread");
    if (timed) {
        debug_write("/sys/kernel/debug/bkl/long", "0\n", "bkl/long cannot be emptied");
    }
    t0 = now_us();
    errno = 0;
    if (close(in) != 0) {
        fail("close of an instance");
    }
    took = now_us() - t0;
    holds = call_holds(SYS_close, &held_us);
    debug_write("/sys/kernel/debug/bkl/calls", "0\n", "bkl/calls cannot count every thread");
    printf("inotifyclosemusl: instance %s: close of %ld watches took %lld us, %ld holds of the "
           "big lock, %ld us in all\n",
           name, watches, took, holds, held_us);
    if (timed && (records = long_holds((long)getpid(), SYS_close)) != 0) {
        snprintf(why, sizeof(why), "instance %s: close held the big lock 16 ms or more, %d times",
                 name, records);
        fail(why);
    }
    return holds;
}

/** Close the instance `in` of `watches` watches as `close_counted` does,
 * and fail unless it took the big lock more than the `base` holds of the
 * close of an instance with no watch. */
static void close_and_judge(int in, const char *name, long watches, long base, int timed)
{
    char why[128];
    long holds = close_counted(in, name, watches, timed);

    if (holds <= base) {
        snprintf(why, sizeof(why),
                 "instance %s: the close of %ld watches took the big lock %ld times, an empty "
                 "one's %ld",
                 name, watches, holds, base);
        fail(why);
    }
}

int main(int argc, char **argv)
{
    long long t0;
    long base;
    int a, b, empty, timed;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1) {
        dir_path = argv[1];
    }
    if (argc > 2) {
        nfiles = atol(argv[2]);
    }
    if (nfiles < EXIT_OPENS) {
        fail("FILES must be 1000 or more");
    }
    timed = holds_timed();
    if (!timed) {
        printf("inotifyclosemusl: the big lock's holds are not timed here: bkl/long not read\n");
    }
    raise_limit();
    t0 = now_us();
    make_files();
    printf("inotifyclosemusl: %ld files made in %lld us\n", nfiles, now_us() - t0);
    start_spinner(); /* before the instances, so that it holds none */
    errno = 0;
    a = inotify_init1(IN_CLOEXEC);
    b = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    empty = inotify_init1(IN_CLOEXEC);
    if (a < 0 || b < 0 || empty < 0) {
        fail("inotify_init1");
    }
    t0 = now_us();
    watch_all(a, "a");
    watch_all(b, "b");
    printf("inotifyclosemusl: %ld watches made in %lld us\n", 2 * nfiles, now_us() - t0);
    errno = 0;
    if (inotify_add_watch(b, file_path(0), IN_ATTRIB) != 1) {
        fail("a second watch of a file did not return the first one's descriptor");
    }
    if (inotify_rm_watch(b, 1) != 0) {
        fail("inotify_rm_watch");
    }
    expect_event(b, 1, IN_IGNORED, "inotify_rm_watch queued no IN_IGNORED");
    errno = 0;
    if (inotify_rm_watch(b, 1) != -1 || errno != EINVAL) {
        fail("a second inotify_rm_watch of a watch did not fail with EINVAL");
    }
    exit_and_judge(timed);
    base = close_counted(empty, "empty", 0, timed);
    close_and_judge(a, "a", nfiles, base, timed);
    errno = 0;
    if (chmod(file_path(nfiles - 1), 0600) != 0) {
        fail("chmod of the last file");
    }
    expect_event(b, (int)nfiles, IN_ATTRIB, "instance b did not hear the last file's chmod");
    close_and_judge(b, "b", nfiles - 1, base, timed);
    cleanup();
    puts("INOTIFYCLOSEMUSL OK");
    return 0;
}
