/* rules.c: openat2(2) by its rules, for ../mounts.md: process 1 of a guest, on
 * our kernel or on Linux. First each path of a small tree under each set of
 * rules, by each way to open it, from a descriptor and from the working
 * directory: one line each, to compare between kernels. Then for two seconds
 * two threads open by a `..` under a directory that a third moves out of the
 * anchor and back, and count what they got from outside. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct how { uint64_t flags, mode, resolve; };
enum { XDEV = 1, NOMAGIC = 2, NOSYM = 4, BENEATH = 8, INROOT = 16 };

static long open2(int dir, const char *path, uint64_t flags, uint64_t resolve)
{
    struct how h = {flags, flags & O_CREAT ? 0600 : 0, resolve};

    return syscall(437, dir, path, &h, sizeof h);
}

static void put(const char *name, const char *text)
{
    int fd = open(name, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    if (fd < 0 || write(fd, text, strlen(text)) < 0 || close(fd)) printf("FAIL %s: %s\n", name, strerror(errno));
}

static const char *const paths[] = {
    "a/b/f", "a/./b//f", "a/b/../b/f", "a/../a/b/f", "./a/b/f", "a", "a/", "a/.", "a/b/..", ".", "/", "..", "../out/s",
    "a/../../out/s", "a/b/../../../out/s", "/a/b/f", "/w/in/a/b/f", "/w/out/s", "//a/b/f", "/..", "/../a/b/f", "abs", "up", "rel",
    "a/back", "loop", "dang", "dangup", "dangabs", "absin", "ldir/f", "ldir/../f", "lup/s", "lmid/../f", "lroot/out/s", "m", "m/g", "m/../a/b/f",
    "m/out", "m/in/..", "none", "none/x", "a/b/f/", "a/b/f/x", "a/b/f/..", "new", "a/new", "m/new", "new/", "/new", "/w/in/new", "../new",
    "p/self/status", "p/self", "p/self/cwd", "p/self/root", "p/self/exe", "p/self/fd/0", "p/self/ns/mnt", "p/self/cwd/f", "p/none", "d/x", "d/null", "lfd/a/b/f", "/p/version",
};
static const uint64_t rules[] = {0, XDEV, NOMAGIC, NOSYM, BENEATH, INROOT, BENEATH | XDEV, INROOT | XDEV, BENEATH | NOSYM, INROOT | NOSYM, BENEATH | NOMAGIC, BENEATH | INROOT};
static const uint64_t ways[] = {O_RDONLY, O_RDONLY | O_NOFOLLOW, O_PATH, O_PATH | O_NOFOLLOW, O_DIRECTORY, O_RDWR | O_CREAT, O_RDWR | O_CREAT | O_EXCL, O_WRONLY | O_TRUNC | O_NOFOLLOW};

static const char *where(int fd, char *out)
{
    static struct stat was;
    char link[64];
    ssize_t n;
    struct stat st;

    sprintf(link, "/proc/self/fd/%d", fd);
    n = readlink(link, out, 200);
    out[n < 0 ? 0 : n] = '\0';
    if (!strncmp(out, "/proc/", 6) || strstr(out, ":[")) strcpy(out, strstr(out, ":[") ? "ns" : "/proc");
    fstat(fd, &st);
    sprintf(out + strlen(out), " %o", st.st_mode & S_IFMT);
    (void)was;
    return out;
}

static void clean(void)
{
    static const char *const made[] = {"/w/in/new", "/w/in/a/new", "/w/in/m/new", "/w/new", "/new", "/w/in/fresh", "/w/out/fresh", "/w/in/w/out/fresh", "/w/in/none", "/fresh", "/w/in/dangt"};
    unsigned i;

    for (i = 0; i < sizeof made / sizeof *made; i++)
        if (unlink(made[i]) == 0) printf("  made %s\n", made[i]);
    put("/w/in/a/b/f", "in"), put("/w/out/s", "secret"), put("/w/in/m/g", "g");
}

static int dir;
static volatile int stop;

static void *mover(void *arg)
{
    long n = 0;

    while (!stop) {
        rename("/w/in/a/b", "/w/out/b");
        rename("/w/out/b", "/w/in/a/b");
        n++;
    }
    *(long *)arg = n;
    return NULL;
}

static void *thief(void *arg)
{
    long *n = arg;
    static const char *const at[] = {"a/b/../../s", "a/b/../s", "a/b/../../out/s", "a/b/../../../w/out/s"};
    unsigned i = 0;

    while (!stop) {
        long fd = open2(dir, at[i++ % 4], O_RDONLY, i & 4 ? BENEATH : INROOT);

        n[0]++;
        if (fd >= 0) n[1]++, close((int)fd);
        else if (errno == ENOENT) n[2]++;
        else if (errno == EAGAIN) n[3]++;
        else n[4]++;
    }
    return NULL;
}

int main(void)
{
    unsigned r, p, w, c;
    char out[400];
    long moves = 0, n[2][5] = {{0}};
    pthread_t t[3];
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (open("/dev/console", O_RDWR) < 0) mknod("/dev/console", S_IFCHR | 0600, 5 << 8 | 1);
    mkdir("/proc", 0755), mkdir("/w", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("w", "/w", "tmpfs", 0, NULL);
    mkdir("/w/in", 0755), mkdir("/w/in/a", 0755), mkdir("/w/in/a/b", 0755), mkdir("/w/out", 0755), mkdir("/w/in/m", 0755), mkdir("/w/in/p", 0755), mkdir("/w/in/d", 0755);
    mount("m", "/w/in/m", "tmpfs", 0, NULL), mkdir("/w/in/m/in", 0755);
    mount("/proc", "/w/in/p", NULL, MS_BIND, NULL);
    mknod("/w/in/d/null", S_IFCHR | 0666, 1 << 8 | 3);
    put("/w/in/f", "f"), clean();
    symlink("/w/out/s", "/w/in/abs"), symlink("../out/s", "/w/in/up"), symlink("a/b/f", "/w/in/rel"), symlink("../a/b/f", "/w/in/a/back");
    symlink("loop", "/w/in/loop"), symlink("fresh", "/w/in/dang"), symlink("../out/fresh", "/w/in/dangup"), symlink("/w/out/fresh", "/w/in/dangabs");
    symlink("/a/b/f", "/w/in/absin"), symlink("a/b", "/w/in/ldir"), symlink("../out", "/w/in/lup"), symlink("a/b", "/w/in/lmid"), symlink("/w", "/w/in/lroot"), symlink("/w/out", "/w/in/m/out");
    symlink("p/self/cwd", "/w/in/lfd");
    dir = open("/w/in", O_PATH | O_DIRECTORY);
    chdir("/w/in");
    for (r = 0; r < sizeof rules / sizeof *rules; r++)
        for (p = 0; p < sizeof paths / sizeof *paths; p++)
            for (w = 0; w < sizeof ways / sizeof *ways; w++)
                for (c = 0; c < 2; c++) {
                    fd = (int)open2(c ? AT_FDCWD : dir, paths[p], ways[w], rules[r]);
                    printf("R %s%llu %s %llo %s\n", c ? "cwd " : "", (unsigned long long)rules[r], paths[p], (unsigned long long)ways[w], fd < 0 ? strerror(errno) : where(fd, out));
                    if (fd >= 0) close(fd);
                    if (ways[w] & (O_CREAT | O_TRUNC)) clean();
                }
    pthread_create(&t[0], NULL, mover, &moves), pthread_create(&t[1], NULL, thief, n[0]), pthread_create(&t[2], NULL, thief, n[1]);
    sleep(2), stop = 1;
    for (r = 0; r < 3; r++) pthread_join(t[r], NULL);
    printf("RACE %ld moves; %ld opens: %ld outside the anchor, %ld not there, %ld again, %ld other\n", moves, n[0][0] + n[1][0], n[0][1] + n[1][1], n[0][2] + n[1][2], n[0][3] + n[1][3], n[0][4] + n[1][4]);
    printf("RULES DONE\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
