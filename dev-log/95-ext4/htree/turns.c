/*
 * turns.c: as process 1 of a guest, Rach2 or Linux, one turn of the test that
 * both keep the hashed index of one directory. turns.sh starts the turns.
 *
 * Each disk has a volume whose file `turn` counts the turns so far, and a
 * directory `d` whose names follow from that count alone. A turn finds out
 * whether the directory has those names and no other, by a look at each name
 * there can be and by a listing, and then makes the next changes from four
 * processes at once, while a fifth lists: each name that no process changes
 * must be in every listing once. Then it looks again.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NAMES     24000u /* the names there can be */
#define SAME      48u    /* the first of them share three hashes of the legacy kind */
#define TARGETS   8u     /* the files that the names are links of */
#define FIRST     30000u /* the changes of the first turn, which mostly add */
#define CHANGES   10000u /* those of each later one */
#define PROCESSES 4u
#define DISKS     8

#ifndef FS_IOC_GETFLAGS /* <linux/fs.h> */
#define FS_IOC_GETFLAGS _IOR('f', 1, long)
#endif
#define FS_INDEX_FL 0x1000

static char *name[NAMES];
static uint8_t have[NAMES];  /* 1 a link, 2 a directory */
static uint8_t moved[NAMES]; /* a change of this turn names it */
static uint8_t given[NAMES];
static uint32_t rolled;
static int faults;
static const char *volume;
static int linux_guest;

/** Report a fault, the first few of a volume in full. */
#define fault(...)                    \
    do {                              \
        if (faults++ < 8) {           \
            printf("%s: ", volume);   \
            printf(__VA_ARGS__);      \
            printf("\n");             \
        }                             \
    } while (0)

/** The next number below `n` of a row that is the same on every system. */
static uint32_t roll(uint32_t n)
{
    rolled = rolled * 1664525u + 1013904223u;
    return (uint32_t)((uint64_t)rolled * n >> 32);
}

/** Take the two words of the legacy hash, of unsigned bytes, on by `s`. */
static void legacy_go(uint32_t state[2], const char *s, uint32_t len)
{
    uint32_t i, hash;

    for (i = 0; i < len; i++) {
        hash = state[1] + (state[0] ^ (uint32_t)(uint8_t)s[i] * 7152373u);
        hash -= hash >> 31 ? 0x7FFFFFFFu : 0;
        state[1] = state[0];
        state[0] = hash;
    }
}

/** Make the end of the name `s`, whose first `n` bytes are there, so that its
 * legacy hash is `wanted`: seven bytes are tried, and the last is solved for. */
static void name_solve(char *s, uint32_t n, uint32_t wanted)
{
    uint32_t begun[2] = {0x12A3FE2Du, 0x37ABE8F9u}, state[2], tried, k, inverse = 1;

    for (k = 0; k < 5; k++) {
        inverse *= 2 - 7152373u * inverse;
    }
    legacy_go(begun, s, n);
    for (tried = 0;; tried++) {
        for (k = 0; k < 6; k++) {
            s[n + k] = (char)('A' + (tried >> k * 5 & 31u));
        }
        memcpy(state, begun, sizeof(state));
        legacy_go(state, s + n, 6);
        for (k = 1; k < 128; k++) {
            uint32_t hash = state[1] + (state[0] ^ k * 7152373u), last;

            hash -= hash >> 31 ? 0x7FFFFFFFu : 0;
            last = (hash ^ (wanted - state[0])) * inverse;
            last = last > 127 ? (hash ^ (wanted + 0x7FFFFFFFu - state[0])) * inverse : last;
            if (last > 0 && last < 128 && last != '/' && k != '/') {
                uint32_t end[2] = {begun[0], begun[1]};

                s[n + 6] = (char)k;
                s[n + 7] = (char)last;
                s[n + 8] = 0;
                legacy_go(end, s + n, 8);
                if (end[0] == wanted) {
                    return;
                }
            }
        }
    }
}

/** Make the names: number and letters, of 8 to 90 bytes and some of 250. */
static void names_make(void)
{
    static const uint32_t wanted[3] = {0x12345678u, 1u, 0x7FFFFFFEu};
    uint32_t i, n, len;
    char s[256];

    for (i = 0; i < NAMES; i++) {
        n = (uint32_t)snprintf(s, sizeof(s), "%u-", i);
        len = i % 97 == 0 || i < SAME ? 240 : n + i * 2654435761u % 83;
        for (; n < len; n++) {
            s[n] = (char)('a' + (i + n) % 26);
        }
        s[n] = 0;
        if (i < SAME) {
            name_solve(s, n, wanted[i % 3]);
        }
        name[i] = strdup(s);
    }
}

