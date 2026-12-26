/* mem.c: the calls that bring in pages of a process by themselves, and what
 * they return when a page finds no memory: the locks of memory, ptrace's peek
 * and poke, /proc/PID/mem, process_vm_readv and process_vm_writev, and reads
 * of /proc/PID/cmdline and environ. Each call reaches pages nobody has touched.
 * As the init of a guest, the kernel's line sets the load:
 *
 *   c.load=cache  two processes of root fill pipes, which takes the last
 *                 frames for moments while the file cache holds most of
 *                 memory; beside them three processes make calls, of root for
 *                 half of the time and then of the user 1000
 *   c.load=none   a process of root that may not be ended takes every frame
 *                 with pipes; then each call is made until it fails, and that
 *                 one is timed, and made again once the frames are back
 *   c.time=N      seconds of the first load, 16 unless given
 *
 * As any other process it makes each call a few times over, for a kernel that
 * refuses each request for memory once (loop a's trial kernel of #7242).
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
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { LOCK, LOCK2, PEEK, POKE, READ, WRITE, READV, WRITEV, ARGS, TITLE, ENV, ALL, KINDS };
static const char *names[KINDS] = {
    "mlock", "mlock2", "ptrace peek", "ptrace poke", "read of mem", "write of mem",
    "process_vm_readv", "process_vm_writev", "read of cmdline", "read of a title",
    "read of environ", "mlockall"
};

#define PAGE  4096ul
#define SPAN  (4 * PAGE)     /* what one call reaches, in a region of its own */
#define TREE  (512 * PAGE)   /* the tracee's region */
#define WRONG 1000           /* a call that succeeded with less, or with other bytes */
#define WORDS 15000          /* the length of argv[0] and of the environment's string */

