/*
 * ssinit.c: process 1 of the guest of run.sh, which times small starts by
 * vfork and execve beside a large file's write-back, in the LENOVO's layout.
 *
 * The disk's first partition is the data partition, mounted at /data. It holds the root
 * image root.ext2, attached to a loop device and mounted at /root, and the
 * programs, which the root names by a symbolic link, as the store's are named.
 * The disk's second partition is swap. The kernel's line sets the load:
 *
 *   ss.form=core|write|fsync|none   a process of ss.mib= MiB dumps core in
 *                       /data/home, or a file of that size is written there
 *                       without an fsync or with one
 *   ss.where=data|root  the directory of the large file: /data/home or /root
 *   ss.every=S          seconds from one round to the next
 *   ss.secs=S           the length of the run
 *   ss.hold=MIB         anonymous memory held and touched again and again
 *   ss.cold=N           each Nth start is of one of COLD copies of the program,
 *                       each in a directory of its own, that nothing has read
 *                       since the copy before the last COLD; 0 for never
 *   ss.near=1           the large file goes in /data/home/near, among 2,000
 *                       programs, one of which is removed for it; each cold
 *                       start is of a program not yet started whose inode was
 *                       beside the removed one's, whose name so lies in the
 *                       same part of the directory, or while there is none,
 *                       of a copy as above
 *   ss.near=2           the same with the large file in /data/home, so that it
 *                       shares no directory with the programs
 *   ss.sync=S           a sync(2) S seconds after each large file; 0 for none
 *   ss.journal=MS       a 4 KiB append and fsync on the root each MS ms
 *
 * Each start over ss.slow= ms prints `ss: SLOW` as soon as it is that late,
 * with the child's wchan, and `ss: start` with its time once it ends. The
 * end prints the starts, the longest, and those over 100, 500 and 1000 ms,
 * the cold ones apart. The time is the vfork's, which ends as execve commits.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_FD 0x4C00
#define COLD        2000 /* run.sh makes as many */

static char cmdline[4096];
static char program[64] = "/root/run/helper";

/* The start under way, which the watcher reads: when it began, 0 for none,
 * and the child's pid, which the child writes. */
static volatile double begun;
static volatile int child;
static long slow_ms;

#define NEAR      "/data/home/near"
#define NEAR_MOST 4096
#define PER_BLOCK 16 /* inodes of 256 bytes in a block of the table */

/* The programs of NEAR by number, 0 for one removed or started, and the
 * inode the large file took, 0 for none yet: shared by the processes. */
static struct near {
    volatile long taken;
    volatile unsigned long ino[NEAR_MOST];
} *near;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(double s)
{
    struct timespec t;

    t.tv_sec = (time_t)s;
    t.tv_nsec = (long)((s - (double)t.tv_sec) * 1e9);
    nanosleep(&t, NULL);
}

/** Say what failed, and power off. */
static void require(int ok, const char *what)
{
    if (!ok) {
        printf("ss: fail: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

static long opt(const char *key, long dflt)
{
    const char *at = strstr(cmdline, key);

    return at ? strtol(at + strlen(key), NULL, 10) : dflt;
}

static int is(const char *word)
{
    return strstr(cmdline, word) != NULL;
}

static ssize_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, cap - 1);

    if (fd >= 0) {
        close(fd);
    }
    buf[n > 0 ? n : 0] = 0;
    return n;
}

static long meminfo(const char *key)
{
    char buf[16384], *at;

    slurp("/proc/meminfo", buf, sizeof(buf));
    at = strstr(buf, key);
    return at ? strtol(at + strlen(key), NULL, 10) / 1024 : -1;
}

/** Print the buffer cache's rows of /proc/disk, the disk's flushes and the
 * memory left, on one line that begins with `tag`. */
static void cache_line(const char *tag)
{
    char buf[16384], *line, *save;

    slurp("/proc/disk", buf, sizeof(buf));
    printf("ss: %s %.3f free %ld avail %ld", tag, now(), meminfo("MemFree:"),
           meminfo("MemAvailable:"));
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "cache-", 6) == 0) {
            printf("; %s", line + 6);
        } else if (strncmp(line, "disk-flushes ", 13) == 0) {
            printf("; %s", line);
        }
    }
    printf("\n");
}

/** Print a late start while it is late, once for each. */
static void *watch(void *arg)
{
    double seen = 0;

    (void)arg;
    for (;;) {
        double b = begun;

        if (b != 0 && b != seen && (now() - b) * 1000 > slow_ms) {
            char path[64], w[128], st[512];

            seen = b;
            snprintf(path, sizeof(path), "/proc/%d/wchan", child);
            slurp(path, w, sizeof(w));
            snprintf(path, sizeof(path), "/proc/%d/stat", child);
            slurp(path, st, sizeof(st));
            printf("ss: SLOW %.3f pid %d wchan %s; %s", now(), child, w, st);
            printf("\n");
        }
        nap(0.02);
    }
    return NULL;
}

