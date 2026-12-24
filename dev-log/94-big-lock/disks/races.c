/*
 * races: each race on the table of the disks, the loop devices, the nodes that
 * drivers register and kueventd's passes, forced once with its protection off
 * and once with it, on a kernel with the holds of hold.py.
 *
 * Run as init by guest.py. Disk 1 has an ext2 volume at its sector 2048 and no
 * table, disk 2 is one no other row uses, and disk 3 the stick. With
 * `race.crash` on the kernel's line it forces only the race that stops the
 * kernel without its protection: a panic on x86-64, and on i686, which has
 * memory at address 0, a processor that reads the size there for ever. Powers
 * off.
 */
#define _GNU_SOURCE
#include <dirent.h>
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01

/* What the processes tell each other. */
struct told {
    volatile int done, ready, over;
    volatile long a, b;
    char text[8192];
};
static struct told *told;
static int wrongs[2], met, unmet, kueventd;

static long ctl(int cmd, long off, long spot, long nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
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
    close(fd);
    return n;
}

/* The line of `text` that has `word`, cut out, or "". */
static const char *line_of(const char *text, const char *word)
{
    static char line[256];
    const char *at = strstr(text, word), *end;
    size_t n;

    line[0] = 0;
    if (at) {
        while (at > text && at[-1] != '\n') {
            at--;
        }
        end = strchr(at, '\n');
        n = end ? (size_t)(end - at) : strlen(at);
        n = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
        memcpy(line, at, n);
        line[n] = 0;
    }
    return line;
}

/* Run `held`, stopped at `spot`, and `rival`, a process made before, once it
 * stands there: 1 when the rival's calls ended before the held call went on, 0
 * when they waited, -1 when the held call never came to the spot. With `pid`
 * the process of that number is held, which `held`, run by a process that is
 * not, wakes. */
static int meet(int off, int spot, int pid, void (*held)(void), void (*rival)(void))
{
    pid_t a, b;
    int st, early = 0, tries;

    told->done = told->ready = told->over = 0;
    told->a = told->b = 0;
    told->text[0] = 0;
    ctl(1, off, 0, 0);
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
        ctl(pid ? 6 : 1, off, spot, pid ? pid : 1);
        held();
        _exit(0);
    }
    for (tries = 0; ctl(2, 0, 0, 0) != 1; tries++) {
        if (pid ? tries > 4000 : waitpid(a, &st, WNOHANG) == a) {
            if (ctl(2, 0, 0, 0) == 1) {
                break;
            }
            printf("races: unmet: the hold is in state %ld\n", ctl(2, 0, 0, 0));
            told->over = 1;
            waitpid(b, &st, 0);
            if (pid) {
                waitpid(a, &st, 0);
            }
            return -1;
        }
        if (pid) {
            ms(1);
        }
    }
    ctl(11, 0, 0, 0);
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = told->done;
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    waitpid(b, &st, 0);
    return early;
}

static void verdict(const char *what, int off, int early, int wrong, const char *text)
{
    printf("races: %-32s protection %-3s the other %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", text);
    early < 0 ? unmet++ : met++;
    wrongs[off != 0] += early >= 0 && wrong;
}

/* Disk 1's table: an MBR with partition 1 at `one` of `n1` sectors and
 * partition 2 at `two` of `n2`, one of no sectors left out, and no table at all
 * for two of none; then the kernel reads it. */
static int table(unsigned one, unsigned n1, unsigned two, unsigned n2)
{
    static unsigned char s[512];
    unsigned at[4] = {one, n1, two, n2};
    int fd, i, rc;

    /* The last table's writer may not have closed it yet. */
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
    rc = ioctl(fd, BLKRRPART, 0) == 0 ? 0 : errno;
    close(fd);
    return rc;
}

static void table_one(void) { table(2048, 16384, 0, 0); }
static void table_two(void) { table(0, 0, 4096, 32768); }
static void table_both(void) { table(2048, 16384, 20480, 8192); }
static void table_long(void) { table(2048, 24576, 0, 0); }
static void table_none(void) { table(0, 0, 0, 0); }
static void read_partitions(void) { whole("/proc/partitions", told->text, sizeof(told->text)); }
static void read_disk(void) { whole("/proc/disk", told->text, sizeof(told->text)); }
static void read_loop(void) { whole("/proc/loop", told->text, sizeof(told->text)); }
static void read_usb(void) { whole("/proc/usb", told->text, sizeof(told->text)); }

