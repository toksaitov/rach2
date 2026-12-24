/*
 * gitload.c: an init for Linux that makes commits with the host's git on the
 * volume at /v, as the load `commits` of ext2cut does on Rach2, so that
 * lxcut.py can judge the same cuts there. Behind a commit comes, in turn,
 * another program's fdatasync of an old file, a sync, the write-back, or seven
 * seconds. With `packed` on the kernel's line git packs the branch first.
 */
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

static void require(int ok, const char *what)
{
    if (!ok) {
        printf("gitload: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        reboot(RB_POWER_OFF);
    }
}

static void put(const char *path, long a, long b)
{
    char text[2500];
    int i, fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    for (i = 0; i < (int)sizeof(text); i++)
        text[i] = "0123456789abcdef"[(i * 7 + a * 31 + b * 5 + i / 16) & 15];
    require(fd >= 0 && write(fd, text, sizeof(text)) == sizeof(text), path);
    close(fd);
}

static void git(const char *a, const char *b, const char *c)
{
    static char *const env[] = {"HOME=/", "PATH=/tool", "GIT_EXEC_PATH=/tool", "LD_LIBRARY_PATH=/tool",
                                "GIT_CONFIG_NOSYSTEM=1", "GIT_AUTHOR_NAME=cut",
                                "GIT_AUTHOR_EMAIL=cut@localhost", "GIT_COMMITTER_NAME=cut",
                                "GIT_COMMITTER_EMAIL=cut@localhost", NULL};
    char *argv[] = {"git", "-C", "/v/git", (char *)a, (char *)b, (char *)c, NULL};
    int status = -1;
    pid_t pid = fork();

    if (pid == 0) {
        execve("/tool/git", argv, env);
        _exit(127);
    }
    require(waitpid(pid, &status, 0) == pid && status == 0, a);
}

static void sysctl(const char *name, const char *value)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "/proc/sys/vm/%s", name);
    fd = open(path, O_WRONLY);
    require(fd >= 0 && write(fd, value, strlen(value)) > 0, name);
    close(fd);
}

int main(void)
{
    char path[64], subject[32], line[512] = "";
    int i, k, fd, n = 12;

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    for (i = 0; snprintf(path, sizeof(path), "/m/%d.ko", i), (fd = open(path, O_RDONLY)) >= 0; i++) {
        syscall(SYS_finit_module, fd, "", 0);
        close(fd);
    }
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/v", 0755);
    mkdir("/tool", 0755);
    mkdir("/lib64", 0755);
    fd = open("/proc/cmdline", O_RDONLY);
    require(read(fd, line, sizeof(line) - 1) > 0, "cmdline");
    require(mount("/dev/vda", "/v", strstr(line, "fs=ext2") ? "ext2" : "ext4", 0, 0) == 0, "volume");
    require(mount("/dev/vdb", "/tool", "ext2", MS_RDONLY, 0) == 0, "tool");
    require(mount("/tool", "/lib64", 0, MS_BIND, 0) == 0, "lib64");
    require(mkdir("/v/git", 0755) == 0, "git");
    git("init", "-q", "-bmain");
    for (i = 1; i <= n; i++) {
        snprintf(path, sizeof(path), "/v/git/new.%d", i);
        require(mkdir(path, 0755) == 0, path);
        snprintf(path, sizeof(path), "/v/git/new.%d/f", i);
        put(path, i, 9);
        for (k = 0; k < 4; k++) {
            snprintf(path, sizeof(path), "/v/git/f.%d", k);
            put(path, i, k);
        }
        snprintf(subject, sizeof(subject), "-m%d", i);
        git("add", "-A", ".");
        if (strstr(line, "packed"))
            git("pack-refs", "--all", NULL);
        git("commit", "-q", subject);
        if (i == 1) {
            sync();
            put("/v/ready", 0, 0);
            sync();
        } else if (i % 4 == 1) {
            fd = open("/v/ready", O_WRONLY);
            require(pwrite(fd, "new", 3, 0) == 3 && fdatasync(fd) == 0, "fdatasync");
            close(fd);
        } else if (i % 4 == 2) {
            sync();
        } else if (i % 4 == 3) {
            sysctl("dirty_expire_centisecs", "5");
            sysctl("dirty_writeback_centisecs", "5");
            usleep(400000);
            sysctl("dirty_writeback_centisecs", "500");
            sysctl("dirty_expire_centisecs", "3000");
        } else {
            sleep(7);
        }
        printf("gitload: commit %d\n", i);
        fflush(stdout);
    }
    require(umount("/v") == 0, "umount");
    printf("gitload: done\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
