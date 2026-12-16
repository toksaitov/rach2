/**
 * devwatchmusl: check that inotify reports the opens and closes of device
 * nodes, as udev's watch of a disk needs.
 *
 * A watch of /dev/null reports an open, and the last close as
 * IN_CLOSE_WRITE for a description open for writing and IN_CLOSE_NOWRITE for
 * one open for reading, when the last of the descriptors that dup and fork
 * made goes; a description opened before the watch reports its close, and an
 * O_PATH one nothing. A watch of /dev reports the same with the node's name.
 * A node that mknod made on a tmpfs reports to its own watch and its
 * directory's, and nothing to the watch of /dev/null, whose device it opens.
 * The slave of a pseudo-terminal reports as /dev/null does.
 *
 * The program runs as root, since it mounts a tmpfs and makes a device node,
 * in a mount namespace of its own, on a directory that mkdtemp makes.
 * It prints `DEVWATCHMUSL OK` and exits 0 on success, and prints
 * `DEVWATCHMUSL FAIL (detail)` and exits 1 otherwise. It writes etude's
 * report records (probe_report.h) for the case ETUDE_CASE names, an
 * assertion for each check, as `assertion_id` lists them; a failed check
 * fails its assertion and leaves those after it not run.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define EVENTS (IN_OPEN | IN_CLOSE)

/* The directory of the tmpfs of the node that mknod makes, and the node; and
 * whether the program made the directory and has the tmpfs mounted there, so
 * that it undoes only what it did. */
static char mnt[] = "/tmp/devwatchmusl.XXXXXX";
static char node[sizeof(mnt) + 2];
static int made, mounted;

/* The assertions, in the order the checks report them. */
static const char *const assertion_id[] = {"node", "last-close", "directory", "made-node", "pty"};

static unsigned int reported;

/** Report that the next assertion held. */
static void held(void)
{
    report_pass(assertion_id[reported++]);
}

/** Report one failed check with errno, leave the rest not run, and return
 * 1, the failure status. */
static int fail(const char *what)
{
    char why[160];

    snprintf(why, sizeof(why), "%s: errno %d", what, errno);
    printf("DEVWATCHMUSL FAIL (%s)\n", why);
    report_fail(assertion_id[reported++], why);
    while (reported < sizeof(assertion_id) / sizeof(assertion_id[0])) {
        report_notrun(assertion_id[reported++], "an earlier check failed");
    }
    report_end();
    if (mounted) {
        umount2(mnt, MNT_DETACH);
    }
    if (made) {
        rmdir(mnt);
    }
    return 1;
}

/** Whether the next event of the instance `in` is `mask` of the watch `wd`,
 * with the name `name`, or with none for NULL. */
static int next_is(int in, int wd, uint32_t mask, const char *name)
{
    char buf[sizeof(struct inotify_event) + 64]
        __attribute__((aligned(__alignof__(struct inotify_event)))) = {0};
    const struct inotify_event *ev = (const struct inotify_event *)buf;
    ssize_t n = read(in, buf, sizeof(struct inotify_event) + (name ? 16 : 0));

    if (n < (ssize_t)sizeof(*ev)) {
        return 0;
    }
    if (ev->wd != wd || ev->mask != mask || (ev->len != 0) != (name != NULL) ||
        (name && strcmp(ev->name, name) != 0)) {
        printf("devwatchmusl: event wd %d mask %x name %s\n", ev->wd, (unsigned)ev->mask,
               ev->len ? ev->name : "-");
        return 0;
    }
    return 1;
}

/** Whether the nonblocking instance `in` has no event. */
static int quiet(int in)
{
    char buf[256];

    return read(in, buf, sizeof(buf)) == -1 && errno == EAGAIN;
}