/** Do the next change of a turn, or with `dry` only note what it makes: a name goes
 * or comes, or gives its place to another of the same process. A name that is
 * there stays in `add` of 100 cases. */
static void change(uint32_t add, int dry)
{
    uint32_t i = roll(NAMES), way = roll(100), to = (i + PROCESSES) % NAMES, was = have[i];
    uint32_t kind = i % 16 == 0 ? 2 : 1;
    char target[16];
    int rc = 0;

    moved[i] = 1;
    if (was && way < 20 && !have[to]) {
        moved[to] = 1;
        rc = dry ? 0 : rename(name[i], name[to]);
        have[to] = (uint8_t)was;
        have[i] = 0;
    } else if (was && way >= add) {
        rc = dry ? 0 : was == 2 ? rmdir(name[i]) : unlink(name[i]);
        have[i] = 0;
    } else if (!was) {
        snprintf(target, sizeof(target), "../f%u", i / 16 % TARGETS);
        rc = dry ? 0 : kind == 2 ? mkdir(name[i], 0755) : link(target, name[i]);
        have[i] = (uint8_t)kind;
    }
    if (rc != 0) {
        fault("name %u, was %u, does not change: %s", i, was, strerror(errno));
    }
}

/** Make the changes of turn `turn`: those of the names of process `me`, or of
 * all with PROCESSES, dry. The row of numbers is one for each process. */
static void changes(uint32_t turn, uint32_t me)
{
    uint32_t p, k;

    for (p = 0; p < PROCESSES; p++) {
        if (me != PROCESSES && me != p) {
            continue;
        }
        rolled = turn * 7919u + p * 104729u;
        for (k = 0; k < (turn == 0 ? FIRST : CHANGES) / PROCESSES;) {
            uint32_t kept = rolled, i = roll(NAMES);

            if (i % PROCESSES == p) {
                rolled = kept;
                change(turn == 0 ? 90 : 30, me == PROCESSES);
                k++;
            }
        }
    }
}

/** List the directory by calls of `room` bytes. Each name of `must` that no
 * change of this turn names is there once, and with `whole` no other. One that
 * comes back while it is listed may be given again, but for a listing in the
 * order of the hashes, where it has the same place. Without an index Linux may
 * give any name again (../upstream.md, "Linux's ext4 lists a block again"). */
static void list(uint32_t room, const uint8_t *must, int whole)
{
    static char entries[65536] __attribute__((aligned(8)));
    int fd = open(".", O_RDONLY | O_DIRECTORY);
    uint32_t dots = 0, i, bad = 0, wrong = 0;
    int flags = 0, linear;
    struct stat st;
    long got, at;

    memset(given, 0, sizeof(given));
    while ((got = syscall(SYS_getdents64, fd, entries, room)) > 0) {
        for (at = 0; at < got; at += *(uint16_t *)(entries + at + 16)) {
            const char *s = entries + at + 19;

            i = (uint32_t)strtoul(s, NULL, 10);
            if (s[0] == '.') {
                dots++;
            } else if (i >= NAMES || strcmp(s, name[i]) != 0) {
                fault("a listing gives a name nobody made");
            } else {
                given[i] += given[i] < 2;
            }
        }
    }
    if (got < 0 || dots != 2) {
        fault("a listing ends with %s and %u dots", got < 0 ? strerror(errno) : "0", dots);
    }
    if (fstat(fd, &st) != 0 || ioctl(fd, FS_IOC_GETFLAGS, &flags) != 0) {
        fault("the flags of the directory: %s", strerror(errno));
    }
    linear = !(flags & FS_INDEX_FL) && st.st_size > st.st_blksize;
    for (i = 0; i < NAMES; i++) {
        if (whole ? given[i] != (must[i] != 0)
                  : (given[i] > 1 && !(linear && (moved[i] || linux_guest))) || (!moved[i] && given[i] != (must[i] != 0))) {
            bad++;
            wrong = i;
        }
    }
    if (bad) {
        fault("a listing by %u bytes has %u names wrong: name %u %u times, %smoved", room, bad,
              wrong, given[wrong], moved[wrong] ? "" : "not ");
    }
    close(fd);
}

