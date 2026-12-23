/* Names relative to an open directory while another process moves the
 * directory, mounts below it, removes and makes names in it, or while another
 * thread changes the caller's root: each answer must be one that some order of
 * the calls allows. As a guest's init, on ext2 and on a tmpfs with ext2 bound
 * below it. At the end the mounts must unmount and every inode must be free
 * again, so that no walk has kept a hold. The kernel's command line may name
 * one row, `race.row=renames`, and its length, `race.seconds=1`. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WALKERS 3

static int seconds = 3;
static const char *only = "";
static char base[64];
static ino_t f_ino, x_ino, bx_ino, etc_ino, jail_ino;
static struct shared {
    volatile int stop, bad;
    volatile long walks, turns, both[2];
} *sh;

static void die(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

static const char *at(const char *rest)
{
    static __thread char buf[4][256];
    static __thread int i;

    i = (i + 1) % 4;
    snprintf(buf[i], sizeof(buf[i]), "%s/%s", base, rest);
    return buf[i];
}

static void bad(const char *what, long got)
{
    if (!__sync_fetch_and_add(&sh->bad, 1))
        printf("BAD %s: %ld, %s\n", what, got, strerror(errno));
}

static ino_t make(const char *rest, int dir)
{
    struct stat st;
    int fd = -1;

    if (dir ? mkdir(at(rest), 0755) : (fd = open(at(rest), O_CREAT | O_RDWR, 0644)) < 0)
        die(at(rest));
    if (fd >= 0)
        close(fd);
    if (stat(at(rest), &st))
        die(at(rest));
    return st.st_ino;
}

/** Every call of a walker on the directory `d`, once. `texts` says whether
 * the paths of open files are judged, which another root changes. */
static void calls(int d, int texts)
{
    static const int how[] = {O_RDONLY | O_CLOEXEC, O_PATH | O_CLOEXEC, O_PATH | O_NOFOLLOW | O_CLOEXEC,
                              O_RDWR | O_CLOEXEC, O_RDWR | O_CREAT | O_CLOEXEC};
    struct stat st;
    char buf[300], name[64];
    unsigned i;
    int fd, n;

    for (i = 0; i < sizeof(how) / sizeof(how[0]); i++) {
        fd = openat(d, i & 1 ? "f" : "./f", how[i], 0644);
        if (fd < 0 || fstat(fd, &st) || st.st_ino != f_ino)
            snprintf(name, sizeof(name), "open f with %#o", how[i]),
                bad(name, fd < 0 ? -errno : (long)st.st_ino);
        if (fd >= 0 && texts) {
            snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
            n = readlink(name, buf, sizeof(buf) - 1);
            buf[n < 0 ? 0 : n] = '\0';
            if (strcmp(buf, at("p1/d/f")) && strcmp(buf, at("p2/e/f")))
                bad(buf, n);
        }
        if (fd >= 0)
            close(fd);
    }
    if (fstatat(d, "f", &st, 0) || st.st_ino != f_ino)
        bad("stat f", (long)st.st_ino);
    if (fstatat(d, "lf", &st, 0) || st.st_ino != f_ino)
        bad("stat lf", (long)st.st_ino);
    if (faccessat(d, "f", R_OK, 0))
        bad("access f", -errno);
    if (readlinkat(d, "lf", buf, sizeof(buf)) != 1 || buf[0] != 'f')
        bad("readlink lf", -errno);
    if (openat(d, "missing", O_RDONLY) >= 0 || errno != ENOENT)
        bad("open missing", -errno);
    if (fstatat(d, "missing", &st, 0) == 0 || errno != ENOENT)
        bad("stat missing", -errno);
    if (fstatat(d, "sub/x", &st, 0) || (st.st_ino != x_ino && st.st_ino != bx_ino))
        bad("stat sub/x", (long)st.st_ino);
    else
        sh->both[st.st_ino == bx_ino]++;
    fd = openat(d, "sub/x", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) || (st.st_ino != x_ino && st.st_ino != bx_ino))
        bad("open sub/x", fd < 0 ? -errno : (long)st.st_ino);
    if (fd >= 0)
        close(fd);
    fd = openat(d, "sub", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || fstatat(fd, "x", &st, 0) || (st.st_ino != x_ino && st.st_ino != bx_ino))
        bad("open sub, stat x", fd < 0 ? -errno : (long)st.st_ino);
    if (fd >= 0)
        close(fd);
    fd = openat(d, "new", O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno != ENOENT)
        bad("open new", -errno);
    if (fd >= 0)
        close(fd);
    fd = openat(d, "newd/in", O_PATH | O_CLOEXEC);
    if (fd < 0 && errno != ENOENT)
        bad("open newd/in", -errno);
    if (fd >= 0)
        close(fd);
    sh->walks += 20;
}

static void rename_turn(int i)
{
    if (rename(at(i & 1 ? "p2/e" : "p1/d"), at(i & 1 ? "p1/d" : "p2/e")))
        die("rename");
}

static void bind_turn(int i)
{
    if (mount(at("other"), at("p1/d/sub"), NULL, MS_BIND, NULL))
        die("bind");
    while (umount2(at("p1/d/sub"), i & 1 ? MNT_DETACH : 0))
        if (errno != EBUSY)
            die("unbind");
}

static void name_turn(int i)
{
    int fd = open(at("p1/d/new"), O_CREAT | O_RDWR, 0644);

    (void)i;
    if (fd < 0 || close(fd) || mkdir(at("p1/d/newd"), 0755) ||
        (fd = open(at("p1/d/newd/in"), O_CREAT | O_RDWR, 0644)) < 0 || close(fd) ||
        unlink(at("p1/d/newd/in")) || rmdir(at("p1/d/newd")) || unlink(at("p1/d/new")))
        die("names");
}

