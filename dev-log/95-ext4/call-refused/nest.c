/* nest.c: the init of a guest whose innermost file system lies in an image on a
 * file system that is itself in an image: /dev/disk1 at /m0 has the file outer,
 * /dev/loop0 over it at /m1 has the file inner, and /dev/loop1 over that is at
 * /m2. Programs of root and of the user 1000 write on all three beside a full
 * file cache and memory that goes to swap, while the kernel finds no memory.
 * The kernel's line says how:
 *
 *   n.low=TYPE    the type of /dev/disk1, ext4 unless given; or tmpfs, for which
 *                 outer is copied to memory from that volume
 *   n.time=N      seconds of the load, 30 unless given
 *   n.refuse      refuse a request for a frame every few milliseconds
 *                 (rach2.framefail)
 *   n.none=N      for the trial kernel of nest.patch: refuse every request for
 *                 a frame for N seconds, once 8 seconds have passed
 *   n.fs=ext2     ext2 in the place of ext4 everywhere, for a kernel without it
 *   n.outer=vfat  the type of the volume in outer, ext4 unless given
 *   n.anon=N      MiB of anonymous memory, 96 unless given, 0 for none
 *   n.gone=N      a real shortage with no hook: for N seconds, once 8 have
 *                 passed, a process that nobody may end takes every frame it can
 *                 get in pipes, until process 1 kills it
 *   n.single      no /m2: its programs work on /m1, over one loop device
 *   n.maps=N      programs more that dirty mappings of files on /m2
 *   n.alone       no program works outside /m1 and /m2 but that one
 *   n.noswap      no swap
 *   n.dump        with nest.patch: log the stack of every thread that sleeps when
 *                 a worker is found to stand
 *   n.still=N     seconds after which a worker that does not move is a fault, 10
 *   n.spare       no process may be ended for want of memory
 *   n.vmstat      all of /proc/vmstat at the end, and what each source of reclaim
 *                 gave (debugfs's reclaim)
 *   n.dirty=N     N per cent of memory for data not yet written, with the
 *                 periodic writing off
 *
 * /dev/disk0 is an ext2 volume with the file big, /dev/disk2 swap. A worker that
 * stands while the kernel refuses everything is no fault; one that stands
 * afterwards has a line that begins with NEST BAD, and the kernel's detector of
 * hung tasks logs where each thread sleeps. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define WORKERS     24
#define FILES       10

/* What the processes share. */
static struct shared {
    volatile uint32_t stop, bad, short_of; /* calls that answered ENOMEM */
    struct {
        char name[24];
        volatile uint32_t steps, longest, pid;
        volatile const char *call;
    } w[WORKERS];
} *all;

static char line[1024];
static int me;
static double call_at;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int option(const char *name, int missing)
{
    char *p = strstr(line, name);

    return p ? atoi(p + strlen(name)) : missing;
}

static void bad(const char *format, ...)
{
    int e = errno;
    char text[256];
    va_list ap;

    va_start(ap, format);
    vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    if (e == ENOMEM) { /* an answer that the program may be given */
        __atomic_fetch_add(&all->short_of, 1, __ATOMIC_SEQ_CST);
        return;
    }
    if (__atomic_fetch_add(&all->bad, 1, __ATOMIC_SEQ_CST) < 40) {
        printf("NEST BAD %s: %s: %s\n", me < WORKERS ? all->w[me].name : "init", text, strerror(e));
    }
}

/* A step of the worker: how long the call `name`, begun by step(NULL), took. */
static void step(const char *name)
{
    double t = now();
    uint32_t ms = (uint32_t)((t - call_at) * 1000);

    if (name && ms > all->w[me].longest) {
        all->w[me].longest = ms;
        all->w[me].call = name;
    }
    call_at = t;
    all->w[me].steps++;
}

static int going(void)
{
    return !all->stop;
}