/** Look for each name there can be, and list. */
static void look(const char *when)
{
    uint32_t i, bad = 0;
    struct stat st;

    for (i = 0; i < NAMES; i++) {
        int rc = lstat(name[i], &st);

        if (rc != 0 && errno != ENOENT) {
            fault("%s: name %u: %s", when, i, strerror(errno));
        }
        bad += (rc == 0) != (have[i] != 0) || (rc == 0 && S_ISDIR(st.st_mode) != (have[i] == 2));
    }
    if (bad) {
        fault("%s: %u names are found and should not be, or not found", when, bad);
    }
    list(65536, have, 1);
    list(700, have, 1);
}

/** One turn of the volume mounted here. */
static void turn(void)
{
    static uint8_t before[NAMES];
    uint32_t done = 0, i, p, lists, count = 0;
    int fd = open("turn", O_RDWR | O_CREAT, 0644), status;
    char path[8];
    pid_t lister;
    volatile uint32_t *listed = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    memset(have, 0, sizeof(have));
    if (pread(fd, &done, sizeof(done), 0) == 0) {
        for (i = 0; i < TARGETS; i++) {
            snprintf(path, sizeof(path), "f%u", i);
            close(open(path, O_CREAT | O_WRONLY, 0644));
        }
        mkdir("d", 0755);
    }
    for (i = 0; i < done; i++) {
        changes(i, PROCESSES);
    }
    if (chdir("d") != 0) {
        fault("the directory: %s", strerror(errno));
        return;
    }
    look("before");
    memcpy(before, have, sizeof(have));
    memset(moved, 0, sizeof(moved));
    changes(done, PROCESSES);
    lister = fork();
    if (lister == 0) {
        for (lists = 0; !listed[1]; lists++) {
            list(lists % 3 == 0 ? 65536 : lists % 3 == 1 ? 4096 : 700, before, 0);
            listed[0]++;
        }
        _exit(faults != 0);
    }
    for (p = 0; p < PROCESSES; p++) {
        if (fork() == 0) {
            memcpy(have, before, sizeof(have));
            changes(done, p);
            _exit(faults != 0);
        }
    }
    for (p = 0; p <= PROCESSES; p++) {
        listed[1] = p == PROCESSES;
        if (waitpid(p == PROCESSES ? lister : -1, &status, 0) > 0 && status != 0) {
            fault("a process ends with %x", (unsigned)status);
        }
    }
    look("after");
    for (i = 0; i < NAMES; i++) {
        count += have[i] != 0;
    }
    done++;
    if (pwrite(fd, &done, sizeof(done), 0) != sizeof(done) || close(fd) != 0 || chdir("/") != 0) {
        fault("the count of turns: %s", strerror(errno));
    }
    printf("%s: turn %u: %u names, %u listings beside the changes, %d faults\n", volume, done, count,
           listed[0], faults);
}

int main(void)
{
    char dev[32], where[16];
    int console, i, fd;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        dup2(console, 1);
        dup2(console, 2);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = open("/virtio_blk.ko", O_RDONLY);
    linux_guest = fd >= 0;
    if (linux_guest && syscall(SYS_finit_module, fd, "", 0) != 0) {
        printf("virtio_blk.ko: %s\n", strerror(errno));
    }
    names_make();
    for (i = 0; i < DISKS; i++) {
        snprintf(dev, sizeof(dev), linux_guest ? "/dev/vd%c" : "/dev/disk%d", linux_guest ? 'a' + i : i);
        snprintf(where, sizeof(where), "disk %d", i);
        volume = where;
        faults = 0;
        if (access(dev, F_OK) != 0) {
            break;
        }
        if (mount(dev, "/mnt", "ext3", 0, NULL) != 0 && mount(dev, "/mnt", "ext2", 0, NULL) != 0) {
            printf("%s: mount: %s\n", volume, strerror(errno));
            continue;
        }
        if (chdir("/mnt") == 0) {
            turn();
        }
        if (chdir("/") != 0 || umount("/mnt") != 0) {
            printf("%s: umount: %s\n", volume, strerror(errno));
        }
    }
    printf("turns: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
