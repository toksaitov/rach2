/* Exercise the fallback of absolute opens on a disposable tmpfs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

/** Stop the guest after a failed check. */
static void fail(const char *label)
{
    perror(label);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Stop the guest unless the check succeeded. */
static void require(int ok, const char *label)
{
    if (!ok) fail(label);
}

/** Check the error of an open that must fail. */
static void expect_error(const char *path, int flags, int error)
{
    int fd = open(path, flags, 0644);
    require(fd == -1 && errno == error, path);
}

/** Exercise a full walk after a cached attempt and shut down. */
int main(void)
{
    struct rlimit limit = {32, 32};
    char path[64], target[256];
    ssize_t n;
    int fd, next, i, filled[32], used = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/mem", 0755);
    mkdir("/proc", 0755);
    require(mount("tmpfs", "/mem", "tmpfs", 0, NULL) == 0, "mount tmpfs");
    require(mount("proc", "/proc", "proc", 0, NULL) == 0, "mount proc");
    require(setrlimit(RLIMIT_NOFILE, &limit) == 0, "setrlimit");
    require(mkdir("/mem/dir", 0755) == 0, "mkdir");
    fd = open("/mem/dir/file", O_CREAT | O_EXCL | O_RDWR, 0644);
    require(fd >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0, "create");
    require(symlink("file", "/mem/dir/link") == 0, "link");
    fd = open("/mem/dir/file", O_RDONLY);
    require(fd >= 0 && close(fd) == 0, "first descriptor");
    for (i = 0; i < 4000; i++) {
        expect_error("/mem/dir/missing", O_RDONLY, ENOENT);
        expect_error("/mem/dir/file/", O_RDONLY, ENOTDIR);
        expect_error("/mem/dir/link", O_RDONLY | O_NOFOLLOW, ELOOP);
        next = open("/mem/dir/link", O_RDONLY);
        require(next == fd && read(next, target, 1) == 1 && target[0] == 'x', "link open");
        require(close(next) == 0, "close");
    }
    while ((next = open("/mem/dir/file", O_RDONLY)) >= 0) {
        require(used < 32, "limit not enforced");
        filled[used++] = next;
    }
    require(errno == EMFILE && used > 0, "EMFILE");
    expect_error("/mem/dir/new", O_CREAT | O_RDWR, EMFILE);
    require(access("/mem/dir/new", F_OK) < 0 && errno == ENOENT, "new file at EMFILE");
    while (used) require(close(filled[--used]) == 0, "close filled");
    next = open("/mem/dir/new", O_CREAT | O_RDWR, 0644);
    require(next == fd, "reuse lowest slot");
    snprintf(path, sizeof(path), "/proc/self/fd/%d", next);
    n = readlink(path, target, sizeof(target));
    require(n == (ssize_t)strlen("/mem/dir/new") && !memcmp(target, "/mem/dir/new", n), "proc path");
    require(rename("/mem/dir/new", "/mem/dir/renamed") == 0, "rename");
    n = readlink(path, target, sizeof(target));
    require(n == (ssize_t)strlen("/mem/dir/renamed") && !memcmp(target, "/mem/dir/renamed", n), "renamed proc path");
    require(close(next) == 0, "close new");
    puts("RESERVATION DONE");
    sync(); reboot(RB_POWER_OFF); return 1;
}
