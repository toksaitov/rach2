/*
 * leave: a process removes a file it has open on each of four volumes and closes
 * it 30 ms later, while another powers the machine off. Run as init by guest.py:
 * a kernel whose shutdown waits for a last put on its way leaves the ext2
 * volumes clean, and one that does not says `removed but open`.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define VOLUMES 4

/* The root, which is mounted already, and a volume of each type. */
static const char *const dev[] = {NULL, "/dev/disk2", "/dev/disk3", "/dev/disk5"};
static const char *const at[] = {"", "/b", "/c", "/d"};
static const char *const type[] = {NULL, "ext2", "vfat", "exfat"};

int main(void)
{
    static const struct timespec soon = {0, 30000000};
    static char data[32768];
    volatile int *gone = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char path[16];
    int k, fd[VOLUMES];

    for (k = 1; k < VOLUMES; k++) {
        mkdir(at[k], 0755);
        if (mount(dev[k], at[k], type[k], 0, "") != 0) {
            printf("leave: mount %s: %s\n", dev[k], strerror(errno));
        }
    }
    if (fork() == 0) {
        for (k = 0; k < VOLUMES; k++) {
            snprintf(path, sizeof(path), "%s/f", at[k]);
            fd[k] = open(path, O_CREAT | O_RDWR, 0644);
            if (write(fd[k], data, sizeof(data)) != sizeof(data) || unlink(path) != 0) {
                printf("leave: %s: %s\n", path, strerror(errno));
            }
        }
        *gone = 1;
        nanosleep(&soon, NULL);
        for (k = 0; k < VOLUMES; k++) {
            close(fd[k]);
        }
        for (;;) {
            pause();
        }
    }
    while (!*gone) {
        usleep(1000);
    }
    printf("leave: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
