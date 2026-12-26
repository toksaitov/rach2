/**
 * stallkillmusl: a manual check of the rule of a sustained stall
 * (rach2/sys/mm/pressure.h, `mem_watch_low`): that a working set past memory,
 * with swap to spare, costs one disposable process killed with reason stall
 * 20 to 40 seconds in, and that a load which writes as much memory out once
 * and goes on survives.
 *
 * Usage: stallkillmusl DEVICE
 *
 * DEVICE is a block device that mkswap(8) has prepared, with room for five
 * times the machine's memory, which the check puts on with swapon(2) and
 * takes off at its end. The checker locks its own memory and sets its
 * oom_score_adj to -1000, so that only its children's memory goes to swap
 * and only they may be chosen.
 *
 * * progress: a child at oom_score_adj 500 writes STREAM_MIB of fresh
 *   memory every 100 ms for STREAM_SECONDS, each page once, up to five
 *   times the machine's memory, and exits. Reclaim writes its memory out as
 *   fast as it comes, and nothing of it is read back, so it must end of
 *   itself with no victim chosen.
 * * stall: a holder at oom_score_adj -1000 writes a little more than the
 *   thrasher will and sleeps, so that only its protection keeps it from
 *   being the first choice. Then a thrasher at 0 writes a region of a
 *   quarter more than MemAvailable and touches its pages in a random order
 *   from THRASH_THREADS threads, as a program of many threads does whose
 *   working set no longer fits, until it dies. The stall begins when the
 *   first page of the working set is read back after the fill
 *   (workingset_activate_anon and _file), where the rule's 20 seconds
 *   begin. The thrasher must die of SIGKILL, with one victim counted, of
 *   reason stall (oom_kill_stall in /proc/vmstat), 20 to 40 seconds into
 *   the stall, less the 100 ms by which the row may see its start late, and
 *   the kernel log must name it with reason stall after the rule's own
 *   line. The holder must still live.
 *
 * Every 5 seconds of each row it prints free memory, swap in use, the
 * machine's memory pressure and the working set read back, for the record.
 * The check turns zswap off while it runs and back on after, when it was
 * on, so that the pages reclaim swaps go to the area, as the rows count
 * them, and not to the pool of compressed pages, which keeps them in memory.
 * It prints STALLKILLMUSL OK and exits 0 when every check held, or
 * STALLKILLMUSL FAIL with the reason of each that failed and exits 1. Run it
 * as root on a machine of 128 MiB and two processors with no other area on,
 * from the debug shell, under KVM, with a disk of 1 GiB whose first partition
 * mkswap has prepared and which QEMU holds to 5000 requests a second
 * (throttling.iops-total=5000). The rule judges the thrasher's own pressure,
 * as systemd-oomd does, and that passes 50% only where its threads wait for
 * the disk most of the time: on a disk as fast as the host's memory the
 * thrasher stands at 50% here and at 30% on Linux 6.18, and under TCG a
 * fault's own work takes as long as its read:
 *
 *     exec /musl/stallkillmusl /dev/disk0p1
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE           4096ul
#define MIB            (1024ul * 1024ul)
#define STREAM_MIB     1ul  /* written each 100 ms by the progress row */
#define STREAM_SECONDS 70ul /* the progress row's length */
#define THRASH_THREADS 4u   /* the stall row's thrasher's threads */
#define STALL_FIRST    20.0 /* the rule's least time into the stall */
#define POLL_LATE      0.1  /* the most by which a row sees the stall late */
#define STALL_LAST     40.0 /* its most */
#define STALL_WAIT     120  /* seconds the stall row waits for its victim */
#define LOG_BYTES      (128 * 1024)
#define ZSWAP_ENABLED  "/sys/module/zswap/parameters/enabled"

/* The failed checks. */
static int failures;

/* The kernel log as klogctl read it. */
static char log_text[LOG_BYTES + 1];

/** Record the failed check `what`. */
static void fail(const char *what)
{
    printf("stallkillmusl: fail: %s\n", what);
    failures++;
}

/** The seconds of the monotonic clock. */
static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/** The value of `name` in the file `path` of lines "NAME VALUE" or
 * "NAME: VALUE kB", or -1 when it is not there. */
