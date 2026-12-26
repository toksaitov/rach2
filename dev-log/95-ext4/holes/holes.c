/*
 * holes.c: as process 1 of a guest, of ours or of Linux, where lseek(2) says
 * that a file has its data and its holes, whether a copy that goes by the
 * answer is the file and as small, and when statx(2) says that a file was made.
 * run.sh starts it with a volume on the first disk and FAT32 on the second.
 *
 * Each line begins `P PLACE ROW`, so that the lines of two kernels compare. A
 * `lost` row is the one that matters: the pages that a program had stored and
 * lseek then called a hole, which a copy would have left out.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE  4096
#define SIZE  (1024 * 1024 + 100)
#define PAGES 2048

static const char *place; /* the name of the file system under test */
static char dir[64];      /* and where it is mounted */
static char block[PAGE];

/** The path of `name` there. */
static const char *at(const char *name)
{
    static char path[2][128];
    static int turn;

    turn = !turn;
    snprintf(path[turn], sizeof(path[turn]), "%s/%s", dir, name);
    return path[turn];
}

/** A new file `name` of `size` bytes, all of them a hole. */
static int hollow(const char *name, off_t size)
{
    int fd;

    unlink(at(name));
    fd = open(at(name), O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, size) != 0) {
        printf("P %s %s: %s\n", place, name, strerror(errno));
    }
    return fd;
}

/** Print the runs of data of `fd`, as SEEK_DATA and SEEK_HOLE give them. */
static void runs(const char *row, int fd)
{
    off_t data, hole = 0;
    int n = 0;

    printf("P %s %s:", place, row);
    while (n++ < 12 && (data = lseek(fd, hole, SEEK_DATA)) >= 0) {
        hole = lseek(fd, data, SEEK_HOLE);
        printf(" %lld-%lld", (long long)data, (long long)hole);
        if (hole <= data) {
            break;
        }
    }
    printf("%s\n", errno == ENXIO ? "" : " and an error");
}

/** Copy `from` as cp(1) does, by its runs of data, and compare the two. */
static void copy(const char *row, int from)
{
    static char a[PAGE], b[PAGE];
    int to = hollow("copy", 0), same = 1;
    struct stat was, is;
    off_t data, hole = 0, i;
    ssize_t n;

    fstat(from, &was);
    while ((data = lseek(from, hole, SEEK_DATA)) >= 0) {
        hole = lseek(from, data, SEEK_HOLE);
        for (i = data; i < hole; i += n) {
            n = pread(from, a, hole - i < PAGE ? hole - i : PAGE, i);
            if (n <= 0 || pwrite(to, a, n, i) != n) {
                printf("P %s %s: the copy failed\n", place, row);
                break;
            }
        }
    }
    ftruncate(to, was.st_size);
    for (i = 0; i < was.st_size; i += PAGE) {
        n = pread(from, a, PAGE, i);
        same &= n > 0 && pread(to, b, PAGE, i) == n && memcmp(a, b, n) == 0;
    }
    fsync(to);
    fstat(to, &is);
    printf("P %s %s: the copy is %s, %s\n", place, row, same ? "the file" : "ANOTHER FILE",
           is.st_blocks * 512 < was.st_size / 2 ? "small" : "of the full size");
    close(to);
}

/** The answers at the edges, and the offset that a refused seek leaves. */
static void edges(int fd)
{
    static const off_t from[] = {-1, 0, 65536, 65537, 70000, SIZE - 1, SIZE, SIZE + 1};
    unsigned i;
    int k;

    for (k = 0; k < 2; k++) {
        printf("P %s %s from:", place, k ? "hole" : "data");
        for (i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
            off_t got;

            lseek(fd, 7, SEEK_SET);
            got = lseek(fd, from[i], k ? SEEK_HOLE : SEEK_DATA);
            if (got < 0) {
                printf(" %s%s", errno == ENXIO ? "ENXIO" : strerror(errno),
                       lseek(fd, 0, SEEK_CUR) == 7 ? "" : " AND MOVED");
            } else {
                printf(" %lld%s", (long long)got, lseek(fd, 0, SEEK_CUR) == got ? "" : "?");
            }
        }
        printf("\n");
    }
}

