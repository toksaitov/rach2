/*
 * land.c: process 1 that asks names below an open directory of /sys or /proc
 * while the directory's path passes to another, or a mount comes over it.
 *
 * net: two taps change names; the directory of the first must go on giving its
 * own index. pid: a process ends and another takes its number; the directory
 * of the first must give nothing. mount: a bind comes over /sys/kernel/debug
 * and goes; the directory below it must never give the bind's file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct ifr {
    char name[16];
    union {
        short flags;
        char newname[16];
        char pad[24];
    } u;
};

static volatile int stop;
static volatile long tries, right, wrong, none, other;
static int dir = -1, dir2 = -1, own;
static char ownpid[64];

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* number, and whether the file goes on giving another process's text. */
static volatile long w_open, w_read;
static int bound(int d, const char *n, int was)
{
    char b[32];
    int f = openat(d, n, O_RDONLY), r, v;

    if (f < 0)
        return -errno;
    r = read(f, b, 31);
    b[r > 0 ? r : 0] = 0;
    v = r > 0 ? atoi(b) : -1000;
    if (v > 0 && v != was) {
        r = pread(f, b, 31, 0);
        b[r > 0 ? r : 0] = 0;
        __sync_fetch_and_add(r > 0 && atoi(b) != was ? &w_open : &w_read, 1);
    }
    close(f);
    return v;
}

static int number(int d, const char *n)
{
    char b[32];
    int f = openat(d, n, O_RDONLY), r;

    if (f < 0)
        return -errno;
    r = read(f, b, 31);
    close(f);
    if (r <= 0)
        return -1000;
    b[r] = 0;
    return atoi(b);
}

static void judge(int v)
{
    __sync_fetch_and_add(&tries, 1);
    __sync_fetch_and_add(v == own ? &right : v > 0 ? &wrong : v == -ENOENT || v == -ESRCH ? &none : &other, 1);
    if (v != own && v <= 0 && v != -ENOENT && v != -ESRCH && other < 4)
        printf("land: answer %d\n", v);
}

static volatile long w_plain, w_dots, w_ino, w_gone;
static void *read_index(void *a)
{
    struct stat st, was;
    int v;

    fstatat(dir, "ifindex", &was, 0);
    while (!stop) {
        judge(v = number(dir, "ifindex"));
        w_plain += v > 0 && v != own;
        judge(v = number(dir, "./power/../ifindex"));
        w_dots += v > 0 && v != own;
        v = fstatat(dir, "ifindex", &st, 0);
        w_gone += v != 0;
        w_ino += !v && st.st_ino != was.st_ino;
        if (faccessat(dir, "uevent", F_OK, 0))
            __sync_fetch_and_add(&other, 1);
    }
    return 0;
}

static int tap(const char *n)
{
    struct ifr r;
    int f = open("/dev/net/tun", O_RDWR);

    memset(&r, 0, sizeof(r));
    strcpy(r.name, n);
    r.u.flags = 2 | 0x1000;
    if (f < 0 || ioctl(f, 0x400454ca, &r))
        printf("land: tap %s: %s\n", n, strerror(errno));
    return f;
}

static int name(int s, const char *from, const char *to)
{
    struct ifr r;

    memset(&r, 0, sizeof(r));
    strcpy(r.name, from);
    strcpy(r.u.newname, to);
    return ioctl(s, 0x8923, &r);
}

static void run(void *(*f)(void *), int n, double secs, void (*turn)(void))
{
    pthread_t t[8];
    double end = now() + secs;
    long turns = 0;
    int i;

    stop = 0;
    tries = right = wrong = none = other = 0;
    for (i = 0; i < n; i++)
        pthread_create(&t[i], 0, f, 0);
    while (now() < end) {
        turn();
        turns++;
    }
    stop = 1;
    for (i = 0; i < n; i++)
        pthread_join(t[i], 0);
    printf("turns %ld, asked %ld: its own %ld, WRONG %ld, none %ld, other %ld\n", turns, tries, right, wrong, none, other);
    syscall(SYS_faccessat, -4242, "", 0);
    fflush(stdout);
}

static int sock;
static double gap;
static int spin(void)
{
    double end = now() + gap / 1e6;
    while (gap && now() < end)
        ;
    return 0;
}

static void turn_net(void)
{
    static int bad;
    if ((name(sock, "ta", "tc") || spin() || name(sock, "tb", "ta") || spin() || name(sock, "tc", "tb") || spin()) && !bad++)
        printf("land: rename: %s\n", strerror(errno));
}

/* pid: the comm of every process here is its generation. */
static volatile int gen = 100000;
static volatile long halves;
static pid_t kid;

