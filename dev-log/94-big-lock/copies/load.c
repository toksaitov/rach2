/*
 * load: copies, advice, counts of cached pages, splices, ranges of closes and
 * stats beside writes, truncations, renames and removals, on a few files of an
 * ext2, a tmpfs, an overlay and the KRFFS root for SECONDS. A byte of a file is
 * 0 or what its place in its page says, and every read checks that. The
 * processes share descriptions, and two and two a table. Run as init with an
 * empty ext2 as second disk; says what all did, unmounts, powers off.
 */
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
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MEN     12
#define SECONDS 10
#define KINDS   16
#define MOST    60000

#ifdef __i386__
#define NR_STAT          106
#define ADVISE(fd, o, a) syscall(272, fd, (long)(o), 0, 20000, 0, a)
#define AHEAD(fd, o)     syscall(SYS_readahead, fd, (long)(o), 0, 20000)
#else
#define NR_STAT          4
#define ADVISE(fd, o, a) syscall(221, fd, (long)(o), 20000l, a)
#define AHEAD(fd, o)     syscall(SYS_readahead, fd, (long)(o), 20000l)
#endif

static unsigned (*did)[KINDS], (*ok)[KINDS], *wrong;
static unsigned char good[MOST + 4096], back[MOST + 4096];
static int common[4];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Whether the `n` bytes read from `at` on are ones a file may have there. */
static int check(const char *how, const char *name, long at, long n)
{
    long i;

    for (i = 0; i < n; i++) {
        if (back[i] != 0 && back[i] != good[(at + i) % 4096]) {
            if ((*wrong)++ < 20) {
                printf("load: %s of %s: byte %ld is %d\n", how, name, at + i, back[i]);
            }
            return -1;
        }
    }
    return 0;
}

static void man(int me, double end)
{
    unsigned r = me * 7919 + 17;
    char a[64], b[64], st[256];
    int p[2];

    pipe2(p, O_NONBLOCK);
    while (now() < end) {
        unsigned long long span[2] = {0, 0}, cs[5];
        long long x, y;
        long rc = -1, n, at;
        struct iovec v;
        int k, fd, to, low;

        r = r * 1103515245u + 12345u;
        k = (r >> 16) % KINDS;
        snprintf(a, sizeof(a), "/%c/d/f%d", "etok"[(r >> 9) % 4], (r >> 12) % 3);
        snprintf(b, sizeof(b), "/%c/d/f%d", "etok"[(r >> 14) % 4], (r >> 21) % 3);
        at = r % MOST;
        n = (r >> 7) % 20000 + 1;
        fd = open(a, O_RDWR);
        switch (k) {
        case 0:
        case 1:
            to = open(b, O_CREAT | O_RDWR, 0644);
            x = at % 20000;
            y = x % 4096 + 4096 * (r % 9);
            rc = syscall(SYS_copy_file_range, fd, &x, to, &y, n, 0);
            close(to);
            break;
        case 2:
            to = open(a, O_CREAT | O_RDWR, 0644);
            rc = pwrite(to, good + at % 4096, n, at % 30000 / 4096 * 4096 + at % 4096);
            close(to);
            break;
        case 3:
            rc = n = pread(fd, back, n, at);
            check("pread", a, at, n);
            break;
        case 4:
            x = lseek(common[r % 4], 0, SEEK_CUR);
            rc = read(common[r % 4], back, n);
            if (rc <= 0) {
                rc = lseek(common[r % 4], 0, SEEK_SET);
            }
            break;
        case 5:
            rc = ADVISE(r & 64 ? fd : common[r % 4], at, r % 6);
            break;
        case 6:
            rc = AHEAD(r & 64 ? fd : common[r % 4], at);
            break;
        case 7:
            rc = syscall(451, r & 64 ? fd : common[r % 4], span, cs, 0);
            if (rc == 0 && cs[0] > (2 * MOST) / 4096) {
                printf("load: cachestat of %s: %llu pages\n", a, cs[0]);
                (*wrong)++;
            }
            break;
        case 8:
            v.iov_base = good;
            v.iov_len = n;
            n = syscall(SYS_vmsplice, p[1], &v, 1l, 0);
            v.iov_base = back;
            v.iov_len = sizeof(back);
            rc = syscall(SYS_vmsplice, p[0], &v, 1l, 0);
            if (rc != n || check("vmsplice", "a pipe", 0, rc) != 0) {
                printf("load: vmsplice gave %ld and %ld\n", n, rc);
                (*wrong)++;
            }
            break;
        case 9:
            v.iov_base = good;
            v.iov_len = n;
            n = syscall(SYS_vmsplice, p[1], &v, 1l, 0);
            y = 4096 * (r % 5);
            rc = fd < 0 ? -1 : syscall(SYS_splice, p[0], NULL, fd, &y, n, 0);
            while (read(p[0], back, sizeof(back)) > 0) {
            }
            break;
        case 10:
            low = 100 + 20 * (me / 2);
            dup2(common[r % 4], low + r % 20);
            dup2(p[0], low + (r >> 5) % 20);
            rc = syscall(SYS_close_range, low + r % 10, low + 19, r & 128 ? 4 : 0);
            rc |= syscall(SYS_close_range, low, low + 9, 0);
            break;
        case 11:
            rc = truncate(a, at);
            break;
        case 12:
            rc = r & 128 ? unlink(a) : close(syscall(SYS_creat, a, 0644));
            break;
        case 13:
            b[1] = a[1];
            rc = rename(a, b);
            break;
        case 14:
            rc = fsync(fd);
            break;
        case 15:
            rc = syscall(NR_STAT, a, st);
            x = 0;
            if (rc == 0) {
                rc = sendfile(p[1], fd, NULL, 3000);
                n = read(p[0], back, sizeof(back));
                check("sendfile", a, 0, n);
            }
            break;
        }
        close(fd);
        did[me][k]++;
        ok[me][k] += rc >= 0;
    }
    _exit(0);
}