/* What one process that makes calls counts, which it alone writes. */
struct seen {
    volatile unsigned long calls[KINDS], failed[KINDS];
    volatile int error[KINDS];
    volatile double worst;
};
static struct seen *seen;
static volatile int *stop;
static char cmd[4096], text[65536], block[1 << 16], words[WORDS + 8];
static char *args, *args_end, *env_end; /* this process's strings */
static int mem = -1;                    /* its /proc/self/mem */
static pid_t tracee;
static char *tree;
static size_t used; /* of the tracee's region */

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static const char *told(int error)
{
    return error == WRONG ? "short or wrong" : error ? strerror(error) : "made";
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

/* Read `kib` of the file, from where the last read ended. */
static void fill(long kib)
{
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

/* A stopped process of ours whose region nobody has touched. */
static void trace(void)
{
    int st;

    if (tracee > 0) {
        kill(tracee, SIGKILL);
        waitpid(tracee, &st, 0);
    }
    used = 0;
    tracee = fork();
    if (tracee == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        raise(SIGSTOP);
        _exit(0);
    }
    if (tracee > 0) {
        waitpid(tracee, &st, 0);
    }
}

static void prepare(void)
{
    tree = mmap(NULL, TREE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1,
                0);
    madvise(tree, TREE, MADV_NOHUGEPAGE);
    mem = open("/proc/self/mem", O_RDWR);
    if (mem < 0) {
        perror("/proc/self/mem");
    }
    trace();
}

/* The whole pages of the program's strings. */
static char *strings(size_t *len)
{
    char *from = (char *)(((unsigned long)args + PAGE - 1) & ~(PAGE - 1));

    *len = ((unsigned long)env_end & ~(PAGE - 1)) - (unsigned long)from;
    return from;
}

/* What a call of `kind` reaches, made before it: pages that are not there.
 * A hole after each region keeps it from its neighbour, so that a lock splits
 * and joins none. */
static char *before(int kind)
{
    size_t len;
    char *p;

    switch (kind) {
    case PEEK:
    case POKE:
        if (used == TREE) {
            trace();
        }
        p = tree + used;
        used += PAGE;
        return p;
    case ARGS:
    case TITLE:
    case ENV:
        p = strings(&len);
        munlock(p, len); /* the advice is refused where memory is locked */
        if (madvise(p, len, MADV_DONTNEED) != 0) {
            return NULL;
        }
        if (kind == TITLE) {
            args_end[-1] = 'x';
        }
        return p;
    default:
        p = mmap(NULL, 2 * SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            return NULL;
        }
        munmap(p + SPAN, SPAN);
        return p;
    }
}

static void after(int kind, char *p)
{
    if (kind == ALL) {
        munlockall();
    }
    if (p && (kind < PEEK || (kind > POKE && kind < ARGS) || kind == ALL)) {
        munmap(p, SPAN);
    }
}

/* Read the file at `path` to its end: its length, or -1. */
static long whole(const char *path)
{
    int fd = open(path, O_RDONLY), error;
    ssize_t n;
    long all = 0;

    while (fd >= 0 && (n = read(fd, text, sizeof(text))) != 0) {
        if (n < 0) {
            all = -1;
            break;
        }
        all += n;
    }
    error = errno;
    close(fd);
    errno = error;
    return fd < 0 ? -1 : all;
}

/* The pages of the region at `p` that are in memory. */
static int inside(char *p)
{
    unsigned char in[SPAN / PAGE];
    int i, n = 0;

    if (mincore(p, SPAN, in) != 0) {
        return -1;
    }
    for (i = 0; i < (int)(SPAN / PAGE); i++) {
        n += in[i] & 1;
    }
    return n;
}

/* One call of `kind` on `p`: 0, its errno or WRONG. */
static int call(int kind, char *p)
{
    static char data[2 * PAGE];
    struct iovec here = { data, sizeof(data) }, there = { p, sizeof(data) };
    ssize_t n = 0;
    size_t len;
    long word;

    if (!p) {
        return ENOBUFS; /* `before` found no memory, which is not the call's */
    }
    switch (kind) {
    case LOCK:
    case LOCK2:
        if (kind == LOCK ? mlock(p, SPAN) : (int)syscall(SYS_mlock2, p, SPAN, 0)) {
            return errno;
        }
        return inside(p) == (int)(SPAN / PAGE) ? 0 : WRONG;
    case ALL:
        if (mlockall(MCL_CURRENT) != 0) {
            return errno;
        }
        return inside(p) == (int)(SPAN / PAGE) ? 0 : WRONG;
    case PEEK:
        errno = 0;
        word = ptrace(PTRACE_PEEKDATA, tracee, p + 64, NULL);
        return errno ? errno : word ? WRONG : 0;
    case POKE:
        if (ptrace(PTRACE_POKEDATA, tracee, p + 64, (void *)0x1234l) != 0) {
            return errno;
        }
        return ptrace(PTRACE_PEEKDATA, tracee, p + 64, NULL) == 0x1234 ? 0 : WRONG;
    case READ:
    case WRITE:
        /* A count short of the whole is what a page refused after the first
         * may give, and the next read goes on from there. */
        for (len = 0; len < sizeof(data); len += (size_t)n) {
            off_t at = (off_t)((unsigned long)p + len);

            n = kind == READ ? pread(mem, data + len, sizeof(data) - len, at)
                             : pwrite(mem, data + len, sizeof(data) - len, at);
            if (n <= 0) {
                return n < 0 ? errno : WRONG;
            }
        }
        return 0;
    case READV:
    case WRITEV:
        for (len = 0; len < sizeof(data); len += (size_t)n) {
            here.iov_base = data + len;
            there.iov_base = p + len;
            here.iov_len = there.iov_len = sizeof(data) - len;
            n = kind == READV ? process_vm_readv(getpid(), &here, 1, &there, 1, 0)
                              : process_vm_writev(getpid(), &here, 1, &there, 1, 0);
            if (n <= 0) {
                return n < 0 ? errno : WRONG;
            }
        }
        return 0;
    case ENV:
        word = whole("/proc/self/environ");
        return word < 0 ? errno : word == env_end - args_end ? 0 : WRONG;
    case ARGS:
        word = whole("/proc/self/cmdline");
        return word < 0 ? errno : word == args_end - args ? 0 : WRONG;
    default: /* the title ends at its first NUL, where the dropped pages begin */
        word = whole("/proc/self/cmdline");
        return word < 0 ? errno : word == strings(&len) - args + 1 ? 0 : WRONG;
    }
}

/* Calls of each kind that `uid` may make until `*stop`. */
static void caller(struct seen *s, uid_t uid)
{
    int kind, error;
    char *p;
    double t;

    if (uid != 0 && (setgid(uid) != 0 || setuid(uid) != 0)) {
        _exit(1);
    }
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0); /* its /proc files are its own again */
    prepare();
    for (kind = 0; !*stop; kind = (kind + 1) % KINDS) {
        p = before(kind);
        t = now();
        error = call(kind, p);
        t = now() - t;
        s->worst = t > s->worst ? t : s->worst;
        s->calls[kind]++;
        if (error) {
            s->failed[kind]++;
            s->error[kind] = error;
        }
        after(kind, p);
    }
    kill(tracee, SIGKILL);
    _exit(0);
}

/* Fill 12 MiB of pipes and let them go, again and again, until `*stop`. */
static void filler(void)
{
    struct rlimit files = { 100000, 100000 };
    int kib, fd[2], at;
    static int held[1024];

    setrlimit(RLIMIT_NOFILE, &files);
    while (!*stop) {
        for (at = 0, kib = 0; kib < 12288 && at + 2 <= 1024 && !*stop; kib += 64) {
            if (pipe2(fd, O_NONBLOCK) != 0) {
                break;
            }
            held[at++] = fd[0];
            held[at++] = fd[1];
            if (write(fd[1], block, sizeof(block)) < 0) {
                break;
            }
        }
        while (at > 0) {
            close(held[--at]);
        }
    }
    _exit(0);
}

/* The calls of `uid` beside the fillers for `seconds`. */
static void cache(uid_t uid, int seconds)
{
    const char *who = uid ? "user" : "root";
    pid_t pids[5];
    unsigned long calls, failed;
    long cached, least = 1 << 30;
    int i, k, st;
    double end, worst = 0;

    memset(seen, 0, 5 * sizeof(*seen));
    *stop = 0;
    fill(field("/proc/meminfo", "MemTotal"));
    for (i = 0; i < 5; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            if (i < 2) {
                filler();
            }
            caller(&seen[i], uid);
        }
    }
    for (end = now() + seconds; now() < end;) {
        fill(4096);
        cached = field("/proc/meminfo", "Cached");
        least = cached < least ? cached : least;
        usleep(5000);
    }
    *stop = 1;
    for (i = 0; i < 5; i++) {
        waitpid(pids[i], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            printf("MEM process %d ended by %d\n", i, st);
        }
        worst = seen[i].worst > worst ? seen[i].worst : worst;
    }
    for (k = 0; k < KINDS; k++) {
        calls = failed = 0;
        st = 0;
        for (i = 2; i < 5; i++) {
            calls += seen[i].calls[k];
            failed += seen[i].failed[k];
            st = seen[i].error[k] ? seen[i].error[k] : st;
        }
        printf("MEM %s, %s: %lu calls, %lu failed%s%s\n", who, names[k], calls, failed,
               failed ? ": " : "", failed ? told(st) : "");
    }
    printf("MEM %s: longest %.2f s, cached never below %ld KiB, oom_kill %ld\n", who, worst, least,
           field("/proc/vmstat", "oom_kill"));
}