static long long field(const char *path, const char *name)
{
    char line[256];
    size_t n = strlen(name);
    long long v = -1;
    FILE *fp = fopen(path, "r");

    if (!fp) {
        return -1;
    }
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, name, n) == 0 && (line[n] == ' ' || line[n] == ':')) {
            v = strtoll(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return v;
}

/** A counter of /proc/vmstat. */
static long long vmstat(const char *name)
{
    return field("/proc/vmstat", name);
}

/** The working set read back since boot, as the rule counts it. */
static long long read_back(void)
{
    return vmstat("workingset_activate_anon") + vmstat("workingset_activate_file");
}

/** Write `v` to /proc/self/oom_score_adj; 0 or -1. */
static int set_adj(int v)
{
    FILE *fp = fopen("/proc/self/oom_score_adj", "w");
    int rc;

    if (!fp) {
        return -1;
    }
    rc = fprintf(fp, "%d\n", v) > 0 ? 0 : -1;
    return fclose(fp) == 0 ? rc : -1;
}

/** Write `text` to the file `path`; 0 or -1 with errno set. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = write(fd, text, strlen(text));
    close(fd);
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

/** Turn zswap off: 1 when it was on and is now off, 0 when it was off or
 * the kernel has none, -1, with the failure recorded, when it stays on. */
static int zswap_off(void)
{
    char text[8] = "";
    int fd = open(ZSWAP_ENABLED, O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    if (read(fd, text, sizeof(text) - 1) < 0) {
        text[0] = '\0';
    }
    close(fd);
    if (text[0] != 'Y') {
        return 0;
    }
    if (put(ZSWAP_ENABLED, "N") != 0) {
        fail("turn zswap off");
        return -1;
    }
    return 1;
}

/** Print the machine's figures at `t` seconds into the row `row`. */
static void reading(const char *row, double t)
{
    char line[128] = "";
    FILE *fp = fopen("/proc/pressure/memory", "r");

    if (fp) {
        if (fgets(line, sizeof(line), fp)) {
            line[strcspn(line, "\n")] = 0;
        }
        if (!fgets(line, sizeof(line), fp)) {
            line[0] = 0;
        }
        line[strcspn(line, "\n")] = 0;
        fclose(fp);
    }
    printf("stallkillmusl: %s: %5.1f s: free %lld kib, swap used %lld kib, read back %lld, "
           "%s\n",
           row, t, field("/proc/meminfo", "MemFree"),
           field("/proc/meminfo", "SwapTotal") - field("/proc/meminfo", "SwapFree"), read_back(),
           line);
    fflush(stdout);
}

/** The progress row's child: write STREAM_MIB of fresh memory each 100 ms
 * for STREAM_SECONDS, up to `most` bytes, each page once, and exit 0. */
static void stream(size_t most)
{
    struct timespec tick = {0, 100000000L};
    size_t done = 0, step = STREAM_MIB * MIB, off;
    double start = now();
    unsigned char *p;

    if (set_adj(500) != 0) {
        _exit(2);
    }
    p = mmap(NULL, most, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        _exit(3);
    }
    while (now() - start < (double)STREAM_SECONDS && done + step <= most) {
        for (off = 0; off < step; off += PAGE) {
            p[done + off] = (unsigned char)(off / PAGE + 1u);
        }
        done += step;
        /* interval: the streamer writes a MiB every 100 ms */
        nanosleep(&tick, NULL);
    }
    _exit(0);
}

/** The stall row's holder: write `bytes`, say so on `done`, and sleep,
 * protected. */
static void hold(size_t bytes, int done)
{
    unsigned char *p;
    size_t off;

    if (set_adj(-1000) != 0) {
        _exit(2);
    }
    p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        _exit(3);
    }
    for (off = 0; off < bytes; off += PAGE) {
        p[off] = 1;
    }
    if (write(done, "h", 1) != 1) {
        _exit(4);
    }
    for (;;) {
        pause();
    }
}

/* The thrasher's region and its size in pages, which its threads share. */
static unsigned char *thrash_region;
static size_t thrash_pages;

/** A thread of the thrasher: touch the region's pages in a random order of
 * its own, `arg` its seed, until the process is ended. */
static void *thrash_thread(void *arg)
{
    uint32_t x = (uint32_t)(uintptr_t)arg;

    for (;;) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        thrash_region[(size_t)(x % thrash_pages) * PAGE + (x >> 20) % PAGE]++;
    }
    return NULL;
}

