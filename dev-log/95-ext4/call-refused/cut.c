/* cut.c: the init of a guest that counts the calls which move fewer bytes of a
 * file than they were asked for, with no error, while memory is short: read,
 * readv, sendfile, splice and copy_file_range, and a write to a socket beside
 * them. The kernel's line sets the load:
 *
 *   c.load=calm   nothing beside the calls, which tells the calls that are cut
 *                 for another reason than memory
 *   c.load=cache  four processes of root fill pipes and close them again and
 *                 again beside a file cache that holds nearly all of memory
 *   c.load=limit  one call of each kind, the caller's memory group at its
 *                 memory.max with 80 KiB of room, and nobody in it to be ended
 *   c.time=N      seconds of the first two, 20 unless given
 *
 * Each call asks for 512 KiB that the file has and its other end has room for.
 * /dev/disk0 is an ext2 volume with the file big. The program for x86-64 runs on
 * Linux too, where it loads the modules /m/0.ko and on first (cut.sh). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ASK (512u << 10)
#define GROUP "/tmp/group/g"

enum { READ, READV, SENDNULL, SENDUNIX, SENDTCP, SPLICE, COPYTMP, COPYEXT2, WRITEUNIX, WRITETCP, KINDS };
static const char *names[KINDS] = { "read", "readv", "sendfile to /dev/null", "sendfile to AF_UNIX",
                                    "sendfile to TCP", "splice to a pipe", "copy_file_range to tmpfs",
                                    "copy_file_range in one ext2", "write to AF_UNIX", "write to TCP" };

struct seen {
    volatile unsigned long calls, cut, odd, nomem, other;
    volatile int error;
    volatile long at, got;
};
static struct seen *seen;
static char cmd[4096], text[65536], *block;
static off_t size;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        printf("CUT BAD %s: %s\n", path, strerror(errno));
    }
    close(fd);
}

static void get(const char *path)
{
    int fd = open(path, O_RDONLY);
    ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);

    text[got > 0 ? got : 0] = 0;
    close(fd);
}

static long field(const char *path, const char *name)
{
    char *p;

    get(path);
    p = strstr(text, name);
    return p ? strtol(p + strlen(name) + 1, NULL, 10) : -1;
}

/* A process that reads `fd` until its other end is closed. */
static void drain(int fd, int other)
{
    static char sink[1 << 16];

    if (fork() == 0) {
        close(other);
        while (read(fd, sink, sizeof(sink)) > 0) {
        }
        _exit(0);
    }
    close(fd);
}

static int out[KINDS], from, pipes[2];

static void ready(void)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int fd[2], l;

    from = open("/tmp/mnt/big", O_RDONLY);
    out[SENDNULL] = open("/dev/null", O_WRONLY);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) {
        perror("CUT BAD socketpair");
    }
    out[SENDUNIX] = fd[0];
    drain(fd[1], fd[0]);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l = socket(AF_INET, SOCK_STREAM, 0);
    out[SENDTCP] = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(l, (void *)&a, sizeof(a)) != 0 || listen(l, 1) != 0 ||
        getsockname(l, (void *)&a, &len) != 0 ||
        connect(out[SENDTCP], (void *)&a, sizeof(a)) != 0) {
        perror("CUT BAD tcp");
    }
    drain(accept(l, NULL, NULL), out[SENDTCP]);
    if (pipe(pipes) != 0 || fcntl(pipes[1], F_SETPIPE_SZ, 1 << 20) < 0) {
        perror("CUT BAD pipe");
    }
    sprintf(text, "/tmp/copy.%d", (int)getpid());
    out[COPYTMP] = open(text, O_RDWR | O_CREAT, 0600);
    sprintf(text, "/tmp/mnt/copy.%d", (int)getpid());
    out[COPYEXT2] = open(text, O_RDWR | O_CREAT, 0600);
}

