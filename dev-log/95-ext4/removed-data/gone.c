/* gone.c: the init of a guest in which files are made, replaced and removed
 * while the volume is synced over and over, for gone.py to look at what a cut of
 * the power would leave. Every file is written once, before it gets its name,
 * and each of its sectors names the file and the sector, so that one with other
 * bytes than its own shows by itself. The kernel's line says how:
 *
 *   g.fs=TYPE  the type of the volume, ext4 unless given
 *   g.time=N   tenths of a second, 20 unless given
 *
 * The three programs that make files also keep files open that have lost their
 * names, and read them again. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAKERS 3
#define NAMES  24 /* of one maker */
#define OPEN   6  /* files without a name that one maker has open */
#define MOST   64 /* KiB in a file */

struct sector {
    uint32_t magic, file, at, rest[125];
};

static struct sector page[MOST * 2], got[MOST * 2];

static void bad(const char *what)
{
    printf("GONE BAD %s: %s\n", what, strerror(errno));
}

/* The bytes of file `file`, in KiB of its own. */
static uint32_t size_of(uint32_t file)
{
    return (1 + file * 2654435761u % (file % 4 == 0 ? MOST : 12)) * 1024;
}

static void make(const char *path, uint32_t file)
{
    uint32_t i, size = size_of(file);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);

    for (i = 0; i < size / 512; i++) {
        page[i].magic = 0x454E4F47;
        page[i].file = file;
        page[i].at = i;
    }
    if (fd < 0 || write(fd, page, size) != (ssize_t)size || close(fd) != 0) {
        bad(path);
    }
}

/* Whether the open file `fd` still has all the bytes of `file`. */
static void look(int fd, uint32_t file)
{
    uint32_t i, size = size_of(file);

    if (pread(fd, got, size, 0) != (ssize_t)size) {
        bad("a file without a name is short");
        return;
    }
    for (i = 0; i < size / 512; i++) {
        if (got[i].magic != 0x454E4F47 || got[i].file != file || got[i].at != i) {
            printf("GONE BAD sector %u of file %x without a name: %x of file %x\n", i, file,
                   got[i].at, got[i].file);
            return;
        }
    }
}

static void maker(uint32_t me)
{
    static uint32_t has[NAMES], open_file[OPEN];
    static int open_fd[OPEN];
    char a[64], b[64];
    uint32_t i, k;

    for (i = 1;; i++) {
        uint32_t file = (me + 1) << 24 | i, slot = i % NAMES;

        snprintf(a, sizeof(a), "/a/new-%u", me);
        snprintf(b, sizeof(b), "/a/file-%u-%u", me, slot);
        make(a, file);
        if (i % 5 == 0 && has[slot]) {
            k = i / 5 % OPEN;
            if (open_fd[k] > 0) {
                look(open_fd[k], open_file[k]);
                close(open_fd[k]);
            }
            open_fd[k] = open(b, O_RDONLY);
            open_file[k] = has[slot];
        }
        if (rename(a, b) != 0) {
            bad(b);
        }
        has[slot] = file;
        if (i % 7 == 0) {
            has[slot] = 0;
            if (unlink(b) != 0) {
                bad(b);
            }
        }
    }
}

int main(void)
{
    static char line[1024];
    char type[16] = "ext4", *p;
    struct timespec t, pause_ = {0, 3000000};
    pid_t pid[MAKERS];
    uint32_t n = 0, i;
    long end;
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    p = strstr(line, "g.fs=");
    sscanf(p ? p + 5 : "ext4", "%15s", type);
    p = strstr(line, "g.time=");
    end = p ? atoi(p + 7) : 20;
    if (mount("/dev/disk0", "/a", type, 0, NULL) != 0) {
        bad("mount");
    }
    for (i = 0; i < MAKERS; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            maker(i);
        }
    }
    fd = open("/a", O_RDONLY | O_DIRECTORY);
    clock_gettime(CLOCK_MONOTONIC, &t);
    end += t.tv_sec * 10 + t.tv_nsec / 100000000;
    for (; t.tv_sec * 10 + t.tv_nsec / 100000000 < end; n++) {
        if (n % 2 ? fsync(fd) != 0 : syncfs(fd) != 0) {
            bad("sync");
        }
        nanosleep(&pause_, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t);
    }
    for (i = 0; i < MAKERS; i++) {
        kill(pid[i], SIGKILL);
        waitpid(pid[i], NULL, 0);
    }
    close(fd);
    if (umount("/a") != 0) {
        bad("umount");
    }
    printf("GONE %u syncs\nGONE end\n", n);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
