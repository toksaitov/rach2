/*
 * filerace.c: the init of a guest that asks the files of /proc, /sys and /dev
 * what lseek, ioctl and statx answer, a line `filerace: answer` for each, and
 * then has threads seek on one open and read one open of /dev/kmsg at once.
 * An answer line is the same on two kernels that agree. The races: each seek of
 * 1 from where the open is counts; each record written is given to one reader of
 * the open; of the readers that wait, a signal ends the one it is sent to; a
 * seek and a poll beside the readers leave the open at a whole record.
 * `rounds=N` on the kernel's line changes the length, `only=NAME` runs one.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

#define THREADS   4
#define MOUNTROOT 0x2000 /* STATX_ATTR_MOUNT_ROOT */
#ifndef FICLONE
#define FICLONE 0x40049409
#endif

static volatile long gate, wrongs, total;
static int rounds = 2000, one_fd;

static void wrong(const char *what, long a, long b)
{
    if (__sync_fetch_and_add(&wrongs, 1) < 8) {
        char line[160];
        int n = snprintf(line, sizeof(line), "filerace: wrong: %s %ld %ld\n", what, a, b);

        write(1, line, n);
    }
}

/* Run `fn` in THREADS threads, each with its number, and wait for all. */
static void crew(void *(*fn)(void *))
{
    pthread_t t[THREADS];
    long i;

    gate = 0;
    for (i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, fn, (void *)i);
    for (i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
}
static void meet(void)
{
    __sync_fetch_and_add(&gate, 1);
    while (gate < THREADS) __asm__ volatile("pause");
}

/* The answers of one file or directory. */
static const char *answer(long rc)
{
    static char s[4][32];
    static int n;
    char *p = s[n++ & 3];

    snprintf(p, sizeof(s[0]), "%ld", rc < 0 ? -(long)errno : rc);
    return p;
}
static long root_of(int fd, const char *path, int flags)
{
    struct statx sx;

    memset(&sx, 0, sizeof(sx));
    if (syscall(SYS_statx, fd, path, flags, STATX_BASIC_STATS, &sx) != 0) return -1;
    return !(sx.stx_attributes_mask & MOUNTROOT) ? 2 : !!(sx.stx_attributes & MOUNTROOT);
}
static void ask(const char *path, int want)
{
    static const struct { int whence; long off; } seeks[] = {
        {SEEK_SET, 0}, {SEEK_SET, 7}, {SEEK_CUR, 3}, {SEEK_CUR, -100}, {SEEK_END, 0},
        {SEEK_END, -1}, {SEEK_DATA, 0}, {SEEK_HOLE, 0}, {99, 0}, {SEEK_SET, -1}, {SEEK_SET, 0}};
    int fd = open(path, O_RDONLY | O_NONBLOCK), v = 0;
    long byfd, bypath, bylink;
    unsigned short ws[4];
    struct termios t;
    unsigned i;

    if (fd < 0) {
        printf("filerace: answer %s open %s\n", path, answer(-1));
        return;
    }
    byfd = root_of(fd, "", AT_EMPTY_PATH);
    bypath = root_of(AT_FDCWD, path, 0);
    bylink = root_of(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW);
    printf("filerace: root %s fd %ld path %ld nofollow %ld\n", path, byfd, bypath, bylink);
    if (byfd != want || bypath != want) wrong(path, byfd, bypath);
    printf("filerace: answer %s seek", path);
    for (i = 0; i < sizeof(seeks) / sizeof(seeks[0]); i++) {
        printf(" %s", answer(lseek(fd, seeks[i].off, seeks[i].whence)));
    }
    printf(" ioctl %s", answer(ioctl(fd, TCGETS, &t)));
    printf(" %s", answer(ioctl(fd, FIONREAD, &v)));
    printf(" %s", answer(ioctl(fd, TIOCGWINSZ, ws)));
    printf(" %s", answer(ioctl(fd, 0x80086601, &v)));
    printf(" %s", answer(ioctl(fd, FICLONE, fd)));
    printf(" %s\n", answer(ioctl(fd, 0x1234, 0)));
    close(fd);
}
static void answers(void)
{
    static const struct { const char *path; int root; } files[] = {
        {"/", 1}, {"/proc", 1}, {"/sys", 1}, {"/dev", 1}, {"/tmp", 0}, {"/proc/self", 0},
        {"/proc/1", 0}, {"/proc/self/status", 0}, {"/proc/self/task", 0}, {"/proc/self/fd", 0},
        {"/proc/sys", 0}, {"/proc/sys/kernel/ostype", 0}, {"/proc/meminfo", 0},
        {"/proc/mounts", 0}, {"/proc/self/mem", 0}, {"/proc/self/ns/pid", 0}, {"/proc/net", 0},
        {"/sys/kernel", 0}, {"/sys/class", 0}, {"/sys/devices/system/cpu/online", 0},
        {"/dev/null", 0}, {"/dev/zero", 0}, {"/dev/kmsg", 0}, {"/dev/pts", 0},
        {"/mnt/sys", 1}, {"/mnt/null", 1}, {"/mnt/ostype", 1}, {"/mnt/sys/kernel", 0},
        {"/mnt/proc", 1}, {"/mnt/proc/sys", 0}, {"/mnt/task", 1}};
    unsigned i;

    mkdir("/mnt/sys", 0755); mkdir("/mnt/proc", 0755); mkdir("/mnt/task", 0755);
    close(open("/mnt/null", O_CREAT | O_WRONLY, 0644));
    close(open("/mnt/ostype", O_CREAT | O_WRONLY, 0644));
    if (mount("/proc/sys", "/mnt/sys", NULL, MS_BIND, NULL) ||
        mount("/dev/null", "/mnt/null", NULL, MS_BIND, NULL) ||
        mount("/proc/1/task", "/mnt/task", NULL, MS_BIND, NULL) ||
        mount("/proc/sys/kernel/ostype", "/mnt/ostype", NULL, MS_BIND, NULL) ||
        mount("proc", "/mnt/proc", "proc", 0, NULL)) {
        printf("filerace: wrong: mount: %s\n", strerror(errno));
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) ask(files[i].path, files[i].root);
}

/* THREADS threads each move one open by 1, and all of it must be there. */
static void *seeker(void *arg)
{
    int i;

    (void)arg;
    meet();
    for (i = 0; i < rounds; i++) lseek(one_fd, 1, SEEK_CUR);
    return NULL;
}
static void r_seek(void)
{
    static const char *const files[] = {"/proc/self/status", "/proc", "/sys", "/sys/kernel",
                                        "/proc/sys/kernel/ostype"};
    unsigned i;
    long at;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        one_fd = open(files[i], O_RDONLY);
        crew(seeker);
        at = lseek(one_fd, 0, SEEK_CUR);
        if (at != (long)THREADS * rounds) wrong(files[i], at, (long)THREADS * rounds);
        total += (long)THREADS * rounds;
        close(one_fd);
    }
}

