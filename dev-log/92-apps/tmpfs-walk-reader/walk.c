/* Exercise ordinary tmpfs name operations on four processors in a guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** Report a failed guest operation and end the process. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "walk: %s: %s\n", what, strerror(errno));
        _exit(1);
    }
}

/** Create a file holding one byte, then close it. */
static void make_file(const char *name)
{
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);

    check(fd >= 0, "open");
    check(write(fd, "a", 1) == 1, "write");
    check(close(fd) == 0, "close");
}

/** Open a file and check its contents. */
static void read_file(const char *name)
{
    char byte;
    int fd = open(name, O_RDONLY);

    check(fd >= 0, "open for read");
    check(read(fd, &byte, 1) == 1 && byte == 'a', "read");
    check(close(fd) == 0, "close");
}

/** Read the shared tree and change names in the worker's own directory. */
static void worker(int index)
{
    char name[32], target[32];
    struct stat st;
    unsigned long count = 0;
    time_t start = time(NULL), next = start + 10;

    snprintf(name, sizeof(name), "/walk/w%d", index);
    check(mkdir(name, 0700) == 0 && chdir(name) == 0, "worker directory");
    do {
        read_file("/walk/shared/./sub/../file");
        read_file("/walk/link");
        check(readlink("/walk/link", target, sizeof(target)) == 11 &&
                  memcmp(target, "shared/file", 11) == 0, "readlink");
        check(stat("/walk/shared/file", &st) == 0 && st.st_size == 1, "stat");
        check(access("/walk/shared/file", R_OK) == 0, "access");
        make_file("old");
        check(rename("old", "new") == 0, "rename");
        read_file("new");
        check(unlink("new") == 0, "unlink");
        check(mkdir("empty", 0700) == 0 && rmdir("empty") == 0, "rmdir");
        count++;
        if (time(NULL) >= next) {
            printf("walk: worker %d: %lu rounds\n", index, count);
            next += 10;
        }
    } while (time(NULL) - start < 120);
    check(chdir("/") == 0 && rmdir(name) == 0, "worker cleanup");
    printf("walk: worker %d: done: %lu rounds\n", index, count);
    _exit(0);
}

/** Mount a scratch tmpfs, run the workers and power off the guest. */
int main(void)
{
    pid_t children[4];
    int i, status, failed = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    check(mkdir("/walk", 0755) == 0, "mkdir /walk");
    check(mount("tmpfs", "/walk", "tmpfs", 0, "size=16m") == 0, "mount");
    check(mkdir("/walk/shared", 0755) == 0, "mkdir shared");
    check(mkdir("/walk/shared/sub", 0755) == 0, "mkdir sub");
    make_file("/walk/shared/file");
    check(symlink("shared/file", "/walk/link") == 0, "symlink");
    for (i = 0; i < 4; i++) {
        children[i] = fork();
        if (children[i] == 0)
            worker(i);
        check(children[i] > 0, "fork");
    }
    for (i = 0; i < 4; i++) {
        if (waitpid(children[i], &status, 0) != children[i] || status != 0)
            failed = 1;
    }
    if (umount("/walk") != 0)
        failed = 1;
    printf("walk: %s\n", failed ? "FAIL" : "OK");
    reboot(RB_POWER_OFF);
    return failed;
}