/* One call of `kind` for `ask` bytes at `at`, with its bytes thrown away. */
static void once(int kind, off_t at, size_t ask)
{
    struct seen *s = &seen[kind];
    struct iovec v[2];
    ssize_t n = -1, left, k;
    loff_t pos = at, zero = 0;
    int error;

    switch (kind) {
    case READ:
        n = pread(from, block, ask, at);
        break;
    case READV:
        v[0].iov_base = block;
        v[0].iov_len = ask / 2;
        v[1].iov_base = block + ask / 2;
        v[1].iov_len = ask - ask / 2;
        n = preadv(from, v, 2, at);
        break;
    case SPLICE:
        n = splice(from, &pos, pipes[1], NULL, ask, 0);
        break;
    case COPYTMP:
    case COPYEXT2:
        n = copy_file_range(from, &pos, out[kind], &zero, ask, 0);
        break;
    case WRITEUNIX:
    case WRITETCP: /* on the socket of the sendfile, from the program's memory */
        n = write(out[kind == WRITEUNIX ? SENDUNIX : SENDTCP], block, ask);
        break;
    default:
        n = sendfile(out[kind], from, &pos, ask);
        break;
    }
    error = errno;
    __sync_fetch_and_add(&s->calls, 1);
    if (n < 0) {
        __sync_fetch_and_add(error == ENOMEM ? &s->nomem : &s->other, 1);
        s->error = error;
    } else if ((size_t)n < ask) {
        __sync_fetch_and_add(&s->cut, 1);
        if ((at + n) % 4096 != 0) {
            __sync_fetch_and_add(&s->odd, 1); /* not at an edge of a page of the file */
        }
        s->at = (long)at;
        s->got = (long)n;
    }
    if (kind == SPLICE) {
        for (left = n; left > 0; left -= k) {
            k = read(pipes[0], block, left < (ssize_t)ASK ? (size_t)left : ASK);
            if (k <= 0) {
                break;
            }
        }
    } else if (kind == COPYTMP || kind == COPYEXT2) {
        ftruncate(out[kind], 0);
    }
}

static void calls(unsigned int seed, double until)
{
    int kind;

    for (kind = (int)(seed % KINDS); now() < until; kind = (kind + 1) % KINDS) {
        off_t at = (off_t)(rand_r(&seed) % (unsigned int)((size - (off_t)ASK) / 4096)) * 4096;

        once(kind, at, ASK);
    }
}

static void press(double until)
{
    struct rlimit files = { 100000, 100000 };
    static int fds[4096];
    int n, fd[2];

    setrlimit(RLIMIT_NOFILE, &files);
    while (now() < until) {
        for (n = 0; n < 2 * 192; n += 2) {
            if (pipe2(fd, O_NONBLOCK) != 0) {
                break;
            }
            fds[n] = fd[0];
            fds[n + 1] = fd[1];
            write(fd[1], block, 1 << 16);
        }
        while (n > 0) {
            close(fds[--n]);
        }
    }
    _exit(0);
}

static void say(const char *load)
{
    int i;

    for (i = 0; i < KINDS; i++) {
        const struct seen *s = &seen[i];

        printf("CUT %s %s: %lu calls, %lu cut short with no error (%lu off a page's edge), %lu ENOMEM, "
               "%lu other", load, names[i], s->calls, s->cut, s->odd, s->nomem, s->other);
        if (s->cut) {
            printf("; last: %ld of %u bytes at %ld", s->got, ASK, s->at);
        }
        if (s->other) {
            printf("; errno %s", strerror(s->error));
        }
        printf("\n");
    }
}

