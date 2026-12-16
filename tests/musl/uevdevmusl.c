/**
 * uevdevmusl: check the devices' classes, links and uevents that udev reads,
 * as kueventd publishes and sends them (rach2/sys/fs/sysfs_dev.h).
 *
 * /sys/class/mem/null has `dev` 1:3, a `uevent` with its numbers and name
 * and a `subsystem` link to mem, and /sys/dev/char/1:3 is the same
 * directory; each device of the classes tty, mem, misc and sound has a `dev`
 * that is its node's, and loop-control is the misc device 10:237. Each
 * interface of /sys/class/net, and rtc0, has a `subsystem` link to its
 * class, and rtc0 has the `dev` and `uevent` of /dev/rtc0. A file attached
 * to a free loop device sends "add" of block/loopN with its numbers and type
 * to a NETLINK_KOBJECT_UEVENT socket, and puts loopN in /sys/class/block;
 * "change" written to its `uevent` sends "change"; its detach sends
 * "remove" and takes it out of /sys/class/block, the last close of its node
 * reports IN_CLOSE_WRITE to a watch of the node, and the node keeps the
 * group and mode root gave it. A TUN interface sends "add" and "remove" of
 * class/net/NAME. A write of "change" to the `uevent` of each directory of
 * /sys/class/CLASS and /sys/bus/BUS/devices succeeds, or fails as udevadm
 * trigger ignores, and sends "change" of a path that ends in the
 * directory's name, with the subsystem CLASS or BUS.
 *
 * The program runs as root, since it mounts a tmpfs for the loop device's
 * file, in a mount namespace of its own on a directory that mkdtemp makes,
 * and writes the uevent files. A failure once the file is attached detaches
 * it, since the attach asks for no autoclear. Given `machine=native`, it
 * leaves out the TUN, the writes of every uevent file, which reach the
 * machine's udev and its desktop, and the node's group and mode, which udev
 * sets as it hears the loop device's uevents. It prints `UEVDEVMUSL OK` and
 * exits 0 on success, and prints `UEVDEVMUSL FAIL (detail)` and exits 1
 * otherwise.
 * It writes etude's report records (probe_report.h) for the case
 * ETUDE_CASE names, an assertion for each check, as `assertion_id` lists
 * them; a failed check fails its assertion and leaves those after it not
 * run. It waits for each uevent with no limit of its own.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* Linux's uapi, which the musl build has no headers for: <linux/netlink.h>,
 * <linux/loop.h> and <linux/if_tun.h>, the parts used here. */
#define NETLINK_KOBJECT_UEVENT 15
#define LOOP_SET_FD            0x4C00
#define LOOP_CLR_FD            0x4C01
#define LOOP_CTL_GET_FREE      0x4C82
#define TUNSETIFF              0x400454caU
#define TUN_IFF_TUN            0x0001
#define TUN_IFF_NO_PI          0x1000

struct sockaddr_nl {
    unsigned short nl_family;
    unsigned short nl_pad;
    unsigned int nl_pid;
    unsigned int nl_groups;
};

/* A uevent as the socket gives it: its first string, ACTION@DEVPATH, and
 * the variables udev reads, "" for one it lacks. */
struct uevent {
    char head[160];
    char subsystem[32];
    char devname[64];
    char devtype[16];
    char major[12];
    char minor[12];
    char interface[IF_NAMESIZE];
};

/* The assertions, in the order the checks report them. */
static const char *const assertion_id[] = {"classes",     "subsystems", "loop-add", "loop-change",
                                           "loop-remove", "net",        "trigger"};

static unsigned int reported;
/* The directory of the tmpfs of the loop device's file, and the file; and
 * whether the program made the directory and has the tmpfs mounted there. */
static char mnt[] = "/tmp/uevdevmusl.XXXXXX";
static char back_path[sizeof(mnt) + 5];
static int made, mounted;
/* The loop device's descriptor while the file is attached to it, or -1. */
static int attached = -1;
/* The uevent files the trigger's walk wrote. */
static unsigned int written;

/** Report that the next assertion held. */
static void held(void)
{
    report_pass(assertion_id[reported++]);
}

/** Report one failed check with errno, leave the rest not run, and return
 * 1, the failure status. */
static int fail(const char *what)
{
    char why[200];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("UEVDEVMUSL FAIL (%s)\n", why);
    report_fail(assertion_id[reported++], why);
    while (reported < sizeof(assertion_id) / sizeof(assertion_id[0])) {
        report_notrun(assertion_id[reported++], "an earlier check failed");
    }
    report_end();
    if (attached >= 0) {
        ioctl(attached, LOOP_CLR_FD);
        attached = -1;
    }
    if (mounted) {
        umount2(mnt, MNT_DETACH);
    }
    if (made) {
        rmdir(mnt);
    }
    return 1;
}