/* Write files whole, sync some, rename them and read them back. */
static void files(const char *dir)
{
    static uint32_t data[16384], back[16384];
    char a[80], b[80];
    uint32_t k, i;

    for (k = 0; going(); k++) {
        int fd, rc = 0;

        snprintf(a, sizeof(a), "%s/new-%d", dir, me);
        snprintf(b, sizeof(b), "%s/file-%d-%u", dir, me, k % FILES);
        for (i = 0; i < 16384; i++) {
            data[i] = k * 2654435761u + i;
        }
        step(NULL);
        fd = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            bad("open of %s", a);
            continue;
        }
        step("open");
        for (i = 0; i < 6 && rc == 0; i++) {
            if (write(fd, data, sizeof(data)) != sizeof(data)) {
                bad("write of %s", a);
                rc = -1;
            }
            step("write");
        }
        if (k % 3 == 0 && fsync(fd) != 0) {
            bad("fsync of %s", a);
        }
        step("fsync");
        if (rc == 0) {
            ssize_t got = pread(fd, back, sizeof(back), 65536 * (k % 6));

            if (got < 0) {
                bad("read of %s", a);
            } else if (got != sizeof(back)) {
                errno = 0;
                bad("a short read, %d bytes, of %s", (int)got, a);
            } else {
                for (i = 0; i < 16384 && data[i] == back[i]; i++) {
                }
                if (i < 16384) {
                    errno = 0;
                    bad("wrong bytes, %x for %x in round %u at word %u of piece %u of %s", back[i],
                        data[i], k, i, k % 6, a);
                }
            }
        }
        step("read");
        close(fd);
        step("close");
        if (rename(a, b) != 0) {
            bad("rename to %s", b);
        }
        step("rename");
        if (k % 5 == 0 && unlink(b) != 0) {
            bad("unlink of %s", b);
        }
        step("unlink");
    }
}

/* Rewrite one large file, which leaves as many dirty pages as may be. */
static void stream(const char *dir)
{
    static char data[1 << 18];
    char path[80];
    int fd, i;

    snprintf(path, sizeof(path), "%s/stream-%d", dir, me);
    fd = open(path, O_RDWR | O_CREAT, 0644);
    while (going()) {
        for (i = 0; i < 64 && going(); i++) {
            step(NULL);
            if (pwrite(fd, data, sizeof(data), (off_t)i << 18) != sizeof(data)) {
                bad("write of %s", path);
            }
            step("write");
        }
    }
}

/* Dirty a mapping of a file. */
static void maps(const char *dir)
{
    char path[80], *p;
    int fd, i;

    snprintf(path, sizeof(path), "%s/map-%d", dir, me);
    fd = open(path, O_RDWR | O_CREAT, 0644);
    if (ftruncate(fd, 8 << 20) != 0 ||
        (p = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
        bad("mapping of %s", path);
        return;
    }
    while (going()) {
        for (i = 0; i < 2048 && going(); i++) {
            step(NULL);
            p[i * 4096]++;
            step("a store in a mapping");
        }
        step(NULL);
        if (msync(p, 8 << 20, MS_SYNC) != 0) {
            bad("msync of %s", path);
        }
        step("msync");
    }
}

static void syncs(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY);

    while (going()) {
        step(NULL);
        if (syncfs(fd) != 0) {
            bad("syncfs of %s", dir);
        }
        step("syncfs");
        usleep(300000);
    }
}

static void cached(const char *file)
{
    static char data[1 << 18];
    int fd = open(file, O_RDONLY);

    while (going()) {
        step(NULL);
        if (read(fd, data, sizeof(data)) <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
        step("read");
    }
}

/* Go over more memory than is free, so that some is always in swap. */
static void anon(const char *size)
{
    uint32_t n = (uint32_t)atoi(size) * 256, i, k;
    uint32_t *p = mmap(NULL, n * 4096ul, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    for (k = 1; going(); k++) {
        for (i = 0; i < n && going(); i++) {
            step(NULL);
            if (k > 1 && p[i * 1024] != k - 1 + i) {
                errno = 0;
                bad("a page of swap has %u, not %u", p[i * 1024], k - 1 + i);
            }
            p[i * 1024] = k + i;
            step("a store");
        }
    }
}

static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) < 0) {
        printf("NEST no %s: %s\n", path, strerror(errno));
    }
    close(fd);
}