static void beside(int pressing, int seconds)
{
    double until;
    pid_t pids[8];
    int i, n = 0, st;

    for (i = 0; i < size / (int)ASK; i++) {
        pread(from, block, ASK, (off_t)i * ASK);
    }
    printf("CUT cached %ld KiB, free %ld KiB of %ld KiB\n", field("/proc/meminfo", "\nCached:"),
           field("/proc/meminfo", "MemFree:"), field("/proc/meminfo", "MemTotal:"));
    fflush(stdout);
    until = now() + seconds;
    for (i = 0; i < 4 + (pressing ? 4 : 0); i++) {
        pids[n] = fork();
        if (pids[n++] == 0) {
            if (i >= 4) {
                press(until);
            }
            ready();
            calls((unsigned int)i * 77u + 1u, until);
            _exit(0);
        }
    }
    for (i = 0; i < n; i++) {
        waitpid(pids[i], &st, 0);
        if (!WIFEXITED(st)) {
            printf("CUT BAD process %d was ended\n", i);
        }
    }
    say(pressing ? "beside a full cache," : "calm,");
    printf("CUT oom_kill %ld, cached %ld KiB\n", field("/proc/vmstat", "oom_kill"),
           field("/proc/meminfo", "\nCached:"));
}

/* Each kind of call with room in the group for 20 pages alone. */
static void limited(void)
{
    char number[32];
    int kind;

    if (mount("cgroup2", "/tmp/group", "cgroup2", 0, NULL) != 0) {
        perror("CUT BAD cgroup2");
    }
    put("/tmp/group/cgroup.subtree_control", "+memory");
    mkdir(GROUP, 0755);
    put(GROUP "/cgroup.procs", "0");
    put("/proc/self/oom_score_adj", "-1000");
    ready();
    mlockall(MCL_CURRENT | MCL_FUTURE);
    for (kind = 0; kind < KINDS; kind++) {
        put(GROUP "/memory.max", "1048576");
        put(GROUP "/memory.max", "max");
        get(GROUP "/memory.current");
        snprintf(number, sizeof(number), "%ld", atol(text) + 81920);
        put(GROUP "/memory.max", number);
        once(kind, (off_t)(kind + 1) * 8 * ASK, ASK);
        put(GROUP "/memory.max", "max");
    }
    say("at a group's limit,");
}

/* What Linux needs first: its modules, a console, the loopback up. */
static void linux_first(void)
{
    char path[32];
    struct ifreq lo;
    int i, fd;

    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    for (i = 0; i < 3; i++) {
        dup2(open("/dev/console", O_RDWR), i);
    }
    for (i = 0;; i++) {
        sprintf(path, "/m/%d.ko", i);
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            break;
        }
        if (syscall(SYS_finit_module, fd, "", 0) != 0) {
            printf("CUT BAD module %d: %s\n", i, strerror(errno));
        }
        close(fd);
    }
    for (i = 0; i < 100 && access("/dev/vda", F_OK) != 0; i++) {
        usleep(50000);
    }
    memset(&lo, 0, sizeof(lo));
    strcpy(lo.ifr_name, "lo");
    lo.ifr_flags = IFF_UP | IFF_RUNNING;
    if (ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &lo) != 0) {
        perror("CUT BAD lo");
    }
}

/* Mount the ext2 volume, on a Linux without that type by its ext4 driver. */
static void volume(void)
{
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/vda", "/tmp/mnt", "ext4", 0, NULL) != 0) {
        perror("CUT BAD mount");
    }
}

int main(void)
{
    char *p;
    struct stat st;

    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/tmp", 01777);
    if (access("/m/0.ko", F_OK) == 0) {
        linux_first();
    }
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    get("/proc/cmdline");
    memcpy(cmd, text, sizeof(cmd) - 1);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    mkdir("/tmp/mnt", 0755);
    mkdir("/tmp/group", 0755);
    volume();
    signal(SIGPIPE, SIG_IGN);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    block = mmap(NULL, ASK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(block, 1, ASK);
    if (stat("/tmp/mnt/big", &st) != 0) {
        perror("CUT BAD big");
    }
    size = st.st_size;
    from = open("/tmp/mnt/big", O_RDONLY);
    p = strstr(cmd, "c.time=");
    if (strstr(cmd, "c.load=limit")) {
        limited();
    } else {
        beside(strstr(cmd, "c.load=calm") == NULL, p ? atoi(p + 7) : 20);
    }
    printf("CUT end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
