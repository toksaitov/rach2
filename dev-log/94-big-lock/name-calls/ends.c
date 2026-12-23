/* ends: closes on tmpfs, /proc, /sys and /dev by four processes at once,
 * beside processes that read and walk through the links of those descriptors
 * in /proc/PID/fd, and beside removals of the files. Every text read must be
 * the file's, and every inode of the tmpfs must come back. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 3
#define M 3

struct shared {
    volatile int stop;
    volatile int pid[N];
    long opened[N], failed[N], bad[N];
    long read[M], none[M], wrong[M];
} *s;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static unsigned int next(unsigned int *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

static const char *const fixed[] = {"/proc/self/fd", "/proc/self", "/proc/meminfo", "/sys/class", "/sys/devices/system/cpu/online",
                                    "/dev/null", "/dev", "/proc/self/task", "/proc/self/mountinfo", "/b", "/proc/self/fdinfo",
                                    "/proc/uptime", "/proc", "/sys", "/dev/zero", "/proc/self/stat", "/proc/self/maps", "/proc/self/ns"};
#define FIXED (sizeof(fixed) / sizeof(fixed[0]))

/* Hold eight descriptors and exchange one at a time. */
static void opener(int me)
{
    unsigned int x = 77 + me;
    int fd[8], i, k, d;
    char n[64], b[64];
    cpu_set_t c;

    CPU_ZERO(&c);
    CPU_SET(me, &c);
    sched_setaffinity(0, sizeof(c), &c);
    for (i = 0; i < 8; i++) {
        fd[i] = open("/dev/null", O_RDONLY);
    }
    s->pid[me] = getpid();
    while (!s->stop) {
        i = next(&x) % 8;
        close(fd[i]);
        k = next(&x) % (FIXED + 12);
        if (k < (int)FIXED) {
            fd[i] = open(fixed[k], next(&x) % 4 == 0 ? O_PATH : O_RDONLY);
        } else if (k < (int)FIXED + 6) { /* a file, removed while open */
            sprintf(n, "/b/f%d.%d", me, k);
            d = open(n, O_CREAT | O_RDWR, 0644);
            sprintf(b, "%-16s", n + 3);
            s->bad[me] += write(d, b, 16) != 16;
            close(d);
            fd[i] = open(n, next(&x) % 2 ? O_RDONLY : O_RDWR);
            s->bad[me] += unlink(n) != 0;
            memset(b, 0, sizeof(b));
            s->bad[me] += pread(fd[i], b, 16, 0) != 16 || strncmp(b, n + 3, strlen(n + 3));
        } else if (k < (int)FIXED + 9) { /* a directory, removed while open */
            sprintf(n, "/b/d%d.%d", me, k);
            s->bad[me] += mkdir(n, 0755) != 0;
            fd[i] = open(n, O_RDONLY | O_DIRECTORY);
            s->bad[me] += rmdir(n) != 0;
        } else { /* a memfd */
            fd[i] = memfd_create("m", 0);
            s->bad[me] += write(fd[i], "f memfd", 7) != 7;
        }
        s->opened[me]++;
        s->failed[me] += fd[i] < 0;
    }
    for (i = 0; i < 8; i++) {
        close(fd[i]);
    }
}

/* Read the links of the openers' descriptors, open them again, and go on past
 * them, while they are closed. */