/** The stall row's thrasher: write `bytes`, say so on `done`, then touch
 * its pages from THRASH_THREADS threads until it is ended, as a program of
 * many threads does whose working set no longer fits. */
static void thrash(size_t bytes, int done)
{
    pthread_t t;
    size_t off;
    uintptr_t i;

    if (set_adj(0) != 0) {
        _exit(2);
    }
    thrash_pages = bytes / PAGE;
    thrash_region = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (thrash_region == MAP_FAILED) {
        _exit(3);
    }
    for (off = 0; off < bytes; off += PAGE) {
        thrash_region[off] = 1;
    }
    if (write(done, "f", 1) != 1) {
        _exit(4);
    }
    for (i = 1; i < THRASH_THREADS; i++) {
        if (pthread_create(&t, NULL, thrash_thread, (void *)(2463534242u + i * 7919u)) != 0) {
            _exit(5);
        }
    }
    thrash_thread((void *)(uintptr_t)2463534242u);
}

/** The progress row, as the header says. */
static void row_progress(long long total_kib)
{
    long long stalls = vmstat("oom_kill_stall"), kills = vmstat("oom_kill");
    long long out = vmstat("pswpout"), back = read_back();
    double start = now(), next = 5.0;
    int status;
    pid_t pid, got;

    pid = fork();
    if (pid == 0) {
        stream((size_t)total_kib * 1024u * 5u);
    }
    if (pid < 0) {
        fail("progress: fork");
        return;
    }
    for (;;) {
        got = waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            break;
        }
        if (now() - start >= next) {
            reading("progress", now() - start);
            next += 5.0;
        }
        /* interval: the rows read the machine every 100 ms */
        usleep(100000);
    }
    reading("progress", now() - start);
    printf("stallkillmusl: progress: %lld pages written out, %lld read back as working set\n",
           vmstat("pswpout") - out, read_back() - back);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fail(WIFSIGNALED(status) ? "progress: the streamer was killed"
                                 : "progress: the streamer failed");
    }
    if (vmstat("oom_kill_stall") != stalls || vmstat("oom_kill") != kills) {
        fail("progress: a victim was chosen");
    }
    if ((vmstat("pswpout") - out) * 4 < total_kib) {
        fail("progress: the streamer sent less than its memory to swap");
    }
}

/** Whether the kernel log names `pid` killed with reason stall after the
 * rule's line. */
static int logged_stall(pid_t pid)
{
    char want[96];
    const char *rule, *kill;
    int n = klogctl(3, log_text, LOG_BYTES);

    if (n < 0) {
        fail("stall: klogctl");
        return 0;
    }
    log_text[n] = 0;
    snprintf(want, sizeof(want), "oom: killed pid %ld (stallkillmusl), reason stall,", (long)pid);
    kill = strstr(log_text, want);
    rule = strstr(log_text, "oom: stall: full ");
    if (rule) {
        printf("stallkillmusl: stall: kernel: %.*s\n", (int)strcspn(rule, "\n"), rule);
    }
    if (kill) {
        printf("stallkillmusl: stall: kernel: %.*s\n", (int)strcspn(kill, "\n"), kill);
    }
    return rule && kill && rule < kill;
}

/**
 * Watch the thrasher `pid` until it dies or STALL_WAIT passes, when it is
 * ended here and the row fails. `fd` gives its byte once it has filled its
 * memory; the stall starts at the first reading after that which finds a
 * page of the working set read back, and goes in `stalled`, in seconds after
 * `start` as is the return value, the time of the death.
 */
static double watch(pid_t pid, int fd, double start, int *status, double *stalled)
{
    double filled = 0, died = 0, next = 5.0;
    long long base = 0;
    pid_t got;
    char c;

    for (;;) {
        got = waitpid(pid, status, WNOHANG);
        if (got == pid) {
            died = now() - start;
            break;
        }
        if (filled == 0 && read(fd, &c, 1) == 1) {
            filled = now() - start;
            base = read_back();
            printf("stallkillmusl: stall: the thrasher filled its memory in %.1f s\n", filled);
        }
        if (filled != 0 && *stalled == 0 && read_back() > base) {
            *stalled = now() - start;
            printf("stallkillmusl: stall: its working set is read back from %.1f s\n", *stalled);
        }
        if (now() - start >= next) {
            reading("stall", now() - start);
            next += 5.0;
        }
        if (now() - start > STALL_WAIT) {
            died = now() - start;
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            fail("stall: no victim within the wait");
            break;
        }
        /* interval: the rows read the machine every 100 ms */
        usleep(100000);
    }
    return died;
}