/* THREADS readers of one open beside a writer: each record to one of them. */
static volatile unsigned char given[1 << 20];
static volatile long taken, written, stop;
static int log_fd;
static void *reader(void *arg)
{
    char rec[600];

    while (!stop) {
        struct pollfd p = {one_fd, POLLIN, 0};
        long n = read(one_fd, rec, sizeof(rec) - 1), id;
        char *at;

        if (n < 0 && errno == EAGAIN) {
            poll(&p, 1, 20);
            continue;
        }
        if (n < 0) {
            wrong("a read's errno, reader", errno, (long)arg);
            continue;
        }
        rec[n] = 0;
        at = strstr(rec, ";race ");
        if (rec[n - 1] != '\n' || !strchr(rec, ';')) wrong("a record's end", n, (long)arg);
        if (at && sscanf(at, ";race %ld", &id) == 1 && id >= 0 && id < (long)sizeof(given)) {
            if (__sync_fetch_and_add(&given[id], 1)) wrong("given again", id, (long)arg);
            __sync_fetch_and_add(&taken, 1);
        }
    }
    return NULL;
}
static void *seek_beside(void *arg)
{
    (void)arg;
    while (!stop) {
        struct pollfd p = {one_fd, POLLIN, 0};

        lseek(one_fd, 0, SEEK_CUR);
        poll(&p, 1, 0);
    }
    return NULL;
}
static void write_records(long n)
{
    char line[64];
    long i;

    for (i = 0; i < n; i++) {
        int len = snprintf(line, sizeof(line), "<14>race %ld", i);

        while (written - taken > 300 && !wrongs) usleep(100);
        __sync_fetch_and_add(&written, 1);
        if (write(log_fd, line, len) != len) wrong("a write's errno", errno, i);
    }
}
static void r_records(int flags)
{
    pthread_t t[THREADS + 1];
    long i, n = rounds, spins = 0;

    memset((void *)given, 0, sizeof(given));
    taken = written = stop = 0;
    one_fd = open("/dev/kmsg", O_RDONLY | flags);
    lseek(one_fd, 0, SEEK_END);
    for (i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, reader, (void *)i);
    pthread_create(&t[THREADS], NULL, seek_beside, NULL);
    write_records(n);
    while (taken < n && spins++ < 20000) usleep(100);
    stop = 1;
    /* The readers that wait end by a record each. */
    for (i = 0; i < THREADS; i++) { write(log_fd, "<14>end", 7); usleep(2000); }
    for (i = 0; i <= THREADS; i++) pthread_join(t[i], NULL);
    if (taken != n) wrong("records given", taken, n);
    for (i = 0; i < n; i++) if (given[i] != 1) { wrong("a record's readers", i, given[i]); break; }
    total += n;
    close(one_fd);
}
static void r_kmsg(void) { r_records(0); }
static void r_nonblock(void) { r_records(O_NONBLOCK); }

