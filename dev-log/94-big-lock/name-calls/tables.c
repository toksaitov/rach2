/*
 * tables.c: as process 1 of a guest, names of /dev and /sys that come and go
 * while three other processes look the same names up without a pause.
 *
 * One process makes a directory with a directory and a link in it under /dev, and
 * a network device through /dev/net/tun, and takes both away again. After each
 * change it asks for each name itself: a name that has just come must be
 * there, one that has just gone must not, and a link must have the text of
 * this round. The others keep the names in the name cache, which must answer
 * none of them from before the change.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

/* What <linux/if_tun.h> defines. */
struct tun_req {
    char name[16];
    short flags;
    char rest[22];
};
#define TUNSETIFF _IOW('T', 202, int)
#define TUN_TAP   0x1002 /* IFF_TAP | IFF_NO_PI */

#define SECONDS 3
#define READERS 3

static long wrong, checks;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void want(const char *what, const char *path, int got, int expect)
{
    checks++;
    if (got != expect && wrong++ < 12) {
        printf("tables: %s %s: %d, not %d\n", what, path, got, expect);
    }
}

/* The answer of a call on `path`: 0 or the error. */
static int by_stat(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 ? 0 : errno;
}
static int by_open(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0) {
        return errno;
    }
    close(fd);
    return 0;
}

#define NAMES 9
#define TAP   3 /* the first name of the network device */
#define KEYS  6 /* the first name of the keyboard */

/* The names, `event` that of the keyboard the host plugs in and out. */
static void names(int event, char path[NAMES][64])
{
    snprintf(path[0], 64, "/dev/t");
    snprintf(path[1], 64, "/dev/t/dir");
    snprintf(path[2], 64, "/dev/t/link");
    snprintf(path[3], 64, "/sys/class/net/tap7");
    snprintf(path[4], 64, "/sys/class/net/tap7/mtu");
    snprintf(path[5], 64, "/sys/class/net/tap7/address");
    snprintf(path[6], 64, "/dev/input/event%d", event);
    snprintf(path[7], 64, "/sys/dev/char/13:%d", 64 + event);
    snprintf(path[8], 64, "/sys/dev/char/13:%d/uevent", 64 + event);
}

static void reader(int event)
{
    char path[NAMES][64], text[256];
    int i;

    names(event, path);
    for (;;) {
        for (i = 0; i < NAMES; i++) {
            by_stat(path[i]);
            access(path[i], F_OK);
            by_open(path[i]);
            readlink(path[i], text, sizeof(text));
        }
    }
}

/* A new network device tap7, which goes with its descriptor: that, or -1. */
static int device_make(void)
{
    struct tun_req r;
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);

    memset(&r, 0, sizeof(r));
    strcpy(r.name, "tap7");
    r.flags = TUN_TAP;
    if (fd >= 0 && ioctl(fd, TUNSETIFF, &r) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Whether /dev/input lists event `event`, which asks no name cache. */
static int listed(int event)
{
    DIR *d = opendir("/dev/input");
    struct dirent *e;
    char name[32];
    int found = 0;

    snprintf(name, sizeof(name), "event%d", event);
    while (d && (e = readdir(d)) != NULL) {
        found |= strcmp(e->d_name, name) == 0;
    }
    if (d) {
        closedir(d);
    }
    return found;
}

/* Follow the keyboard: each of its names must come and go with the list of
 * /dev/input, within a tenth of a second. Returns the changes seen. */
static int follow(int event, char path[NAMES][64], double until)
{
    int i, was = listed(event), changes = 0, is;
    double by;

    while (now() < until) {
        is = listed(event);
        if (is == was) {
            usleep(500);
            continue;
        }
        was = is;
        changes++;
        for (i = KEYS; i < NAMES; i++) {
            for (by = now() + 0.1; (by_stat(path[i]) == 0) != is && now() < by;) {
            }
            want(is ? "the plugged" : "the unplugged", path[i], by_stat(path[i]), is ? 0 : ENOENT);
        }
    }
    return changes;
}

int main(void)
{
    char path[NAMES][64], text[64], got[64];
    pid_t pid[READERS];
    long rounds = 0;
    double end;
    int i, fd, event = 0, changes;

    mkdir("/dev", 0755);
    mkdir("/sys", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (listed(event)) {
        event++;
    }
    names(event, path);
    fd = device_make();
    printf("tables: a network device: %d\n", fd);
    for (i = TAP; i < KEYS; i++) {
        want("with it", path[i], by_stat(path[i]), 0);
    }
    close(fd);
    for (i = 0; i < READERS; i++) {
        if ((pid[i] = fork()) == 0) {
            reader(event);
        }
    }
    for (end = now() + SECONDS; now() < end; rounds++) {
        want("mkdir", path[0], mkdir(path[0], 0755) ? errno : 0, 0);
        want("stat of the new", path[0], by_stat(path[0]), 0);
        want("stat before it is made", path[1], by_stat(path[1]), ENOENT);
        want("mkdir", path[1], mkdir(path[1], 0700) ? errno : 0, 0);
        want("stat of the new", path[1], by_stat(path[1]), 0);
        want("open of the new", path[1], by_open(path[1]), 0);
        snprintf(text, sizeof(text), "to%ld", rounds);
        want("symlink", path[2], symlink(text, path[2]) ? errno : 0, 0);
        i = readlink(path[2], got, sizeof(got) - 1);
        got[i > 0 ? i : 0] = '\0';
        want("the link's text", got, strcmp(got, text), 0);
        fd = device_make();
        for (i = TAP; fd >= 0 && i < KEYS; i++) {
            want("stat of the new", path[i], by_stat(path[i]), 0);
            want("open of the new", path[i], by_open(path[i]), 0);
            want("access of the new", path[i], access(path[i], F_OK) ? errno : 0, 0);
        }
        if (fd >= 0) {
            close(fd);
        }
        for (i = TAP; fd >= 0 && i < KEYS; i++) {
            want("stat of the gone", path[i], by_stat(path[i]), ENOENT);
            want("open of the gone", path[i], by_open(path[i]), ENOENT);
            want("readlink of the gone", path[i], readlink(path[i], got, 60) < 0 ? errno : 0,
                 ENOENT);
        }
        want("rmdir", path[1], rmdir(path[1]) ? errno : 0, 0);
        want("stat of the gone", path[1], by_stat(path[1]), ENOENT);
        want("unlink", path[2], unlink(path[2]) ? errno : 0, 0);
        want("rmdir", path[0], rmdir(path[0]) ? errno : 0, 0);
        want("stat of the gone", path[0], by_stat(path[0]), ENOENT);
    }
    printf("tables: %ld rounds, %ld answers, %ld wrong\n", rounds, checks, wrong);
    printf("tables: plug event%d\n", event);
    changes = follow(event, path, now() + 6);
    printf("tables: %d changes of the keyboard, %ld answers, %ld wrong\n", changes, checks, wrong);
    for (i = 0; i < READERS; i++) {
        kill(pid[i], SIGKILL);
        waitpid(pid[i], NULL, 0);
    }
    printf("tables: done\n");
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
