/*
 * count: the holds of the big lock by the calls on the first root, a KRFFS
 * image, and on a KRFFS volume. Run as init by run.sh; makes each call TIMES
 * times, reads the thread's rows of debugfs's bkl/calls after each, prints holds
 * and their time for one call, and powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define TIMES 100

static char text[1 << 18], buf[65536];
static int calls = -1;

static void choose(void)
{
    char line[64];

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    if (write(calls, line, strlen(line)) < 0) {
        printf("count: bkl/calls: %s\n", strerror(errno));
    }
}

static void row(const char *where, const char *name, int times, int failed)
{
    unsigned n, count, wall, holds, us, held = 0, time = 0;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    char kind[16], *at;

    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &holds, &us) == 6) {
            held += holds;
            time += us;
        }
    }
    printf("count: %-7s %-28s %7.2f holds %8.2f us%s%s\n", where, name, (double)held / times,
           (double)time / times, failed ? " FAILED " : "", failed ? strerror(failed) : "");
}

#define COUNT(where, name, times, call)   \
    do {                                  \
        int i_, f_ = 0;                   \
        choose();                         \
        for (i_ = 0; i_ < (times); i_++) { \
            if ((long)(call) < 0) {       \
                f_ = errno;               \
            }                             \
        }                                 \
        row(where, name, times, f_);      \
    } while (0)

static long listed(int fd)
{
    long n, all = 0;

    lseek(fd, 0, SEEK_SET);
    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        all += n;
    }
    return n < 0 ? n : all;
}

static long mapped(int fd)
{
    char *m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    long c;

    if (m == MAP_FAILED) {
        return -1;
    }
    c = *(volatile char *)m;
    munmap(m, 4096);
    return c & 0;
}

static long bound(const char *p)
{
    struct sockaddr_un sun = {AF_UNIX, ""};
    int s = socket(AF_UNIX, SOCK_STREAM, 0), rc;

    strcpy(sun.sun_path, p);
    rc = bind(s, (struct sockaddr *)&sun, sizeof(sun));
    close(s);
    unlink(p);
    return rc;
}

static long ran(const char *p)
{
    int st = 1;
    pid_t pid = vfork();

    if (pid == 0) {
        execl(p, p, "child", (char *)NULL);
        _exit(1);
    }
    waitpid(pid, &st, 0);
    return st == 0 ? 0 : -1;
}

static void one(const char *where, const char *at)
{
    struct stat st;
    struct statvfs vs;
    char f[64], d[64], g[64];
    int fd, dir;

    snprintf(f, sizeof(f), "%s/f", at);
    snprintf(g, sizeof(g), "%s/g", at);
    snprintf(d, sizeof(d), "%s/d", at);
    fd = open(f, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        printf("count: %s: %s\n", f, strerror(errno));
        return;
    }
    (void)!write(fd, buf, 65536);
    COUNT(where, "stat", TIMES, stat(f, &st));
    COUNT(where, "open and close", TIMES, close(open(f, O_RDONLY)));
    COUNT(where, "open to write, and close", TIMES, close(open(f, O_RDWR)));
    COUNT(where, "read 4 KiB", TIMES, pread(fd, buf, 4096, 0));
    COUNT(where, "write 4 KiB", TIMES, pwrite(fd, buf, 4096, 0));
    COUNT(where, "fstat", TIMES, fstat(fd, &st));
    dir = open(at, O_RDONLY | O_DIRECTORY);
    COUNT(where, "listing", TIMES, listed(dir));
    close(dir);
    COUNT(where, "fsync", TIMES, fsync(fd));
    COUNT(where, "ftruncate", TIMES, ftruncate(fd, i_ & 1 ? 65536 : 60000));
    COUNT(where, "chmod", TIMES, chmod(f, i_ & 1 ? 0644 : 0600));
    COUNT(where, "flock and unlock", TIMES, (flock(fd, LOCK_EX), flock(fd, LOCK_UN)));
    COUNT(where, "statvfs", TIMES, statvfs(f, &vs));
    COUNT(where, "mmap, a touch and munmap", TIMES, mapped(fd));
    COUNT(where, "create and unlink", TIMES, (close(open(g, O_CREAT | O_RDWR, 0644)), unlink(g)));
    COUNT(where, "mkdir and rmdir", TIMES, (mkdir(d, 0755), rmdir(d)));
    COUNT(where, "rename", TIMES, rename(i_ & 1 ? g : f, i_ & 1 ? f : g));
    COUNT(where, "bind, close and unlink", TIMES, bound(g));
    COUNT(where, "chdir", TIMES, chdir(at));
    COUNT(where, "sync", 10, (sync(), 0));
    close(fd);
}

int main(int argc, char **argv)
{
    struct stat st;

    if (argc > 1) {
        return 0;
    }
    (void)argv;
    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mkdir("/v", 0755);
    mkdir("/t", 0755);
    mkdir("/debug", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("debug", "/debug", "debugfs", 0, NULL);
    mount("tmp", "/t", "tmpfs", 0, NULL);
    calls = open("/debug/bkl/calls", O_RDWR);
    one("root", "/tmp");
    COUNT("root", "vfork, exec, exit and wait", 20, ran("/sbin/init"));
    if (mount("/dev/disk0", "/v", "krffs", 0, "") != 0) {
        printf("count: mount: %s\n", strerror(errno));
    }
    one("volume", "/v");
    /* What a mounted KRFFS costs a call elsewhere. */
    COUNT("tmpfs", "stat", TIMES, stat("/t", &st));
    COUNT("tmpfs", "create and unlink", TIMES,
          (close(open("/t/g", O_CREAT | O_RDWR, 0644)), unlink("/t/g")));
    COUNT("tmpfs", "mkdir . and chdir", TIMES, (mkdir("/t/.", 0755), chdir("/t")));
    COUNT("volume", "umount and mount", 5,
          (chdir("/"), umount("/v"), mount("/dev/disk0", "/v", "krffs", 0, "")));
    printf("count: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
