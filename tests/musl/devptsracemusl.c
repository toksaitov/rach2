/**
 * devptsracemusl: stat files without pause on some processors while others
 * make and take down mounts of devpts, so that a walk of the mount table for
 * a file's mount meets a devpts that is being made or unmade.
 *
 * fstat of a pipe or an eventfd, whose device is on no mount, looks for a
 * synthetic mount of that device through every entry of the mount table,
 * and ustat of a device looks for its mount the same way; each reads a
 * devpts entry's instance behind its root. A devpts that another processor
 * is making is in the table, with its type, before it has a root, and one
 * being unmounted may have lost its root before it leaves the table.
 * The program makes that moment as often as it can: mounters mount and
 * unmount devpts by mount(2), with and without newinstance, and by fsopen,
 * fsmount and move_mount, closing every other fsmount's mount unplaced; at
 * each 16 of their mounts a copier makes a mount namespace that copies the
 * devpts mounts there are, mounts one of its own in it and lets it go with
 * the namespace. The statters call fstat and statx on a pipe, an eventfd, a
 * socket, /proc/self/stat, /dev/null, /dev/ptmx and a terminal of a mounted
 * devpts, call ustat on a device no mount has and on the device of every
 * mount /proc/self/mountinfo lists, and read the descriptors' fdinfo, until
 * every mounter has made its mounts. The kernel has no statmount or
 * listmount, so the statters do not call them.
 *
 * The count of mounts each mounter makes is `rounds=N`, 3000 by default; a
 * forced run gives more. The first mounter reports the count of all, as
 * etude's progress of the witness `mounts`, at each 2000th of its own, so
 * that a long run shows it goes on. `pause_us=N`, 0 by default, has each
 * mounter sleep N microseconds after each mount, so that a run of many
 * minutes stays within the 32 MiB of console etude keeps, since the kernel
 * logs every mount and unmount at the serial port.
 *
 * It works in a mount namespace of its own, made private, under a tmpfs of
 * the namespace's own at /tmp, so that it makes and removes nothing on the
 * machine's file systems; the namespace's end takes what is left. It must
 * run as root, on more than one processor to be of use.
 *
 * It prints `DEVPTSRACEMUSL OK` with the counts of mounts, stats and ustats
 * and exits 0 when every call gave what it should; `DEVPTSRACEMUSL FAIL
 * (detail)` and exits 1 otherwise. The fault it looks for stops the kernel,
 * which the case reads in the console. It writes etude's report records
 * (probe_report.h) for the case ETUDE_CASE names.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

#define TOP "/tmp/ptsrace"

/* The calls, which have one number in every ABI. */
#define NR_MOVE_MOUNT 429
#define NR_FSOPEN     430
#define NR_FSCONFIG   431
#define NR_FSMOUNT    432
#define NR_STATX      (SYS_statx)

#define SET_FLAG    0
#define CREATE      6
#define F_EMPTY     0x04u  /* MOVE_MOUNT_F_EMPTY_PATH */
#define EMPTY_PATH  0x1000 /* AT_EMPTY_PATH */
#define STATX_BASIC 0x7ffu
#define STATX_MNT   0x1000u     /* STATX_MNT_ID */
#define NO_DEV      0x7fffffffL /* a device number no mount has */

#define MOUNTERS  3
#define STATTERS  3
#define COPY_EACH 16 /* a copier's namespace for each COPY_EACH mounts */

extern char **environ;

/* What the processes share: the mounters that have ended, the counts, and
 * the first failure, which ends the run. */
struct shared {
    volatile int done;
    volatile int failed;
    volatile long mounts, stats, ustats;
    char why[96];
};

static struct shared *sh;

/* The assertions, in the order the program makes them. */
static const char *const assertion_id[] = {"setup", "mounts", "stats"};

/** Report one failed check, end the report there, and return 1. */
static int fail(const char *what)
{
    printf("DEVPTSRACEMUSL FAIL (%s: errno %d)\n", what, errno);
    report_stop(what);
    return 1;
}

/** In a child, record the run's first failure, `what` with errno, and end
 * the child. */
static void child_fail(const char *what)
{
    if (!sh->failed) {
        sh->failed = 1;
        snprintf(sh->why, sizeof(sh->why), "%s: errno %d", what, errno);
    }
    _exit(1);
}

/** fsopen(2). */
static int fs_open(const char *type, unsigned flags)
{
    return (int)syscall(NR_FSOPEN, type, flags);
}

/** fsconfig(2). */
static int fs_config(int fd, unsigned cmd, const char *key, const char *value, int aux)
{
    return (int)syscall(NR_FSCONFIG, fd, cmd, key, value, aux);
}

