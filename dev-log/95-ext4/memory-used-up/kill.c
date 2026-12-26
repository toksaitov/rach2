/* kill.c: the init of a guest in which a program takes all memory with pages
 * that cannot be dropped, and what the others beside it see. The kernel's
 * line sets the load:
 *
 *   k.read=1    a reader of the mapped file big of /dev/disk0 (ext2) beside it
 *   k.swap=1    /dev/disk1 is a swap area, on before the load
 *   k.idle=N    a program of N MiB that sleeps, and reads its memory each second
 *   k.after=N   seconds the others are watched after the kill, 15 unless given
 *   k.limit=N   seconds the runaway has to be killed in, 120 unless given
 *   k.readers=N threads of the reader, one unless given
 *   k.mix=1     the runaway reads the mapped file too, in a thread of its own
 *   k.hog=N     the runaway stops at N MiB and writes them again and again
 *   k.every=N   milliseconds between two rounds of the idle program, 1000
 *   k.lenovo=1  the LENOVO's vm settings
 *   k.quiet=N   no runaway: nothing may be killed in N seconds
 *
 * At the end the reader is killed by SIGKILL, and the time to its end taken.
 *
 * A heartbeat forks a child every 100 ms and waits for it, and says the
 * longest it waited; init says each second what memory holds. Then it says
 * who was killed, what the others did after it, and powers off. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* What the programs share: counters that only their owner writes. */
struct shared {
    volatile unsigned long reads, wrong, beats, beats_failed, hog_pages, idle_rounds;
    volatile double worst_beat, worst_idle, last_beat;
};
static struct shared *sh;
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
    size_t n = strlen(name), have = 0;
    ssize_t got;
    char *p = text;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    while (have < sizeof(text) - 1 && (got = read(fd, text + have, sizeof(text) - 1 - have)) > 0) {
        have += (size_t)got;
    }
    text[have] = 0;
    close(fd);
    while (p) {
        if (!strncmp(p, name, n) && (p[n] == ' ' || p[n] == ':')) {
            return strtol(p + n + 1, NULL, 10);
        }
        p = strchr(p, '\n');
        p = p ? p + 1 : NULL;
    }
    return -1;
}

static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        perror(path);
    }
    if (fd >= 0) {
        close(fd);
    }
}

static void adjust(const char *value)
{
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        perror("oom_score_adj");
    }
    if (fd >= 0) {
        close(fd);
    }
}

/* Every page of the file, in order, again and again; word 0 is its number. */
static void *read_all(void *from)
{
    struct stat st;
    volatile unsigned *p;
    unsigned long pages, i;
    int fd = open("/tmp/mnt/big", O_RDWR);

    if (fd < 0 || fstat(fd, &st) != 0) {
        perror("big");
        _exit(1);
    }
    pages = (unsigned long)st.st_size / 4096;
    p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        _exit(1);
    }
    for (i = pages / 8 * (unsigned long)from;; i = 0) {
        for (; i < pages; i++) {
            if (p[i * 1024] != (unsigned)i) {
                sh->wrong++;
            }
            __sync_fetch_and_add(&sh->reads, 1ul);
        }
    }
    return NULL;
}

static void reader(int threads)
{
    pthread_t t;
    long i;

    for (i = 1; i < threads; i++) {
        if (pthread_create(&t, NULL, read_all, (void *)i) != 0) {
            perror("thread");
            _exit(1);
        }
    }
    read_all(NULL);
}

/* Pages of its own, each written, without end. */
static void hog(void)
{
    char *p;
    size_t i;
    pthread_t t;
    unsigned long most = (unsigned long)option("k.hog=", 0) * 256;
    static char *runs[4096];
    unsigned long n = 0, j;

    if (option("k.mix=", 0) && pthread_create(&t, NULL, read_all, (void *)4) != 0) {
        perror("thread");
        _exit(1);
    }
    for (;;) {
        while (most && sh->hog_pages >= most) {
            for (j = 0; j < n; j++) {
                for (i = 0; i < 1u << 20; i += 4096) {
                    *(volatile unsigned *)(runs[j] + i) += 2u;
                }
            }
        }
        p = mmap(NULL, 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            /* An address space of 32 bits is used up before memory is. */
            pause();
        }
        for (i = 0; i < 1u << 20; i += 4096) {
            *(volatile unsigned *)(p + i) = (unsigned)(i ^ (size_t)p) | 1u;
            sh->hog_pages++;
        }
        if (n < 4096) {
            runs[n++] = p;
        }
    }
}

static void idler(int mib)
{
    size_t n = (size_t)mib << 20, i;
    char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned long sum;
    double t;

    if (p == MAP_FAILED) {
        perror("idle");
        _exit(1);
    }
    for (i = 0; i < n; i += 4096) {
        *(volatile unsigned *)(p + i) = 7;
    }
    for (;;) {
        t = now();
        for (sum = 0, i = 0; i < n; i += 4096) {
            sum += *(volatile unsigned *)(p + i);
        }
        if (sum != 7ul * (n / 4096)) {
            printf("kill: idle: its memory is wrong\n");
            _exit(3);
        }
        t = now() - t;
        if (t > sh->worst_idle) {
            sh->worst_idle = t;
        }
        sh->idle_rounds++;
        usleep((useconds_t)option("k.every=", 1000) * 1000);
    }
}

static void heart(void)
{
    double t;
    pid_t pid;
    int st;

    for (;;) {
        t = now();
        pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
            sh->beats_failed++;
        }
        t = now() - t;
        if (t > sh->worst_beat) {
            sh->worst_beat = t;
        }
        sh->beats++;
        sh->last_beat = now();
        usleep(100000);
    }
}

