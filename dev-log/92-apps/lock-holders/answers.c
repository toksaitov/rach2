/* Print what the identity calls, fstat and statx answer, in the first
 * namespaces and in a container's, so that two kernels can be compared line
 * by line: the ids of a process and its threads, those after an exec by a
 * thread that does not lead, ids through a map of one and of seven extents,
 * and the attributes by descriptor and by path of sockets, files of /proc,
 * devices, a tmpfs, a directory and the roots of mounts. As process 1 of a
 * guest it ends by powering off. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* The fstat call that fills this struct stat. */
#ifdef __i386__
#define CALL_FSTAT SYS_fstat64
#else
#define CALL_FSTAT SYS_fstat
#endif

static void ids(const char *who)
{
    uid_t r, e, s;
    gid_t g[64];
    int n = getgroups(64, g), i;

    printf("%s: pid %d tid %d ppid %d pgrp %d sid %d uid %u %u gid %u %u", who, getpid(),
           (int)syscall(SYS_gettid), getppid(), getpgrp(), getsid(0), getuid(), geteuid(), getgid(),
           getegid());
    getresuid(&r, &e, &s);
    printf(" res %u %u %u", r, e, s);
    getresgid(&r, &e, &s);
    printf(" %u %u %u groups", r, e, s);
    for (i = 0; i < n; i++)
        printf(" %u", g[i]);
    printf("\n");
}

static void *thread(void *arg)
{
    ids(arg);
    return NULL;
}

static void *exec_thread(void *arg)
{
    ids("before the thread's exec");
    execl("/proc/self/exe", "answers", "--after", (char *)NULL);
    perror("exec");
    return arg;
}

static int in_ns(const char *what, int flags, const char *map, void (*fn)(void));

static void threads(void)
{
    pthread_t t;

    ids("process");
    pthread_create(&t, NULL, thread, "thread");
    pthread_join(t, NULL);
    fflush(stdout);
    if (fork() == 0) {
        pthread_create(&t, NULL, exec_thread, NULL);
        pthread_join(t, NULL);
        _exit(1);
    }
    wait(NULL);
}

static void show(const char *what, int rc, const struct stat *st)
{
    if (rc) {
        printf("  %s: errno %d\n", what, errno);
        return;
    }
    printf("  %s: dev %lx ino %lu mode %o nlink %lu own %u %u rdev %lx size %ld blk %ld\n", what,
           (long)st->st_dev, (long)st->st_ino, st->st_mode, (long)st->st_nlink, st->st_uid,
           st->st_gid, (long)st->st_rdev, (long)st->st_size, (long)st->st_blocks);
}

static void showx(const char *what, int fd, const char *path, int flags)
{
    struct statx x;

    memset(&x, 0, sizeof(x));
    if (syscall(SYS_statx, fd, path, flags, STATX_BASIC_STATS | STATX_MNT_ID, &x)) {
        printf("  statx %s: errno %d\n", what, errno);
        return;
    }
    printf(
        "  statx %s: mask %x attr %llx/%llx dev %x:%x ino %llu mode %o own %u %u rdev %x:%x size "
        "%llu mnt %llu\n",
        what, x.stx_mask, (long long)x.stx_attributes, (long long)x.stx_attributes_mask,
        x.stx_dev_major, x.stx_dev_minor, (long long)x.stx_ino, x.stx_mode, x.stx_uid, x.stx_gid,
        x.stx_rdev_major, x.stx_rdev_minor, (long long)x.stx_size, (long long)x.stx_mnt_id);
}

static void one(const char *path, int flags)
{
    struct stat st;
    int fd = open(path, flags);

    printf(" %s\n", path);
    show("stat", stat(path, &st), &st);
    show("lstat", lstat(path, &st), &st);
    showx("path", AT_FDCWD, path, 0);
    showx("path, no follow", AT_FDCWD, path, AT_SYMLINK_NOFOLLOW);
    if (fd < 0) {
        printf("  open: errno %d\n", errno);
        return;
    }
    show("fstat", syscall(CALL_FSTAT, fd, &st), &st);
    show("fstatat", fstatat(fd, "", &st, AT_EMPTY_PATH), &st);
    showx("descriptor", fd, "", AT_EMPTY_PATH);
    close(fd);
}

