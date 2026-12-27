/* call.c: the init of a guest in which system calls of root and of a user find
 * no frame free, and what they return. The kernel's line sets the load:
 *
 *   c.load=burst  processes of root fork address spaces of many page tables
 *                 again and again, which takes the last frames for moments
 *                 while the file cache holds most of memory; beside them root
 *                 and the user 1000 make small calls, root a mount of
 *                 /dev/disk1, a second ext2 volume, among them
 *   c.load=cache  four processes of root fill pipes at once while the file
 *                 cache holds nearly all of memory, then four of the user's
 *   c.load=none   a process of root that may not be ended takes every frame
 *                 with pipes it fills; then calls are timed, and one that
 *                 waits is ended by SIGKILL
 *   c.tables=N    the page tables of such an address space, 1500 unless given
 *   c.large=N     the processes that fork them, 2 unless given
 *   c.time=N      seconds of the burst, or rounds of the pipes, 6 unless given
 *   c.rounds=N    rounds of the pipes, when c.time is for programs beside it
 *
 * /dev/disk0 is the ext2 volume with the file big. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TABLE_SPAN (sizeof(long) == 8 ? 2ul << 20 : 4ul << 20)

enum { PIPE, PAIR, FORK, OPEN, MMAP, MEMFD, MOUNT, KINDS };
static const char *names[KINDS] = { "pipe", "socketpair", "fork", "open", "mmap", "memfd", "mount" };

/* What one process that makes calls counts, which it alone writes. */
struct seen {
    volatile unsigned long calls, failed[KINDS];
    volatile int error;
    volatile double worst;
};
static struct seen *seen;
static char cmd[4096], text[65536];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int option(const char *name, int missing)
{
    char *p = strstr(cmd, name);

    return p ? atoi(p + strlen(name)) : missing;
}

static long field(const char *path, const char *name)
{
    size_t n = strlen(name);
    int fd = open(path, O_RDONLY);
    ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);
    char *p = text;

    text[got > 0 ? got : 0] = 0;
    close(fd);
    for (; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (!strncmp(p, name, n) && (p[n] == ' ' || p[n] == ':')) {
            return strtol(p + n + 1, NULL, 10);
        }
    }
    return -1;
}

/* No process may be ended for want of memory with -1000. */
static void adjust(const char *value)
{
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        perror("oom_score_adj");
    }
    close(fd);
}

/* One call of `kind`, whose result is undone: 0 or its errno. */
static int small(int kind)
{
    int fd[2], st, bad = 0;
    void *p;
    pid_t pid;

    switch (kind) {
    case PIPE:
    case PAIR:
        bad = kind == PIPE ? pipe(fd) : socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
        if (bad == 0) {
            close(fd[0]);
            close(fd[1]);
        }
        break;
    case FORK:
        pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        bad = pid < 0 ? -1 : 0;
        if (pid > 0) {
            waitpid(pid, &st, 0);
        }
        break;
    case OPEN:
    case MEMFD:
        fd[0] = kind == OPEN ? open("/proc/self/maps", O_RDONLY) : memfd_create("m", 0);
        bad = fd[0] < 0 ? -1 : 0;
        if (bad == 0) {
            close(fd[0]);
        }
        break;
    case MOUNT:
        bad = mount("/dev/disk1", "/tmp/second", "ext2", MS_RDONLY, NULL);
        if (bad == 0 && umount("/tmp/second") != 0) {
            perror("umount");
        }
        break;
    default:
        p = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        bad = p == MAP_FAILED ? -1 : 0;
        if (bad == 0) {
            munmap(p, 1u << 16);
        }
        break;
    }
    return bad ? errno : 0;
}

/* Small calls without end, as the user `uid`. */
static void caller(struct seen *s, uid_t uid)
{
    int kind, error;
    double t;

    if (uid != 0 && (setgid(uid) != 0 || setuid(uid) != 0)) {
        perror("setuid");
        _exit(1);
    }
    for (kind = 0;; kind = (kind + 1) % KINDS) {
        if (kind == MOUNT && uid != 0) {
            continue; /* which the user may not */
        }
        t = now();
        error = small(kind);
        t = now() - t;
        s->worst = t > s->worst ? t : s->worst;
        s->calls++;
        if (error) {
            s->failed[kind]++;
            s->error = error;
        }
    }
}