static void *read_dead(void *a)
{
    char n[80], b[32], t[64];

    while (!stop) {
        int d = open(ownpid, O_RDONLY), was, v;

        if (d < 0)
            continue;
        was = number(d, "comm");
        if (was < 100000) { /* the parent's name, or one half written */
            if (was > 0)
                __sync_fetch_and_add(&halves, 1);
            close(d);
            continue;
        }
        snprintf(t, sizeof(t), "%s/task", ownpid);
        while (!stop) {
            v = bound(d, "comm", was);
            __sync_fetch_and_add(&tries, 1);
            if (v == was) {
                __sync_fetch_and_add(&right, 1);
                continue;
            }
            if (v > 0) {
                printf("land: was %d, now %d, the turn %d\n", was, v, gen);
                __sync_fetch_and_add(&wrong, 1);
            } else {
                int i;
                for (i = 0; i < 40 && v <= 0; i++)
                    v = bound(d, i & 1 ? "comm" : "./ns/../comm", was);
                __sync_fetch_and_add(v > 0 ? &wrong : &none, 1);
            }
            break;
        }
        close(d);
    }
    return 0;
}

static void turn_pid(void)
{
    char b[32];
    int f, st;

    f = open("/proc/sys/kernel/ns_last_pid", O_WRONLY);
    snprintf(b, sizeof(b), "%d", 5999);
    if (f < 0 || write(f, b, strlen(b)) < 0)
        printf("land: ns_last_pid: %s\n", strerror(errno));
    close(f);
    gen++;
    kid = fork();
    if (!kid) {
        snprintf(b, sizeof(b), "%d", gen);
        prctl(PR_SET_NAME, b);
        usleep(300);
        _exit(0);
    }
    if (kid != 6000 && gen < 100003)
        printf("land: pid %d\n", kid);
    waitpid(kid, &st, 0);
}

static void *read_below(void *a)
{
    struct stat st;
    while (!stop) {
        int v = number(dir, "in");
        __sync_fetch_and_add(&tries, 1);
        __sync_fetch_and_add(v > 0 ? &wrong : v == -ENOENT ? &right : &other, 1);
        if (!fstatat(dir, "in", &st, 0))
            __sync_fetch_and_add(&wrong, 1);
        v = number(dir2, "debug/in");
        __sync_fetch_and_add(v == 77 || v == -ENOENT ? &none : &other, 1);
        if (v != 77 && v != -ENOENT && other < 4)
            printf("land: below %d\n", v);
        if (number(dir2, "debug/../mm/ksm/run") == 12345)
            printf("no\n");
    }
    return 0;
}

static void turn_mount(void)
{
    static int bad;
    if ((mount("/t/d", "/sys/kernel/debug", 0, MS_BIND, 0) || spin() || umount2("/sys/kernel/debug", MNT_DETACH) || spin()) && !bad++)
        printf("land: mount: %s\n", strerror(errno));
}

/* The number after `key` on the kernel's command line, or `none`. */
static double word(const char *key, double none)
{
    static char line[2048];
    int f = open("/proc/cmdline", O_RDONLY), n = read(f, line, sizeof(line) - 1);
    char *p;

    close(f);
    line[n > 0 ? n : 0] = 0;
    p = strstr(line, key);
    return p ? atof(p + strlen(key)) : none;
}

int main(void)
{
    int a, b, f;
    double secs;

    mount("dev", "/dev", "devtmpfs", 0, 0);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sys", "/sys", "sysfs", 0, 0);
    secs = word("secs=", 5);
    gap = word("gap=", 0);
    mount("t", "/t", "tmpfs", 0, 0);
    if (!freopen("/out", "w", stdout))
        return 1;
    mkdir("/t/d", 0755);
    f = open("/t/d/in", O_WRONLY | O_CREAT, 0644);
    write(f, "77", 2);
    close(f);
    a = tap("ta");
    b = tap("tb");
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    dir = open("/sys/class/net/ta", O_RDONLY | O_DIRECTORY);
    own = number(AT_FDCWD, "/sys/class/net/ta/ifindex");
    printf("net: ta is %d, tb is %d; ", own, number(AT_FDCWD, "/sys/class/net/tb/ifindex"));
    run(read_index, 4, secs, turn_net);
    printf("by name %ld, by dots %ld, stat of another %ld, stat of none %ld\n", w_plain, w_dots, w_ino, w_gone);
    close(a);
    close(b);
    printf("net gone: %d; ", number(dir, "ifindex"));
    close(dir);
    dir = open("/sys/kernel/debug", O_RDONLY | O_DIRECTORY);
    dir2 = open("/sys/kernel", O_RDONLY | O_DIRECTORY);
    printf("mount: ");
    run(read_below, 4, secs, turn_mount);
    /* a mount below a name of /proc, so that no walk starts below its root */
    if (mount("/t/d", "/proc/sys/fs", 0, MS_BIND, 0))
        printf("land: bind: %s\n", strerror(errno));
    strcpy(ownpid, "/proc/6000");
    printf("pid: ");
    run(read_dead, 3, secs, turn_pid);
    printf("bound to another by its open %ld, by its read alone %ld, names half written %ld\n", w_open, w_read, halves);
    printf("done\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