static void attributes(void)
{
    static const char *const paths[] = {"/",
                                        "/dir",
                                        "/dir/file",
                                        "/dir/link",
                                        "/bind",
                                        "/bind/file",
                                        "/tmpfs",
                                        "/tmpfs/file",
                                        "/proc",
                                        "/proc/self/stat",
                                        "/proc/self/oom_score_adj",
                                        "/proc/self/uid_map",
                                        "/proc/self/task",
                                        "/proc/self/fd",
                                        "/proc/meminfo",
                                        "/proc/net/tcp",
                                        "/proc/sys/kernel/hostname",
                                        "/proc/self/fdinfo/0",
                                        "/dev/null",
                                        "/dev/zero",
                                        "/dev/urandom",
                                        "/dev/console",
                                        "/dev",
                                        "/sys",
                                        "/sys/class",
                                        "/sys/class/net/lo/address",
                                        "/none",
                                        "/dir/file/"};
    struct stat st;
    unsigned i;
    int sv[2], s, base;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
        one(paths[i], O_RDONLY);
    one("/dir", O_PATH);
    one("/proc/self/stat", O_PATH);
    one("/dev/null", O_PATH);
    showx("a bad flag", AT_FDCWD, "/", 0x40000000);
    showx("a closed descriptor", 99, "", AT_EMPTY_PATH);
    showx("a null path", AT_FDCWD, NULL, 0);
    showx("an empty path", AT_FDCWD, "", 0);
    showx("the working directory", AT_FDCWD, "", AT_EMPTY_PATH);
    chdir("/dir");
    showx("a relative path", AT_FDCWD, "file", 0);
    chdir("/");
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fstat(sv[0], &st);
    base = st.st_ino;
    fstat(sv[1], &st);
    printf(" unix: mode %o blk %ld next %d\n", st.st_mode, (long)st.st_blksize,
           (int)st.st_ino - base);
    s = socket(AF_INET, SOCK_STREAM, 0);
    fstat(s, &st);
    printf(" inet: mode %o own %u %u next %d\n", st.st_mode, st.st_uid, st.st_gid,
           (int)st.st_ino - base);
    close(s);
    close(sv[0]);
    close(sv[1]);
    chown("/dev/null", 7, 8);
    chmod("/dev/null", 0640);
    one("/dev/null", O_RDONLY);
    chown("/dev/null", 0, 0);
    chmod("/dev/null", 0666);
}

static void both(void)
{
    threads();
    attributes();
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text))
        printf("%s: errno %d\n", path, errno);
    close(fd);
}

static int in_ns(const char *what, int flags, const char *map, void (*fn)(void))
{
    int up[2], pid;
    char c;

    printf("== %s\n", what);
    fflush(stdout);
    pipe(up);
    pid = fork();
    if (pid == 0) {
        int down[2], in;

        pipe(down);
        if (unshare(flags))
            printf("unshare: errno %d\n", errno);
        ids("before the map");
        fflush(stdout);
        write(up[1], "x", 1);
        while (access("/tmp/mapped", F_OK))
            usleep(1000);
        in = fork();
        if (in == 0) {
            if (flags & CLONE_NEWPID)
                mount("proc", "/proc", "proc", 0, NULL);
            fn();
            fflush(stdout);
            _exit(0);
        }
        waitpid(in, NULL, 0);
        ids("the parent");
        fflush(stdout);
        _exit(0);
    }
    read(up[0], &c, 1);
    if (flags & CLONE_NEWUSER) {
        char p[64];

        snprintf(p, sizeof(p), "/proc/%d/uid_map", pid);
        put(p, map);
        snprintf(p, sizeof(p), "/proc/%d/gid_map", pid);
        put(p, map);
    }
    close(open("/tmp/mapped", O_CREAT | O_WRONLY, 0644));
    waitpid(pid, NULL, 0);
    unlink("/tmp/mapped");
    return 0;
}

int main(int argc, char **argv)
{
    gid_t g[] = {5, 20, 3000, 70000};

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "--after")) {
        ids("after the thread's exec");
        return 0;
    }
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mkdir("/dir", 0755);
    mkdir("/bind", 0755);
    mkdir("/tmpfs", 0755);
    close(open("/dir/file", O_CREAT | O_WRONLY, 0640));
    chown("/dir/file", 1000, 3000);
    symlink("file", "/dir/link");
    mount("/dir", "/bind", NULL, MS_BIND, NULL);
    mount("tmpfs", "/tmpfs", "tmpfs", 0, NULL);
    close(open("/tmpfs/file", O_CREAT | O_WRONLY, 0600));
    setgroups(4, g);
    printf("ANSWERS BEGIN\n== first\n");
    both();
    in_ns("user", CLONE_NEWUSER, "0 0 65536\n", both);
    in_ns("user, seven extents", CLONE_NEWUSER,
          "100 0 1\n200 1 1\n300 2 1\n5 5 1\n21 20 1\n1000 1000 1\n400 3000 1\n", both);
    in_ns("user and pid", CLONE_NEWUSER | CLONE_NEWPID, "0 0 65536\n", both);
    in_ns("pid", CLONE_NEWPID, "", both);
    printf("ANSWERS END\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
