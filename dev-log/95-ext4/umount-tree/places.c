/* places: process 1 of a guest whose kernel, made with places.patch, refuses
 * the caller of prctl(0x7277) every request for memory for a time that begins
 * once its rename has changed the names: where the tables of mounts and
 * getcwd(3) then put a bind below the renamed directory, and a tmpfs below the
 * bind, on tmpfs, ext4 and FAT. Linux refuses nothing and is the control. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECOND 250 /* ticks */

static int bad;

static long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/** Whether `file` lists `want`, a mount point, in its field number `field`. */
static int listed(const char *file, int field, const char *want)
{
    static char line[4096];
    FILE *f = fopen(file, "r");
    int found = 0, i;

    while (f && !found && fgets(line, sizeof line, f)) {
        char *s = strtok(line, " \n");

        for (i = 1; s && i < field; i++) {
            s = strtok(NULL, " \n");
        }
        found = s && !strcmp(s, want);
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/** Print what the tables and the working directory `at/NAME/b` say while the
 * renamed directory is `at/c`, for the case `how`. */
static void look(const char *how, const char *at)
{
    char want[128], below[128], cwd[256];
    long t = now();
    int info, mounts, sub, here;

    snprintf(want, sizeof want, "%s/c/b", at);
    snprintf(below, sizeof below, "%s/c/b/sub", at);
    info = listed("/proc/self/mountinfo", 5, want);
    mounts = listed("/proc/self/mounts", 2, want);
    sub = listed("/proc/self/mountinfo", 5, below);
    here = getcwd(cwd, sizeof cwd) && !strcmp(cwd, below);
    printf("PLACES %s %s: mountinfo %s, mounts %s, the mount below %s, getcwd %s, %ld ms\n", at, how,
           info ? "now" : "OLD", mounts ? "now" : "OLD", sub ? "now" : "OLD", here ? "now" : "OLD",
           now() - t);
    bad += !info + !mounts + !sub + !here;
}

/** The rename of `at/a` to `at/c` by a child that finds no memory for `ticks`
 * once it has changed the names; `kill_at` and `look_at` are in milliseconds,
 * 0 for never. */
static void turn(const char *how, const char *at, unsigned ticks, int look_at, int kill_at)
{
    char a[64], b[64], c[64], sub[64];
    long t;
    pid_t p;
    int st;

    snprintf(a, sizeof a, "%s/a", at);
    snprintf(b, sizeof b, "%s/a/b", at);
    snprintf(c, sizeof c, "%s/c", at);
    snprintf(sub, sizeof sub, "%s/a/b/sub", at);
    if (mkdir(a, 0755) || mkdir(b, 0755) || mount("/tmp/src", b, NULL, MS_BIND, NULL) ||
        mount("below", sub, "tmpfs", 0, NULL) || chdir(sub)) {
        printf("PLACES %s %s: not made: %s\n", at, how, strerror(errno));
        bad++;
        return;
    }
    fflush(stdout);
    t = now();
    p = fork();
    if (p == 0) {
        prctl(0x7277, ticks, 1, 0, 0);
        st = rename(a, c);
        prctl(0x7277, 0, 0, 0, 0);
        _exit(st == 0 ? 0 : errno);
    }
    if (look_at) {
        usleep(look_at * 1000);
        look(how, at);
        fflush(stdout);
    }
    if (kill_at) {
        usleep(kill_at * 1000);
        kill(p, SIGKILL);
    }
    waitpid(p, &st, 0);
    printf("PLACES %s %s: the rename ended with %s %d after %ld ms\n", at, how,
           WIFSIGNALED(st) ? "signal" : "error", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st),
           now() - t);
    look(how, at);
    snprintf(b, sizeof b, "%s/c/b", at);
    if (chdir("/") || umount2(b, MNT_DETACH) || rmdir(b) || rmdir(c)) {
        printf("PLACES %s %s: not removed: %s\n", at, how, strerror(errno));
        bad++;
    }
    fflush(stdout);
}

int main(void)
{
    static const char *const at[] = {"/tmp/t", "/mnt", "/fat"};
    int i, n = 3;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/tmp", 0755);
    mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    if (access("/dev/disk0", F_OK)) {
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    }
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    if (mkdir("/tmp/src", 0755) || mkdir("/tmp/src/sub", 0755) || mkdir("/tmp/t", 0755) ||
        mount("t", "/tmp/t", "tmpfs", 0, NULL)) {
        printf("PLACES setup: %s\n", strerror(errno));
        bad++;
    }
    if (mount("/dev/disk0", "/mnt", "ext4", 0, NULL) || mount("/dev/disk1", "/fat", "vfat", 0, NULL)) {
        printf("PLACES no disks: %s\n", strerror(errno)); /* Linux has its drivers in modules */
        n = 1;
    }
    for (i = 0; i < n; i++) {
        turn("short for 6 s", at[i], 6 * SECOND, 0, 0);
        turn("read while short", at[i], 2 * SECOND, 500, 0);
        turn("killed while short", at[i], 2 * SECOND, 0, 300);
    }
    printf(bad ? "PLACES FAIL (%d)\n" : "PLACES OK\n", bad);
    sync();
    reboot(RB_POWER_OFF);
    reboot(RB_AUTOBOOT);
    return 0;
}