/* A row of /proc/partitions while the table changes. */
static void race_row(int off)
{
    const char *line;
    int early;

    table_one();
    early = meet(off, 1, 0, read_partitions, table_two);
    line = line_of(told->text, "disk1p");
    verdict("a row and a new table", off, early,
            *line && !strstr(line, " 8192 disk1p1") && !strstr(line, " 16384 disk1p2"), line);
}

/* The lines of a disk while its table goes. */
static void race_lines(int off)
{
    const char *line;
    int early;

    table_one();
    early = meet(off, 2, 0, read_disk, table_none);
    line = line_of(told->text, "disk 1 ");
    verdict("a disk's lines and a table gone", off, early,
            strstr(line, " mbr ") && !strstr(told->text, "part 1 1 "), line);
}

/* /proc/disk while a table of two partitions is read. */
static void race_half(int off)
{
    int early, one, two;

    table_none();
    early = meet(off, 3, 0, table_both, read_disk);
    one = strstr(told->text, "part 1 1 ") != NULL;
    two = strstr(told->text, "part 1 2 ") != NULL;
    verdict("a table half read", off, early, one != two,
            one != two ? "one partition of two" : one ? "two partitions" : "no partition");
}

/* The names of a disk while it gets a table with another partition. */
static void race_names(int off)
{
    const char *line;
    int early;

    table_one();
    early = meet(off, 10, 0, table_two, read_partitions);
    line = line_of(told->text, "disk1p");
    verdict("a new partition's old name", off, early, *line && !strstr(line, " 16384 disk1p2"),
            line);
}

static void rescan(void)
{
    int fd = open("/dev/disk1", O_RDONLY);

    told->a = ioctl(fd, BLKRRPART, 0) == 0 ? 1 : -errno;
    close(fd);
}

static void mount_one(void)
{
    told->b = mount("/dev/disk1p1", "/m", "ext2", MS_RDONLY, "") == 0 ? 1 : -errno;
}

/* A second BLKRRPART while the partition the first showed is mounted. */
static void race_rescan(int off)
{
    char text[80];
    int early;

    table_one();
    early = meet(off, 9, 0, rescan, mount_one);
    snprintf(text, sizeof(text), "mounted %ld, then read again %ld", told->b, told->a);
    verdict("a rescan and a mount", off, early, told->a == 1 && told->b == 1, text);
    umount("/m");
}

/* Loop device N on the file at `path`, none for NULL, by its own ioctls: with
 * the errno. */
static int loop(int n, const char *path)
{
    char dev[16];
    int fd, file = path ? open(path, O_RDWR) : -1, rc;

    snprintf(dev, sizeof(dev), "/dev/loop%d", n);
    fd = open(dev, O_RDWR);
    rc = ioctl(fd, path ? LOOP_SET_FD : LOOP_CLR_FD, path ? file : 0) == 0 ? 0 : errno;
    close(file);
    close(fd);
    return rc;
}

static void loop_again(void)
{
    loop(0, NULL);
    loop(0, "/t/b");
}

/* A line of /proc/loop while the device gets another file. */
static void race_loop(int off)
{
    const char *line;
    int early;

    loop(0, "/t/a");
    early = meet(off, 4, 0, read_loop, loop_again);
    line = line_of(told->text, "loop0");
    verdict("a loop's line and another file", off, early,
            !strstr(line, "loop0 4194304 rw writes 0 syncs 0 /t/a") &&
                !strstr(line, "loop0 8388608 rw writes 0 syncs 0 /t/b"),
            line);
    loop(0, NULL);
}

static int listen_events(void)
{
    struct { unsigned short family, pad; unsigned pid, groups; } at = {16, 0, 0, 1};
    int fd = socket(16, SOCK_DGRAM | SOCK_NONBLOCK, 15);

    if (bind(fd, (struct sockaddr *)&at, sizeof(at)) != 0) {
        printf("races: uevents: %s\n", strerror(errno));
    }
    return fd;
}