/** fsmount(2). */
static int fs_mount(int fd, unsigned flags, unsigned attr)
{
    return (int)syscall(NR_FSMOUNT, fd, flags, attr);
}

/** move_mount(2). */
static int move_mount_to(int from, const char *path, int to, const char *place, unsigned flags)
{
    return (int)syscall(NR_MOVE_MOUNT, from, path, to, place, flags);
}

/** Make a devpts at `dir` by mount(2) when `how` is even, with newinstance
 * every other time, and by fsopen and fsmount when it is odd, every other
 * such mount closed before it has a place. Return 0 or -1. */
static int devpts_up(const char *dir, long how)
{
    int fs, mnt, rc;

    if (how % 2 == 0) {
        return mount("devpts", dir, "devpts", 0, how % 4 == 0 ? "newinstance" : NULL);
    }
    fs = fs_open("devpts", 0);
    if (fs < 0) {
        return -1;
    }
    if (how % 4 == 1 && fs_config(fs, SET_FLAG, "newinstance", NULL, 0) != 0) {
        close(fs);
        return -1;
    }
    if (fs_config(fs, CREATE, NULL, NULL, 0) != 0) {
        close(fs);
        return -1;
    }
    mnt = fs_mount(fs, 0, 0);
    close(fs);
    if (mnt < 0) {
        return -1;
    }
    if (how % 4 == 3) {
        close(mnt);
        return 1;
    }
    rc = move_mount_to(mnt, "", AT_FDCWD, dir, F_EMPTY);
    close(mnt);
    return rc;
}

/** A mounter: make and unmake `rounds` devpts mounts at a directory of its
 * own. */
static void mounter(int k, long rounds, long pause_us)
{
    char dir[64];
    long i;
    int rc;

    snprintf(dir, sizeof(dir), TOP "/m%d", k);
    for (i = 0; i < rounds && !sh->failed; i++) {
        rc = devpts_up(dir, i + k);
        if (rc < 0) {
            child_fail("devpts mount");
        }
        if (rc == 0 && umount2(dir, 0) != 0) {
            child_fail("devpts unmount");
        }
        __sync_fetch_and_add(&sh->mounts, 1);
        if (pause_us > 0) {
            /* interval: a forced run's mounts, paced to the console's room */
            usleep((useconds_t)pause_us);
        }
        if (k == 0 && (i + 1) % 2000 == 0) {
            report_progress("mounts", (int)sh->mounts);
        }
    }
    __sync_fetch_and_add(&sh->done, 1);
    _exit(0);
}

/** The copier: until the mounters end, at each COPY_EACH of their mounts,
 * make a mount namespace that copies those there are, mount a devpts of its
 * own in it, and end, which takes the namespace and its mounts. */
static void copier(void)
{
    long next = 0;
    pid_t pid;
    int st;

    while (sh->done < MOUNTERS && !sh->failed) {
        if (sh->mounts < next) {
            sched_yield();
            continue;
        }
        next = sh->mounts + COPY_EACH;
        pid = fork();
        if (pid < 0) {
            child_fail("copier fork");
        }
        if (pid == 0) {
            if (unshare(CLONE_NEWNS) != 0 || mount("devpts", TOP "/c", "devpts", 0, NULL) != 0) {
                child_fail("copier namespace");
            }
            _exit(0);
        }
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            child_fail("copier child");
        }
    }
    _exit(0);
}