/* Take every frame, then time the call of each kind that finds none. What the
 * calls reach is made before, and what they brought in is kept, so that the
 * next one needs memory of its own. The three that read the program's strings
 * reach the same pages, so each finds them missing only if those before it
 * found no memory. */
static void none(void)
{
    enum { EACH = 160 };
    static char *p[KINDS][EACH];
    static int held[200000];
    struct rlimit files = { 200000, 200000 };
    int k, i, at = 0, error, fd[2];
    int adj = open("/proc/self/oom_score_adj", O_WRONLY);
    double t = 0;

    if (write(adj, "-1000", 5) < 0) {
        perror("oom_score_adj");
    }
    setrlimit(RLIMIT_NOFILE, &files);
    memset(held, 0, sizeof(held));
    prepare();
    mlockall(MCL_CURRENT | MCL_ONFAULT);
    for (k = 0; k < KINDS; k++) { /* once, for the pages of the program itself */
        p[k][0] = before(k);
        error = call(k, p[k][0]);
        after(k, p[k][0]);
        printf("MEM %s with memory free: %s\n", names[k], told(error));
    }
    mlockall(MCL_CURRENT | MCL_ONFAULT);
    for (k = 0; k < KINDS; k++) {
        for (i = 0; i < EACH && (k < ARGS || k == ALL || i == 0); i++) {
            p[k][i] = before(k);
        }
    }
    args_end[-1] = 0; /* as `before` for the environment left it, but there */
    for (;;) {
        t = now();
        if (pipe2(fd, O_NONBLOCK) != 0) {
            break;
        }
        held[at++] = fd[0];
        held[at++] = fd[1];
        t = now();
        if (write(fd[1], block, sizeof(block)) < 0) {
            break;
        }
    }
    printf("MEM memory is used up: %s after %.2f s, %d MiB in pipes\n", strerror(errno), now() - t,
           at / 32);
    for (k = 0; k < KINDS; k++) {
        if (k == TITLE) {
            continue; /* which would need the last page of the arguments */
        }
        for (error = 0, i = 0; i < EACH && p[k][i] && !error; i++) {
            t = now();
            error = call(k, p[k][i]);
            t = now() - t;
        }
        printf("MEM %s with none to be had: %s after %.2f s, %d made before\n", names[k], told(error),
               t, i - 1);
        fflush(stdout);
    }
    while (at > 0) {
        close(held[--at]);
    }
    munlockall();
    for (k = 0; k < KINDS; k++) {
        p[k][0] = before(k);
        printf("MEM %s with the frames back: %s\n", names[k], told(call(k, p[k][0])));
        after(k, p[k][0]);
    }
}

