/*
 * init.c: process 1 of the guests of this folder: mounts what the program
 * needs, runs /sbin/prog with the argument in /sbin/arg, prints the holds of
 * the big lock that began meanwhile, by entry, and powers the machine off.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

#define LINES 600

/* A line of bkl/calls: the entry, its holds, their time and its waits. */
struct entry {
    char key[80];
    long holds, held, wait;
};

static struct entry before[LINES], after[LINES];
static char text[1 << 18];

/** Read bkl/calls into `e`; the number of its lines. */
static int take(struct entry *e)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), n = 0, r, k = 0;
    char *p, *q, kind[20], number[24], name[40];
    long calls, wall;

    while (fd >= 0 && (r = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += r;
    }
    text[n] = 0;
    close(fd);
    for (p = text; (q = strchr(p, '\n')) && k < LINES; p = q + 1) {
        *q = 0;
        name[0] = 0;
        if (sscanf(p, "%19s %23s %ld %ld %ld %ld %ld %39s", kind, number, &calls, &wall,
                   &e[k].holds, &e[k].held, &e[k].wait, name) >= 7) {
            snprintf(e[k].key, sizeof(e[k].key), "%s %s %s", kind, number, name);
            k++;
        }
    }
    return k;
}

static int by_time(const void *a, const void *b)
{
    long x = ((const struct entry *)a)->held, y = ((const struct entry *)b)->held;

    return x < y ? 1 : x > y ? -1 : 0;
}

/** Print the holds between the two reads, the longest entries first. */
static void holds(int was, int is)
{
    long n = 0, us = 0;
    int i, j;

    for (i = 0; i < is; i++) {
        for (j = 0; j < was && strcmp(after[i].key, before[j].key) != 0; j++) {
        }
        if (j < was) {
            after[i].holds -= before[j].holds;
            after[i].held -= before[j].held;
            after[i].wait -= before[j].wait;
        }
        n += after[i].holds;
        us += after[i].held;
    }
    qsort(after, is, sizeof(after[0]), by_time);
    printf("HOLDS all: %ld, %ld us\n", n, us);
    for (i = 0; i < is && i < 14 && after[i].holds; i++) {
        printf("HOLDS %-26s %8ld %9ld us, waited %9ld\n", after[i].key, after[i].holds,
               after[i].held, after[i].wait);
    }
}

int main(void)
{
    char arg[64] = "";
    char *argv[] = {"prog", arg, NULL}, *envp[] = {"PATH=/sbin", NULL};
    int fd = open("/sbin/arg", O_RDONLY), status = 0, was;
    pid_t pid;

    if (fd >= 0) {
        status = read(fd, arg, sizeof(arg) - 1);
        arg[strcspn(arg, "\n")] = 0;
        close(fd);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    (void)mount("proc", "/proc", "proc", 0, NULL);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    (void)mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    was = take(before);
    pid = fork();
    if (pid == 0) {
        execve("/sbin/prog", argv, envp);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) != pid) {
    }
    holds(was, take(after));
    printf("init: status %#x\n", status);
    reboot(RB_POWER_OFF);
    return 0;
}
