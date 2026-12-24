/*
 * answers: two faults that one thread meets, with nothing beside it. The close
 * of a partition let go of the reservation that a writer of its whole disk had,
 * and a stick pulled with swap on it left its disk's record to the next stick.
 * Run as init by guest.py; powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <time.h>
#include <unistd.h>

static void ms(int n)
{
    struct timespec t = {n / 1000, (n % 1000) * 1000000L};

    nanosleep(&t, 0);
}

/* The errno of a call that answered `rc`, or 0. */
static int err(long rc) { return rc < 0 ? errno : 0; }

/* Ask the host for `command`, twice, since a line of the kernel's log may cut
 * one of the two short of its `;`. The answer to the second is an error. */
static void ask(const char *command)
{
    printf("HOST: %s;\nHOST: %s;\n", command, command);
    fflush(stdout);
}

/* The size in sectors of disk `n`, or 0 for none. */
static long size_of(int n)
{
    char path[64];
    long size = 0;
    FILE *f;

    snprintf(path, sizeof(path), "/sys/block/disk%d/size", n);
    f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%ld", &size) != 1) {
            size = 0;
        }
        fclose(f);
    }
    return size;
}

/* Wait until disk 6 or 7 has `size` sectors, and return its number, or 0. */
static int waited(long size)
{
    int i, n;

    for (i = 0; i < 6000; i++) {
        for (n = 6; n < 8; n++) {
            if (size_of(n) == size) {
                return n;
            }
        }
        ms(1);
    }
    return 0;
}

int main(void)
{
    int whole, part, again, on, off, next, i;

    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    if (waited(131072) != 6) {
        printf("answers: no stick\n");
    }
    ms(300);
    whole = open("/dev/disk6", O_RDWR);
    printf("answers: disk6 opened to write: %d\n", err(whole));
    part = open("/dev/disk6p1", O_RDWR);
    printf("answers: disk6p1 opened to write beside it, and closed: %d\n", err(part));
    if (part >= 0) {
        close(part);
    }
    again = open("/dev/disk6", O_RDWR);
    printf("answers: disk6 opened to write by another: %d\n", err(again));
    close(whole);
    if (again >= 0) {
        close(again);
    }

    on = err(swapon("/dev/disk6p1", 0));
    ask("device_del us");
    for (i = 0; i < 6000 && size_of(6) == 131072; i++) {
        ms(1);
    }
    ms(300);
    ask("device_add usb-storage,bus=xhci.0,drive=stick2,id=us");
    next = waited(65536);
    off = err(swapoff("/dev/disk6p1"));
    printf("answers: swap on disk6p1: %d; the stick pulled, the next is disk%d; swap off: %d\n", on,
           next, off);
    printf("answers: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