/* Each call a few times over: what fails, or gives less than all. */
static void once(void)
{
    int k, i, error, bad = 0;
    char *p;

    prepare();
    for (i = 0; i < 24; i++) {
        for (k = 0; k < KINDS; k++) {
            p = before(k);
            error = call(k, p);
            if (error && p) {
                printf("MEM %s: %s\n", names[k], told(error));
                bad++;
            }
            after(k, p);
        }
    }
    kill(tracee, SIGKILL);
    printf("MEM once: %d failed\n", bad);
}

int main(int argc, char **argv, char **envp)
{
    char *again[] = { words, NULL }, *env[] = { words, NULL };
    char *p;
    int seconds;

    if (strlen(argv[0]) != WORDS) { /* once more, with strings of many pages */
        mkdir("/proc", 0755);
        if (access("/proc/self", R_OK) != 0) {
            mount("proc", "/proc", "proc", 0, NULL);
        }
        memset(words, 'a', WORDS);
        execve("/proc/self/exe", again, env);
        perror("execve");
        return 1;
    }
    args = argv[0];
    args_end = argv[argc - 1] + strlen(argv[argc - 1]) + 1;
    env_end = envp[0] + strlen(envp[0]) + 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getpid() != 1) {
        once();
        return 0;
    }
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    stop = (volatile int *)(seen + 8);
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0) {
        perror("mount");
    }
    printf("MEM memory %ld MiB\n", field("/proc/meminfo", "MemTotal") / 1024);
    if (strstr(cmd, "c.load=none")) {
        none();
    } else {
        struct rlimit locks = { RLIM_INFINITY, RLIM_INFINITY };

        p = strstr(cmd, "c.time=");
        seconds = p ? atoi(p + 7) : 16;
        setrlimit(RLIMIT_MEMLOCK, &locks);
        cache(0, seconds / 2);
        cache(1000, seconds / 2);
    }
    printf("MEM end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
