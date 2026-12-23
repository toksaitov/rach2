/*
 * load: every call that changes attributes and sizes, statfs, listings,
 * names, mappings and opens at once on a few files of an ext2, a tmpfs and an
 * overlay on each for SECONDS, with inotify watching. Run as init; says what
 * all processes did, call by call, unmounts, powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MEN     12
#define SECONDS 15
#define KINDS   20

static unsigned (*did)[KINDS], (*ok)[KINDS];
static unsigned *torn;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void man(int me, double end)
{
    unsigned r = me * 7919 + 17;
    static char buf[8192];
    char a[64], b[64];
    int in = inotify_init1(IN_NONBLOCK);

    signal(SIGBUS, SIG_DFL);
    if (me % 3 == 0) {
        inotify_add_watch(in, "/e/d", IN_ALL_EVENTS);
        inotify_add_watch(in, "/e/d/f1", IN_ALL_EVENTS);
        inotify_add_watch(in, "/t/d", IN_ALL_EVENTS);
    }
    while (now() < end) {
        int k, rc = -1, fd, i;
        struct statfs sf;
        struct stat st;
        struct timespec t[2] = {{r, 0}, {0, UTIME_NOW}};

        r = r * 1103515245u + 12345u;
        k = (r >> 16) % KINDS;
        snprintf(a, sizeof(a), "/%c/d/f%d", (r >> 9) % 8 ? 'e' : 't', (r >> 12) % 4);
        snprintf(b, sizeof(b), "/%c/d/f%d", a[1], (r >> 21) % 4);
        if ((r >> 24) % 8 == 0) {
            a[1] = b[1] = r & 32 ? 'o' : 'p'; /* the overlays, on ext2 and on tmpfs */
        }
        switch (k) {
        case 0:
            rc = chmod(a, 0600 | (r & 077));
            break;
        case 1:
            rc = chown(a, r % 3, r % 5);
            break;
        case 2:
            rc = utimensat(AT_FDCWD, a, t, r & 256 ? AT_SYMLINK_NOFOLLOW : 0);
            break;
        case 3:
            rc = truncate(a, r % 40000);
            break;
        case 4:
            rc = statfs(a, &sf);
            break;
        case 5:
            fd = open("/e/d", O_RDONLY);
            while ((rc = syscall(SYS_getdents64, fd, buf, 256 + r % 512)) > 0) {
            }
            close(fd);
            break;
        case 6:
            rc = rename(a, b);
            break;
        case 7:
            rc = unlink(a);
            break;
        case 8:
        case 9:
            fd = open(a, O_CREAT | O_RDWR, 0644);
            rc = write(fd, buf, r % sizeof(buf));
            fchmod(fd, 04755);
            ftruncate(fd, r % 30000);
            fchown(fd, 1, 1);
            fstatfs(fd, &sf);
            futimens(fd, t);
            close(fd);
            break;
        case 10:
            rc = link(a, b);
            break;
        case 11:
            fd = open(a, O_RDWR);
            if (fd >= 0) {
                char *p;

                rc = fallocate(fd, 0, r % 60000, 9000);
                p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (p != MAP_FAILED) {
                    /* read(2) and write(2) of a page past the end are EFAULT, no signal. */
                    i = open("/e/d/pipe", O_RDWR | O_NONBLOCK);
                    write(i, p, 16);
                    read(i, p, 16);
                    close(i);
                    munmap(p, 4096);
                }
                close(fd);
            }
            break;
        case 12:
            rc = fsync(fd = open(a, O_RDONLY));
            close(fd);
            break;
        case 13:
            rc = symlink("f1", b) | lchown(b, r % 3, 0);
            break;
        case 14:
            rc = access(a, R_OK | X_OK);
            break;
        case 15: {
            /* One change gives 1000 with the set-uid bit, another clears it and gives 0. */
            rc = chown("/e/pair", 0, 0);
            rc |= chown("/e/pair", 1000, 1000);
            rc |= chmod("/e/pair", 04755);
            break;
        }
        case 16:
            for (i = 0; i < 50; i++) {
                rc = stat("/e/pair", &st);
                if (rc == 0 && (st.st_mode & 04000) && st.st_uid == 0) {
                    (*torn)++; /* legal only by the chmod of a man between another's calls */
                }
            }
            break;
        case 17:
            rc = chmod("/e/d", 0700 | (r & 077));
            break;
        case 18:
            rc = mkdir(b, 0755) | chmod(b, 0700) | rmdir(b);
            break;
        case 19:
            while ((rc = read(in, buf, sizeof(buf))) > 0) {
            }
            break;
        }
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

    did = (void *)page;
    ok = (void *)(page + 4096);
    torn = (unsigned *)(page + 4092);
    mkdir("/e", 0755), mkdir("/t", 0755);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) {
        printf("load: ext2: %s\n", strerror(errno));
    }
    mount("t", "/t", "tmpfs", 0, "");
    mkdir("/e/d", 0755), mkdir("/t/d", 0755);
    mkfifo("/e/d/pipe", 0666);
    mkdir("/o", 0755), mkdir("/p", 0755);
    mkdir("/e/low", 0755), mkdir("/e/low/d", 0755), mkdir("/e/up", 0755), mkdir("/e/work", 0755);
    mkdir("/t/low", 0755), mkdir("/t/low/d", 0755), mkdir("/t/up", 0755), mkdir("/t/work", 0755);
    for (i = 0; i < 4; i++) {
        char n[32];

        snprintf(n, sizeof(n), "/%c/low/d/f%d", i & 1 ? 'e' : 't', i);
        close(open(n, O_CREAT | O_RDWR, 0644));
    }
    if (mount("o", "/o", "overlay", 0, "lowerdir=/e/low,upperdir=/e/up,workdir=/e/work") != 0 ||
        mount("p", "/p", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/work") != 0) {
        printf("load: overlay: %s\n", strerror(errno));
    }
    close(open("/e/pair", O_CREAT | O_RDWR, 0644));
    end = now() + SECONDS;
    for (i = 0; i < MEN; i++) {
        if ((p[i] = fork()) == 0) {
            man(i, end);
        }
    }
    while (now() < end) {
        struct timespec t = {1, 0};
        static unsigned last;
        unsigned sum = 0;

        nanosleep(&t, NULL);
        for (i = 0; i < MEN * KINDS; i++) {
            sum += did[0][i];
        }
        printf("load: %u calls in the last second\n", sum - last);
        last = sum;
    }
    for (i = 0; i < MEN; i++) {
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
    printf("\n");
    mkdir("/proc", 0755);
    mount("p", "/proc", "proc", 0, "");
    if ((i = open("/proc/lockdep_stats", O_RDONLY)) >= 0) {
        static char text[4096];

        read(i, text, sizeof(text) - 1);
        printf("load: the checker:\n%s", text);
        close(i);
    }
    printf("load: umount %d %d\n", umount("/o") ? errno : 0, umount("/p") ? errno : 0);
    printf("load: umount %d %d\n", umount("/e") ? errno : 0, umount("/t") ? errno : 0);
    printf("load: end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