/** The stall row, as the header says, with `avail_kib` available. */
static void row_stall(long long avail_kib)
{
    size_t bytes = (size_t)avail_kib * 1024u / 4u * 5u;
    long long stalls = vmstat("oom_kill_stall"), kills = vmstat("oom_kill");
    double start, stalled = 0, died;
    int status = 0, pipefd[2];
    pid_t holder, pid;
    char c;

    if (pipe(pipefd) != 0) {
        fail("stall: pipe");
        return;
    }
    holder = fork();
    if (holder == 0) {
        close(pipefd[0]);
        hold(bytes + 16u * MIB, pipefd[1]);
    }
    if (holder < 0 || read(pipefd[0], &c, 1) != 1) {
        fail("stall: the holder did not write its memory");
        if (holder > 0) {
            kill(holder, SIGKILL);
            waitpid(holder, NULL, 0);
        }
        return;
    }
    start = now();
    pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        thrash(bytes, pipefd[1]);
    }
    close(pipefd[1]);
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    if (pid < 0) {
        fail("stall: fork");
        kill(holder, SIGKILL);
        waitpid(holder, NULL, 0);
        return;
    }
    died = watch(pid, pipefd[0], start, &status, &stalled);
    close(pipefd[0]);
    printf("stallkillmusl: stall: the thrasher died %.1f s after its start, %.1f s into the "
           "stall\n",
           died, died - stalled);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
        fail("stall: the thrasher did not die of SIGKILL");
    }
    if (vmstat("oom_kill_stall") != stalls + 1 || vmstat("oom_kill") != kills + 1) {
        fail("stall: not one victim of reason stall");
    }
    if (stalled == 0 || died - stalled < STALL_FIRST - POLL_LATE || died - stalled > STALL_LAST) {
        fail("stall: the victim was not chosen 20 to 40 s into the stall");
    }
    if (!logged_stall(pid)) {
        fail("stall: the kernel log does not name the victim after the rule's line");
    }
    if (kill(holder, 0) != 0 || waitpid(holder, &status, WNOHANG) != 0) {
        fail("stall: the protected holder died");
    }
    kill(holder, SIGKILL);
    waitpid(holder, NULL, 0);
}

int main(int argc, char **argv)
{
    long long total, avail;
    int zswap;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: stallkillmusl DEVICE\n");
        return 2;
    }
    if (set_adj(-1000) != 0 || mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        fail("protect the checker");
    }
    zswap = zswap_off();
    if (swapon(argv[1], 0) != 0) {
        printf("stallkillmusl: fail: swapon %s: %s\n", argv[1], strerror(errno));
        if (zswap > 0) {
            (void)put(ZSWAP_ENABLED, "Y");
        }
        printf("STALLKILLMUSL FAIL\n");
        return 1;
    }
    total = field("/proc/meminfo", "MemTotal");
    avail = field("/proc/meminfo", "MemAvailable");
    printf("stallkillmusl: memory %lld kib, available %lld kib, swap %lld kib\n", total, avail,
           field("/proc/meminfo", "SwapTotal"));
    if (vmstat("oom_kill_stall") < 0 || vmstat("oom_refused") < 0) {
        fail("/proc/vmstat has no oom_kill_stall or oom_refused");
    }
    row_progress(total);
    row_stall(field("/proc/meminfo", "MemAvailable"));
    if (swapoff(argv[1]) != 0) {
        printf("stallkillmusl: fail: swapoff: %s\n", strerror(errno));
        failures++;
    }
    if (zswap > 0 && put(ZSWAP_ENABLED, "Y") != 0) {
        fail("turn zswap on again");
    }
    printf(failures ? "STALLKILLMUSL FAIL\n" : "STALLKILLMUSL OK\n");
    return failures ? 1 : 0;
}