/* Two readers wait on one open: a signal ends the one it is sent to. */
static volatile long ended[2], waiting[2];
static void on_signal(int s) { (void)s; }
static void *waiter(void *arg)
{
    char rec[600];
    long n;

    waiting[(long)arg] = gettid();
    n = read(one_fd, rec, sizeof(rec));
    ended[(long)arg] = n < 0 ? -errno : n;
    return NULL;
}
static int asleep(long tid)
{
    char path[64], line[256] = "", *s;
    int fd;

    snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 1;
    read(fd, line, sizeof(line) - 1);
    close(fd);
    s = strrchr(line, ')');
    return s && s[2] == 'S';
}
static void r_signal(void)
{
    struct sigaction sa;
    pthread_t t[2];
    int r, i;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGUSR1, &sa, NULL);
    for (r = 0; r < rounds / 20 + 1; r++) {
        int first = r & 1;

        one_fd = open("/dev/kmsg", O_RDONLY);
        lseek(one_fd, 0, SEEK_END);
        ended[0] = ended[1] = waiting[0] = waiting[1] = 0;
        for (i = 0; i < 2; i++) {
            pthread_create(&t[i], NULL, waiter, (void *)(long)i);
            while (!waiting[i] || !asleep(waiting[i])) usleep(50);
        }
        pthread_kill(t[first], SIGUSR1);
        pthread_join(t[first], NULL);
        if (ended[first] != -EINTR) wrong("the signalled reader", ended[first], first);
        if (ended[!first] != 0) wrong("the other reader", ended[!first], first);
        write(log_fd, "<14>one", 7);
        pthread_join(t[!first], NULL);
        if (ended[!first] <= 0) wrong("the other reader's record", ended[!first], first);
        close(one_fd);
        total++;
    }
}

/* Opens and closes at once, then a reader that waits beside 0 to 15 opens more:
 * a record wakes it whatever their number, which a count that lost some opens
 * does not say, being 0 at one of them. */
