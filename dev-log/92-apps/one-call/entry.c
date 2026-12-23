/* Read the entry-to-handler-return account of one million gettid calls. */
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
#include <time.h>
#include <unistd.h>

#define LOOPS 1000000

/** Print the gettid row of the kernel's call account. */
static void account(void)
{
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");
    char line[256];

    if (!f) {
        puts("ACCOUNT unavailable");
        return;
    }
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "syscall 186 ", 12))
            fputs(line, stdout);
    fclose(f);
}

/** Measure the same user loop on each kernel. */
int main(void)
{
    int fd, i, j;
    struct timespec begin, end;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/sys", 0755) && errno != EEXIST)
        goto off;
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    fd = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    if (fd >= 0) {
        if (write(fd, "thread 1\n", 9) != 9 || close(fd))
            goto off;
    }
    for (i = 0; i < 10000; i++)
        syscall(SYS_gettid);
    for (j = 0; j < 5; j++) {
        account();
        if (clock_gettime(CLOCK_MONOTONIC, &begin))
            goto off;
        for (i = 0; i < LOOPS; i++)
            if (syscall(SYS_gettid) < 0)
                goto off;
        if (clock_gettime(CLOCK_MONOTONIC, &end))
            goto off;
        printf("ENTRY %d %.3f ns\n", j + 1,
               ((end.tv_sec - begin.tv_sec) * 1e9 + end.tv_nsec - begin.tv_nsec) / LOOPS);
        account();
    }
    puts("ENTRY DONE");
off:
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
