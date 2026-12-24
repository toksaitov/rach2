/* opened.c: process 1 of a guest: three processes open a directory of a disk's
 * volume on /m, reach a file below it by its path while it is open, and close
 * it, while a fourth unmounts the volume and mounts it again. An open file
 * keeps its mount, so the path must reach the file, and an unmount that answers
 * 0 must have ended the volume's mount, so that the device can be mounted
 * again. Two seconds. The volume is on /dev/disk1. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define OPENERS 3

static struct {
    volatile int stop;
    volatile long opens, lost, busy, unmounts, kept;
} *s;

static void die(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    fflush(stdout);
    reboot(RB_POWER_OFF);
}

static void opener(void)
{
    struct stat st;

    while (!s->stop) {
        int d = open("/m/sub", O_RDONLY | O_DIRECTORY);

        if (d >= 0) {
            __sync_fetch_and_add(&s->opens, 1);
            if (stat("/m/sub/x", &st)) __sync_fetch_and_add(&s->lost, 1);
            close(d);
        }
    }
    _exit(0);
}

static void unmounter(void)
{
    while (!s->stop) {
        if (umount("/m")) {
            if (errno != EBUSY) die("umount");
            s->busy++;
            continue;
        }
        s->unmounts++;
        if (mount("/dev/disk1", "/m", "ext2", 0, NULL)) {
            if (errno != EBUSY) die("mount");
            s->kept++;
            while (mount("/dev/disk1", "/m", "ext2", 0, NULL)) if (errno != EBUSY) die("mount again");
        }
    }
    _exit(0);
}

int main(void)
{
    int i, st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/m", 0755);
    if (mount("/dev/disk1", "/m", "ext2", 0, NULL) || mkdir("/m/sub", 0755)) die("mount");
    close(open("/m/sub/x", O_CREAT | O_RDWR, 0644));
    for (i = 0; i <= OPENERS; i++) {
        if (!fork()) {
            if (i < OPENERS) opener();
            unmounter();
        }
    }
    sleep(2);
    s->stop = 1;
    while (wait(&st) > 0) if (st) die("a child's end");
    printf("OPENED: %ld unmounts, %ld with the volume still in use; %ld refused; %ld opens, %ld with the path lost\n",
           s->unmounts, s->kept, s->busy, s->opens, s->lost);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 1;
}
