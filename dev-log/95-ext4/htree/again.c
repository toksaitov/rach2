/*
 * again.c: as process 1 of a guest, Rach2 or Linux, whether a listing of a
 * directory without an index gives names again when the last name of a block
 * goes just before the listing comes to it. The disk has a volume of 4 KiB
 * blocks, made with `mke2fs -t ext3 -O ^dir_index`. Of the names here 67 stand
 * in block 0 and 68 in each later block, in the order they are made. one.sh
 * starts it.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NAMES 340

static const char *path(int i)
{
    static char s[80];

    snprintf(s, sizeof(s), "/mnt/d/%03d-a-name-of-fifty-two-bytes-to-fill-the-blocks-xxx", i);
    return s;
}

/** List the directory, a name a call, and remove the last name of block
 * `block` once the one before it was given. */
static void list(int block)
{
    int fd = open("/mnt/d", O_RDONLY | O_DIRECTORY), last = 66 + block * 68, i, twice = 0, lost = 0;
    char entry[96] __attribute__((aligned(8)));
    static char given[NAMES];

    memset(given, 0, sizeof(given));
    while (syscall(SYS_getdents64, fd, entry, 80) > 0) {
        if (entry[19] == '.') {
            continue;
        }
        i = atoi(entry + 19);
        given[i]++;
        if (i == last - 1 && given[i] == 1 && unlink(path(last)) != 0) {
            printf("again: %s\n", strerror(errno));
        }
    }
    for (i = 0; i < NAMES; i++) {
        twice += given[i] > 1;
        lost += given[i] == 0 && access(path(i), F_OK) == 0;
    }
    close(fd);
    printf("again: the last name of block %d goes: %d names twice, %d not at all\n", block, twice,
           lost);
}

int main(void)
{
    int console, fd, i;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        dup2(console, 1);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/virtio_blk.ko", O_RDONLY);
    if (fd >= 0) {
        syscall(SYS_finit_module, fd, "", 0);
    }
    if (mount(fd >= 0 ? "/dev/vdb" : "/dev/disk1", "/mnt", "ext3", 0, NULL) != 0) {
        printf("again: %s\n", strerror(errno));
    }
    mkdir("/mnt/d", 0755);
    for (i = 0; i < NAMES; i++) {
        close(open(path(i), O_CREAT | O_WRONLY, 0644));
    }
    for (i = 1; i < 5; i++) {
        list(i);
    }
    umount("/mnt");
    reboot(RB_POWER_OFF);
    return 0;
}
