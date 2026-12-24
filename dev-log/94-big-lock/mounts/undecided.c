/* undecided.c: process 1 of a guest: calls that start at an open directory or
 * file of a mount, or at a working directory or a root on it, while another
 * process binds and unmounts it. The descriptor, or the directory, keeps the
 * mount, so none may answer EBUSY, nor ENOENT for what is there. One row for
 * each kind of call, a second long. With the kernel of windows.py and the word
 * race.decide the unmount waits where it decides. The directories are on the
 * root's ext2, or with the word on=tmpfs on a tmpfs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define WALKERS 3
#define KINDS 10

static const char *const kinds[KINDS] = {
    "fstatat(fd, x)",      "openat(fd, x)",         "stat(/proc/self/fd/N/x)", "open(/proc/self/fd/N), a directory",
    "open(/proc/self/fd/N), a file", "fgetxattr(fd)", "fchdir(fd), stat(x)",    "fchdir(fd), getcwd",
    "chroot, stat(/x)",    "readlink(/proc/self/fd/N)"};
static struct {
    volatile int stop;
    volatile long turns, tries, bound, err[140];
} *s;
static int top;

static void die(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    fflush(stdout);
    reboot(RB_POWER_OFF);
    _exit(1);
}

/* One call of the kind `k` at the directory `d`: 0 or its errno. */
static int one(int k, int d)
{
    char name[64], buf[4096];
    struct stat st;
    int fd = -1, rc = 0, x;

    snprintf(name, sizeof(name), k == 2 ? "/proc/self/fd/%d/x" : "/proc/self/fd/%d", d);
    errno = 0;
    switch (k) {
    case 0: rc = fstatat(d, "x", &st, 0); break;
    case 1: rc = fd = openat(d, "x", O_RDONLY); break;
    case 2: rc = stat(name, &st); break;
    case 3: rc = fd = open(name, O_RDONLY | O_DIRECTORY); break;
    case 4:
        if ((x = openat(d, "x", O_RDONLY)) < 0) return errno;
        snprintf(name, sizeof(name), "/proc/self/fd/%d", x);
        rc = fd = open(name, O_RDONLY);
        rc = rc < 0 ? errno : 0;
        close(x), close(fd);
        return rc;
    case 5: rc = fgetxattr(d, "user.a", buf, sizeof(buf)); if (rc < 0 && (errno == ENODATA || errno == EOPNOTSUPP)) rc = 0; break;
    case 6: rc = fchdir(d) || stat("x", &st) ? -1 : 0; x = errno; (void)fchdir(top); errno = x; break;
    case 7: rc = fchdir(d) || !getcwd(buf, sizeof(buf)) ? -1 : 0; x = errno; (void)fchdir(top); errno = x; break;
    case 8: rc = fchdir(d) || chroot(".") || stat("/x", &st) ? -1 : 0; x = errno; if (fchdir(top) || chroot(".")) die("back"); errno = x; break;
    case 9: rc = readlink(name, buf, sizeof(buf)); break;
    }
    rc = rc < 0 ? errno : 0;
    if (fd >= 0) close(fd);
    return rc;
}

static void walker(int k)
{
    int i;

    while (!s->stop) {
        int d = open("/m/p/sub", O_RDONLY | O_DIRECTORY);

        if (d < 0) { __sync_fetch_and_add(&s->err[139], 1); continue; }
        for (i = 0; i < 4; i++) {
            int e = one(k, d);

            __sync_fetch_and_add(&s->tries, 1);
            if (e) __sync_fetch_and_add(&s->err[e < 139 ? e : 138], 1);
        }
        close(d);
    }
    _exit(0);
}

static void row(int k)
{
    int i, st, n;
    pid_t pid[WALKERS + 1];

    memset((void *)s, 0, sizeof(*s));
    fflush(stdout);
    for (i = 0; i <= WALKERS; i++) if (!(pid[i] = fork())) {
        if (i < WALKERS) walker(k);
        for (n = 0; !s->stop; n++) {
            if (mount("/m/other", "/m/p/sub", NULL, MS_BIND, NULL)) die("bind");
            while (umount2("/m/p/sub", n & 1 ? MNT_DETACH : 0)) if (errno != EBUSY) die("unbind");
        }
        s->turns = n;
        _exit(0);
    }
    sleep(1);
    s->stop = 1;
    for (i = 0; i <= WALKERS; i++) if (waitpid(pid[i], &st, 0) != pid[i] || st) die("a child's end");
    printf("ROW %s: %ld turns, %ld calls:", kinds[k], s->turns, s->tries);
    for (i = n = 0; i < 139; i++) if (s->err[i]) printf(" %ld %s", s->err[i], strerror(i)), n++;
    printf("%s", n ? "" : " none failed");
    if (s->err[139]) printf("; %ld opens of the directory failed", s->err[139]);
    printf("\n");
}

int main(void)
{
    char line[1000] = "";
    int k;
    FILE *f;

    setvbuf(stdout, NULL, _IOLBF, 0);
    s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/proc", 0755), mkdir("/m", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL)) die("proc");
    if ((f = fopen("/proc/cmdline", "r")) && fgets(line, sizeof(line), f)) fclose(f);
    if (strstr(line, "on=tmpfs") && mount("t", "/m", "tmpfs", 0, NULL)) die("mount");
    if (mkdir("/m/p", 0755) || mkdir("/m/p/sub", 0755) || mkdir("/m/other", 0755)) die("mkdir");
    close(open("/m/p/sub/x", O_CREAT | O_RDWR, 0644)), close(open("/m/other/x", O_CREAT | O_RDWR, 0644));
    if ((top = open("/", O_RDONLY | O_DIRECTORY)) < 0) die("top");
    for (k = 0; k < KINDS; k++) row(k);
    printf("UNDECIDED DONE\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