/* Make `n` page tables, by a page written under each: 0 or -1. */
static int tables(int n)
{
    int i;
    char *p;

    n = sizeof(long) == 4 && n > 400 ? 400 : n; /* its address space has no more */
    p = mmap(NULL, (size_t)n * TABLE_SPAN, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (p == MAP_FAILED) {
        perror("tables");
        return -1;
    }
    madvise(p, (size_t)n * TABLE_SPAN, MADV_NOHUGEPAGE);
    for (i = 0; i < n; i++) {
        *(volatile char *)(p + (size_t)i * TABLE_SPAN) = 1;
    }
    return 0;
}

/* Forks of an address space of many tables without end. */
static void large(struct seen *s, int n)
{
    double t;
    int error;

    if (tables(n) != 0) {
        _exit(1);
    }
    for (;;) {
        t = now();
        error = small(FORK);
        t = now() - t;
        s->worst = t > s->worst ? t : s->worst;
        s->calls++;
        if (error) {
            s->failed[FORK]++;
            s->error = error;
        }
    }
}

static void say(const char *who, const struct seen *s)
{
    unsigned long all = 0;
    int i;

    for (i = 0; i < KINDS; i++) {
        all += s->failed[i];
    }
    printf("CALL %s: %lu calls, %lu failed", who, s->calls, all);
    for (i = 0; i < KINDS; i++) {
        if (s->failed[i]) {
            printf(", %s %lu", names[i], s->failed[i]);
        }
    }
    printf("%s%s, longest %.2f s\n", all ? ", last: " : "", all ? strerror(s->error) : "", s->worst);
}

/* Read `kib` of the file, from its beginning or where the last read ended, so
 * that the file cache holds what memory is free. */
static void fill(long kib)
{
    static char block[1 << 16];
    static int fd = -1;

    if (fd < 0) {
        fd = open("/tmp/mnt/big", O_RDONLY);
    }
    for (; kib > 0; kib -= 64) {
        if (read(fd, block, sizeof(block)) <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
    }
}

/* Make the calls beside the large forks for `seconds`, and say what they
 * counted. */
static void burst(int seconds)
{
    int most = option("c.large=", 2), i;
    long cached, least = 1 << 30;
    pid_t pids[16];

    fill(field("/proc/meminfo", "MemTotal"));
    for (i = 0; i < most + 2; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            if (i >= 2) {
                large(&seen[i], option("c.tables=", 1500));
            }
            sleep(1);
            caller(&seen[i], i == 0 ? 0 : 1000);
        }
    }
    for (i = 0; i < seconds * 10; i++) {
        usleep(100000);
        cached = field("/proc/meminfo", "Cached");
        least = cached < least ? cached : least;
        if (i % 10 == 9) {
            fill(8192);
        }
    }
    say("root", &seen[0]);
    say("user", &seen[1]);
    for (i = 2; i < most + 2; i++) {
        say("large", &seen[i]);
    }
    printf("CALL caches never below %ld KiB, oom_kill %ld\n", least, field("/proc/vmstat", "oom_kill"));
    for (i = 0; i < most + 2; i++) {
        if (waitpid(pids[i], NULL, WNOHANG) != 0) {
            printf("CALL process %d ended\n", i);
        }
        kill(pids[i], SIGKILL);
        waitpid(pids[i], NULL, 0);
    }
}

/* Fill pipes until one of the two calls that take memory for them fails: how
 * long that call took, with its errno in `*error` and what they hold in `*kib`.
 * Every page this touches is locked already, so that it takes no fault. */
static double take(int *error, unsigned long *kib)
{
    static char block[1 << 16];
    int fd[2];
    double t;

    for (*kib = 0;; *kib += 64) {
        t = now();
        if (pipe2(fd, O_NONBLOCK) != 0) {
            break;
        }
        t = now();
        if (write(fd[1], block, sizeof(block)) < 0) {
            break;
        }
    }
    *error = errno;
    return now() - t;
}

/* Four processes of `uid` fill 12 MiB of pipes each at once, `rounds` times,
 * while the file cache holds nearly all of memory: how many of their calls find
 * no memory though the cache could give it, and what the cache held then. */
static void cache(uid_t uid, int rounds)
{
    volatile long *least = (volatile long *)(seen + 8);
    struct rlimit files = { 100000, 100000 };
    struct seen *s = &seen[uid != 0 ? 4 : 0];
    unsigned long kib, bad = 0, calls = 0;
    pid_t pids[4];
    int i, k, fd[2], error, st;
    double t;
    static char block[1 << 16];

    memset(s, 0, 4 * sizeof(*s));
    *least = 0;
    for (k = 0; k < rounds; k++) {
        fill(field("/proc/meminfo", "MemTotal"));
        for (i = 0; i < 4; i++) {
            pids[i] = fork();
            if (pids[i] != 0) {
                continue;
            }
            setrlimit(RLIMIT_NOFILE, &files);
            if (uid != 0 && (setgid(uid) != 0 || setuid(uid) != 0)) {
                _exit(1);
            }
            for (kib = 0; kib < 12288; kib += 64) {
                t = now();
                error = pipe2(fd, O_NONBLOCK) != 0 || write(fd[1], block, sizeof(block)) < 0;
                t = now() - t;
                s[i].worst = t > s[i].worst ? t : s[i].worst;
                s[i].calls++;
                if (error) {
                    s[i].failed[PIPE]++;
                    s[i].error = errno;
                    *least = field("/proc/meminfo", "Cached");
                }
            }
            _exit(0);
        }
        for (i = 0; i < 4; i++) {
            waitpid(pids[i], &st, 0);
            if (!WIFEXITED(st)) {
                printf("CALL a writer of %s was ended\n", uid ? "the user" : "root");
            }
        }
    }
    for (t = 0, i = 0; i < 4; i++) {
        bad += s[i].failed[PIPE];
        calls += s[i].calls;
        t = s[i].worst > t ? s[i].worst : t;
        error = s[i].failed[PIPE] ? s[i].error : error;
    }
    printf("CALL %s fills pipes beside the cache: %lu, %lu failed%s%s, longest %.2f s",
           uid ? "the user" : "root", calls, bad, bad ? ": " : "", bad ? strerror(error) : "", t);
    if (bad) {
        printf(", cached then %ld KiB", *least);
    }
    printf("; oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

/* Take every frame from one process, then time calls that need some, end by
 * SIGKILL one that waits, and see what the calls do once the frames are back.
 * Nobody may be ended, so there is no memory to be had. */
static void none(void)
{
    struct rlimit files = { 100000, 100000 };
    struct timespec tick = { 0, 10000000 };
    volatile int *full = (volatile int *)(seen + 1);
    unsigned long kib;
    int error, st, i;
    double t;
    pid_t holder, late;

    adjust("-1000");
    holder = fork();
    if (holder == 0) {
        setrlimit(RLIMIT_NOFILE, &files);
        mlockall(MCL_CURRENT);
        t = take(&error, &kib);
        printf("CALL the call that finds no frame: %s after %.2f s, with %lu MiB in pipes\n",
               strerror(error), t, kib / 1024);
        for (i = 0; i < KINDS; i++) {
            if (i != FORK && i != MMAP && i != MOUNT) {
                t = now();
                error = small(i);
                printf("CALL %s then: %s after %.2f s\n", names[i], error ? strerror(error) : "made",
                       now() - t);
            }
        }
        fflush(stdout);
        *full = 1;
        for (;;) {
            nanosleep(&tick, NULL);
        }
    }
    late = fork();
    if (late == 0) {
        setrlimit(RLIMIT_NOFILE, &files);
        mlockall(MCL_CURRENT);
        while (!*full) {
            nanosleep(&tick, NULL);
        }
        for (;;) {
            take(&error, &kib);
        }
    }
    mlockall(MCL_CURRENT);
    while (!*full) {
        nanosleep(&tick, NULL);
    }
    sleep(1);
    t = now();
    kill(late, SIGKILL);
    waitpid(late, &st, 0);
    printf("CALL a process whose call waits ends %.2f s after SIGKILL\n", now() - t);
    kill(holder, SIGKILL);
    waitpid(holder, &st, 0);
    for (i = 0; i < KINDS; i++) {
        error = small(i);
        printf("CALL %s with the frames back: %s\n", names[i], error ? strerror(error) : "made");
    }
    printf("CALL oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

int main(void)
{
    mkdir("/proc", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    mkdir("/tmp/second", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0) {
        perror("mount");
    }
    printf("call: memory %ld MiB\n", field("/proc/meminfo", "MemTotal") / 1024);
    fflush(stdout);
    if (strstr(cmd, "c.load=none")) {
        none();
    } else if (strstr(cmd, "c.load=cache")) {
        cache(0, option("c.rounds=", option("c.time=", 6)));
        cache(1000, option("c.rounds=", option("c.time=", 6)));
    } else {
        burst(option("c.time=", 6));
    }
    printf("CALL end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