/* Refuse the Nth request for a frame in a call, every few milliseconds. */
static void refuse(const char *none)
{
    char number[16];
    uint32_t k;
    int fd = open("/dev/framefail", O_WRONLY);

    (void)none;
    for (k = 1; going(); k = k * 1103515245u + 12345u) {
        snprintf(number, sizeof(number), "%u", 1 + (k >> 16) % 300);
        if (fd < 0 || write(fd, number, strlen(number)) < 0) {
            bad("write of /dev/framefail");
        }
        all->w[me].steps++;
        usleep(3000);
    }
}

/* Take what frames there are in pipes, which no reclaim takes back, 8 seconds
 * after the start, and ask for more until process 1 kills this one. */
static void pipes(const char *none)
{
    static char block[1 << 16];
    struct rlimit most = { 100000, 100000 };
    int fd[2];

    (void)none;
    setrlimit(RLIMIT_NOFILE, &most);
    put("/proc/self/oom_score_adj", "-1000");
    mlockall(MCL_CURRENT);
    usleep(8000000);
    for (;;) {
        if (pipe2(fd, O_NONBLOCK) != 0) {
            usleep(10000);
            continue;
        }
        fcntl(fd[1], F_SETPIPE_SZ, 1 << 20);
        while (write(fd[1], block, sizeof(block)) > 0) {
            all->w[me].steps++; /* in pieces of 64 KiB */
        }
    }
}

static const struct {
    const char *name;
    void (*run)(const char *);
} kinds[] = { { "files", files },   { "stream", stream }, { "maps", maps },     { "syncs", syncs },
              { "cached", cached }, { "anon", anon },     { "refuse", refuse }, { "pipes", pipes } };

static int workers;

static void start(const char *kind, const char *what, int uid)
{
    int n = workers++;
    unsigned i;
    pid_t pid;

    snprintf(all->w[n].name, sizeof(all->w[n].name), "%s %s %d", kind, what, uid);
    pid = fork();
    if (pid == 0) {
        me = n;
        setsid();
        if (strstr(line, "n.spare")) {
            put("/proc/self/oom_score_adj", "-1000");
        }
        if (uid && (setgid(uid) != 0 || setuid(uid) != 0)) {
            bad("setuid");
        }
        for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
            if (!strcmp(kinds[i].name, kind)) {
                kinds[i].run(what);
            }
        }
        _exit(0);
    }
    all->w[n].pid = (uint32_t)pid;
}

/* The lines of `path` whose first word is in `want`, or all for NULL. */
static void show(const char *path, const char *want)
{
    static char text[16384];
    int fd = open(path, O_RDONLY);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    char *p, *end, word[64], *in;

    close(fd);
    text[n > 0 ? n : 0] = 0;
    for (p = text; *p; p = end) {
        end = p + strcspn(p, "\n");
        end += *end == '\n';
        snprintf(word, sizeof(word), "%.*s ", (int)strcspn(p, " :\t\n"), p);
        in = want ? strstr(want, word) : word;
        if (in && word[0] != ' ') {
            printf("NEST   %.*s\n", (int)strcspn(p, "\n"), p);
        }
    }
}

static const char *memory = "MemFree MemAvailable Dirty Writeback Active(file) Inactive(file) SwapFree ";