/** Read the file `path` into `buf` of `cap` bytes, NUL-ended: its length,
 * or -1. */
static int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, cap - 1);

    if (fd >= 0) {
        close(fd);
    }
    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    return (int)n;
}

/** Whether the file `path` holds exactly `text`. */
static int holds(const char *path, const char *text)
{
    char buf[256];

    return read_text(path, buf, sizeof(buf)) >= 0 && strcmp(buf, text) == 0;
}

/** Whether the lines of `text` hold the line `line`. */
static int has_line(const char *text, const char *line)
{
    size_t n = strlen(line);
    const char *p;

    for (p = text; (p = strstr(p, line)) != NULL; p++) {
        if ((p == text || p[-1] == '\n') && (p[n] == '\n' || p[n] == '\0')) {
            return 1;
        }
    }
    return 0;
}

/** Whether the last name of the target of the link `path` is `name`, as
 * udev takes a device's subsystem from its `subsystem` link. */
static int link_names(const char *path, const char *name)
{
    char text[256];
    ssize_t n = readlink(path, text, sizeof(text) - 1);
    const char *leaf;

    if (n <= 0) {
        return 0;
    }
    text[n] = '\0';
    leaf = strrchr(text, '/');
    return strcmp(leaf ? leaf + 1 : text, name) == 0;
}

/** Whether the `dev` of the directory `dir` is the device number of the
 * node `node`. */
static int dev_is_node(const char *dir, const char *node)
{
    char path[512], want[32];
    struct stat st;

    snprintf(path, sizeof(path), "%s/dev", dir);
    if (stat(node, &st) != 0) {
        return 0;
    }
    snprintf(want, sizeof(want), "%u:%u\n", major(st.st_rdev), minor(st.st_rdev));
    return holds(path, want);
}

/** The value of the variable `key` in the `len` bytes of NUL-ended strings
 * at `msg` into `out` of `cap` bytes, "" when it has none. */
static void var_of(const char *msg, size_t len, const char *key, char *out, size_t cap)
{
    size_t at = 0, n = strlen(key);

    out[0] = '\0';
    while (at < len) {
        const char *s = msg + at;
        size_t slen = strnlen(s, len - at);

        if (slen > n && strncmp(s, key, n) == 0 && s[n] == '=') {
            snprintf(out, cap, "%.*s", (int)(slen - n - 1), s + n + 1);
            return;
        }
        at += slen + 1;
    }
}

/** Wait for the next uevent of the socket `sock` into `u`: 0, or -1. */
static int next_uevent(int sock, struct uevent *u)
{
    char msg[4096];
    ssize_t n = recv(sock, msg, sizeof(msg) - 1, 0);

    if (n <= 0) {
        return -1;
    }
    msg[n] = '\0';
    snprintf(u->head, sizeof(u->head), "%.159s", msg);
    var_of(msg, (size_t)n, "SUBSYSTEM", u->subsystem, sizeof(u->subsystem));
    var_of(msg, (size_t)n, "DEVNAME", u->devname, sizeof(u->devname));
    var_of(msg, (size_t)n, "DEVTYPE", u->devtype, sizeof(u->devtype));
    var_of(msg, (size_t)n, "MAJOR", u->major, sizeof(u->major));
    var_of(msg, (size_t)n, "MINOR", u->minor, sizeof(u->minor));
    var_of(msg, (size_t)n, "INTERFACE", u->interface, sizeof(u->interface));
    return 0;
}

/** Wait for the uevent whose first string is `head`, passing over others,
 * into `u`: 0, or -1. */
static int wait_for(int sock, const char *head, struct uevent *u)
{
    do {
        if (next_uevent(sock, u) != 0) {
            return -1;
        }
    } while (strcmp(u->head, head) != 0);
    return 0;
}

/** Write `action` to the file `path`: 0, or -1 with errno. */
static int write_text(const char *path, const char *action)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : write(fd, action, strlen(action));
    int saved = errno;

    if (fd >= 0) {
        close(fd);
    }
    errno = saved;
    return n == (ssize_t)strlen(action) ? 0 : -1;
}

/** The name of the directory of class `cls` in which a device of /sys/class
 * that does not hold what it should is found, or NULL when each holds it: a
 * `uevent` with DEVNAME, a `subsystem` link to `cls` and the `dev` of its
 * node. `*missing` is set when the class has no directory. */
