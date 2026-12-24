/*
 * deep.c: as process 1 of a guest, the time of a call on a warm name by the
 * number of its components and by their length, so that what a call costs,
 * what a component costs and what a byte costs can be told apart, for root and
 * for another user. The least of 60 batches of 500 calls.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

enum { NOTHING, STAT, ACCESS, NOLINK, OPATH, OPEN, OPENAT, FSTAT, OPS };
static const char *const what[OPS] = {"getppid", "stat", "access", "readlink, file", "O_PATH, close",
                                      "open, close", "openat, close", "fstat"};

static void call(int op, const char *path, int fd)
{
    char text[100];
    struct stat st;

    switch (op) {
    case NOTHING:
        syscall(SYS_getppid);
        break;
    case STAT:
        syscall(SYS_stat, path, &st);
        break;
    case ACCESS:
        syscall(SYS_access, path, F_OK);
        break;
    case NOLINK:
        syscall(SYS_readlink, path, text, sizeof(text));
        break;
    case OPATH:
        syscall(SYS_close, (int)syscall(SYS_open, path, O_PATH | O_CLOEXEC));
        break;
    case OPEN:
        syscall(SYS_close, (int)syscall(SYS_open, path, O_RDONLY | O_CLOEXEC));
        break;
    case OPENAT:
        syscall(SYS_close, (int)syscall(SYS_openat, fd, path + 1, O_RDONLY | O_CLOEXEC));
        break;
    default:
        syscall(SYS_fstat, fd, &st);
    }
}

int main(void)
{
    static const int depth[] = {1, 2, 8, 8, 8}, size[] = {4, 9, 2, 9, 45};
    static const char *const text = "cdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz";
    char path[5][500];
    double least, begin;
    int i, j, d, op, fd;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fd > 2) {
        close(fd--);
    }
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
    }
    if (chroot("/mnt") != 0 || chdir("/") != 0) {
        printf("deep: no chroot\n");
    }
    for (d = 0; d < 5; d++) {
        path[d][0] = 0;
        for (i = 1; i < depth[d]; i++) {
            sprintf(path[d] + strlen(path[d]), "/%c%.*s", 'A' + d, size[d] - 1, text);
            mkdir(path[d], 0755);
        }
        strcat(path[d], "/file");
        close(open(path[d], O_CREAT | O_WRONLY, 0644));
    }
    fd = open("/", O_RDONLY | O_DIRECTORY);
    printf("deep: %-15s", "parts of bytes");
    for (d = 0; d < 5; d++) {
        printf("  %d x %2d", depth[d], size[d]);
    }
    printf("\n");
    for (op = 0; op < 2 * OPS; op++) {
        if (op == OPS) {
            printf("deep: as another user\n");
            setresuid(1000, 1000, 0);
        }
        printf("deep: %-15s", what[op % OPS]);
        for (d = 0; d < 5; d++) {
            for (least = 1e9, i = 0; i < 60; i++) {
                begin = now();
                for (j = 0; j < 500; j++) {
                    call(op % OPS, path[d], fd);
                }
                begin = (now() - begin) / 500;
                least = begin < least ? begin : least;
            }
            printf(" %7.0f", least);
        }
        printf("\n");
    }
    printf("deep: done\n");
    fflush(stdout);
    setresuid(0, 0, 0);
    if (fork() == 0) {
        _exit(0);
    }
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