static void *opener(void *arg)
{
    int i;

    (void)arg;
    meet();
    for (i = 0; i < rounds / 100 + 1; i++) close(open("/dev/kmsg", O_RDONLY));
    return NULL;
}
static void r_opens(void)
{
    int more[16], r, k;
    pthread_t t;

    for (r = 0; r < 10; r++) {
        crew(opener);
        total += (long)THREADS * (rounds / 100 + 1);
        for (k = 0; k < 16; k++) {
            one_fd = more[k] = open("/dev/kmsg", O_RDONLY);
            lseek(one_fd, 0, SEEK_END);
            ended[0] = waiting[0] = 0;
            pthread_create(&t, NULL, waiter, (void *)0);
            while (!waiting[0] || !asleep(waiting[0])) usleep(50);
            write(log_fd, "<14>one", 7);
            pthread_join(t, NULL);
            if (ended[0] <= 0) wrong("the reader after the opens", ended[0], k);
        }
        for (k = 0; k < 16; k++) close(more[k]);
    }
}

/* A reader beside seeks to the log's start and end: the number before each
 * record is the one the record has, which a first reading of them all gives. */
static long first_seq, first_id;
static int parse(char *rec, long n, long *seq, long *id)
{
    char *at;

    rec[n] = 0;
    at = strstr(rec, ";place ");
    return at && sscanf(rec, "%*d,%ld,", seq) == 1 && sscanf(at, ";place %ld", id) == 1;
}
static void *seek_ends(void *arg)
{
    (void)arg;
    while (!stop) {
        lseek(one_fd, 0, SEEK_SET);
        lseek(one_fd, 0, SEEK_END);
    }
    return NULL;
}
static void *read_ends(void *arg)
{
    char rec[600];
    long n, i, seq, id;

    (void)arg;
    for (i = 0; i < 20L * rounds || taken == 0; i++) {
        n = read(one_fd, rec, sizeof(rec) - 1);
        if (n > 0 && parse(rec, n, &seq, &id)) {
            if (seq - first_seq != id - first_id) wrong("a record's number", seq - first_seq, id - first_id);
            __sync_fetch_and_add(&taken, 1);
        }
    }
    stop = 1;
    return NULL;
}
static void r_place(void)
{
    char rec[600], line[64];
    pthread_t t[2];
    long n, i;

    one_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    lseek(one_fd, 0, SEEK_END);
    for (i = 0; i < 8000; i++) { /* more than the log holds */
        n = snprintf(line, sizeof(line), "<14>place %ld", i);
        write(log_fd, line, n);
    }
    lseek(one_fd, 0, SEEK_SET);
    for (first_id = -1; first_id < 0;) {
        n = read(one_fd, rec, sizeof(rec) - 1);
        if (n < 0 && errno == EAGAIN) break;
        if (n > 0 && !parse(rec, n, &first_seq, &first_id)) first_id = -1;
    }
    taken = stop = 0;
    pthread_create(&t[0], NULL, seek_ends, NULL);
    pthread_create(&t[1], NULL, read_ends, NULL);
    pthread_join(t[0], NULL);
    pthread_join(t[1], NULL);
    total = taken;
    if (first_id < 0 || taken == 0) wrong("records read", taken, first_id);
    close(one_fd);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"seek", r_seek}, {"kmsg", r_kmsg}, {"nonblock", r_nonblock}, {"signal", r_signal},
        {"opens", r_opens}, {"place", r_place}};
    char line[512] = "", only[32] = "", *p;
    long sum;
    unsigned i;
    int fd;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (access("/dev/kmsg", F_OK)) mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/mnt", "tmpfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0) { read(fd, line, sizeof(line) - 1); close(fd); }
    if ((p = strstr(line, "rounds="))) rounds = atoi(p + 7);
    if ((p = strstr(line, "only="))) sscanf(p + 5, "%31s", only);
    log_fd = open("/dev/kmsg", O_WRONLY);
    if (log_fd < 0) wrong("the log's open", errno, 0);
    if (!only[0]) answers();
    sum = wrongs;
    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (only[0] && strcmp(only, all[i].name)) continue;
        printf("begun %s\n", all[i].name);
        wrongs = total = 0;
        all[i].run();
        printf("filerace: %s: %ld steps, %ld wrong\n", all[i].name, total, wrongs);
        sum += wrongs;
    }
    printf("filerace: %ld wrong in all\n", sum);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
