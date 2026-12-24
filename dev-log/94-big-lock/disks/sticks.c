/*
 * sticks: what a stick plugged for the first time does to a loop device that is
 * attached; and then sticks of two sizes in turn for SECONDS, while four
 * programs read /proc and /sys, another attaches and detaches a loop device and
 * another has the kernel read a disk's table again, each text checked.
 *
 * Run as init by guest.py, where the stick is disk 4. Powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECONDS     20
#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01

struct seen { long reads, wrong; char text[200]; };
static struct seen *seen;
static volatile int *stop;
static char buf[65536];

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static long whole(const char *path)
{
    int fd = open(path, O_RDONLY);
    long n = 0, got = 0;

    while (fd >= 0 && (got = read(fd, buf + n, sizeof(buf) - 1 - (size_t)n)) > 0) {
        n += got;
    }
    buf[n] = 0;
    if (fd >= 0) {
        close(fd);
    }
    return n;
}

static void wrong(int k, const char *what, const char *line)
{
    seen[k].wrong++;
    snprintf(seen[k].text, sizeof(seen[k].text), "%s: %.150s", what, line);
}

static int has(const char *line, const char *word)
{
    return strstr(line, word) != NULL;
}

/* The lines of /proc: a stick's all of one stick. */
static void read_disk(int k)
{
    char *line, *rest;
    int longer = -1, parts = 0, kind = 0;

    whole("/proc/disk");
    for (line = strtok_r(buf, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        if (strncmp(line, "disk 4 ", 7) == 0) {
            longer = has(line, " 131072 ");
            kind = has(line, " mbr ") ? 1 : has(line, " none ") ? 2 : 0;
            if (longer ? kind == 2 : kind == 1) {
                wrong(k, "a table of the other", line);
            }
        } else if (strncmp(line, "identity 4 ", 11) == 0 && !has(line, " removable ")) {
            wrong(k, "a stick that is fixed", line);
        } else if (strncmp(line, "part 4 ", 7) == 0) {
            parts++;
        }
    }
    if (longer >= 0 && parts != (longer && kind == 1)) {
        wrong(k, "partitions", kind ? "a table read" : "none read");
    }
}

static void read_partitions(int k)
{
    char *line, *rest;
    int longer = -1;

    whole("/proc/partitions");
    for (line = strtok_r(buf, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        if (has(line, " disk4p") && (longer != 1 || !has(line, " 32768 disk4p1"))) {
            /* The row of a disk and its partition's are of two moments. */
            if (!has(line, " 32768 disk4p1")) {
                wrong(k, "a partition", line);
            }
        } else if (has(line, " disk4")) {
            longer = has(line, " 65536 ");
            if (!longer && !has(line, " 32768 ")) {
                wrong(k, "a size", line);
            }
        }
    }
}

static void read_usb(int k)
{
    char *line, *rest;

    whole("/proc/usb");
    for (line = strtok_r(buf, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        if (has(line, " ready ") && !has(line, " 131072 sectors 1 parts") &&
            !has(line, " 65536 sectors 0 parts")) {
            wrong(k, "a stick", line);
        }
    }
}

/* Every name and text under `path`. */
static long tree(const char *path, int depth)
{
    char at[512], to[256];
    struct dirent *e;
    struct stat st;
    DIR *d = opendir(path);
    long n = 0;

    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(at, sizeof(at), "%s/%s", path, e->d_name);
        if (lstat(at, &st) == 0) {
            n++;
            if (S_ISDIR(st.st_mode) && depth) {
                n += tree(at, depth - 1);
            } else if (S_ISLNK(st.st_mode)) {
                (void)!readlink(at, to, sizeof(to));
            } else {
                whole(at);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    return n;
}

static void loops(int k)
{
    int file = open("/t/b", O_RDWR), fd = open("/dev/loop1", O_RDWR);

    if (ioctl(fd, LOOP_SET_FD, file) != 0) {
        wrong(k, "LOOP_SET_FD", strerror(errno));
    }
    whole("/sys/block/loop1/loop/backing_file");
    if (strcmp(buf, "/t/b\n") != 0) {
        wrong(k, "backing_file", buf);
    }
    whole("/proc/loop");
    if (!has(buf, "loop1 4194304 rw writes 0 syncs 0 /t/b\n")) {
        wrong(k, "/proc/loop", buf);
    }
    if (ioctl(fd, LOOP_CLR_FD, 0) != 0) {
        wrong(k, "LOOP_CLR_FD", strerror(errno));
    }
    close(file);
    close(fd);
}

static void rescans(int k)
{
    int fd = open("/dev/disk0", O_RDONLY);

    if (ioctl(fd, BLKRRPART, 0) != 0) {
        wrong(k, "BLKRRPART", strerror(errno));
    }
    close(fd);
    whole("/sys/block/disk0/disk0p2/size");
    if (strcmp(buf, "32768\n") != 0) {
        wrong(k, "disk0p2", buf);
    }
    ms(1);
}

static const char *const kinds[] = {"/proc/disk", "/proc/partitions", "/proc/usb",
                                    "all of /sys/block", "a loop's ioctls", "BLKRRPART"};
#define KINDS 6

static void work(int k)
{
    while (!*stop) {
        switch (k) {
        case 0: read_disk(k); break;
        case 1: read_partitions(k); break;
        case 2: read_usb(k); break;
        case 3: tree("/sys/block", 2); break;
        case 4: loops(k); break;
        default: rescans(k); break;
        }
        seen[k].reads++;
    }
    _exit(0);
}

/* Ask the host for `command`, twice, since a line of the kernel's log may cut
 * one of the two short of its `;`. The answer to the second is an error. */
static void ask(const char *command)
{
    printf("HOST: %s;\nHOST: %s;\n", command, command);
    fflush(stdout);
}

/* Plug the stick NAME, or pull the one there for NULL, and wait until its size
 * is there, or it is gone: 0, or -1. */
static int stick(const char *name, const char *size)
{
    char command[80];
    int i;

    for (i = 0; i < 5000; i++) {
        if (i % 250 == 0) {
            snprintf(command, sizeof(command), "device_add usb-storage,bus=xhci.0,drive=%s,id=us",
                     name ? name : "");
            ask(name ? command : "device_del us");
        }
        if (!name) {
            /* Its number is free once nothing holds it, and QEMU gives the
             * drive back a moment later. */
            whole("/proc/usb");
            if (access("/sys/block/disk4", F_OK) != 0 && !has(buf, "closing")) {
                ms(50);
                return 0;
            }
        } else if (whole("/sys/block/disk4/size") > 0 && strcmp(buf, size) == 0) {
            return 0;
        }
        ms(1);
    }
    return -1;
}

int main(void)
{
    struct { unsigned short family, pad; unsigned pid, groups; } at = {16, 0, 0, 1};
    int fd, file, k, turns = 0, count = 0, st;
    pid_t p[KINDS];
    time_t end;
    char event[4096], *line;
    ssize_t n;

    mkdir("/t", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    file = open("/t/a", O_CREAT | O_RDWR, 0600);
    (void)!ftruncate(file, 4 << 20);
    close(open("/t/b", O_CREAT | O_RDWR, 0600));
    (void)!truncate("/t/b", 4 << 20);
    fd = open("/dev/loop0", O_RDWR);
    if (ioctl(fd, LOOP_SET_FD, file) != 0) {
        printf("sticks: LOOP_SET_FD: %s\n", strerror(errno));
    }
    ms(500);
    fd = socket(16, SOCK_DGRAM | SOCK_NONBLOCK, 15);
    bind(fd, (struct sockaddr *)&at, sizeof(at));
    if (stick("stick", "131072\n") != 0) {
        printf("sticks: no stick\n");
    }
    ms(500);
    while ((n = recv(fd, event, sizeof(event) - 1, 0)) > 0) {
        event[n] = 0;
        count += has(event, "loop0");
    }
    close(fd);
    printf("sticks: a first stick: %d uevents of loop0, which nobody touched\n", count);
    seen = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    stop = (volatile int *)(seen + KINDS);
    fflush(stdout);
    for (k = 0; k < KINDS; k++) {
        p[k] = fork();
        if (p[k] == 0) {
            work(k);
        }
    }
    for (end = time(NULL) + SECONDS; time(NULL) < end; turns++) {
        if (stick(NULL, NULL) != 0 ||
            stick(turns & 1 ? "stick" : "stick2", turns & 1 ? "131072\n" : "65536\n") != 0) {
            printf("sticks: turn %d: not there\n", turns);
            break;
        }
    }
    *stop = 1;
    for (k = 0; k < KINDS; k++) {
        waitpid(p[k], &st, 0);
        printf("sticks: %-18s %7ld times, %ld wrong %s%s\n", kinds[k], seen[k].reads, seen[k].wrong,
               seen[k].text, WIFEXITED(st) ? "" : " KILLED");
    }
    mkdir("/g", 0755);
    mount("g", "/g", "debugfs", 0, "");
    whole("/g/bkl/calls");
    for (line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        if (has(line, "kueventd") || has(line, "usb-storage")) {
            printf("sticks: bkl/calls: %s\n", line);
        }
    }
    printf("sticks: end, %d sticks\n", turns);
    reboot(RB_POWER_OFF);
    return 0;
}
