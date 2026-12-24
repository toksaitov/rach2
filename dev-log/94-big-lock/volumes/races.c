/*
 * races: each race on the claims, the opens and the scans of the disks, the
 * loop devices, the staging buffer, a disk's position, the mounts' flags, the
 * check of a FAT volume, the release of a mapped file and the names of tmpfs,
 * forced once, on a kernel with the holds of hold.py.
 *
 * Run as init by guest.py, with a word on the kernel's line: `race.off` forces
 * each without its protection, `race.on` with it, and `race.crash` the one that
 * stops the kernel without its protection. Powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_STATUS64 0x4C04
#define LOOP_GET_STATUS64 0x4C05
#define LOOP_CLR_FD       0x4C01

/* What the processes tell each other. */
struct told {
    volatile int done, ready, over, fin;
    volatile long a, b, c;
};
static struct told *told;
static int wrongs, met, unmet, off, scan_fd;
static int carried = -1; /* a descriptor for the rival alone */

static long ctl(int cmd, long bits, long spot, long nth)
{
    return prctl(0x52414346, cmd, bits, spot, nth);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static long whole(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    long n = 0, got = 0;

    while (fd >= 0 && (got = read(fd, buf + n, cap - 1 - (size_t)n)) > 0) {
        n += got;
    }
    buf[n] = 0;
    if (fd >= 0) {
        close(fd);
    }
    return n;
}

/* Wait until the other side has made its call, or the hold must have ended. */
static void rest(volatile int *flag)
{
    int i;

    for (i = 0; !*flag && i < 3000; i++) {
        ms(1);
    }
}

/* Run `held`, stopped at `spot`, and `rival`, once it stands there: 1 when the
 * rival's calls ended before the held call went on, 0 when they waited, -1 when
 * the held call never came to the spot. */
static int meet(int bits, int spot, void (*held)(void), void (*rival)(void))
{
    pid_t a, b;
    int st, early = 0, unseen;

    memset((void *)told, 0, sizeof(*told));
    ctl(1, bits, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        told->ready = 1;
        while (ctl(2, 0, 0, 0) != 1) {
            if (told->over) {
                _exit(0);
            }
        }
        ctl(11, 0, 0, 0);
        rival();
        told->done = 1;
        _exit(0);
    }
    while (!told->ready) {
        ms(1);
    }
    a = fork();
    if (a == 0) {
        close(carried);
        ctl(1, bits, spot, 1);
        held();
        told->fin = 1;
        _exit(0);
    }
    close(carried);
    while (ctl(2, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            if (ctl(2, 0, 0, 0) == 1) {
                break;
            }
            printf("races: unmet: the hold is in state %ld\n", ctl(2, 0, 0, 0));
            told->over = 1;
            waitpid(b, &st, 0);
            return -1;
        }
    }
    ctl(11, 0, 0, 0);
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = told->done && ctl(2, 0, 0, 0) == 1;
    }
    unseen = ctl(2, 0, 0, 0) == 4;
    ctl(3, 0, 0, 0);
    told->over = 1;
    waitpid(a, &st, 0);
    waitpid(b, &st, 0);
    carried = -1;
    ctl(1, 0, 0, 0);
    if (unseen) {
        printf("races: unmet: the rival was not run while the hold stood\n");
        return -1;
    }
    return early;
}