/** Write a file of `mib` MiB at `path`, with an fsync when `sync_it`. */
static void big_write(const char *path, long mib, int sync_it)
{
    static char blk[1 << 20];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    long i;

    require(fd >= 0, path);
    for (i = 0; i < mib; i++) {
        memset(blk, (int)i + 1, sizeof(blk));
        require(write(fd, blk, sizeof(blk)) == sizeof(blk), "large write");
    }
    require(!sync_it || fsync(fd) == 0, "fsync");
    close(fd);
}

/** Read the inode numbers of NEAR's programs from the directory alone, so
 * that no inode of them is read before its start. */
static void near_read(void)
{
    DIR *d = opendir(NEAR);
    struct dirent *e;

    near = mmap(0, sizeof(*near), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(d != NULL && near != MAP_FAILED, NEAR);
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9') {
            near->ino[atol(e->d_name) % NEAR_MOST] = e->d_ino;
        }
    }
    closedir(d);
}

/** Remove the program of NEAR that round `n` gives the large file the inode
 * of: the lowest inode of a block of the table, so that the file, which
 * takes the lowest free one, gets it. */
static void near_hole(long n)
{
    char path[64];
    long i, best = -1;

    near->taken = 0;
    for (i = 0; i < NEAR_MOST; i++) {
        unsigned long ino = near->ino[i];

        if (ino != 0 && (ino - 1) % PER_BLOCK == 0 && ino / PER_BLOCK % 8 == (unsigned long)n % 8 &&
            (best < 0 || ino < near->ino[best])) {
            best = i;
        }
    }
    require(best >= 0, "a hole");
    snprintf(path, sizeof(path), NEAR "/%ld", best);
    require(unlink(path) == 0, path);
    near->taken = (long)near->ino[best];
    near->ino[best] = 0;
}

/** Name in `program` a program not yet started beside the large file's
 * inode: 1, or 0 when there is none. */
static int near_pick(void)
{
    long i;

    for (i = 0; near && near->taken != 0 && i < NEAR_MOST; i++) {
        if (near->ino[i] != 0 &&
            (near->ino[i] - 1) / PER_BLOCK == ((unsigned long)near->taken - 1) / PER_BLOCK) {
            near->ino[i] = 0;
            snprintf(program, sizeof(program), NEAR "/%ld", i);
            return 1;
        }
    }
    return 0;
}

/** The large file's process: a round each `every` seconds, for ever. */
static void large(const char *dir, long mib, long every, long sync_after)
{
    char path[128];
    struct stat made;
    long n;
    int st;

    snprintf(path, sizeof(path), "%s/large", dir);
    require(chdir(dir) == 0, "chdir");
    for (n = 1;; n++) {
        double t0 = now();
        pid_t pid;

        unlink("core");
        unlink(path);
        if (near) {
            near_hole(n);
        }
        printf("ss: round %ld begins %.3f\n", n, t0);
        cache_line("before");
        if (is("ss.form=core")) {
            if ((pid = fork()) == 0) {
                struct rlimit r = {RLIM_INFINITY, RLIM_INFINITY};
                char *p = mmap(0, (size_t)mib << 20, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                long i;

                setrlimit(RLIMIT_CORE, &r);
                require(p != MAP_FAILED, "the core's memory");
                for (i = 0; i < mib << 20; i += 4096) {
                    *(long *)(p + i) = i + n;
                }
                abort();
            }
            waitpid(pid, &st, 0);
            require(WIFSIGNALED(st) && WCOREDUMP(st), "core dump");
        } else {
            big_write(path, mib, is("ss.form=fsync"));
        }
        require(stat(is("ss.form=core") ? "core" : path, &made) == 0, "the large file");
        printf("ss: round %ld written %.3f in %.3f s, inode %lu, the hole's %ld\n", n, now(),
               now() - t0, (unsigned long)made.st_ino, near ? near->taken : 0);
        cache_line("after");
        if (sync_after > 0) {
            nap(sync_after);
            t0 = now();
            sync();
            printf("ss: round %ld synced %.3f in %.3f s\n", n, now(), now() - t0);
        }
        while (now() - t0 < every) {
            nap(0.2);
        }
    }
}

/** Hold `mib` MiB and touch all of it again and again. */
static void hold(long mib)
{
    long i, n = mib << 20;
    char *p = mmap(0, (size_t)n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    require(p != MAP_FAILED, "the held memory");
    for (;;) {
        for (i = 0; i < n; i += 4096) {
            *(long *)(p + i) += 1;
            if (i % (64 << 20) == 0) {
                nap(0.02);
            }
        }
    }
}

/** Append 4 KiB to a file on the root and fsync it, each `ms`. */
static void journal(long ms)
{
    char buf[4096];
    int fd = open("/root/var/journal", O_WRONLY | O_CREAT | O_APPEND, 0600);
    double longest = 0;

    require(fd >= 0, "journal");
    memset(buf, 'j', sizeof(buf));
    for (;;) {
        double t0 = now();

        require(write(fd, buf, sizeof(buf)) == sizeof(buf) && fsync(fd) == 0, "journal write");
        if (now() - t0 > longest) {
            longest = now() - t0;
            printf("ss: journal's longest write and fsync %.3f s at %.3f\n", longest, now());
        }
        nap(ms / 1000.0);
    }
}

/** Write `value` to the file `path`. */
static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);

    require(fd >= 0 && write(fd, value, strlen(value)) > 0, path);
    close(fd);
}