static int slash, jail, dir_fd;

/** A thread's turns of the root it shares with the walker. */
static void *roots(void *arg)
{
    long n = 0;

    (void)arg;
    while (!sh->stop) {
        if (fchdir(n & 1 ? slash : jail) || chroot("."))
            die("chroot");
        n++;
    }
    if (fchdir(slash) || chroot("."))
        die("chroot");
    sh->turns += n;
    return NULL;
}

static void rooted(void)
{
    struct stat st;
    pthread_t t;

    slash = open("/", O_RDONLY | O_DIRECTORY), jail = open(at("jail"), O_RDONLY | O_DIRECTORY);
    if (slash < 0 || jail < 0 || pthread_create(&t, NULL, roots, NULL))
        die("thread");
    while (!sh->stop) {
        calls(dir_fd, 0);
        if (fstatat(dir_fd, "labs", &st, 0) || (st.st_ino != etc_ino && st.st_ino != jail_ino))
            bad("stat labs", (long)st.st_ino);
    }
    pthread_join(t, NULL);
}

/** Walkers beside `turn` for `seconds`, or beside a thread's chroot. */
static void row(const char *kind, const char *what, void (*turn)(int))
{
    pid_t pid[WALKERS + 1];
    int i, st;

    if (*only && strcmp(only, what))
        return;
    memset((void *)sh, 0, sizeof(*sh));
    dir_fd = open(at("p1/d"), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0)
        die("open d");
    fflush(stdout);
    for (i = 0; i <= WALKERS; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            if (i < WALKERS && !turn)
                rooted();
            for (; i < WALKERS && !sh->stop;)
                calls(dir_fd, 1);
            if (i == WALKERS && turn) {
                int n = 0;

                while (!sh->stop || (n & 1))
                    turn(n++);
                sh->turns = n;
            }
            _exit(0);
        }
    }
    sleep(seconds);
    sh->stop = 1;
    for (i = 0; i <= WALKERS; i++)
        if (waitpid(pid[i], &st, 0) != pid[i] || st)
            die("a walker's end");
    close(dir_fd);
    printf("ROW %s, %s: %s, %ld turns, %ld walks, sub/x here %ld, bound %ld\n", kind, what,
           sh->bad ? "BAD" : "ok", sh->turns, sh->walks, sh->both[0], sh->both[1]);
}

static void rows(const char *kind)
{
    struct stat st;

    make("p1", 1), make("p2", 1), make("p1/d", 1), make("p1/d/sub", 1), make("other", 1);
    make("jail", 1), jail_ino = make("jail/etcname", 0);
    f_ino = make("p1/d/f", 0), x_ino = make("p1/d/sub/x", 0), bx_ino = make("other/x", 0);
    if (symlink("f", at("p1/d/lf")) || symlink("/etcname", at("p1/d/labs")) || stat("/etcname", &st))
        die("links");
    etc_ino = st.st_ino;
    row(kind, "renames", rename_turn), row(kind, "binds", bind_turn), row(kind, "names", name_turn);
    row(kind, "roots", NULL);
}

static void clear(void)
{
    static const char *files[] = {"p1/d/lf", "p1/d/labs", "p1/d/f", "p1/d/sub/x", "other/x", "jail/etcname"};
    static const char *dirs[] = {"p1/d/sub", "p1/d", "p1", "p2", "other", "jail"};
    unsigned i;

    for (i = 0; i < 6; i++)
        if (unlink(at(files[i])))
            die(files[i]);
    for (i = 0; i < 6; i++)
        if (rmdir(at(dirs[i])))
            die(dirs[i]);
}

/** Whether the file system at `p` has `was` free inodes. */
static void freed(const char *p, unsigned long was)
{
    struct statvfs v;

    sync();
    if (statvfs(p, &v))
        die("statvfs");
    printf("ROW %s: %s, %lu inodes free of %lu before\n", p, v.f_ffree == was ? "ok" : "BAD",
           (unsigned long)v.f_ffree, was);
}

int main(void)
{
    struct statvfs disk, mem;
    static char line[1000], what[20];
    FILE *f;
    char *p;

    setvbuf(stdout, NULL, _IOLBF, 0);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("/dev/disk1", "/mnt", "ext2", 0, NULL))
        die("mount");
    f = fopen("/proc/cmdline", "r");
    if (f && fgets(line, sizeof(line), f)) {
        if ((p = strstr(line, "race.seconds=")))
            seconds = atoi(p + 13);
        if ((p = strstr(line, "race.row=")) && sscanf(p + 9, "%19s", what) == 1)
            only = what;
    }
    close(open("/etcname", O_CREAT | O_RDWR, 0644));
    if (statvfs("/mnt", &disk))
        die("statvfs");
    strcpy(base, "/mnt");
    rows("ext2");
    clear();
    freed("/mnt", disk.f_ffree);
    strcpy(base, "/mnt/top");
    if (mkdir("/mnt/top", 0755) || mkdir("/mnt/vol", 0755) || mount("tmpfs", base, "tmpfs", 0, NULL) ||
        statvfs(base, &mem))
        die("tmpfs");
    rows("tmpfs");
    clear();
    freed(base, mem.f_ffree);
    if (mkdir("/mnt/top/v", 0755) || mount("/mnt/vol", "/mnt/top/v", NULL, MS_BIND, NULL))
        die("bind the volume");
    strcpy(base, "/mnt/top/v");
    rows("ext2 bound in a tmpfs");
    clear();
    if (umount("/mnt/top/v") || umount("/mnt/top") || rmdir("/mnt/top") || rmdir("/mnt/vol"))
        die("unmount");
    freed("/mnt", disk.f_ffree);
    if (umount("/mnt"))
        die("unmount the disk");
    puts("RACE DONE");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