/* Count the events on `fd` that begin with `head`; in `*bare` those of them
 * with no MAJOR. */
static int events(int fd, const char *head, int *bare)
{
    static char buf[4096];
    ssize_t n, i;
    int count = 0, major;

    *bare = 0;
    while ((n = recv(fd, buf, sizeof(buf) - 1, 0)) > 0) {
        buf[n] = 0;
        if (strncmp(buf, head, strlen(head)) != 0) {
            continue;
        }
        count++;
        major = 0;
        for (i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1) {
            major |= strncmp(buf + i, "MAJOR=", 6) == 0;
        }
        *bare += !major;
    }
    return count;
}

static void loop0_a(void) { loop(0, "/t/a"); }
static void loop1_b(void) { loop(1, "/t/b"); }

/* Two passes at once, each of which finds the same new device. */
static void race_passes(int off)
{
    char text[80];
    int early, fd = listen_events(), bare, n;

    early = meet(65536 | off, 5, 0, loop0_a, loop1_b);
    ms(50);
    n = events(fd, "add@/block/loop0", &bare);
    snprintf(text, sizeof(text), "%d add of loop0", n);
    verdict("two passes over the devices", off, early, n != 1, text);
    close(fd);
    ctl(1, 0, 0, 0);
    loop(0, NULL);
    loop(1, NULL);
    ms(50);
}

static void loop1_heard(void)
{
    int fd = listen_events(), bare;

    loop1_b();
    told->a = events(fd, "add@/block/loop1", &bare);
}

/* A loop device attached while another's pass is under way. */
static void race_heard(int off)
{
    int early = meet(65536 | off, 5, 0, loop0_a, loop1_heard);

    verdict("an ioctl's uevent sent by its end", off, early, told->a != 1,
            told->a ? "heard" : "not heard");
    ctl(1, 0, 0, 0);
    loop(0, NULL);
    loop(1, NULL);
    ms(50);
}

/* A partition gone before kueventd wrote the variables of its add or change. */
static void race_gone(int off, int change)
{
    char text[80];
    int early, fd, bare, n;

    change ? table_one() : table_none();
    ms(100);
    fd = listen_events();
    early = meet(off, change ? 6 : 5, kueventd, change ? table_long : table_one, table_none);
    ms(100);
    n = events(fd, change ? "change@/block/disk1/disk1p1" :
                            "add@/block/disk1/disk1p1", &bare);
    snprintf(text, sizeof(text), "%d %s, %d without numbers", n, change ? "change" : "add", bare);
    verdict(change ? "a change of a partition gone" : "an add of a partition gone", off, early,
            bare != 0, text);
    close(fd);
}

static void node_read(void) { told->a = ctl(9, 0, 0, 0); }
static void node_swap(void) { ctl(8, 1, 0, 0); }

/* A registered node while another takes its slot. */
static void race_node(int off)
{
    int early;

    if (ctl(8, 0, 0, 0) != 0) {
        printf("races: the node: not registered\n");
    }
    early = meet(off, 8, 0, node_read, node_swap);
    verdict("a driver's node and another", off, early, told->a == 2,
            told->a == 2 ? "one's name with the other's numbers" : "one node's");
}

/* Ask the host for `command`, twice, since a line of the kernel's log may cut
 * one of the two short of its `;`. The answer to the second is an error. */
static void ask(const char *command)
{
    printf("HOST: %s;\nHOST: %s;\n", command, command);
    fflush(stdout);
}

/* Have the host pull the stick in and plug the other, of `mib`. */
static int plug(int mib, int pulled)
{
    char size[32], want[32];
    int i;

    if (pulled) {
        ask("device_del us");
        for (i = 0; i < 4000 && access("/sys/block/disk3", F_OK) == 0; i++) {
            ms(1);
        }
        ms(200);
    }
    ask(mib == 64 ? "device_add usb-storage,bus=xhci.0,drive=stick,id=us" :
                    "device_add usb-storage,bus=xhci.0,drive=stick2,id=us");
    snprintf(want, sizeof(want), "%d\n", mib * 2048);
    for (i = 0; i < 6000; i++) {
        whole("/sys/block/disk3/size", size, sizeof(size));
        if (strcmp(size, want) == 0) {
            ms(300);
            return 0;
        }
        ms(1);
    }
    return -1;
}