static void reader(int me)
{
    unsigned int x = 1077 + me;
    char n[96], b[256], t[256];
    struct stat st;
    long k;
    int fd, p, f;

    while (!s->stop) {
        p = s->pid[next(&x) % N];
        f = 3 + next(&x) % 9;
        sprintf(n, "/proc/%d/fd/%d", p, f);
        k = readlink(n, b, sizeof(b) - 1);
        s->none[me] += k < 0;
        s->read[me]++;
        b[k > 0 ? k : 0] = 0;
        s->wrong[me] += k >= 0 && b[0] != '/' && strncmp(b, "mnt:", 4);
        if (stat(n, &st) == 0) {
            s->read[me]++;
        }
        fd = open(n, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            sprintf(t, "/proc/self/fd/%d", fd);
            k = readlink(t, b, sizeof(b) - 1);
            b[k > 0 ? k : 0] = 0;
            if (!strncmp(b, "/b/f", 4) && fstat(fd, &st) == 0 && st.st_size == 16) {
                k = pread(fd, t, 16, 0);
                s->wrong[me] += k != 16 || t[0] != 'f';
            }
            close(fd);
        }
        sprintf(n, "/proc/%d/fd/%d/..", p, f);
        if (stat(n, &st) == 0) {
            s->wrong[me] += !S_ISDIR(st.st_mode);
        }
        sprintf(n, "/proc/%d/fdinfo/%d", p, f);
        fd = open(n, O_RDONLY);
        if (fd >= 0) {
            k = read(fd, b, 5);
            s->wrong[me] += k > 0 && strncmp(b, "pos:\t", 5);
            close(fd);
        }
    }
}

static long slab(void)
{
    char b[4096], *p;
    int fd = open("/proc/meminfo", O_RDONLY);
    long k = read(fd, b, sizeof(b) - 1);

    close(fd);
    b[k > 0 ? k : 0] = 0;
    p = strstr(b, "MemFree:");
    return p ? atol(p + 8) : 0;
}

static void round_of(double secs)
{
    struct statfs a, z;
    int i, p[N + M];

    memset(s, 0, sizeof(*s));
    statfs("/b", &a);
    for (i = 0; i < N + M; i++) {
        p[i] = fork();
        if (p[i] == 0) {
            if (i < N) {
                opener(i);
            } else {
                while (!s->pid[N - 1]) {
                    usleep(100);
                }
                reader(i - N);
            }
            _exit(0);
        }
    }
    usleep((unsigned int)(secs * 1e6));
    s->stop = 1;
    for (i = 0; i < N + M; i++) {
        waitpid(p[i], NULL, 0);
    }
    statfs("/b", &z);
    printf("ends: failed opens %ld, wrong at the openers %ld, wrong at the readers %ld, inodes kept %ld, blocks kept %ld\n",
           s->failed[0] + s->failed[1] + s->failed[2], s->bad[0] + s->bad[1] + s->bad[2],
           s->wrong[0] + s->wrong[1] + s->wrong[2], (long)a.f_ffree - (long)z.f_ffree, (long)a.f_bfree - (long)z.f_bfree);
    printf("ends: turns: opened %ld, links read %ld, not there %ld, free memory %ld kB\n",
           s->opened[0] + s->opened[1] + s->opened[2], s->read[0] + s->read[1] + s->read[2],
           s->none[0] + s->none[1] + s->none[2], slab());
}

int main(void)
{
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/b", 0755);
    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/sys", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    printf("ends: tmpfs %d\n", mount("tmpfs", "/b", "tmpfs", 0, "size=64m"));
    for (i = 0; i < 4; i++) {
        round_of(2);
    }
    /* A mount namespace of its own whose /proc and tmpfs go with its last descriptor. */
    for (i = 0; i < 300; i++) {
        int p = fork();

        if (p == 0) {
            int a, b;

            unshare(CLONE_NEWNS | (i & 1 ? CLONE_NEWPID : 0));
            mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
            if (fork() == 0) {
                mkdir("/b/p", 0755);
                mount("proc", "/b/p", "proc", 0, NULL);
                mount("tmpfs", "/b", "tmpfs", 0, NULL);
                a = open("/b", O_RDONLY | O_DIRECTORY);
                b = open("/proc/self/mountinfo", O_RDONLY);
                umount2("/b", MNT_DETACH);
                close(a);
                close(b);
                _exit(0);
            }
            wait(NULL);
            _exit(0);
        }
        waitpid(p, NULL, 0);
    }
    printf("ends: the tmpfs's unmount %d\n", umount2("/b", 0) ? errno : 0);
    printf("ends: turns: free memory %ld kB\n", slab());
    printf("ends: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