/** One start: the seconds of its vfork. */
static double start(void)
{
    char *const argv[] = {program, NULL};
    double t0 = now(), t;
    pid_t pid;
    int st;

    child = 0;
    begun = t0;
    pid = vfork();
    if (pid == 0) {
        child = getpid();
        execv(program, argv);
        _exit(127);
    }
    t = now() - t0;
    begun = 0;
    require(pid > 0 && waitpid(pid, &st, 0) == pid && st == 0, "the helper");
    return t;
}

/** Count `t` in the row `r`: starts, over 100, 500 and 1000 ms. */
static void tally(long *r, double *longest, double t)
{
    r[0]++;
    r[1] += t > 0.1;
    r[2] += t > 0.5;
    r[3] += t > 1.0;
    if (t > *longest) {
        *longest = t;
    }
}

int main(void)
{
    long secs, cold, n, hot_row[4] = {0}, cold_row[4] = {0};
    double hot_max = 0, cold_max = 0, end;
    pthread_t th;
    int fd, lo;

    setvbuf(stdout, NULL, _IOLBF, 0);
    slurp("/proc/cmdline", cmdline, sizeof(cmdline));
    slow_ms = opt("ss.slow=", 300);
    require(mount("/dev/disk0p1", "/data", "ext2", 0, NULL) == 0, "mount /data");
    fd = open("/data/root.ext2", O_RDWR | O_CLOEXEC);
    lo = open("/dev/loop0", O_RDWR | O_CLOEXEC);
    require(fd >= 0 && lo >= 0 && ioctl(lo, LOOP_SET_FD, fd) == 0, "loop");
    require(mount("/dev/loop0", "/root", "ext2", 0, NULL) == 0, "mount /root");
    require(swapon("/dev/disk0p2", 0) == 0, "swapon");
    /* The installed system's settings, nix/memory/default.nix. */
    put("/proc/sys/vm/swappiness", "100\n");
    put("/proc/sys/vm/page-cluster", "0\n");
    put("/proc/sys/vm/watermark_scale_factor", "125\n");
    if (opt("ss.hold=", 0) > 0 && fork() == 0) {
        hold(opt("ss.hold=", 0));
    }
    if (opt("ss.journal=", 1000) > 0 && fork() == 0) {
        journal(opt("ss.journal=", 1000));
    }
    require(pthread_create(&th, NULL, watch, NULL) == 0, "thread");
    nap(opt("ss.settle=", 10));
    if (opt("ss.near=", 0)) {
        near_read();
    }
    if (!is("ss.form=none") && fork() == 0) {
        large(opt("ss.near=", 0) == 1 ? NEAR
              : near                  ? "/data/home"
              : is("ss.where=root") ? "/root/home" : "/data/home", opt("ss.mib=", 400),
              opt("ss.every=", 40), opt("ss.sync=", 0));
    }
    secs = opt("ss.secs=", 60);
    cold = opt("ss.cold=", 0);
    end = now() + secs;
    for (n = 1; now() < end; n++) {
        int is_cold = cold > 0 && n % cold == 0;
        double t0, t;

        if (is_cold && !near_pick()) {
            snprintf(program, sizeof(program), "/root/run/c/%ld/helper", n / cold % COLD);
        } else if (!is_cold) {
            strcpy(program, "/root/run/helper");
        }
        t0 = now();
        t = start();
        if (is_cold) {
            tally(cold_row, &cold_max, t);
        } else {
            tally(hot_row, &hot_max, t);
        }
        if (t * 1000 > slow_ms) {
            printf("ss: start %ld %s at %.3f took %.3f s, %s\n", n, is_cold ? "cold" : "warm", t0,
                   t, program);
        }
        nap(0.25);
    }
    printf("ss: warm: %ld starts, longest %.3f s, over 100 ms %ld, 500 ms %ld, 1 s %ld\n",
           hot_row[0], hot_max, hot_row[1], hot_row[2], hot_row[3]);
    printf("ss: cold: %ld starts, longest %.3f s, over 100 ms %ld, 500 ms %ld, 1 s %ld\n",
           cold_row[0], cold_max, cold_row[1], cold_row[2], cold_row[3]);
    printf("ss: end: free %ld avail %ld swapfree %ld\n", meminfo("MemFree:"),
           meminfo("MemAvailable:"), meminfo("SwapFree:"));
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