/* Watch the workers for `seconds`, with the shortage of n.none in them. */
static void watch(int seconds, uint32_t most)
{
    static uint32_t seen[WORKERS], still[WORKERS];
    int n, s, none = option("n.none=", 0), gone = option("n.gone=", 0), short_of = 0, standing = 0;
    char number[32], path[64];

    for (s = 0; s < seconds; s++) {
        sleep(1);
        if (none && s == 8) {
            snprintf(number, sizeof(number), "%u", 5000000u + (uint32_t)none * 1000u);
            printf("NEST every request is refused for %d s\n", none);
            put("/dev/framefail", number);
        }
        if (gone && s == 8 + gone) { /* the last worker, which has the memory */
            printf("NEST %u MiB in pipes go\n", all->w[workers - 1].steps / 16);
            kill((pid_t)all->w[workers - 1].pid, SIGKILL);
            waitpid((pid_t)all->w[workers - 1].pid, NULL, 0);
            all->w[workers - 1].pid = 0;
        }
        short_of = (none && s >= 8 && s <= 8 + none) || (gone && s >= 8 && s <= 8 + gone);
        if (none && s == 9 + none) {
            printf("NEST memory is back\n");
        }
        for (n = 0; n < workers; n++) {
            if (!all->w[n].pid || all->w[n].steps != seen[n] || short_of) {
                if (still[n] >= most) {
                    printf("NEST %s moves again after %u s\n", all->w[n].name, still[n]);
                }
                seen[n] = all->w[n].steps;
                still[n] = 0;
            } else if (waitpid((pid_t)all->w[n].pid, NULL, WNOHANG) > 0) {
                printf("NEST %s was ended after %d s\n", all->w[n].name, s);
                all->w[n].pid = 0;
            } else if (++still[n] == most) {
                errno = 0;
                bad("%s (pid %u) has not moved for %u s", all->w[n].name, all->w[n].pid, most);
                snprintf(path, sizeof(path), "/proc/%u/wchan", all->w[n].pid);
                show(path, NULL);
                standing = 1;
            }
        }
        if (standing) {
            show("/proc/meminfo", memory);
            if (strstr(line, "n.dump")) {
                put("/dev/framefail", "4999999");
            }
            standing = 0;
        }
    }
}

/* Attach `file` to loop device `n` and mount it as a `type` at `at`. */
static void attach(const char *file, int n, const char *type, const char *at)
{
    char dev[16];
    int fd = open(file, O_RDWR), loop;

    snprintf(dev, sizeof(dev), "/dev/loop%d", n);
    loop = open(dev, O_RDWR);
    if (fd < 0 || loop < 0 || ioctl(loop, LOOP_SET_FD, fd) != 0) {
        bad("LOOP_SET_FD of %s", file);
    }
    close(fd);
    close(loop);
    if (mount(dev, at, type, 0, strcmp(type, "vfat") ? NULL : "umask=0") != 0) {
        bad("mount of %s", file);
    }
    chmod(at, 01777);
}

static void copy(const char *from, const char *to)
{
    static char block[1 << 16], zeros[1 << 16];
    int in = open(from, O_RDONLY), out = open(to, O_RDWR | O_CREAT, 0600);
    off_t at = 0;
    ssize_t n;

    while ((n = read(in, block, sizeof(block))) > 0) {
        if (memcmp(block, zeros, sizeof(block)) && pwrite(out, block, (size_t)n, at) != n) {
            bad("copy of %s", from);
        }
        at += n;
    }
    if (n < 0 || ftruncate(out, at) != 0) {
        bad("copy of %s", from);
    }
    close(in);
    close(out);
}