int main(void)
{
    int i, k, st;
    double end;
    char *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t p[MEN];

    setvbuf(stdout, NULL, _IOLBF, 0);
    did = (void *)page;
    ok = (void *)(page + 4096);
    wrong = (unsigned *)(page + 4092);
    for (i = 0; i < (int)sizeof(good); i++) {
        good[i] = (i % 4096 * 7 + i % 4096 / 256) % 251 + 1;
    }
    mkdir("/e", 0755), mkdir("/t", 0755), mkdir("/o", 0755), mkdir("/k", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0 || mount("t", "/t", "tmpfs", 0, "") != 0) {
        printf("load: mount: %s\n", strerror(errno));
    }
    mkdir("/e/up", 0755), mkdir("/e/work", 0755), mkdir("/e/low", 0755), mkdir("/e/low/d", 0755);
    close(open("/e/low/d/f1", O_CREAT | O_RDWR, 0644));
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/work") != 0) {
        printf("load: overlay: %s\n", strerror(errno));
    }
    for (i = 0; i < 4; i++) {
        char n[32];

        snprintf(n, sizeof(n), "/%c/d", "etok"[i]);
        mkdir(n, 0755);
        snprintf(n, sizeof(n), "/%c/d/same", "etok"[i]);
        common[i] = open(n, O_CREAT | O_RDWR, 0644);
        if (write(common[i], good, MOST) != MOST) {
            printf("load: %s: %s\n", n, strerror(errno));
        }
    }
    end = now() + SECONDS;
    for (i = 0; i < MEN; i += 2) {
        if ((p[i] = fork()) == 0) {
            pid_t with = syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);

            if (with == 0) {
                man(i + 1, end);
            }
            if (fork() == 0) {
                man(i, end);
            }
            while (wait(&st) > 0) {
                if (st != 0) {
                    printf("load: a process of %d ended %x\n", i, st);
                }
            }
            _exit(0);
        }
    }
    while (now() < end) {
        struct timespec t = {2, 0};
        static unsigned last;
        unsigned sum = 0;

        nanosleep(&t, NULL);
        for (i = 0; i < MEN * KINDS; i++) {
            sum += did[0][i];
        }
        printf("load: %u calls in 2 seconds\n", sum - last);
        last = sum;
    }
    for (i = 0; i < MEN; i += 2) {
        waitpid(p[i], &st, 0);
        if (st != 0) {
            printf("load: process %d ended %x\n", i, st);
        }
    }
    printf("load: calls (that went well)");
    for (k = 0; k < KINDS; k++) {
        unsigned a = 0, b = 0;

        for (i = 0; i < MEN; i++) {
            a += did[i][k];
            b += ok[i][k];
        }
        printf(" %d:%u(%u)", k, a, b);
    }
    printf("\nload: %u wrong answers\n", *wrong);
    mkdir("/proc", 0755);
    mount("p", "/proc", "proc", 0, "");
    if ((i = open("/proc/lockdep_stats", O_RDONLY)) >= 0) {
        static char text[4096];

        read(i, text, sizeof(text) - 1);
        printf("load: the checker:\n%s", text);
        close(i);
    }
    for (i = 0; i < 4; i++) {
        close(common[i]);
    }
    printf("load: umount %d", umount("/o") ? errno : 0);
    printf(" %d", umount("/e") ? errno : 0);
    printf(" %d\n", umount("/t") ? errno : 0);
    printf("load: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