/** The files a row each: what was written, mapped, set aside and punched. */
static void files(void)
{
    int fd = hollow("f", SIZE), drop, i;
    char *map;

    runs("empty", fd);
    pwrite(fd, block, PAGE, 65536);
    pwrite(fd, block, 10, 700000);
    runs("written", fd);
    edges(fd);
    copy("written", fd);
    fsync(fd);
    runs("synced", fd);
    drop = open("/proc/sys/vm/drop_caches", O_WRONLY);
    write(drop, "3", 1);
    close(drop);
    runs("read anew", fd);
    close(fd);

    fd = hollow("m", SIZE);
    map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map != MAP_FAILED) {
        map[5 * PAGE + 9] = 1;
        map[200 * PAGE] = 1;
        runs("mapped", fd);
        copy("mapped", fd);
        map[90 * PAGE] = 1;
        munmap(map, SIZE);
        close(fd);
        fd = open(at("m"), O_RDONLY);
        runs("mapped and closed", fd);
    }
    close(fd);

    fd = hollow("a", 0);
    if (fallocate(fd, 0, 0, 262144) == 0) {
        runs("set aside", fd);
        pwrite(fd, block, PAGE, 131072);
        runs("set aside and written", fd);
        fsync(fd);
        runs("set aside, synced", fd);
    }
    close(fd);

    fd = hollow("p", 0);
    for (i = 0; i < 64; i++) {
        write(fd, block, PAGE);
    }
    runs("full", fd);
    if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 40960, 81920) == 0) {
        runs("punched", fd);
    }
    close(fd);

    fd = hollow("l", 5LL << 30);
    pwrite(fd, block, PAGE, (9LL << 29) + 8192);
    runs("large", fd);
    close(fd);
}

/** One program puts bytes into the pages of a hole in no order, by write(2) or
 * through a mapping, and says after each how far it came, while another syncs.
 * This one asks for each page it was told of: each must be data. */
static void lost(int mapped)
{
    volatile int *told =
        mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int fd = hollow("r", (off_t)PAGES * PAGE), i, gone = 0, late = 0;
    pid_t writer, syncer;

    writer = fork();
    if (writer == 0) {
        char *map = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

        for (i = 0; i < PAGES; i++) {
            long page = (long)i * 1021 % PAGES;

            if (mapped) {
                map[page * PAGE + 1] = 1;
            } else {
                pwrite(fd, block, 100, page * PAGE);
            }
            __sync_synchronize();
            *told = i + 1;
        }
        _exit(0);
    }
    syncer = fork();
    if (syncer == 0) {
        for (;;) {
            fdatasync(fd);
            usleep(1000);
        }
    }
    close(fd);
    fd = open(at("r"), O_RDONLY);
    for (i = 0; i < PAGES; i++) {
        off_t page = (long)i * 1021 % PAGES * PAGE;

        while (*told <= i) {
            usleep(20);
        }
        gone += lseek(fd, page, SEEK_DATA) != page;
    }
    waitpid(writer, NULL, 0);
    kill(syncer, SIGKILL);
    waitpid(syncer, NULL, 0);
    late = lseek(fd, 0, SEEK_HOLE) != (off_t)PAGES * PAGE;
    printf("P %s lost %s: %d of %d%s\n", place, mapped ? "mapped" : "written", gone, PAGES,
           late ? ", and a hole at the end" : "");
    close(fd);
    munmap((void *)told, PAGE);
}