static const char *class_fault(const char *cls, char *dir, size_t cap, int *missing)
{
    char path[512], text[256], node[96];
    struct dirent *de;
    const char *name;
    DIR *d;

    snprintf(dir, cap, "/sys/class/%s", cls);
    d = opendir(dir);
    *missing = d == NULL;
    while (d && (de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        snprintf(dir, cap, "/sys/class/%s/%s", cls, de->d_name);
        snprintf(path, sizeof(path), "%s/uevent", dir);
        name = read_text(path, text, sizeof(text)) < 0 ? NULL : strstr(text, "DEVNAME=");
        if (name) {
            snprintf(node, sizeof(node), "/dev/%.*s", (int)strcspn(name + 8, "\n"), name + 8);
            snprintf(path, sizeof(path), "%s/subsystem", dir);
        }
        if (!name || !link_names(path, cls) || !dev_is_node(dir, node)) {
            closedir(d);
            return dir;
        }
    }
    if (d) {
        closedir(d);
    }
    return NULL;
}

/** The checks of the classes of character devices: 0, or 1 after the
 * failure is reported. */
static int classes(void)
{
    static const char *const names[] = {"tty", "mem", "misc", "sound"};
    char dir[300], text[256];
    const char *fault;
    struct stat a, b, st;
    size_t i;
    int missing;

    if (!holds("/sys/class/mem/null/dev", "1:3\n") ||
        read_text("/sys/class/mem/null/uevent", text, sizeof(text)) < 0 ||
        !has_line(text, "MAJOR=1") || !has_line(text, "MINOR=3") ||
        !has_line(text, "DEVNAME=null") || !link_names("/sys/class/mem/null/subsystem", "mem") ||
        stat("/sys/class/mem/null", &a) != 0 || stat("/sys/dev/char/1:3", &b) != 0 ||
        a.st_ino != b.st_ino || stat("/sys/devices/virtual/mem/null", &b) != 0 ||
        a.st_ino != b.st_ino) {
        return fail("/sys/class/mem/null");
    }
    /* An empty `active` would send systemd to /dev for the console. */
    if (access("/sys/class/tty/console/active", F_OK) == 0 ||
        !link_names("/sys/class/tty/console/subsystem", "tty")) {
        return fail("/sys/class/tty/console");
    }
    if (!holds("/sys/class/misc/loop-control/dev", "10:237\n") ||
        stat("/dev/loop-control", &st) != 0 || st.st_rdev != makedev(10, 237)) {
        return fail("loop-control as the misc device 10:237");
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        fault = class_fault(names[i], dir, sizeof(dir), &missing);
        if (fault || (missing && i < 3)) {
            return fail(dir);
        }
    }
    held();
    return 0;
}

/** The checks of the interfaces' and the clock's links: 0, or 1 after the
 * failure is reported. */
static int subsystems(void)
{
    char path[320], text[256];
    struct dirent *de;
    DIR *d = opendir("/sys/class/net");

    if (!d) {
        return fail("/sys/class/net");
    }
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "/sys/class/net/%s/subsystem", de->d_name);
        if (!link_names(path, "net")) {
            closedir(d);
            return fail(path);
        }
    }
    closedir(d);
    if (!link_names("/sys/class/rtc/rtc0/subsystem", "rtc") ||
        !dev_is_node("/sys/class/rtc/rtc0", "/dev/rtc0") ||
        read_text("/sys/class/rtc/rtc0/uevent", text, sizeof(text)) < 0 ||
        !has_line(text, "DEVNAME=rtc0")) {
        return fail("/sys/class/rtc/rtc0");
    }
    held();
    return 0;
}

/** Whether `u` is the uevent of the block device loop`n` with its numbers,
 * name and type. */
static int is_loop(const struct uevent *u, int n)
{
    char name[16], minor_text[12];

    snprintf(name, sizeof(name), "loop%d", n);
    snprintf(minor_text, sizeof(minor_text), "%d", n);
    return strcmp(u->subsystem, "block") == 0 && strcmp(u->devname, name) == 0 &&
           strcmp(u->devtype, "disk") == 0 && strcmp(u->major, "7") == 0 &&
           strcmp(u->minor, minor_text) == 0;
}

/**
 * Attach a file of a tmpfs mounted on `mnt` to a free loop device, whose
 * number goes into `*n`, `*dev` and `*back` the descriptors of its node and
 * the file, and check its "add": 0, or 1 after the failure is reported.
 */
