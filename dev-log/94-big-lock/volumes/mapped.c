/*
 * mapped: for 8 s, a file of an ext2 volume is changed through a mapping, closed
 * and removed in turn, and the volume is made read-only and writable again,
 * beside a process that syncs, and the refusals are counted. Then a file is
 * changed through a mapping, closed and removed, another is removed while it is
 * open, and the machine is powered off. Run as init by guest.py.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Make the file `path` of 32 KiB and change it all through a mapping. */
static int change(const char *path, int with)
{
    static char data[32768];
    int fd = open(path, O_CREAT | O_RDWR, 0644);
    char *map;

    if (write(fd, data, sizeof(data)) != sizeof(data)) {
        printf("mapped: write: %s\n", strerror(errno));
    }
    map = mmap(NULL, sizeof(data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        printf("mapped: mmap: %s\n", strerror(errno));
        return fd;
    }
    memset(map, with, sizeof(data));
    munmap(map, sizeof(data));
    return fd;
}

int main(void)
{
    long rounds = 0, busy = 0, other = 0;
    time_t end;
    pid_t p;

    mkdir("/a", 0755);
    if (mount("/dev/disk2", "/a", "ext2", 0, "") != 0) {
        printf("mapped: mount: %s\n", strerror(errno));
    }
    p = fork();
    if (p == 0) {
        for (;;) {
            sync();
        }
    }
    end = time(NULL) + 8;
    while (time(NULL) < end) {
        close(change("/a/f", (int)rounds));
        if (rounds % 2) {
            unlink("/a/f");
        }
        if (mount(NULL, "/a", NULL, MS_REMOUNT | MS_RDONLY, "") != 0) {
            errno == EBUSY ? busy++ : other++;
        } else if (mount(NULL, "/a", NULL, MS_REMOUNT, "") != 0) {
            printf("mapped: writable: %s\n", strerror(errno));
        }
        rounds++;
    }
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    printf("mapped: %ld rounds beside sync, %ld refused as busy, %ld otherwise\n", rounds, busy, other);
    close(change("/a/closed", 'c'));
    unlink("/a/closed");
    change("/a/open", 'o');
    unlink("/a/open");
    printf("mapped: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
