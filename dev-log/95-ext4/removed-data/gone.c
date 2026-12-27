/* gone.c: the init of a guest in which files are made, replaced and removed
 * while the volume is synced over and over, for gone.py to look at what a cut of
 * the power would leave. Every file is written once, before it gets its name,
 * and each of its sectors names the file and the sector, so that one with other
 * bytes than its own shows by itself. The kernel's line says how:
 *
 *   g.fs=TYPE   the type of the volume, ext4 unless given
 *   g.time=N    tenths of a second, 20 unless given
 *   g.cut=1     of three files with a name one is cut to half its length or
 *               less, and one is written anew in its place, as another file;
 *               every eleventh gets a hole, where the volume's type has holes
 *   g.rounds=N  no such programs: a file of 1 MiB is written, cut to 1 KiB and
 *               the volume synced, N times, so that the bytes the disk gets
 *               tell whether the data of the blocks cut off was written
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
#define ANEW   (1u << 23) /* in the number of a file written in another's place */
#define HOLED  11         /* a file whose number leaves 4 at this may have a hole */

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

/* Cut the file at `path`, which has just got its name and whose data a commit
 * may be waiting for: to half its length, by another file written in its place,
 * or with a hole that leaves its first and last blocks. The new end is on a
 * boundary of 4 KiB: inside a block the zeros behind it may reach the disk
 * before the new length does, as on Linux, and would look like a fault. */
static void cut(const char *path, uint32_t file, uint32_t i)
{
    uint32_t size = size_of(file);

    if (file % HOLED == 4 && size >= 3 * 4096) {
        int fd = open(path, O_RDWR);

        if (fd < 0 || (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096,
                                 size - 2 * 4096) != 0 &&
                       errno != EOPNOTSUPP) ||
            close(fd) != 0) {
            bad("a hole");
        }
    } else if (i % 3 == 1) {
        if (truncate(path, size / 2 & ~4095u) != 0) {
            bad("a cut");
        }
    } else if (i % 3 == 2) {
        make(path, file | ANEW);
    }
}

/* `g.rounds`: the same file written, cut and synced `rounds` times. */
static void alone(int dir, uint32_t rounds)
{
    uint32_t r, i, k;

    for (r = 1; r <= rounds; r++) {
        int fd = open("/a/cut", O_RDWR | O_CREAT | O_TRUNC, 0644);

        for (k = 0; k < 1024 / MOST; k++) {
            for (i = 0; i < MOST * 2; i++) {
                page[i].magic = 0x454E4F47;
                page[i].file = r;
                page[i].at = k * MOST * 2 + i;
            }
            if (fd < 0 || write(fd, page, sizeof(page)) != (ssize_t)sizeof(page)) {
                bad("/a/cut");
            }
        }
        if (close(fd) != 0 || truncate("/a/cut", 1024) != 0 || syncfs(dir) != 0) {
            bad("a round");
        }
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

static void maker(uint32_t me, int cuts)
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
        if (cuts && i % 7 != 0 && (i % 3 != 0 || file % HOLED == 4)) {
            cut(b, file, i);
            has[slot] = 0;
        }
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
    uint32_t n = 0, i, rounds;
    long end;
    int fd, cuts;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    p = strstr(line, "g.fs=");
    sscanf(p ? p + 5 : "ext4", "%15s", type);
    p = strstr(line, "g.time=");
    end = p ? atoi(p + 7) : 20;
    cuts = strstr(line, "g.cut=1") != NULL;
    p = strstr(line, "g.rounds=");
    rounds = p ? (uint32_t)atoi(p + 9) : 0;
    if (mount("/dev/disk0", "/a", type, 0, NULL) != 0) {
        bad("mount");
    }
    fd = open("/a", O_RDONLY | O_DIRECTORY);
    if (rounds) {
        alone(fd, rounds);
        end = 0;
    }
    for (i = 0; i < MAKERS && !rounds; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            maker(i, cuts);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t);
    end += t.tv_sec * 10 + t.tv_nsec / 100000000;
    for (; !rounds && t.tv_sec * 10 + t.tv_nsec / 100000000 < end; n++) {
        if (n % 2 ? fsync(fd) != 0 : syncfs(fd) != 0) {
            bad("sync");
        }
        nanosleep(&pause_, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t);
    }
    for (i = 0; i < MAKERS && !rounds; i++) {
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