enum { HOG, READER, IDLE, HEART, ROLES };
static const char *names[ROLES] = { "runaway", "reader", "idle", "heart" };
static pid_t pids[ROLES];
static int ended[ROLES], status[ROLES];

static void start(int role, int arg)
{
    pid_t pid = fork();

    if (pid == 0) {
        adjust("0");
        munlockall();
        if (role == HOG) {
            hog();
        } else if (role == READER) {
            reader(option("k.readers=", 1));
        } else if (role == IDLE) {
            idler(arg);
        } else {
            heart();
        }
        _exit(1);
    }
    pids[role] = pid;
}

static void look(double t0)
{
    int st, i;
    pid_t pid;

    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        for (i = 0; i < ROLES; i++) {
            if (pids[i] == pid) {
                ended[i] = 1;
                status[i] = st;
                printf("kill: %5.1f s: %s ended: %s %d\n", now() - t0, names[i],
                       WIFSIGNALED(st) ? "signal" : "exit",
                       WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            }
        }
    }
    printf("S %5.1f free %ld avail %ld swapfree %ld hog %lu reads %lu beats %lu worst %.2f oom %ld\n",
           now() - t0, field("/proc/meminfo", "MemFree") / 1024,
           field("/proc/meminfo", "MemAvailable") / 1024, field("/proc/meminfo", "SwapFree") / 1024,
           sh->hog_pages / 256, sh->reads, sh->beats, sh->worst_beat, field("/proc/vmstat", "oom_kill"));
    fflush(stdout);
}

int main(void)
{
    int read_it, swap, idle, after, limit, quiet, others = 1, i, ok;
    unsigned long reads, beats, rounds;
    double t0, t1, worst;

    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    read_it = option("k.read=", 0);
    swap = option("k.swap=", 0);
    idle = option("k.idle=", 0);
    after = option("k.after=", 15);
    limit = option("k.limit=", 120);
    quiet = option("k.quiet=", 0);
    if (option("k.lenovo=", 0)) {
        put("/proc/sys/vm/swappiness", "100");
        put("/proc/sys/vm/watermark_scale_factor", "125");
        put("/proc/sys/vm/page-cluster", "0");
    }
    sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mlockall(MCL_CURRENT);
    adjust("-1000");
    if (swap && swapon("/dev/disk1", 0) != 0) {
        perror("swapon");
    }
    if (read_it && mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0) {
        perror("mount");
    }
    printf("kill: memory %ld MiB, swap %ld MiB, reader %d, idle %d MiB\n",
           field("/proc/meminfo", "MemTotal") / 1024, field("/proc/meminfo", "SwapTotal") / 1024,
           read_it, idle);
    start(HEART, 0);
    if (idle) {
        start(IDLE, idle);
    }
    if (read_it) {
        start(READER, 0);
    }
    t0 = now();
    for (i = 0; i < 4; i++) {
        sleep(1);
        look(t0);
    }
    while (quiet && now() - t0 < quiet && !ended[READER] && !ended[IDLE]) {
        sleep(1);
        look(t0);
    }
    if (quiet) {
        ok = !ended[READER] && !ended[IDLE] && !ended[HEART] && !sh->wrong &&
             field("/proc/vmstat", "oom_kill") == 0;
        printf("KILL: quiet for %.0f s: oom_kill %ld; longest answer %.2f s, longest round of the "
               "%d MiB program %.2f s; %lu reads, %.0f a second; wrong pages %lu\n",
               now() - t0, field("/proc/vmstat", "oom_kill"), sh->worst_beat, idle, sh->worst_idle,
               sh->reads, (double)sh->reads / (now() - t0), sh->wrong);
        goto end;
    }
    printf("kill: %5.1f s: the runaway starts\n", now() - t0);
    start(HOG, 0);
    t1 = now();
    while (!ended[HOG] && now() - t1 < limit) {
        usleep(500000);
        look(t0);
    }
    t1 = now() - t1;
    worst = sh->worst_beat;
    reads = sh->reads;
    beats = sh->beats;
    rounds = sh->idle_rounds;
    sh->worst_beat = 0;
    for (i = 0; i < after; i++) {
        sleep(1);
        look(t0);
    }
    others = !ended[HEART] && (!idle || !ended[IDLE]) && (!read_it || !ended[READER]);
    printf("KILL: runaway %s after %.1f s at %lu MiB; others %s; longest answer %.2f s before, %.2f s after; "
           "after it beats +%lu, idle +%lu, reads +%lu; wrong pages %lu, forks failed %lu; oom_kill %ld\n",
           ended[HOG] && WIFSIGNALED(status[HOG]) ? "killed" : "NOT killed", t1, sh->hog_pages / 256,
           others ? "live" : "NOT all live", worst, sh->worst_beat, sh->beats - beats,
           sh->idle_rounds - rounds, sh->reads - reads, sh->wrong, sh->beats_failed,
           field("/proc/vmstat", "oom_kill"));
    ok = ended[HOG] && WIFSIGNALED(status[HOG]) && others && !sh->wrong && sh->beats > beats &&
         (!read_it || sh->reads > reads) && (!idle || sh->idle_rounds > rounds);
end:
    if (read_it && !ended[READER]) {
        t1 = now();
        kill(pids[READER], SIGKILL);
        while (waitpid(pids[READER], &i, WNOHANG) != pids[READER] && now() - t1 < 10) {
            usleep(1000);
        }
        t1 = now() - t1;
        printf("KILL: the reader ended %.3f s after SIGKILL\n", t1);
        ok = ok && t1 < 1;
    }
    printf("KILL %s\n", ok ? "OK" : "FAIL");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
