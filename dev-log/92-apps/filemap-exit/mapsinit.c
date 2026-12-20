/* mapsinit.c: task 6656's forced load as a root's init: for each case a
 * victim with K private mappings of a 4 KiB ext2 file and a filler with N,
 * the victim made first (old) or last (new); the victim is killed with
 * bkl/long emptied just before, and the exit's time and the long holds are
 * printed. Then the machine powers off. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PATH "/mnt/map"
#define LONG "/sys/kernel/debug/bkl/long"

static const struct {
    int k, n, old;
} cases[] = {
    {1000, 2500, 1}, {1000, 10000, 1}, {1000, 20000, 1}, {2000, 20000, 1}, {1000, 10000, 0},
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void put(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);

    if (fd >= 0) {
        write(fd, s, strlen(s));
        close(fd);
    }
}

static void show(const char *path)
{
    static char buf[1 << 16];
    int fd = open(path, O_RDONLY);
    ssize_t n, off = 0;

    if (fd < 0) {
        printf("mapsinit: open %s failed\n", path);
        return;
    }
    while (off < (ssize_t)sizeof(buf) - 1 && (n = read(fd, buf + off, sizeof(buf) - 1 - off)) > 0) {
        off += n;
    }
    close(fd);
    buf[off] = 0;
    fputs(buf, stdout);
}

/* A child that maps PATH `count` times and waits for its signal; its pid,
 * or -1 when a mapping failed. */
static pid_t holder(int count)
{
    int p[2], fd, i;
    char ok = 0;
    pid_t pid;

    if (pipe(p) != 0) {
        return -1;
    }
    pid = fork();
    if (pid == 0) {
        close(p[0]);
        fd = open(PATH, O_RDONLY);
        for (i = 0; fd >= 0 && i < count; i++) {
            if (mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED) {
                break;
            }
        }
        ok = fd >= 0 && i == count ? '1' : '0';
        write(p[1], &ok, 1);
        for (;;) {
            pause();
        }
    }
    close(p[1]);
    if (pid < 0 || read(p[0], &ok, 1) != 1 || ok != '1') {
        ok = 0;
    }
    close(p[0]);
    if (!ok && pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    return ok ? pid : -1;
}

int main(void)
{
    char page[4096];
    unsigned i;
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/sys", 0755);
    mkdir("/sys/kernel", 0755);
    mkdir("/sys/kernel/debug", 0755);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    mkdir("/mnt", 0755);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("mapsinit: mount");
        goto out;
    }
    memset(page, 'x', sizeof(page));
    fd = open(PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, page, sizeof(page)) != (ssize_t)sizeof(page)) {
        perror("mapsinit: " PATH);
        goto out;
    }
    close(fd);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        pid_t victim, filler;
        double t;

        if (cases[i].old) {
            victim = holder(cases[i].k);
            filler = holder(cases[i].n);
        } else {
            filler = holder(cases[i].n);
            victim = holder(cases[i].k);
        }
        if (victim < 0 || filler < 0) {
            printf("mapsinit: case %u: a mapping failed\n", i);
            goto out;
        }
        put(LONG, "0\n");
        t = now();
        kill(victim, SIGKILL);
        waitpid(victim, NULL, 0);
        t = now() - t;
        printf("maps: victim %d mappings, %s; filler %d: exit took %.3f s\n", cases[i].k,
               cases[i].old ? "old" : "new", cases[i].n, t);
        show(LONG);
        kill(filler, SIGKILL);
        waitpid(filler, NULL, 0);
    }
    unlink(PATH);
    printf("mapsinit: done\n");
out:
    umount("/mnt");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
