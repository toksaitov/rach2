/* grow.c: process 1. Files with long names in one directory, until the kernel
 * under test ends the machine at a new block of it. */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    char name[128];
    int i, fd;

    mkdir("/mnt", 0755);
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, 0) != 0 || mkdir("/mnt/d", 0755) != 0)
        perror("GROW VOID mount");
    for (i = 0; i < 3000; i++) {
        sprintf(name, "/mnt/d/%04d-a-name-of-some-length-so-that-few-fill-a-block", i);
        fd = open(name, O_CREAT | O_WRONLY, 0644);
        if (fd < 0) {
            perror("GROW VOID open");
            break;
        }
        close(fd);
    }
    printf("GROW VOID no cut after %d names\n", i);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
