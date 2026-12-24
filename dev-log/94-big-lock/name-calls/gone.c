/* gone: what a descriptor's name in /proc says once the file, its directory or
 * a renamed directory above it is gone, for opens by a whole path and below a
 * descriptor, after a reopen and an exec. The same lines on two kernels mean
 * the same names. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void show(const char *what, int fd)
{
    char link[64], to[4200];
    ssize_t n;

    if (fd < 0) {
        printf("gone: %s: open %d\n", what, errno);
        return;
    }
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, to, sizeof(to) - 1);
    to[n > 0 ? n : 0] = 0;
    printf("gone: %s: %zd %s\n", what, n, n < 0 ? strerror(errno) : to);
}

static int again(int fd, int flags)
{
    char link[64];

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    return open(link, flags);
}

static void below(int dir, const char *how, int removed)
{
    static const char *const names[] = {"f",        "sub",      "sub/g",     "./f",      "sub//g", "sub/",
                                        "sub/../f", "link",     "sublink/g", "fb",       "mouse",  "none",
                                        "f/",       "sub/none", "to-dev",    "to-proc",  "abs",    "dev/x",
                                        "",         "..",       "sub/.",     "f/x"};
    static const int flags[] = {O_RDONLY, O_PATH, O_PATH | O_NOFOLLOW, O_RDONLY | O_DIRECTORY, O_RDWR, O_RDONLY | O_CREAT};
    int fd[22][6], more[22][6];
    char what[128];
    unsigned i, k;

    for (i = 0; i < 22; i++) {
        for (k = 0; k < 6; k++) {
            fd[i][k] = openat(dir, names[i], flags[k], 0644);
            snprintf(what, sizeof(what), "%s %s flags %x", how, names[i], flags[k]);
            show(what, fd[i][k]);
            more[i][k] = fd[i][k] >= 0 ? again(fd[i][k], flags[k] & O_PATH) : -1;
        }
    }
    if (!removed) {
        return;
    }
    system("true");
    unlinkat(dir, "none", 0);
    unlinkat(dir, "sub/none", 0);
    unlinkat(dir, "f", 0);
    unlinkat(dir, "sub/g", 0);
    unlinkat(dir, "sub", AT_REMOVEDIR);
    unlinkat(dir, "dev/x", 0);
    unlinkat(dir, "dev", AT_REMOVEDIR);
    for (i = 0; i < 22; i++) {
        for (k = 0; k < 6; k++) {
            if (fd[i][k] >= 0) {
                snprintf(what, sizeof(what), "%s removed %s flags %x", how, names[i], flags[k]);
                show(what, fd[i][k]);
                snprintf(what, sizeof(what), "%s removed, reopened %s flags %x", how, names[i], flags[k]);
                if (more[i][k] >= 0) {
                    show(what, more[i][k]);
                }
                close(fd[i][k]);
                close(more[i][k]);
            }
        }
    }
}

static void put(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY, 0755);

    close(fd);
}

static void tree(void)
{
    mkdir("/g", 0755);
    mkdir("/g/d", 0755);
    mkdir("/g/d/sub", 0755);
    mkdir("/g/d/dev", 0755);
    put("/g/d/f");
    put("/g/d/sub/g");
    put("/g/d/dev/x");
    symlink("f", "/g/d/link");
    symlink("sub", "/g/d/sublink");
    symlink("/g/d/sub/g", "/g/d/abs");
    symlink("/dev/null", "/g/d/to-dev");
    symlink("/proc/self/fd/0", "/g/d/to-proc");
}

static void run(const char *self, int dir, const char *name, const char *how)
{
    int st, fd = openat(dir, name, O_RDONLY), p;
    char *argv[] = {(char *)self, (char *)how, NULL}, *env[] = {NULL};

    fflush(stdout);
    p = fork();
    if (p == 0) {
        syscall(SYS_execveat, fd, "", argv, env, AT_EMPTY_PATH);
        printf("gone: %s: exec %s\n", how, strerror(errno));
        _exit(1);
    }
    waitpid(p, &st, 0);
    close(fd);
}

static void chain(void)
{
    int fd[41], i;
    char what[32];

    mkdir("/g/c", 0755);
    fd[0] = open("/g/c", O_PATH | O_DIRECTORY);
    for (i = 1; i <= 40; i++) {
        mkdirat(fd[i - 1], "n", 0755);
        fd[i] = openat(fd[i - 1], "n", O_PATH | O_DIRECTORY);
    }
    for (i = 40; i > 0; i--) {
        unlinkat(fd[i - 1], "n", AT_REMOVEDIR);
    }
    rmdir("/g/c");
    for (i = 0; i <= 40; i += 4) {
        snprintf(what, sizeof(what), "chain %d", i);
        show(what, fd[i]);
    }
    for (i = 0; i <= 40; i++) {
        close(fd[i]);
    }
}

int main(int argc, char **argv)
{
    int fd, d, in, out;
    char buf[65536], to[4200];
    ssize_t n;

    if (getpid() != 1) {
        n = readlink("/proc/self/exe", to, sizeof(to) - 1);
        to[n > 0 ? n : 0] = 0;
        printf("gone: %s: exe %s\n", argc > 1 ? argv[1] : "?", to);
        return 0;
    }
    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    in = open("/init", O_RDONLY);
    if (in < 0) {
        in = open(argv[0], O_RDONLY);
    }
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 && mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
    }
    mkdir("/mnt/dev", 0755);
    mkdir("/mnt/proc", 0755);
    mount("devtmpfs", "/mnt/dev", "devtmpfs", 0, NULL);
    mount("proc", "/mnt/proc", "proc", 0, NULL);
    if (chroot("/mnt") != 0 || chdir("/") != 0) {
        printf("gone: no chroot\n");
    }
    tree();
    out = open("/g/prog", O_CREAT | O_WRONLY, 0755);
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        write(out, buf, n);
    }
    close(out);
    d = open("/g/d", O_RDONLY | O_DIRECTORY);
    below(d, "whole", 1);
    tree();
    close(d);
    d = open("/g/d", O_PATH | O_DIRECTORY);
    below(d, "path", 0);
    rename("/g/d", "/g/e");
    show("renamed", d);
    below(d, "renamed", 0);
    close(d);
    rename("/g/e", "/g/d");
    chdir("/g");
    d = openat(AT_FDCWD, "d", O_PATH | O_DIRECTORY);
    below(d, "working", 1);
    d = open("/g", O_PATH | O_DIRECTORY);
    run("prog", d, "prog", "exec below");
    chain();
    {
        int s = openat(d, "prog", O_RDONLY), st, p;
        char *av[] = {"prog", "exec removed", NULL}, *env[] = {NULL};

        unlink("/g/prog");
        fflush(stdout);
        p = fork();
        if (p == 0) {
            syscall(SYS_execveat, s, "", av, env, AT_EMPTY_PATH);
            _exit(1);
        }
        waitpid(p, &st, 0);
    }
    printf("gone: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