int main(void)
{
    char low[16] = "ext4", outer[32] = "/m0/outer", from[32] = "/m0/outer", number[16];
    int fd, i, s, seconds, fat, alone, single;
    struct statvfs st;
    const char *p, *fs, *in = "/m2";

    me = WORKERS;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    p = strstr(line, "n.low=");
    sscanf(p ? p + 6 : "ext4", "%15s", low);
    seconds = option("n.time=", 30);
    fat = strstr(line, "n.outer=vfat") != NULL;
    alone = strstr(line, "n.alone") != NULL;
    single = strstr(line, "n.single") != NULL;
    fs = strstr(line, "n.fs=ext2") ? "ext2" : "ext4";
    if (access("/dev/disk0", F_OK) != 0) { /* Linux, with its virtio disks */
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        symlink("vda", "/dev/disk0");
        symlink("vdb", "/dev/disk1");
        symlink("vdc", "/dev/disk2");
    }
    put("/proc/sys/kernel/hung_task_timeout_secs", "8");
    put("/proc/sys/kernel/hung_task_warnings", "40");
    i = option("n.dirty=", 0);
    if (i) {
        snprintf(number, sizeof(number), "%d", i);
        put("/proc/sys/vm/dirty_ratio", number);
        snprintf(number, sizeof(number), "%d", i - 1);
        put("/proc/sys/vm/dirty_background_ratio", number);
        put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    }
    if (mount("/dev/disk0", "/mnt", "ext2", MS_RDONLY, NULL) != 0 ||
        (!strstr(line, "n.noswap") && swapon("/dev/disk2", 0) != 0)) {
        bad("the disks");
    }
    if (mount("/dev/disk1", "/m0", !strcmp(low, "tmpfs") ? fs : low, 0, NULL) != 0) {
        bad("mount of /dev/disk1");
    }
    if (fat) {
        strcpy(outer, "/m0/outer.fat");
        strcpy(from, outer);
    }
    if (!strcmp(low, "tmpfs")) {
        mount("tmpfs", "/tmp", "tmpfs", 0, "size=200m");
        copy(from, "/tmp/outer");
        strcpy(outer, "/tmp/outer");
    }
    attach(outer, 0, fat ? "vfat" : fs, "/m1");
    if (single) {
        in = "/m1";
    } else {
        attach("/m1/inner", 1, fs, in);
    }
    if (all->bad) {
        goto out;
    }
    printf("NEST load on %s: %d s\n", low, seconds);
    start("files", in, 1000);
    start("files", in, 1000);
    start("files", in, 0);
    start("stream", in, 1000);
    start("stream", in, 0);
    start("maps", in, 1000);
    start("syncs", in, 0);
    start("files", "/m1", 1000);
    start("files", "/m1", 0);
    start("stream", "/m1", 1000);
    for (i = option("n.maps=", 0); i > 0; i--) {
        start("maps", in, 1000);
    }
    if (!alone) {
        start("files", strcmp(low, "tmpfs") ? "/m0" : "/tmp", 0);
        start("cached", "/mnt/big", 0);
    }
    if (!alone && option("n.anon=", 96)) {
        snprintf(number, sizeof(number), "%d", option("n.anon=", 96));
        start("anon", number, 1000);
    }
    if (strstr(line, "n.refuse")) {
        start("refuse", "-", 0);
    }
    if (option("n.gone=", 0)) {
        start("pipes", "-", 0);
    }
    mlockall(MCL_CURRENT);
    watch(seconds, (uint32_t)option("n.still=", 10));
    all->stop = 1;
    for (i = 0; i < workers; i++) {
        for (s = 0; s < 300 && all->w[i].pid && waitpid((pid_t)all->w[i].pid, NULL, WNOHANG) == 0; s++) {
            usleep(100000);
        }
        if (s == 300) {
            errno = 0;
            bad("%s did not end in 30 s", all->w[i].name);
            show("/proc/meminfo", memory);
        }
        printf("NEST %s: %u steps, longest %u ms%s%s\n", all->w[i].name, all->w[i].steps,
               all->w[i].longest, all->w[i].call ? " in " : "",
               all->w[i].call ? (const char *)all->w[i].call : "");
    }
    if (strstr(line, "n.vmstat")) {
        mkdir("/tmp/debug", 0755);
        mount("debugfs", "/tmp/debug", "debugfs", 0, NULL);
        show("/tmp/debug/reclaim", NULL);
        umount("/tmp/debug");
    }
    show("/proc/vmstat", strstr(line, "n.vmstat")
                             ? NULL
                             : "pswpout pageoutrun pgscan_kswapd pgscan_direct oom_kill ");
    for (i = single ? 1 : 2; i >= 0; i--) {
        char at[8];

        snprintf(at, sizeof(at), "/m%d", i);
        if (statvfs(at, &st) != 0 || (st.f_flag & ST_RDONLY)) {
            errno = EROFS;
            bad("%s", at);
        }
    }
out:
    put("/dev/framefail", "0");
    if (umount(single ? "/m1" : "/m2") != 0) {
        bad("umount of %s", single ? "/m1" : "/m2");
    }
    for (i = single ? 0 : 1; i >= 0; i--) {
        char dev[16];

        snprintf(dev, sizeof(dev), "/dev/loop%d", i);
        fd = open(dev, O_RDWR);
        if (ioctl(fd, LOOP_CLR_FD, 0) != 0) {
            bad("LOOP_CLR_FD of %s", dev);
        }
        close(fd);
        if (i && umount("/m1") != 0) {
            bad("umount of /m1");
        }
    }
    if (!strcmp(low, "tmpfs")) {
        copy("/tmp/outer", from);
    }
    if (umount("/m0") != 0) {
        bad("umount of /m0");
    }
    printf("NEST end: %u bad, %u calls answered ENOMEM\n", all->bad, all->short_of);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