static int loop_attach(int sock, int *n, int *dev, int *back)
{
    char node[32], head[64], path[96];
    struct uevent u;
    int ctl;

    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        !(made = (mkdtemp(mnt) != NULL))) {
        return fail("a directory of its own in a mount namespace of its own");
    }
    if (mount("uevdevmusl", mnt, "tmpfs", 0, "size=1m") != 0) {
        return fail("mount a tmpfs on its directory");
    }
    mounted = 1;
    snprintf(back_path, sizeof(back_path), "%s/back", mnt);
    *back = open(back_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    *n = ctl < 0 ? -1 : ioctl(ctl, LOOP_CTL_GET_FREE);
    if (*back < 0 || ftruncate(*back, 65536) != 0 || *n < 0) {
        return fail("a file and a free loop device");
    }
    close(ctl);
    snprintf(node, sizeof(node), "/dev/loop%d", *n);
    *dev = open(node, O_RDWR | O_CLOEXEC);
    if (*dev < 0 || ioctl(*dev, LOOP_SET_FD, *back) != 0) {
        return fail("LOOP_SET_FD");
    }
    attached = *dev;
    snprintf(head, sizeof(head), "add@/block/loop%d", *n);
    snprintf(path, sizeof(path), "/sys/class/block/loop%d", *n);
    if (wait_for(sock, head, &u) != 0 || !is_loop(&u, *n) || !dev_is_node(path, node)) {
        return fail(head);
    }
    snprintf(path, sizeof(path), "/sys/block/loop%d/subsystem", *n);
    if (!link_names(path, "block")) {
        return fail(path);
    }
    held();
    return 0;
}

/** Whether the next event of the inotify instance `in` is IN_CLOSE_WRITE of
 * the watch `wd`, waiting for it. */
static int closed_write(int in, int wd)
{
    char buf[sizeof(struct inotify_event) + 32];
    struct inotify_event ev;
    ssize_t n = read(in, buf, sizeof(buf));

    if (n < (ssize_t)sizeof(ev)) {
        return 0;
    }
    memcpy(&ev, buf, sizeof(ev));
    return ev.wd == wd && ev.mask == IN_CLOSE_WRITE;
}

/**
 * Detach loop`n`, whose node is open as `dev` and file as `back`, and check
 * that the last close of the node reports IN_CLOSE_WRITE to a watch of it,
 * as udev's watch of a disk hears a writer, and that its "remove" comes and
 * takes it out of /sys/class/block. Unless `native`, the node is given the
 * group 6 and mode 0640 first, which it must keep, and then those it had:
 * 0, or 1 after the failure is reported.
 */
static int loop_detach(int sock, int n, int dev, int back, int native)
{
    char node[32], head[64], path[96];
    struct uevent u;
    struct stat st, before;
    int in, wd, kept;

    snprintf(node, sizeof(node), "/dev/loop%d", n);
    snprintf(head, sizeof(head), "remove@/block/loop%d", n);
    snprintf(path, sizeof(path), "/sys/class/block/loop%d", n);
    in = inotify_init1(IN_CLOEXEC);
    wd = in < 0 ? -1 : inotify_add_watch(in, node, IN_CLOSE_WRITE);
    if (wd < 0 || stat(node, &before) != 0 ||
        (!native && (chown(node, (uid_t)-1, 6) != 0 || chmod(node, 0640) != 0))) {
        return fail("a watch of the loop device's node, and its group and mode");
    }
    if (ioctl(dev, LOOP_CLR_FD) != 0) {
        return fail(head);
    }
    attached = -1;
    if (close(dev) != 0 || close(back) != 0 || !closed_write(in, wd) ||
        wait_for(sock, head, &u) != 0 || !is_loop(&u, n) || lstat(path, &st) == 0 ||
        errno != ENOENT) {
        return fail(head);
    }
    close(in);
    kept = native || (stat(node, &st) == 0 && st.st_gid == 6 && (st.st_mode & 07777) == 0640);
    if (!native &&
        (chown(node, (uid_t)-1, before.st_gid) != 0 || chmod(node, before.st_mode & 07777) != 0)) {
        return fail("give the loop device's node back its group and mode");
    }
    if (!kept) {
        errno = 0;
        return fail("the loop device's node lost its group and mode at the detach");
    }
    return 0;
}

/** The checks of a loop device's attach, change and detach, and unless
 * `native` its node's group and mode: 0, or 1 after the failure is
 * reported. */
static int loop(int sock, int native)
{
    char head[64], path[96];
    struct uevent u;
    int dev, back, n;

    if (loop_attach(sock, &n, &dev, &back)) {
        return 1;
    }
    snprintf(path, sizeof(path), "/sys/class/block/loop%d/uevent", n);
    snprintf(head, sizeof(head), "change@/block/loop%d", n);
    if (write_text(path, "change") != 0 || wait_for(sock, head, &u) != 0 || !is_loop(&u, n)) {
        return fail(head);
    }
    held();
    if (loop_detach(sock, n, dev, back, native)) {
        return 1;
    }
    if (umount2(mnt, 0) != 0) {
        return fail("unmount the tmpfs");
    }
    mounted = 0;
    if (rmdir(mnt) != 0) {
        return fail("remove the tmpfs's directory");
    }
    made = 0;
    held();
    return 0;
}