/** The time `name` was made, as statx gives it: 1, or 0 for none. */
static int made(const char *name, struct statx_timestamp *when)
{
    struct statx sx;

    memset(&sx, 0, sizeof(sx));
    if (statx(AT_FDCWD, at(name), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) {
        printf("P %s statx %s: %s\n", place, name, strerror(errno));
        return 0;
    }
    *when = sx.stx_btime;
    return (sx.stx_mask & STATX_BTIME) != 0;
}

/** Whether `name` says that it was made between `from`, less the `slack` that a
 * type rounds by, and now. */
static const char *born(const char *name, time_t from, int slack)
{
    struct statx_timestamp t;

    if (!made(name, &t)) {
        return "unknown";
    }
    return t.tv_sec >= from - slack && t.tv_sec <= time(NULL) ? "now" : "AT ANOTHER TIME";
}

/** The time a file, a directory and a link were made, and that no change of the
 * file moves it. */
static void births(int slack)
{
    static const struct timespec old[2] = {{1000000000, 0}, {1000000000, 0}};
    struct statx_timestamp a, b;
    time_t from = time(NULL);
    int fd;

    fd = hollow("b", 0);
    mkdir(at("d"), 0755);
    symlink("b", at("s"));
    printf("P %s made: file %s, directory %s, link %s\n", place, born("b", from, slack),
           born("d", from, slack), born("s", from, slack));
    if (made("b", &a)) {
        sleep(2);
        write(fd, block, PAGE);
        fsync(fd);
        fchmod(fd, 0600);
        futimens(fd, old);
        rename(at("b"), at("c"));
        printf("P %s made: %s after a write, a mode, old times and a new name\n", place,
               made("c", &b) && a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec ? "the same"
                                                                               : "ANOTHER TIME");
    }
    close(fd);
}

/** Every row on the file system mounted at `where`. */
static void rows(const char *name, const char *where, int slack)
{
    place = name;
    snprintf(dir, sizeof(dir), "%s", where);
    files();
    lost(0);
    lost(1);
    births(slack);
}

/** The word behind `key` in the kernel's line, or `none`. */
static const char *word(const char *key, const char *none)
{
    static char line[2048];
    char *p;
    int fd = open("/proc/cmdline", O_RDONLY);
    ssize_t n = read(fd, line, sizeof(line) - 1);

    close(fd);
    line[n > 0 ? n : 0] = '\0';
    p = strstr(line, key);
    if (!p) {
        return none;
    }
    p += strlen(key);
    p[strcspn(p, " \n")] = '\0';
    return p;
}

int main(void)
{
    static const char *const dirs[] = {"/dev", "/proc", "/mnt", "/fat", "/tmp", "/over"};
    struct statx_timestamp a, b;
    int fd, linux_guest, known;
    char type[16];
    unsigned i;

    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        mkdir(dirs[i], 0755);
    }
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 1);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    memset(block, 'x', sizeof(block));
    fd = open("/virtio_blk.ko", O_RDONLY);
    linux_guest = fd >= 0;
    if (linux_guest) {
        syscall(SYS_finit_module, fd, "", 0);
    }
    snprintf(type, sizeof(type), "%s", word("holes.type=", "ext4"));
    if (mount(linux_guest ? "/dev/vda" : "/dev/disk0", "/mnt", type, 0, "") != 0) {
        printf("holes: mount: %s\n", strerror(errno));
        reboot(RB_POWER_OFF);
    }
    rows(type, "/mnt", 0);
    place = type;
    snprintf(dir, sizeof(dir), "/mnt");
    known = made("c", &a);
    umount("/mnt");
    mount(linux_guest ? "/dev/vda" : "/dev/disk0", "/mnt", type, 0, "");
    if (known) {
        printf("P %s made: %s after a mount\n", type,
               made("c", &b) && a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec ? "the same"
                                                                               : "ANOTHER TIME");
    }
    mount("none", "/tmp", "tmpfs", 0, "");
    rows("tmpfs", "/tmp", 0);
    mkdir("/mnt/low", 0755);
    mkdir("/mnt/up", 0755);
    mkdir("/mnt/work", 0755);
    snprintf(dir, sizeof(dir), "/mnt/low");
    fd = hollow("below", SIZE);
    pwrite(fd, block, PAGE, 65536);
    close(fd);
    if (mount("none", "/over", "overlay", 0,
              "lowerdir=/mnt/low,upperdir=/mnt/up,workdir=/mnt/work") == 0) {
        rows("overlay", "/over", 0);
        fd = open("/over/below", O_RDONLY);
        runs("of the lower layer", fd);
        close(fd);
    }
    if (mount(linux_guest ? "/dev/vdb" : "/dev/disk1", "/fat", "vfat", 0, "") == 0) {
        place = "vfat";
        snprintf(dir, sizeof(dir), "/fat");
        fd = hollow("f", 0);
        pwrite(fd, block, PAGE, 65536);
        runs("written", fd);
        copy("written", fd);
        close(fd);
        births(2);
        umount("/fat");
    }
    umount("/over");
    umount("/mnt");
    printf("holes: done\n");
    reboot(RB_POWER_OFF);
    return 0;
}
