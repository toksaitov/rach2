/*
 * gitlike.c: a root's init that makes a commit on an ext2 disk with the calls
 * that change it in `git commit` of git 2.53, none of which syncs, as strace
 * shows them; on Rach2 or on Linux, for gitcut.sh. A first commit is on the
 * disk before. With `other` on the kernel's line a file beside the repository
 * is then synced, as by another program. The console says `cut`, and the
 * machine waits for the host to end it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/** Write `text` to the file `path`, opened with `flags`, and close it. */
static void put(const char *path, const char *text, int flags)
{
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);

    if (fd < 0 || write(fd, text, strlen(text)) < 0)
        printf("gitlike: %s: %s\n", path, strerror(errno));
    close(fd);
}

/** Add an object as git does: written under a name of its own in the new
 * directory `dir`, linked as `name`, the first name removed. */
static void object(const char *dir, const char *name, const char *text)
{
    char tmp[96], to[96];

    mkdir(dir, 0755);
    snprintf(tmp, sizeof(tmp), "%s/tmp_obj", dir);
    snprintf(to, sizeof(to), "%s/%s", dir, name);
    put(tmp, text, O_EXCL);
    if (link(tmp, to) != 0 || unlink(tmp) != 0)
        printf("gitlike: %s: %s\n", to, strerror(errno));
}

/** Commit number `n`: the file's object, the index, the commit's object, the
 * log, and the branch, which a rename puts over the old one. */
static void commit(const char *n)
{
    char dir[64], ref[64];

    snprintf(dir, sizeof(dir), "/mnt/git/objects/b%s", n);
    object(dir, "blob", "the file's bytes\n");
    put("/mnt/git/index.lock", n, O_EXCL);
    rename("/mnt/git/index.lock", "/mnt/git/index");
    snprintf(dir, sizeof(dir), "/mnt/git/objects/c%s", n);
    object(dir, "commit", "the commit\n");
    put("/mnt/git/HEAD.lock", "", O_EXCL);
    snprintf(ref, sizeof(ref), "c%s\n", n);
    put("/mnt/git/refs/master.lock", ref, O_EXCL);
    put("/mnt/git/logs", ref, O_APPEND);
    rename("/mnt/git/refs/master.lock", "/mnt/git/refs/master");
    unlink("/mnt/git/HEAD.lock");
}

int main(void)
{
    char path[32], line[512] = "";
    int i, fd;

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    for (i = 0; snprintf(path, sizeof(path), "/m/%d.ko", i), (fd = open(path, O_RDONLY)) >= 0; i++) {
        syscall(SYS_finit_module, fd, "", 0);
        close(fd);
    }
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < 100; i++) {
        if (mount("/dev/vda", "/mnt", "ext2", 0, 0) == 0 || mount("/dev/disk0", "/mnt", "ext2", 0, 0) == 0)
            break;
        usleep(50000);
    }
    mkdir("/mnt/git", 0755);
    mkdir("/mnt/git/objects", 0755);
    mkdir("/mnt/git/refs", 0755);
    mkdir("/mnt/other", 0755);
    put("/mnt/other/old", "old\n", 0);
    commit("1");
    sync();
    sleep(1);
    commit("2");
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    if (strstr(line, "other")) {
        fd = open("/mnt/other/old", O_WRONLY);
        pwrite(fd, "new\n", 4, 0);
        if (fdatasync(fd) != 0)
            printf("gitlike: fdatasync: %s\n", strerror(errno));
    }
    printf("cut\n");
    fflush(stdout);
    for (;;)
        pause();
}