/** The checks of a TUN interface's coming and going: 0, or 1 after the
 * failure is reported. */
static int net(int sock)
{
    struct ifreq ifr;
    struct uevent u;
    int tun;

    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, "tunuev");
    ifr.ifr_flags = TUN_IFF_TUN | TUN_IFF_NO_PI;
    tun = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    if (tun < 0 || ioctl(tun, TUNSETIFF, &ifr) != 0) {
        return fail("make tunuev");
    }
    if (wait_for(sock, "add@/class/net/tunuev", &u) != 0 || strcmp(u.subsystem, "net") != 0 ||
        strcmp(u.interface, "tunuev") != 0 ||
        !link_names("/sys/class/net/tunuev/subsystem", "net")) {
        return fail("add@/class/net/tunuev");
    }
    close(tun);
    if (wait_for(sock, "remove@/class/net/tunuev", &u) != 0 || strcmp(u.subsystem, "net") != 0 ||
        strcmp(u.interface, "tunuev") != 0) {
        return fail("remove@/class/net/tunuev");
    }
    held();
    return 0;
}

/**
 * Write "change" to the `uevent` of each directory below the directories
 * of `top` (`sub` below each, or none for NULL), as udevadm trigger does,
 * and check the uevent each sends: 0, or 1 after the failure is reported.
 */
static int trigger_all(int sock, const char *top, const char *sub)
{
    char dir[600], path[1024];
    struct dirent *group, *de;
    struct uevent u;
    struct stat st;
    DIR *t = opendir(top), *d;
    size_t n;

    if (!t) {
        return fail(top);
    }
    while ((group = readdir(t)) != NULL) {
        if (group->d_name[0] == '.') {
            continue;
        }
        snprintf(dir, sizeof(dir), "%s/%s%s%s", top, group->d_name, sub ? "/" : "", sub ? sub : "");
        d = opendir(dir);
        while (d && (de = readdir(d)) != NULL) {
            snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
            if (de->d_name[0] == '.' || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
                continue;
            }
            snprintf(path, sizeof(path), "%s/%s/uevent", dir, de->d_name);
            if (write_text(path, "change") != 0) {
                if (errno == ENOENT || errno == ENODEV) {
                    continue;
                }
                closedir(d);
                closedir(t);
                return fail(path);
            }
            written++;
            do {
                if (next_uevent(sock, &u) != 0) {
                    closedir(d);
                    closedir(t);
                    return fail(path);
                }
            } while (strncmp(u.head, "change@", 7) != 0);
            n = strlen(u.head) - strlen(de->d_name);
            if (strlen(u.head) <= strlen(de->d_name) || u.head[n - 1] != '/' ||
                strcmp(u.head + n, de->d_name) != 0 || strcmp(u.subsystem, group->d_name) != 0) {
                printf("uevdevmusl: %s sent %s of %s\n", path, u.head, u.subsystem);
                errno = 0;
                closedir(d);
                closedir(t);
                return fail(path);
            }
        }
        if (d) {
            closedir(d);
        }
    }
    closedir(t);
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    struct sockaddr_nl sa;
    size_t i;
    int sock, native;

    probe_args(argc, argv);
    native = probe_native();
    report_begin(report_case(envp, "guest.default.uevdevmusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    sock = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    sa.nl_family = AF_NETLINK;
    sa.nl_pad = 0;
    sa.nl_pid = 0;
    sa.nl_groups = 1;
    if (sock < 0 || bind(sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        reported = 2;
        return fail("a socket of NETLINK_KOBJECT_UEVENT");
    }
    if (classes() || subsystems() || loop(sock, native)) {
        return 1;
    }
    if (native) {
        report_notrun(assertion_id[reported++], "machine=native: the TUN is left out");
        report_notrun(assertion_id[reported++], "machine=native: the writes reach udev");
    } else if (net(sock) || trigger_all(sock, "/sys/class", NULL) ||
               trigger_all(sock, "/sys/bus", "devices")) {
        return 1;
    } else if (written == 0) {
        errno = 0;
        return fail("the trigger's walk wrote no uevent file");
    } else {
        printf("uevdevmusl: trigger: %u uevent files\n", written);
        held();
    }
    report_end();
    printf("UEVDEVMUSL OK\n");
    return 0;
}
