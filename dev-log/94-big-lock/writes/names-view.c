/*
 * names-view.c: as process 1 of a guest, read a file by an absolute path from
 * a root on a mount of another mount namespace, which /proc/PID/root gives.
 *
 * The other process has the ext2 volume /dev/disk0 as its root and /dev/disk1
 * over a directory of it, both with a file of the same name. Every open and
 * every stat of the path must lead to the file of the mount on top, as that
 * process itself sees it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LOOKS 100

/** Print what the lock checker's kernel reported, if this is one. */
static void checker(void)
{
    char line[128];
    FILE *f = fopen("/proc/lockdep_stats", "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (strstr(line, "reports:")) {
            printf("names-view: lock checker:%s", line);
        }
    }
}

static void must(int ok, const char *what)
{
    if (!ok) {
        printf("names-view: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}

static void put(const char *path, const char *text)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    must(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text), path);
    close(fd);
}

/** Open and stat /d/f LOOKS times each, say how often `who` met another file
 * than the one that reads "over", and return that number. */
static int look(const char *who)
{
    char text[16];
    struct stat st;
    int i, n, opened = 0, looked = 0;

    for (i = 0; i < LOOKS; i++) {
        int fd = open("/d/f", O_RDONLY);

        must(fd >= 0, "open /d/f");
        n = (int)read(fd, text, sizeof(text) - 1);
        text[n > 0 ? n : 0] = 0;
        opened += strcmp(text, "over") != 0;
        close(fd);
        must(stat("/d/f", &st) == 0, "stat /d/f");
        looked += st.st_size != 4;
    }
    printf("names-view: %s: the file under the mount: %d of %d opens, %d of %d stats\n", who,
           opened, LOOKS, looked, LOOKS);
    return opened + looked;
}

int main(void)
{
    char root[64];
    int ready[2], bad;
    pid_t other;
    char c;

    setvbuf(stdout, NULL, _IONBF, 0);
    must(mount("proc", "/proc", "proc", 0, NULL) == 0 || errno == EBUSY, "mount /proc");
    must(pipe(ready) == 0, "pipe");
    other = fork();
    if (other == 0) {
        must(unshare(CLONE_NEWNS) == 0, "unshare");
        must(mount("/dev/disk0", "/t", "ext2", 0, NULL) == 0, "mount /t");
        must(mkdir("/t/d", 0755) == 0, "mkdir");
        put("/t/d/f", "under");
        must(mount("/dev/disk1", "/t/d", "ext2", 0, NULL) == 0, "mount /t/d");
        put("/t/d/f", "over");
        must(chroot("/t") == 0 && chdir("/") == 0, "chroot /t");
        look("its own namespace");
        must(write(ready[1], "", 1) == 1, "write");
        pause();
    }
    must(read(ready[0], &c, 1) == 1, "read");
    sprintf(root, "/proc/%d/root", (int)other);
    must(chroot(root) == 0 && chdir("/") == 0, "chroot to its root");
    bad = look("another namespace");
    checker();
    printf("names-view: done: failed %d\n", bad != 0);
    reboot(RB_POWER_OFF);
    return 0;
}
