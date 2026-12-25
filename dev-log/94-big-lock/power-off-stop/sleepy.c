/* sleepy.c: process 1 of a guest whose processors go idle between the disk's
 * requests: four processes write a block to files of their own on an ext2 disk,
 * sync it, and sleep for 0 to 400 us, 1,200 times each; then the disk is
 * unmounted and the machine powered off. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(void)
{
    static char block[4096];
    char name[32];
    int p, i, fd, status, bad = 0;

    mount("none", "/dev", "devtmpfs", 0, NULL);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, "") != 0) {
        perror("sleepy: mount");
    }
    for (p = 0; p < 4; p++) {
        if (fork() == 0) {
            unsigned seed = (unsigned)p + 1;
            snprintf(name, sizeof(name), "/mnt/f%d", p);
            fd = open(name, O_CREAT | O_RDWR, 0600);
            for (i = 0; i < 1200; i++) {
                struct timespec t = {0, rand_r(&seed) % 400000};
                if (pwrite(fd, block, sizeof(block), (off_t)(i % 64) * 4096) != sizeof(block) || fdatasync(fd) != 0) {
                    _exit(1);
                }
                nanosleep(&t, NULL);
            }
            _exit(0);
        }
    }
    while (wait(&status) > 0) {
        bad += status != 0;
    }
    printf("sleepy: 4800 synced writes, %d of 4 failed, unmount %d\n", bad, umount("/mnt"));
    fflush(stdout);
    sync();
    return reboot(RB_POWER_OFF);
}
