/* turns.c: the longest creat, unlink, sync and fsync on an ext2 volume, made at
 * once by a process or two for each, beside a program that changes the sizes and
 * the modes of files there without a pause, as init. A creat is measured with
 * the write of 100 bytes and the close that follow it, and a call still under
 * way at the end counts with the time it has taken. On the command line
 * "seconds=N" says how long, 25 by default, "alone" leaves the size changer out,
 * and "changers=N" runs N of them on the same files and nothing else, for their
 * rate. */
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FILES 200 /* whose sizes change */
#define NEW   400 /* names that come and go, of two makers */

enum { CREAT, UNLINK, SYNC, FSYNC, CALLS };
static const char *const names[CALLS] = {"creat", "unlink", "sync", "fsync"};

struct shared {
    unsigned long cuts, errors;
    unsigned long begun[CALLS][2]; /* when each maker's call under way began, in us, or 0 */
    unsigned long most[CALLS], sum[CALLS], n[CALLS], slow[CALLS];
    int stop;
};
static struct shared *s;
static int who; /* which maker this is */

#define GET(x)    __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define SET(x, v) __atomic_store_n(&(x), v, __ATOMIC_SEQ_CST)
#define ADD(x, v) __atomic_add_fetch(&(x), v, __ATOMIC_SEQ_CST)

static unsigned long us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000ul + t.tv_nsec / 1000;
}

/* Count an error, and say what the first few were. */
static void failed(const char *what, const char *path)
{
    if (ADD(s->errors, 1) <= 5)
        printf("turns: %s %s: %s\n", what, path, strerror(errno));
}

/* Change the size and the mode of one file after another until told to stop. */
static void sizer(void)
{
    char p[64];
    unsigned i;

    for (i = 0; !GET(s->stop); i++) {
        snprintf(p, sizeof(p), "/mnt/d/k%u", i % FILES);
        if (truncate(p, i % 9000u * 977u % 9000u) != 0)
            failed("truncate", p);
        if (chmod(p, 0600 + (i & 7)) != 0)
            failed("chmod", p);
        ADD(s->cuts, 1);
    }
}

static void begin(int call)
{
    SET(s->begun[call][who], us());
}

/* Count the end of the call that began last. */
static void end(int call)
{
    unsigned long t = us() - s->begun[call][who];

    SET(s->begun[call][who], 0);
    ADD(s->n[call], 1);
    ADD(s->sum[call], t);
    ADD(s->slow[call], t > 100000);
    if (t > s->most[call])
        s->most[call] = t;
}

/* Make files of 100 bytes, every other name from `w` on, sync them, so that
 * their removals wait for the disk, and remove them again. */
static void maker(int w)
{
    char p[64], b[100] = "";
    int i, fd;

    for (;;) {
        for (i = w; i < NEW; i += 2) {
            snprintf(p, sizeof(p), "/mnt/d/new%d", i);
            begin(CREAT);
            fd = creat(p, 0644);
            if (fd < 0 || write(fd, b, sizeof(b)) != sizeof(b))
                failed("creat", p);
            close(fd);
            end(CREAT);
        }
        sync();
        for (i = w; i < NEW; i += 2) {
            snprintf(p, sizeof(p), "/mnt/d/new%d", i);
            begin(UNLINK);
            if (unlink(p) != 0)
                failed("unlink", p);
            end(UNLINK);
        }
    }
}

/* Sync the volume, or with `call` FSYNC a file of its own, every 1 ms. */
static void syncer(int call)
{
    int fd = open(call == SYNC ? "/mnt/a" : "/mnt/b", O_RDWR | O_CREAT, 0644);

    for (;;) {
        if (pwrite(fd, "x", 1, 0) != 1)
            failed("write", names[call]);
        begin(call);
        if (call == SYNC)
            sync();
        else if (fsync(fd) != 0)
            failed("fsync", names[call]);
        end(call);
        usleep(1000);
    }
}

/* The number after `word` in the kernel's command line `line`, or `none`. */
static int number(const char *line, const char *word, int none)
{
    const char *at = strstr(line, word);

    return at ? atoi(at + strlen(word)) : none;
}

/* Print each call's count and times after `seconds`. */
static void report(int seconds, int calls)
{
    unsigned long now = us();
    int i;

    for (i = 0; i < CALLS && calls; i++) {
        unsigned long most = s->most[i], under = GET(s->begun[i][0]), other = GET(s->begun[i][1]);

        if (!under || (other && other < under))
            under = other;
        under = under && under < now ? now - under : 0;
        printf("turns: %-6s longest %8lu us, mean %6lu us of %6lu calls, %3lu over 0.1 s, "
               "under way %8lu us\n",
               names[i], most > under ? most : under, s->n[i] ? s->sum[i] / s->n[i] : 0, s->n[i],
               s->slow[i], under);
    }
    printf("turns: %lu size changes a second, %lu errors\n", GET(s->cuts) / seconds,
           GET(s->errors));
}

int main(void)
{
    char line[512] = "", p[64], b[5000] = "";
    int i, fd, n = 0, seconds, changers, alone;
    pid_t pid[16];

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < 100 && mount("/dev/disk0", "/mnt", "ext2", 0, 0) != 0; i++)
        usleep(50000);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    seconds = number(line, "seconds=", 25);
    changers = number(line, "changers=", 0);
    alone = strstr(line, "alone") != 0;
    s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/mnt/d", 0755);
    for (i = 0; i < FILES; i++) {
        snprintf(p, sizeof(p), "/mnt/d/k%d", i);
        fd = open(p, O_WRONLY | O_CREAT, 0644);
        if (fd < 0 || write(fd, b, sizeof(b)) != sizeof(b))
            failed("make", p);
        close(fd);
    }
    sync();
    for (i = 0; i < (changers ? changers : 5) && n < 16; i++) {
        if (!changers && i == 0 && alone)
            continue;
        fflush(stdout);
        if ((pid[n++] = fork()) != 0)
            continue;
        if (changers || i == 0)
            sizer();
        else if (i <= 2)
            maker(who = i - 1);
        else
            syncer(i == 3 ? SYNC : FSYNC);
        _exit(0);
    }
    sleep(seconds);
    report(seconds, !changers);
    fflush(stdout);
    SET(s->stop, 1);
    for (i = 0; i < n && !changers; i++)
        kill(pid[i], SIGKILL);
    while (wait(NULL) > 0)
        ;
    umount("/mnt");
    printf("cut\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