static void replug(void) { told->a = plug(32, 1); }

/* A stick's line while another stick takes its place: the first has 131072
 * sectors and one partition, the second 65536 and none. */
static void race_stick(int off)
{
    const char *line;
    int early;

    ctl(7, 20, 0, 0);
    early = meet(off, 11, 0, read_usb, replug);
    ctl(7, 0, 0, 0);
    line = line_of(told->text, "disk");
    verdict("a stick's line and another stick", off, early,
            *line && !strstr(line, " 131072 sectors 1 parts") &&
                !strstr(line, " 65536 sectors 0 parts"),
            line);
    if (told->a != 0 || plug(64, 1) != 0) {
        printf("races: the sticks: not plugged again\n");
    }
}

static void plug_only(void)
{
    ask("device_add usb-storage,bus=xhci.0,drive=stick,id=us");
}

static int find_thread(const char *name);

/* What /proc/disk says of a stick the moment it is there. */
static void race_fixed(int off)
{
    const char *line;
    int early, i;

    ask("device_del us");
    for (i = 0; i < 4000 && access("/sys/block/disk3", F_OK) == 0; i++) {
        ms(1);
    }
    ms(300);
    early = meet(off, 15, find_thread("usb-storage"), plug_only, read_disk);
    line = line_of(told->text, "identity 3 ");
    verdict("a stick entered", off, early, strstr(line, " fixed") != NULL, line);
    for (i = 0; i < 4000 && access("/sys/block/disk3/disk3p1", F_OK) != 0; i++) {
        ms(1);
    }
}

static void disk_leaves(void) { ctl(10, 2, 0, 0); }

/* A disk released while its row is read. Without the protection the kernel
 * reads through no device. */
static void race_leaves(int off)
{
    int early = meet(off, 14, 0, read_partitions, disk_leaves);
    const char *line = line_of(told->text, "disk2");

    verdict("a row of a disk that goes", off, early, *line && !strstr(line, " 16384 disk2"), line);
}

/* The number of the kernel's thread `name`. */
static int find_thread(const char *name)
{
    char path[300], comm[64];
    struct dirent *e;
    DIR *d = opendir("/proc");
    int pid = 0;

    while (d && (e = readdir(d))) {
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        if (atoi(e->d_name) > 0 && whole(path, comm, sizeof(comm)) > 0 &&
            strncmp(comm, name, strlen(name)) == 0) {
            pid = atoi(e->d_name);
        }
    }
    closedir(d);
    if (!pid) {
        printf("races: no thread %s\n", name);
    }
    return pid;
}

int main(void)
{
    static char line[512];
    int off, i;

    mkdir("/t", 0755);
    mkdir("/m", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    told = mmap(NULL, sizeof(*told), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    close(open("/t/a", O_CREAT | O_RDWR, 0600));
    close(open("/t/b", O_CREAT | O_RDWR, 0600));
    (void)!truncate("/t/a", 4 << 20);
    (void)!truncate("/t/b", 8 << 20);
    for (i = 0; i < 100 && access("/sys/block/disk3/disk3p1", F_OK) != 0; i++) {
        ms(100);
    }
    kueventd = find_thread("kueventd");
    whole("/proc/cmdline", line, sizeof(line));
    if (strstr(line, "race.crash")) {
        printf("races: a row of a disk that goes, without the protection\n");
        fflush(stdout);
        race_leaves(1);
        printf("races: end, no panic\n");
        reboot(RB_POWER_OFF);
    }
    for (off = 1; off >= 0; off--) {
        race_row(off);
        race_lines(off);
        race_half(2 * off);
        race_names(512 * off);
        race_rescan(256 * off);
        race_loop(4 * off);
        race_heard(16 * off);
        race_passes(8 * off);
        race_gone(64 * off, 0);
        race_gone(32 * off, 1);
        race_node(128 * off);
        race_stick(1024 * off);
        race_fixed(8192 * off);
    }
    race_leaves(0);
    printf("races: end, %d forced, %d not, wrong %d without the protection, %d with it\n", met,
           unmet, wrongs[1], wrongs[0]);
    reboot(RB_POWER_OFF);
    return 0;
}