static void verdict(const char *what, int early, int wrong, const char *text)
{
    printf("races: %-34s the other %-8s %-5s %s\n", what,
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", text);
    fflush(stdout);
    early < 0 ? unmet++ : met++;
    wrongs += early >= 0 && wrong;
}

static char say[256];

/* Write the table of disk 1 and read nothing: an MBR with partition 1 at `one`
 * of `n1` sectors and partition 2 at `two` of `n2`, one of no sectors left out,
 * and no table for two of none. */
static void put_table(unsigned one, unsigned n1, unsigned two, unsigned n2)
{
    static unsigned char s[512];
    unsigned at[4] = {one, n1, two, n2};
    int fd, i;

    for (i = 0; (fd = open("/dev/disk1", O_RDWR)) < 0 && i < 1000; i++) {
        ms(1);
    }
    memset(s, 0, sizeof(s));
    for (i = 0; i < 2 && (n1 || n2); i++) {
        if (at[2 * i + 1]) {
            s[446 + 16 * i + 4] = 0x83;
            memcpy(s + 446 + 16 * i + 8, &at[2 * i], 8);
        }
        s[510] = 0x55;
        s[511] = 0xAA;
    }
    if (pwrite(fd, s, 512, 0) != 512) {
        printf("races: disk1: %s\n", strerror(errno));
    }
    fsync(fd);
    close(fd);
}

/* Read the table of the disk at `path` again: 0 or -errno. */
static long rescan(const char *path)
{
    int fd = open(path, O_RDONLY);
    long rc = ioctl(fd, BLKRRPART, 0) == 0 ? 0 : -errno;

    close(fd);
    return rc;
}

static void table(unsigned one, unsigned n1, unsigned two, unsigned n2)
{
    long rc;

    put_table(one, n1, two, n2);
    rc = rescan("/dev/disk1");
    if (rc != 0) {
        printf("races: the table of disk1: %s\n", strerror(-rc));
    }
}

static long mounted(const char *dev, const char *at, const char *type, long flags)
{
    return mount(dev, at, type, flags, "") == 0 ? 0 : -errno;
}

/* A mount of a partition, its window found and not yet claimed, and a scan. */
static void claim_held(void) { told->a = mounted("/dev/disk1p1", "/m", "ext2", MS_RDONLY); }
static void scan_rival(void) { told->b = ioctl(scan_fd, BLKRRPART, 0) == 0 ? 0 : -errno; }

static void race_claim(void)
{
    int early;

    table(2048, 16384, 0, 0);
    put_table(0, 0, 0, 0);
    scan_fd = open("/dev/disk1", O_RDONLY);
    early = meet(1 * off, 1, claim_held, scan_rival);
    snprintf(say, sizeof(say), "mount %ld, scan %ld", told->a, told->b);
    verdict("a mount's claim and a scan", early, told->a == 0 && told->b == 0, say);
    umount("/m");
    close(scan_fd);
}

/* An open of a partition's node and a scan that gives the node to another. */
static void open_held(void)
{
    unsigned long long size = 0;
    int fd = open("/dev/disk1p1", O_RDONLY);

    told->a = fd < 0 ? -errno : 0;
    if (fd >= 0) {
        ioctl(fd, BLKGETSIZE64, &size);
    }
    told->c = (long)(size >> 9);
}

static void race_open(void)
{
    int early;

    table(2048, 16384, 0, 0);
    put_table(0, 0, 4096, 32768);
    scan_fd = open("/dev/disk1", O_RDONLY);
    early = meet(2 * off, 2, open_held, scan_rival);
    snprintf(say, sizeof(say), "open of disk1p1 %ld, of %ld sectors, scan %ld", told->a, told->c,
             told->b);
    verdict("an open and a scan", early, told->a == 0 && told->c != 16384, say);
    close(scan_fd);
}

/* Two opens of one disk for writing, each kept until the other was made. */
static void write_held(void)
{
    int fd = open("/dev/disk2", O_WRONLY);

    told->a = fd < 0 ? -errno : 0;
    rest(&told->done);
}

static void write_rival(void)
{
    int fd = open("/dev/disk2", O_WRONLY);

    told->b = fd < 0 ? -errno : 0;
    told->done = 1;
    rest(&told->fin);
}

static void race_writers(void)
{
    int early = meet(4 * off, 3, write_held, write_rival);

    snprintf(say, sizeof(say), "opens %ld and %ld", told->a, told->b);
    verdict("two writers of one disk", early, told->a == 0 && told->b == 0, say);
}

/* A line for /dev/loop-control: 0 or -errno. */
static long loop_say(const char *line)
{
    int fd = open("/dev/loop-control", O_RDWR);
    long rc = write(fd, line, strlen(line)) > 0 ? 0 : -errno;

    close(fd);
    return rc;
}

/* What the kernel says that loop device 0 is on, "" for nothing. */
static const char *loop_on(void)
{
    static char path[256];

    path[0] = 0;
    if (access("/sys/block/loop0/loop/backing_file", F_OK) == 0) {
        whole("/sys/block/loop0/loop/backing_file", path, sizeof(path));
    }
    path[strcspn(path, "\n")] = 0;
    return path;
}

static void clr_held(void)
{
    int fd = open("/dev/loop0", O_RDWR);

    told->a = ioctl(fd, LOOP_CLR_FD, 0) == 0 ? 0 : -errno;
    close(fd);
}
static void loop_mount(void) { told->b = mounted("/dev/loop0", "/m", "ext2", 0); }

static void race_detach(void)
{
    int early;

    loop_say("attach 0 /t/img");
    early = meet(8 * off, 4, clr_held, loop_mount);
    snprintf(say, sizeof(say), "detach %ld, mount %ld, then on '%s'", told->a, told->b, loop_on());
    verdict("a detach and a mount", early, told->b == 0 && !*loop_on(), say);
    umount("/m");
    loop_say("detach 0");
}

static void say_detach(void) { told->a = loop_say("detach 0"); }
static void again(void)
{
    told->b = loop_say("detach 0");
    told->c = loop_say("attach 0 /t/b");
}

static void race_detaches(void)
{
    int early;

    loop_say("attach 0 /t/a");
    early = meet(16 * off, 5, say_detach, again);
    snprintf(say, sizeof(say), "detaches %ld and %ld, attach %ld, then on '%s'", told->a, told->b,
             told->c, loop_on());
    verdict("two detaches and an attach", early, told->c == 0 && strcmp(loop_on(), "/t/b") != 0,
            say);
    loop_say("detach 0");
}

/* Ask the host for `command`, twice, since a line of the kernel's log may cut
 * one of the two short of its `;`. The answer to the second is an error. */
static void ask(const char *command)
{
    printf("HOST: %s;\nHOST: %s;\n", command, command);
    fflush(stdout);
}

/* Wait until the disk `disk` has `size` in sectors, "" for no such disk. */
static int disk_is(const char *disk, const char *size)
{
    char path[64], now[32];
    int i;

    snprintf(path, sizeof(path), "/sys/block/%s/size", disk);
    for (i = 0; i < 8000; i++) {
        now[0] = 0;
        if (access(path, F_OK) == 0) {
            whole(path, now, sizeof(now));
        }
        if (strcmp(now, size) == 0) {
            return 0;
        }
        ms(1);
    }
    return -1;
}

static void pull(void)
{
    ask("device_del us");
    if (disk_is("disk6", "") != 0) {
        printf("races: the stick is not gone\n");
    }
    ms(300);
}

/* Plug the first stick, or the second, and wait until it is a disk. */
static int plug(int second, const char *disk)
{
    ask(second ? "device_add usb-storage,bus=xhci.0,drive=stick2,id=us" :
                 "device_add usb-storage,bus=xhci.0,drive=stick,id=us");
    if (disk_is(disk, second ? "65536\n" : "131072\n") != 0) {
        return -1;
    }
    ms(300);
    return 0;
}

static void gone_held(void) { told->a = loop_say("attach 0 /s/f"); }

static void race_gone(void)
{
    int early, fd;

    if (mounted("/dev/disk6p1", "/s", "ext2", 0) != 0) {
        printf("races: the stick: %s\n", strerror(errno));
    }
    fd = open("/s/f", O_CREAT | O_RDWR, 0600);
    (void)!ftruncate(fd, 1 << 20);
    close(fd);
    sync();
    ctl(7, 20, 0, 0);
    early = meet(32 * off, 6, gone_held, pull);
    ctl(7, 0, 0, 0);
    snprintf(say, sizeof(say), "attach %ld, then on '%s'", told->a, loop_on());
    verdict("an attach and a stick pulled", early, told->a == 0, say);
    loop_say("detach 0");
    umount("/s");
    if (plug(0, "disk6") != 0) {
        printf("races: the stick: not plugged again\n");
    }
}

/* The last close of a device that is to clear itself, and an open. */
static void clear_held(void)
{
    unsigned char info[232];
    unsigned flags = 4; /* LO_FLAGS_AUTOCLEAR */
    int fd = open("/dev/loop0", O_RDWR);

    memset(info, 0, sizeof(info));
    memcpy(info + 52, &flags, 4);
    told->a = ioctl(fd, LOOP_SET_STATUS64, info) == 0 ? 0 : -errno;
    close(fd);
}

static void clear_rival(void)
{
    unsigned char info[232];
    int fd = open("/dev/loop0", O_RDWR);

    told->b = fd < 0 ? -errno : 0;
    told->done = 1;
    rest(&told->fin);
    told->c = ioctl(fd, LOOP_GET_STATUS64, info) == 0 ? 0 : -errno;
}

static void race_clear(void)
{
    int early;

    loop_say("attach 0 /t/a");
    early = meet(64 * off, 7, clear_held, clear_rival);
    snprintf(say, sizeof(say), "open %ld, and its device says %ld", told->b, told->c);
    verdict("a device clears itself and an open", early, told->b == 0 && told->c != 0, say);
    loop_say("detach 0");
}

/* An attach of a file in memory and a shared mapping of it. */
static void map_held(void) { told->a = loop_say("attach 0 /t/b"); }
static void map_rival(void)
{
    int fd = open("/t/b", O_RDWR);
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    told->b = p == MAP_FAILED ? -errno : 0;
    if (p != MAP_FAILED) {
        p[0] = 'x';
    }
    told->done = 1;
    rest(&told->fin);
}

static void race_map(void)
{
    int early = meet(128 * off, 6, map_held, map_rival);

    snprintf(say, sizeof(say), "attach %ld, mapping %ld", told->a, told->b);
    verdict("an attach and a shared mapping", early, told->a == 0 && told->b == 0, say);
    loop_say("detach 0");
}

static long number_of(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 ? (long)st.st_rdev : 0;
}

/* What /proc/mounts says of the mount at `at`: "rw", "ro" or "". */
static const char *mode_of(const char *at)
{
    static char text[16384];
    char *line, *rest_, dev[64], dir[64], type[32], opts[128];

    whole("/proc/mounts", text, sizeof(text));
    for (line = strtok_r(text, "\n", &rest_); line; line = strtok_r(NULL, "\n", &rest_)) {
        if (sscanf(line, "%63s %63s %31s %127s", dev, dir, type, opts) == 4 &&
            strcmp(dir, at) == 0) {
            return strncmp(opts, "rw", 2) == 0 ? "rw" : "ro";
        }
    }
    return "";
}

static void writable(void) { told->a = mounted(NULL, "/m", NULL, MS_REMOUNT); }
static void fails(void) { told->b = ctl(12, number_of("/dev/disk2"), 0, 0); }

/* A remount writable whose type has let writers in, and a failed write. */
static void race_stop(void)
{
    int early;

    if (mounted("/dev/disk2", "/m", "ext2", MS_RDONLY) != 0) {
        printf("races: disk2: %s\n", strerror(errno));
    }
    early = meet(256 * off, 8, writable, fails);
    snprintf(say, sizeof(say), "remount %ld, failure %ld, then %s", told->a, told->b,
             mode_of("/m"));
    verdict("a remount and a failed write", early, strcmp(mode_of("/m"), "rw") == 0, say);
    umount("/m");
}

/* A read of a disk and a seek, through one description. */
static int shared;
static void reads(void)
{
    static char block[4096];

    told->a = read(shared, block, sizeof(block));
}
static void seeks(void) { told->b = lseek(shared, 65536, SEEK_SET); }

static void race_seek(void)
{
    int early;
    long at;

    shared = open("/dev/disk2", O_RDONLY);
    early = meet(131072 * off, 12, reads, seeks);
    at = lseek(shared, 0, SEEK_CUR);
    snprintf(say, sizeof(say), "read %ld, seek to %ld, then at %ld", told->a, told->b, at);
    verdict("a read of a disk and a seek", early, at != 65536, say);
    close(shared);
}

/* A program that has stored to a file through a mapping, unmapped and closed it,
 * and unmounts the volume, while another thread writes the file back for it. */
static void unmaps(void)
{
    int fd = open("/m/f", O_CREAT | O_RDWR, 0600);
    char *p;

    (void)!ftruncate(fd, 8 << 20);
    p = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memset(p, 'x', 8 << 20);
    munmap(p, 8 << 20);
    close(fd);
    told->a = umount("/m") == 0 ? 0 : -errno;
}

static void takes(void)
{
    told->done = 1; /* any change of its regions takes the file */
    mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static void race_unmap(void)
{
    int early;

    if (mounted("/dev/disk2", "/m", "ext2", 0) != 0) {
        printf("races: disk2: %s\n", strerror(errno));
    }
    early = meet(262144 * off, 16, unmaps, takes);
    snprintf(say, sizeof(say), "unmount %ld", told->a);
    verdict("an unmap and another's release", early, told->a != 0, say);
    umount("/m");
}

/* The checks of two dirty volumes. */
static void check_one(void) { told->a = mounted("/dev/disk3", "/m", "vfat", 0); }
static void check_two(void) { told->b = mounted("/dev/disk4", "/n", "vfat", 0); }

static void race_check(void)
{
    int early = meet(512 * off, 9, check_one, check_two);

    snprintf(say, sizeof(say), "mounts %ld, %s, and %ld, %s", told->a, mode_of("/m"), told->b,
             mode_of("/n"));
    verdict("the checks of two FAT volumes", early,
            told->a != 0 || told->b != 0 || strcmp(mode_of("/m"), "rw") != 0 ||
                strcmp(mode_of("/n"), "rw") != 0,
            say);
    umount("/m");
    umount("/n");
}

/* A failed write that has found its mount, and the mount's end, by the last
 * close of a file on it once it has left every view, which walks no path. */
static void ends(void)
{
    told->a = close(carried) == 0 ? 0 : -errno;
    ms(100);
}

static void race_fails(void)
{
    int early;

    if (mounted("/dev/disk2", "/m", "ext2", 0) != 0) {
        printf("races: disk2: %s\n", strerror(errno));
    }
    carried = open("/m/f", O_CREAT | O_RDWR, 0600);
    umount2("/m", MNT_DETACH);
    ctl(7, 3, 0, 0);
    early = meet(1024 * off, 10, fails, ends);
    ctl(7, 0, 0, 0);
    snprintf(say, sizeof(say), "close %ld, the record %s", told->a,
             ctl(13, 0, 0, 0) ? "freed under the reader" : "there");
    verdict("a failed write and an unmount", early, ctl(13, 0, 0, 0) != 0, say);
}

/* A mount that has claimed a stick's partition, and another stick. */
static void pulled_held(void) { told->a = mounted("/dev/disk6p1", "/s", "ext2", 0); }
static void swapped(void)
{
    pull();
    ask("device_add usb-storage,bus=xhci.0,drive=stick2,id=us");
    told->b = 0;
    for (told->c = 0; told->c < 6000 && !told->b; told->c++) {
        char now[32];

        now[0] = 0;
        whole("/sys/block/disk6/size", now, sizeof(now));
        if (strcmp(now, "65536\n") == 0) {
            told->b = 6;
        }
        now[0] = 0;
        whole("/sys/block/disk7/size", now, sizeof(now));
        if (strcmp(now, "65536\n") == 0) {
            told->b = 7;
        }
        ms(1);
    }
}

static void race_pulled(void)
{
    int early;

    ctl(7, 40, 0, 0);
    early = meet(4096 * off, 11, pulled_held, swapped);
    ctl(7, 0, 0, 0);
    snprintf(say, sizeof(say), "mount %ld, the next stick is disk%ld", told->a, told->b);
    verdict("a mount and another stick", early, told->b == 6, say);
    umount("/s");
    ask("device_del us");
    if (disk_is(told->b == 6 ? "disk6" : "disk7", "") != 0 || (ms(300), plug(0, "disk6")) != 0) {
        printf("races: the stick: not plugged again\n");
    }
}

/* Two transfers through the one static staging buffer. */
static char first[512], second[512];
static void read_one(void)
{
    int fd = open("/dev/disk0", O_RDONLY);

    told->a = pread(fd, first, 512, 512);
    told->c = memcmp(first, "EFI PART", 8) != 0;
}
static void read_two(void)
{
    int fd = open("/dev/disk2", O_RDONLY);

    told->b = pread(fd, second, 512, 1024);
}

static void race_buffer(void)
{
    int early = meet(16384 | 8192 * off, 12, read_one, read_two);

    snprintf(say, sizeof(say), "reads %ld and %ld, the first of %s", told->a, told->b,
             told->c ? "the other disk" : "its own disk");
    verdict("two reads by one buffer", early, told->c != 0, say);
}

static void scan_one(void) { told->a = rescan("/dev/disk1"); }
static void scan_two(void) { told->b = rescan("/dev/disk6"); }

/* The partitions of disk 1 the kernel has, in `say`. */
static int parts(void)
{
    static char text[16384];
    char *line, *rest_, name[64];
    unsigned long size;
    int n = 0, right = 0;

    say[0] = 0;
    whole("/proc/partitions", text, sizeof(text));
    for (line = strtok_r(text, "\n", &rest_); line; line = strtok_r(NULL, "\n", &rest_)) {
        if (sscanf(line, "%*u %*u %lu %63s", &size, name) == 2 && !strncmp(name, "disk1p", 6)) {
            n++;
            right += (!strcmp(name, "disk1p1") && size == 8192) ||
                     (!strcmp(name, "disk1p2") && size == 4096);
            snprintf(say + strlen(say), sizeof(say) - strlen(say), "%s of %lu KiB ", name, size);
        }
    }
    return n == 2 && right == 2;
}

static void race_scans(void)
{
    int early;

    table(2048, 16384, 20480, 8192);
    early = meet(32768 * off, 13, scan_one, scan_two);
    verdict("two scans", early, !parts(), (parts(), say));
}

static void attach_a(void) { told->a = loop_say("attach 0 /t/a"); }
static void attach_b(void) { told->b = loop_say("attach 0 /t/b"); }

static void race_slot(void)
{
    int early = meet(65536 * off, 14, attach_a, attach_b);

    snprintf(say, sizeof(say), "attaches %ld and %ld, then on '%s'", told->a, told->b, loop_on());
    verdict("two attaches of one device", early, told->a == 0 && told->b == 0, say);
    loop_say("detach 0");
}

/* The two first mounts of a tmpfs, and a name in the second. */
static void names_one(void) { told->a = mounted("x", "/x", "tmpfs", 0); }
static void names_two(void)
{
    told->b = mounted("y", "/y", "tmpfs", 0);
    close(open("/y/name", O_CREAT | O_RDWR, 0600));
}

static void race_names(void)
{
    int early, there;

    ctl(14, 0, 0, 0);
    early = meet(2048 * off, 15, names_one, names_two);
    there = access("/y/name", F_OK) == 0;
    snprintf(say, sizeof(say), "mounts %ld and %ld, the name %s", told->a, told->b,
             there ? "there" : "lost");
    verdict("two first mounts of a tmpfs", early, !there, say);
    umount("/x");
    umount("/y");
}

static void copy(const char *from, const char *to)
{
    static char b[65536];
    int in = open(from, O_RDONLY), out = open(to, O_CREAT | O_RDWR | O_TRUNC, 0600);
    long n;

    while ((n = read(in, b, sizeof(b))) > 0) {
        (void)!write(out, b, (size_t)n);
    }
    close(in);
    close(out);
}

int main(void)
{
    static char line[512];

    mkdir("/t", 0755);
    mkdir("/m", 0755);
    mkdir("/n", 0755);
    mkdir("/s", 0755);
    mkdir("/x", 0755);
    mkdir("/y", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    told = mmap(NULL, sizeof(*told), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    whole("/proc/cmdline", line, sizeof(line));
    off = strstr(line, "race.off") || strstr(line, "race.crash");
    if (strstr(line, "race.crash")) {
        printf("races: the checks of two FAT volumes, without the protection\n");
        race_check();
        printf("races: end, no panic\n");
        reboot(RB_POWER_OFF);
    }
    race_names();
    mount("t", "/t", "tmpfs", 0, "");
    close(open("/t/a", O_CREAT | O_RDWR, 0600));
    close(open("/t/b", O_CREAT | O_RDWR, 0600));
    (void)!truncate("/t/a", 4 << 20);
    (void)!truncate("/t/b", 8 << 20);
    copy("/dev/disk2", "/t/img");
    if (disk_is("disk6", "131072\n") != 0) {
        printf("races: no stick\n");
    }
    ms(300);
    race_claim();
    race_open();
    race_writers();
    race_scans();
    race_slot();
    race_detach();
    race_detaches();
    race_clear();
    race_map();
    race_buffer();
    race_seek();
    race_stop();
    race_fails();
    race_unmap();
    if (!off) {
        race_check();
    }
    race_gone();
    race_pulled();
    printf("races: end, protections %s, %d forced, %d not, %d wrong\n", off ? "off" : "on", met,
           unmet, wrongs);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