/** Read the file `fd` from its start to its end. */
static void drain(int fd)
{
    char buf[4096];

    lseek(fd, 0, SEEK_SET);
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

/** Call ustat on the device of each mount the mount table `mi` lists, and
 * return how many calls were made; a mount gone since the read is EINVAL. */
static long ustat_mounts(int mi)
{
    static char text[32768];
    char *line, *next;
    unsigned maj, min;
    char ub[64];
    long calls = 0;
    ssize_t len = 0, got;

    lseek(mi, 0, SEEK_SET);
    while (len < (ssize_t)sizeof(text) - 1 &&
           (got = read(mi, text + len, sizeof(text) - 1 - (size_t)len)) > 0) {
        len += got;
    }
    text[len] = '\0';
    for (line = text; *line; line = next) {
        next = strchr(line, '\n');
        next = next ? next + 1 : line + strlen(line);
        if (sscanf(line, "%*s %*s %u:%u", &maj, &min) != 2) {
            continue;
        }
        if (syscall(SYS_ustat, (unsigned long)(unsigned)makedev(maj, min), ub) != 0 &&
            errno != EINVAL) {
            child_fail("statter ustat of a mount");
        }
        calls++;
    }
    return calls;
}

/** A statter: fstat and statx the descriptors, call ustat on a device no
 * mount has and on each mount's, and read fdinfo, until the mounters end. */
static void statter(int k)
{
    int fds[8], p[2], s[2], nfd = 0, mi, fi, pty, i;
    char path[64], buf[512];
    long n = 0, us = 0;
    struct stat st;

    if (pipe(p) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        child_fail("statter descriptors");
    }
    fds[nfd++] = p[0];
    fds[nfd++] = p[1];
    fds[nfd++] = s[0];
    fds[nfd++] = eventfd(0, 0);
    fds[nfd++] = open("/proc/self/stat", O_RDONLY);
    fds[nfd++] = open("/dev/null", O_RDONLY);
    pty = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    fds[nfd++] = pty;
    if (pty >= 0 && unlockpt(pty) == 0 && ptsname_r(pty, path, sizeof(path)) == 0) {
        fds[nfd++] = open(path, O_RDWR | O_NOCTTY);
    } else {
        fds[nfd++] = -1;
    }
    for (i = 0; i < nfd; i++) {
        if (fds[i] < 0) {
            child_fail("statter open");
        }
    }
    mi = open("/proc/self/mountinfo", O_RDONLY);
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fds[k % nfd]);
    fi = open(path, O_RDONLY);
    if (mi < 0 || fi < 0) {
        child_fail("statter proc");
    }
    while (sh->done < MOUNTERS && !sh->failed) {
        for (i = 0; i < nfd; i++) {
            if (fstat(fds[i], &st) != 0 ||
                syscall(NR_STATX, fds[i], "", EMPTY_PATH, STATX_BASIC | STATX_MNT, buf) != 0) {
                child_fail("statter stat");
            }
        }
        if (syscall(SYS_ustat, NO_DEV, buf) != -1 || errno != EINVAL) {
            child_fail("statter ustat");
        }
        if (++n % 16 == 0) {
            us += ustat_mounts(mi);
        }
        if (n % 64 == 0) {
            drain(fi);
            stat("/dev/pts/ptmx", &st);
        }
    }
    __sync_fetch_and_add(&sh->stats, n * nfd * 2);
    __sync_fetch_and_add(&sh->ustats, n + us);
    _exit(0);
}

/** Make the namespace and the directories the mounters use. Return 0 or 1. */
static int setup(void)
{
    char dir[64];
    int k;

    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        mount("none", "/tmp", "tmpfs", 0, NULL) != 0 || mkdir(TOP, 0755) != 0 ||
        mkdir(TOP "/c", 0755) != 0) {
        return fail("a namespace of its own");
    }
    for (k = 0; k < MOUNTERS; k++) {
        snprintf(dir, sizeof(dir), TOP "/m%d", k);
        if (mkdir(dir, 0755) != 0) {
            return fail("a mounter's directory");
        }
    }
    report_held();
    return 0;
}

int main(int argc, char **argv)
{
    pid_t pids[MOUNTERS + STATTERS + 1];
    long rounds, pause_us;
    int i, n = 0, st, bad = 0;
    unsigned k;

    probe_args(argc, argv);
    rounds = strtol(probe_arg("rounds", "3000"), NULL, 10);
    pause_us = strtol(probe_arg("pause_us", "0"), NULL, 10);
    setvbuf(stdout, NULL, _IONBF, 0);
    report_begin(report_case(environ, "guest.default.devptsracemusl"));
    for (k = 0; k < sizeof(assertion_id) / sizeof(assertion_id[0]); k++) {
        report_plan(assertion_id[k]);
    }
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED || rounds <= 0) {
        return fail("shared counters");
    }
    if (setup() != 0) {
        return 1;
    }
    for (i = 0; i < STATTERS + MOUNTERS + 1; i++) {
        pids[n] = fork();
        if (pids[n] < 0) {
            sh->failed = 1;
            break;
        }
        if (pids[n] == 0) {
            if (i < STATTERS) {
                statter(i);
            } else if (i < STATTERS + MOUNTERS) {
                mounter(i - STATTERS, rounds, pause_us);
            } else {
                copier();
            }
        }
        n++;
    }
    for (i = 0; i < n; i++) {
        if (waitpid(pids[i], &st, 0) != pids[i] || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            bad = 1;
        }
    }
    if (sh->failed || bad) {
        errno = 0;
        return fail(sh->why[0] ? sh->why : "a child did not end well");
    }
    if (sh->mounts != rounds * MOUNTERS) {
        return fail("the mounters' count");
    }
    report_held();
    if (sh->stats <= 0) {
        return fail("no stat was made");
    }
    report_held();
    umount2(TOP, MNT_DETACH);
    printf("DEVPTSRACEMUSL OK mounts=%ld stats=%ld ustats=%ld\n", sh->mounts, sh->stats,
           sh->ustats);
    report_end();
    return 0;
}