/** The checks on the watch of /dev/null. */
static int dev_null(void)
{
    int in = inotify_init1(IN_NONBLOCK), before = open("/dev/null", O_WRONLY), fd, copy, wd, status;
    pid_t pid;

    wd = inotify_add_watch(in, "/dev/null", EVENTS);
    if (before < 0 || wd < 0) {
        return fail("the watch of /dev/null");
    }
    fd = open("/dev/null", O_RDWR);
    if (fd < 0 || !next_is(in, wd, IN_OPEN, NULL) || close(fd) != 0 ||
        !next_is(in, wd, IN_CLOSE_WRITE, NULL) || (fd = open("/dev/null", O_RDONLY)) < 0 ||
        !next_is(in, wd, IN_OPEN, NULL) || close(fd) != 0 ||
        !next_is(in, wd, IN_CLOSE_NOWRITE, NULL) || (fd = open("/dev/null", O_PATH)) < 0 ||
        close(fd) != 0 || !quiet(in) || close(before) != 0 ||
        !next_is(in, wd, IN_CLOSE_WRITE, NULL)) {
        return fail("the opens and closes of /dev/null");
    }
    held();
    fd = open("/dev/null", O_WRONLY);
    copy = dup(fd);
    if (!next_is(in, wd, IN_OPEN, NULL) || (pid = fork()) < 0) {
        return fail("the fork");
    }
    if (pid == 0) {
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid || close(fd) != 0 || !quiet(in) || close(copy) != 0 ||
        !next_is(in, wd, IN_CLOSE_WRITE, NULL)) {
        return fail("the last close of a shared description");
    }
    held();
    close(in);
    return 0;
}

/** The check on the watch of /dev. */
static int dev_dir(void)
{
    int dir = inotify_init1(IN_NONBLOCK), wd = inotify_add_watch(dir, "/dev", EVENTS), fd;

    if (wd < 0 || (fd = open("/dev/zero", O_RDONLY)) < 0 || !next_is(dir, wd, IN_OPEN, "zero") ||
        close(fd) != 0 || !next_is(dir, wd, IN_CLOSE_NOWRITE, "zero")) {
        return fail("the watch of /dev");
    }
    close(dir);
    held();
    return 0;
}

/** The checks on a node that mknod made. */
static int made_node(void)
{
    int in = inotify_init1(IN_NONBLOCK), dev = inotify_init1(IN_NONBLOCK), fd, wd, dwd;

    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        !(made = (mkdtemp(mnt) != NULL)) ||
        !(mounted = (mount("tmpfs", mnt, "tmpfs", 0, NULL) == 0))) {
        return fail("a tmpfs of its own");
    }
    snprintf(node, sizeof(node), "%s/n", mnt);
    if (mknod(node, S_IFCHR | 0666, makedev(1, 3)) != 0 ||
        (wd = inotify_add_watch(in, node, EVENTS)) < 0 ||
        inotify_add_watch(dev, "/dev/null", EVENTS) < 0 || (fd = open(node, O_WRONLY)) < 0 ||
        !next_is(in, wd, IN_OPEN, NULL) || close(fd) != 0 ||
        !next_is(in, wd, IN_CLOSE_WRITE, NULL) || !quiet(dev)) {
        return fail("a node that mknod made");
    }
    inotify_rm_watch(in, wd);
    if (!next_is(in, wd, IN_IGNORED, NULL) || (dwd = inotify_add_watch(in, mnt, EVENTS)) < 0 ||
        (fd = open(node, O_RDONLY)) < 0 || !next_is(in, dwd, IN_OPEN, "n") || close(fd) != 0 ||
        !next_is(in, dwd, IN_CLOSE_NOWRITE, "n")) {
        return fail("the directory of a node that mknod made");
    }
    close(in);
    close(dev);
    if (umount(mnt) != 0) {
        return fail("the unmount after the closes");
    }
    mounted = 0;
    if (rmdir(mnt) != 0) {
        return fail("the unmount after the closes");
    }
    made = 0;
    held();
    return 0;
}

/** The checks on a pseudo-terminal's slave. */
static int pty_slave(void)
{
    int in = inotify_init1(IN_NONBLOCK), m = posix_openpt(O_RDWR | O_NOCTTY), fd, wd;
    const char *name = m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL;

    if (!name || (wd = inotify_add_watch(in, name, EVENTS)) < 0 ||
        (fd = open(name, O_RDWR | O_NOCTTY)) < 0 || !next_is(in, wd, IN_OPEN, NULL) ||
        close(fd) != 0 || !next_is(in, wd, IN_CLOSE_WRITE, NULL)) {
        return fail("a pseudo-terminal's slave");
    }
    close(m);
    close(in);
    held();
    return 0;
}

/** Check inotify events on device opens and closes. Takes the common
 * probe arguments and returns 0 on success or 1 when a check fails. */
int main(int argc, char **argv)
{
    unsigned int i;

    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.devwatchmusl"));
    for (i = 0; i < sizeof(assertion_id) / sizeof(assertion_id[0]); i++) {
        report_plan(assertion_id[i]);
    }
    if (dev_null() || dev_dir() || made_node() || pty_slave()) {
        return 1;
    }
    report_end();
    printf("DEVWATCHMUSL OK\n");
    return 0;
}
