/**
 * inotifymusl: check inotify's events and errors as Linux reports them.
 *
 * A watch of a directory reports a file made, opened, written twice (one
 * IN_MODIFY, since the second merges with the first), closed, its mode changed,
 * read and closed again, moved away with a cookie that pairs its two events,
 * linked, unlinked, and a directory made and removed with IN_ISDIR. A watch of
 * the file itself reports its attribute change, its opens and closes, the move
 * of it, the changes of its links, and its removal, after which the watch is
 * gone with IN_IGNORED. A rename to the same name, or to the file's other name,
 * changes nothing and reports nothing. A read too small for the next event is
 * EINVAL, an empty queue of a nonblocking instance is EAGAIN, FIONREAD gives
 * the bytes a read returns, and poll shows when an event is queued. A second
 * watch of the same file changes the first and returns its descriptor, with
 * IN_MASK_CREATE it fails with EEXIST, a one-shot watch is removed after its
 * first event, and inotify_rm_watch queues IN_IGNORED. What a program does
 * through a descriptor is told to the directory its file is in at that moment,
 * under the name the file has there: a file opened before the watch, renamed,
 * moved to another directory or exchanged with another, one opened by the
 * second of its two names, and a directory; and one whose name was removed
 * under the name it had, but for what a watch with IN_EXCL_UNLINK leaves out,
 * which is not a truncation. A directory hears of each getdents of it, and a
 * file of each extended attribute set or removed. The watch of a file or of a
 * directory with no name left ends when its last descriptor is closed and its
 * last mapping is gone. A device and a directory that were open before the
 * watch, the directory by its path or as ".", are told to the directory they
 * are in. A file made with the name of a removed one that is open tells the
 * watch of the removed one nothing. inotify_init made with inline assembly
 * leaves the caller's EBX, which i386 code keeps its global offset table in, as
 * it was, and on x86-64 its RDI, where inotify_init1 takes its flags.
 *
 * The directory watched is /dev/shm/inotifymusl, or the one the argument
 * `dir=PATH` names, which must be on a tmpfs, as a native run gives it under
 * the case's own (tests/native/Readme.md). A second one, which may be on any
 * file system, is made in the working directory.
 *
 * The order of two watches' events of one call is judged where Linux and Rach2
 * have the same, which is not so for a change of attributes and for the removal
 * of a file that nobody has open.
 *
 * Prints `INOTIFYMUSL OK` and exits 0 on success, and prints
 * `INOTIFYMUSL FAIL (detail)` and exits 1 otherwise. Writes etude's report
 * records (../probe_report.h) for the case ETUDE_CASE names, an assertion for
 * each check `checks` lists; a failure leaves the checks after it not run.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

extern char **environ;

/* On tmpfs, which has hard links, where the KRFFS root has none. */
static const char *dir_path = "/dev/shm/inotifymusl";
#define DIR_PATH dir_path

/* The flag of renameat2 that swaps two names, which musl does not declare. */
#define SWAP_NAMES 2

/* What the directories of `opened` are watched for: what is done to a file
 * through a descriptor. */
#define DONE (IN_MODIFY | IN_ACCESS | IN_ATTRIB | IN_CLOSE)

/* The directory of `alone` on the file system of the working
 * directory, the KRFFS root in the guest, which has no name cache of its own
 * tree (`vfs_dir_entry`). */
#define HERE "inotifymusl.d"

/**
 * The path of `name` in `DIR_PATH`, in one of four buffers used in turn, so
 * that the paths of the arguments of one call stay apart.
 */
static const char *at(const char *name)
{
    static char paths[4][256];
    static int next;
    char *p = paths[next++ % 4];

    snprintf(p, sizeof(paths[0]), "%s/%s", DIR_PATH, name);
    return p;
}

/* An event a read must return: its watch, its mask, and its name or "". */
struct want {
    int wd;
    unsigned int mask;
    const char *name;
};

/* How `expect` compares: APART takes the events of each watch in order and
 * those of two watches in any, and NAMED passes over an event under a name that
 * no event wanted has, that of another program's file. */
#define APART 1
#define NAMED 2

/* The checks, one assertion each, in the order the program makes them, and
 * the text it prints for each that fails. */
enum {
    INIT1,
    REGISTER_KEPT,
    WATCH_DIR,
    FILE_TO_WATCH,
    WATCH_FILE,
    CALLS_WATCHED,
    EVENTS,
    SMALL_READ,
    SMALL_READ_EVENTS,
    EMPTY_EAGAIN,
    RM_WATCH_EINVAL,
    WATCH_ENOENT,
    ONLYDIR_ENOTDIR,
    NO_EVENTS_EINVAL,
    NOT_INSTANCE_EINVAL,
    SECOND_WATCH,
    MASK_CREATE_EEXIST,
    RM_WATCH,
    RM_WATCH_IGNORED,
    POLL_EMPTY,
    ONESHOT_WATCH,
    POLL_READABLE,
    ONESHOT_EVENTS,
    OPENED_WATCHES,
    OPENED_EARLY,
    OPENED_RENAMED,
    OPENED_MOVED,
    OPENED_EXCHANGED,
    OPENED_SECOND_NAME,
    OPENED_REMOVED,
    OPENED_EXCL_UNLINK,
    OPENED_DIRECTORY,
    READ_DIRECTORY,
    REMOVED_DIRECTORY,
    SET_ATTRIBUTE,
    CUT_REMOVED,
    REMOVED_OPEN,
    REMOVED_MAPPED,
    REPLACED_OPEN,
    DEVICE_EARLY,
    DIRECTORY_EARLY,
    NAME_AGAIN,
    CHECKS
};

static const struct {
    const char *id;
    const char *text;
} checks[CHECKS] = {
    {"init1", "inotify_init1"},
    {"register-kept", "inotify_init changed the caller's register"},
    {"watch-dir", "inotify_add_watch of a directory"},
    {"file-to-watch", "a file to watch"},
    {"watch-file", "inotify_add_watch of a file"},
    {"calls-watched", "the calls watched"},
    {"events", "the events of a directory and a file"},
    {"small-read", "a read too small for an event was not EINVAL"},
    {"small-read-events", "the events after a small read"},
    {"empty-eagain", "an empty queue was not EAGAIN"},
    {"rm-watch-einval", "inotify_rm_watch of no watch was not EINVAL"},
    {"watch-enoent", "a watch of no file was not ENOENT"},
    {"onlydir-enotdir", "IN_ONLYDIR of a file was not ENOTDIR"},
    {"no-events-einval", "a watch of no events was not EINVAL"},
    {"not-instance-einval", "a watch on a descriptor of no instance was not EINVAL"},
    {"second-watch", "a second watch of a directory did not return the first's descriptor"},
    {"mask-create-eexist", "IN_MASK_CREATE of a watched directory was not EEXIST"},
    {"rm-watch", "inotify_rm_watch"},
    {"rm-watch-ignored", "the IN_IGNORED of inotify_rm_watch"},
    {"poll-empty", "an empty instance polled readable"},
    {"oneshot-watch", "a one-shot watch"},
    {"poll-readable", "an instance with an event did not poll readable"},
    {"oneshot-events", "a one-shot watch"},
    {"opened-watches", "two directories to watch"},
    {"opened-early", "a file opened before the watch"},
    {"opened-renamed", "a file renamed while it is open"},
    {"opened-moved", "a file moved to another directory while it is open"},
    {"opened-exchanged", "two open files that exchanged names"},
    {"opened-second-name", "a file opened by the second of its names"},
    {"opened-removed", "a file removed while it is open"},
    {"opened-excl-unlink", "a file removed while it is open, under IN_EXCL_UNLINK"},
    {"opened-directory", "a directory moved and removed while it is open"},
    {"read-directory", "a directory that is read"},
    {"removed-directory", "a directory removed while it is open"},
    {"set-attribute", "an extended attribute set and removed"},
    {"cut-removed", "a removed file that is truncated, under IN_EXCL_UNLINK"},
    {"removed-open", "a watched file removed while it is open"},
    {"removed-mapped", "a watched file removed while it is mapped"},
    {"replaced-open", "a watched file replaced by a rename while it is open"},
    {"device-early", "a device opened before the watch"},
    {"directory-early", "a directory opened before the watch"},
    {"name-again", "a new file with the name of a removed one that is open"},
};

/** In the process that began the report, report every check before `check`
 * as held, `check` as failed with `why`, those after it as not run, and the
 * report's end; with `check` CHECKS, every check held. */
static void report_at(int check, const char *why)
{
    int i;

    if (report_ended || report_getpid() != report_owner) {
        return;
    }
    for (i = 0; i < CHECKS; i++) {
        if (i < check) {
            report_pass(checks[i].id);
        } else if (i == check) {
            report_fail(checks[i].id, why);
        } else {
            report_notrun(checks[i].id, "an earlier check failed");
        }
    }
    report_end();
}

/** Report that the check `check` failed as `what`, with errno, and return 1,
 * the failure status. */
static int fail_as(int check, const char *what)
{
    printf("INOTIFYMUSL FAIL (%s: errno %d)\n", what, errno);
    report_at(check, what);
    return 1;
}

/** Report that the check `check` failed, with errno, and return 1. */
static int fail(int check)
{
    return fail_as(check, checks[check].text);
}

/** The event of `w`, of `n`, that the event `ev` answers, the `i`th read: the
 * `i`th, or with APART in `how` the first of its watch that `used` does not
 * have; -1 when that is another event or there is none, and -2 for one that
 * NAMED passes over. */
static int wanted(const struct inotify_event *ev, const struct want *w, int n, int i, int how,
                  unsigned long used)
{
    const char *name = ev->len ? ev->name : "";
    int named = 0, k;

    for (k = 0; k < n; k++) {
        named |= strcmp(name, w[k].name) == 0;
    }
    if ((how & NAMED) && !named) {
        return -2;
    }
    if (how & APART) {
        for (i = 0; i < n && ((used >> i & 1) || w[i].wd != ev->wd); i++) {
        }
    }
    return i < n && ev->wd == w[i].wd && ev->mask == w[i].mask && strcmp(name, w[i].name) == 0 ? i
                                                                                               : -1;
}

/**
 * Read the queue of `fd` and compare it, as `how` says, with the `n` events of
 * `w`, at most 32, the cookies of each IN_MOVED_FROM and the IN_MOVED_TO after
 * it equal and not zero, every other cookie zero, as the check `check`. Returns
 * 0, or 1 after naming the event that differed.
 */
static int expect_as(int fd, const struct want *w, int n, int check, int how)
{
    const char *what = checks[check].text;
    char buf[4096] __attribute__((aligned(8)));
    char *p;
    int avail = -1, i = 0, k;
    unsigned int cookie = 0;
    unsigned long used = 0;
    ssize_t got;

    if (ioctl(fd, FIONREAD, &avail) != 0) {
        return fail_as(check, "FIONREAD");
    }
    got = read(fd, buf, sizeof buf);
    if (got < 0 || (got != avail && !(how & NAMED))) {
        return fail(check);
    }
    for (p = buf; p < buf + got; p += sizeof(struct inotify_event) + (size_t)avail) {
        struct inotify_event *ev = (struct inotify_event *)p;
        const char *name = ev->len ? ev->name : "";

        avail = (int)ev->len;
        k = wanted(ev, w, n, i, how, used);
        if (k == -2) {
            continue;
        }
        if (k < 0) {
            printf("INOTIFYMUSL FAIL (%s: event %d is wd %d mask %#x name \"%s\")\n", what, i,
                   ev->wd, ev->mask, name);
            report_at(check, what);
            return 1;
        }
        used |= 1ul << k;
        i++;
        if (ev->mask & IN_MOVED_FROM) {
            cookie = ev->cookie;
        }
        if ((ev->mask & (IN_MOVED_FROM | IN_MOVED_TO)) ? ev->cookie == 0 || ev->cookie != cookie
                                                       : ev->cookie != 0) {
            return fail_as(check, "a cookie did not pair a move's two events");
        }
    }
    if (i != n) {
        return fail(check);
    }
    return 0;
}

/** `expect_as` for the events in their order. */
static int expect(int fd, const struct want *w, int n, int check)
{
    return expect_as(fd, w, n, check, 0);
}

/**
 * Watch `DIR_PATH` and a file in it on the instance `fd`, make the calls
 * watched, and compare the events queued, those of each watch in their order.
 * The directory's watch descriptor, which must be 1, is left in `*wd`. Returns
 * 0, or 1 once the failure is reported.
 */
static int events(int fd, int *wd)
{
    int f, wf;
    char c;

    *wd = inotify_add_watch(fd, DIR_PATH, IN_ALL_EVENTS);
    if (*wd != 1) {
        return fail(WATCH_DIR);
    }
    f = open(at("a"), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (f < 0 || write(f, "x", 1) != 1 || write(f, "y", 1) != 1 || close(f) != 0) {
        return fail(FILE_TO_WATCH);
    }
    wf = inotify_add_watch(fd, at("a"), IN_ALL_EVENTS);
    if (wf != 2) {
        return fail(WATCH_FILE);
    }
    f = open(at("a"), O_RDONLY);
    if (chmod(at("a"), 0600) != 0 || f < 0 || read(f, &c, 1) != 1 || close(f) != 0 ||
        rename(at("a"), at("b")) != 0 || rename(at("b"), at("b")) != 0 ||
        link(at("b"), at("c")) != 0 || rename(at("b"), at("c")) != 0 || unlink(at("c")) != 0 ||
        unlink(at("b")) != 0 || mkdir(at("d"), 0755) != 0 || rmdir(at("d")) != 0) {
        return fail(CALLS_WATCHED);
    }
    {
        static const struct want w[] = {{1, IN_CREATE, "a"},
                                        {1, IN_OPEN, "a"},
                                        {1, IN_MODIFY, "a"},
                                        {1, IN_CLOSE_WRITE, "a"},
                                        {2, IN_OPEN, ""},
                                        {1, IN_OPEN, "a"},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_ATTRIB, "a"},
                                        {2, IN_ACCESS, ""},
                                        {1, IN_ACCESS, "a"},
                                        {2, IN_CLOSE_NOWRITE, ""},
                                        {1, IN_CLOSE_NOWRITE, "a"},
                                        {1, IN_MOVED_FROM, "a"},
                                        {1, IN_MOVED_TO, "b"},
                                        {2, IN_MOVE_SELF, ""},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_CREATE, "c"},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_DELETE, "c"},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_DELETE, "b"},
                                        {2, IN_DELETE_SELF, ""},
                                        {2, IN_IGNORED, ""},
                                        {1, IN_CREATE | IN_ISDIR, "d"},
                                        {1, IN_DELETE | IN_ISDIR, "d"}};

        return expect_as(fd, w, (int)(sizeof w / sizeof w[0]), EVENTS, APART);
    }
}

/**
 * Check the errors of read, inotify_add_watch and inotify_rm_watch on the
 * instance `fd`, a second watch of the directory watched as `wd`, poll, and a
 * one-shot watch. Returns 0, or 1 once the failure is reported.
 */
static int refusals(int fd, int wd)
{
    char small[8];
    struct pollfd pf;

    close(open(at("e"), O_CREAT | O_WRONLY, 0644));
    if (read(fd, small, sizeof small) != -1 || errno != EINVAL) {
        return fail(SMALL_READ);
    }
    {
        static const struct want w[] = {
            {1, IN_CREATE, "e"}, {1, IN_OPEN, "e"}, {1, IN_CLOSE_WRITE, "e"}};

        if (expect(fd, w, 3, SMALL_READ_EVENTS)) {
            return 1;
        }
    }
    if (read(fd, small, sizeof small) != -1 || errno != EAGAIN) {
        return fail(EMPTY_EAGAIN);
    }
    if (inotify_rm_watch(fd, 999) != -1 || errno != EINVAL) {
        return fail(RM_WATCH_EINVAL);
    }
    if (inotify_add_watch(fd, "/nonexistent", IN_MODIFY) != -1 || errno != ENOENT) {
        return fail(WATCH_ENOENT);
    }
    if (inotify_add_watch(fd, at("e"), IN_MODIFY | IN_ONLYDIR) != -1 || errno != ENOTDIR) {
        return fail(ONLYDIR_ENOTDIR);
    }
    if (inotify_add_watch(fd, DIR_PATH, 0) != -1 || errno != EINVAL) {
        return fail(NO_EVENTS_EINVAL);
    }
    if (inotify_add_watch(0, DIR_PATH, IN_MODIFY) != -1 || errno != EINVAL) {
        return fail(NOT_INSTANCE_EINVAL);
    }
    if (inotify_add_watch(fd, DIR_PATH, IN_CREATE) != wd) {
        return fail(SECOND_WATCH);
    }
    if (inotify_add_watch(fd, DIR_PATH, IN_CREATE | IN_MASK_CREATE) != -1 || errno != EEXIST) {
        return fail(MASK_CREATE_EEXIST);
    }
    if (inotify_rm_watch(fd, wd) != 0) {
        return fail(RM_WATCH);
    }
    {
        static const struct want w[] = {{1, IN_IGNORED, ""}};

        if (expect(fd, w, 1, RM_WATCH_IGNORED)) {
            return 1;
        }
    }
    pf.fd = fd;
    pf.events = POLLIN;
    if (poll(&pf, 1, 0) != 0) {
        return fail(POLL_EMPTY);
    }
    if (inotify_add_watch(fd, DIR_PATH, IN_CREATE | IN_ONESHOT) != 3) {
        return fail(ONESHOT_WATCH);
    }
    close(open(at("f"), O_CREAT | O_WRONLY, 0644));
    close(open(at("g"), O_CREAT | O_WRONLY, 0644));
    if (poll(&pf, 1, 0) != 1 || !(pf.revents & POLLIN)) {
        return fail(POLL_READABLE);
    }
    {
        static const struct want w[] = {{3, IN_CREATE, "f"}, {3, IN_IGNORED, ""}};

        return expect(fd, w, 2, ONESHOT_EVENTS);
    }
}

#if defined __x86_64__
/**
 * Check that inotify_init (253), which the kernel serves as inotify_init1
 * without flags, leaves the caller's RDI, where inotify_init1 takes them, as
 * it was: `syscall` keeps every register but RAX, RCX and R11. Returns 0, or
 * 1 once the failure is reported.
 */
static int register_kept(void)
{
    unsigned long di;
    long r;

    __asm__ __volatile__("syscall"
                         : "=a"(r), "=D"(di)
                         : "0"(253L), "1"(0xA5A5A5A5A5A5A5A5UL)
                         : "rcx", "r11", "memory");
    if (r < 0 || di != 0xA5A5A5A5A5A5A5A5UL) {
        return fail_as(REGISTER_KEPT, "inotify_init changed the caller's RDI");
    }
    close((int)r);
    return 0;
}
#else
/**
 * Check that inotify_init (291), which the kernel serves as inotify_init1
 * without flags, leaves the caller's EBX as it was. Returns 0, or 1 once the
 * failure is reported.
 */
static int register_kept(void)
{
    unsigned int b;
    int r;

    __asm__ __volatile__("int $0x80" : "=a"(r), "=b"(b) : "0"(291), "1"(0xA5A5A5A5u) : "memory");
    if (r < 0 || b != 0xA5A5A5A5u) {
        return fail_as(REGISTER_KEPT, "inotify_init changed the caller's EBX");
    }
    close(r);
    return 0;
}
#endif

/** Write a byte to the file open as `f`, read one and set its mode: 0, or -1
 * with errno. */
static int use(int f)
{
    char c;

    return write(f, "x", 1) == 1 && pread(f, &c, 1, 0) == 1 ? fchmod(f, 0600) : -1;
}

/** Use the file open as `f`, and close it when `last`, and compare what that
 * queues on the instance `fd` with the events of the watch `wd` under `name`,
 * as the check `check`. Returns 0, or 1 once the failure is reported. */
static int use_told(int fd, int f, int last, int wd, const char *name, int check)
{
    struct want w[4] = {
        {0, IN_MODIFY, ""}, {0, IN_ACCESS, ""}, {0, IN_ATTRIB, ""}, {0, IN_CLOSE_WRITE, ""}};
    int i;

    for (i = 0; i < 4; i++) {
        w[i].wd = wd;
        w[i].name = name;
    }
    if (use(f) != 0 || (last && close(f) != 0)) {
        return fail(check);
    }
    return expect(fd, w, last ? 4 : 3, check);
}

/** The checks of `opened` whose file is renamed, on the instance `fd`: the
 * directories "p" and "q" become its watches 1 and 2, and the file is left open
 * as `*f`, with the name "p/d". Returns 0, or 1 once the failure is
 * reported. */
static int opened_moves(int fd, int *f)
{
    int g;

    if (mkdir(at("p"), 0755) != 0 || mkdir(at("q"), 0755) != 0 ||
        (*f = open(at("p/a"), O_CREAT | O_RDWR, 0600)) < 0 ||
        inotify_add_watch(fd, at("p"), DONE) != 1 || inotify_add_watch(fd, at("q"), DONE) != 2) {
        return fail(OPENED_WATCHES);
    }
    if (use_told(fd, *f, 0, 1, "a", OPENED_EARLY)) {
        return 1;
    }
    if (rename(at("p/a"), at("p/b")) != 0) {
        return fail(OPENED_RENAMED);
    }
    if (use_told(fd, *f, 0, 1, "b", OPENED_RENAMED)) {
        return 1;
    }
    if (rename(at("p/b"), at("q/c")) != 0) {
        return fail(OPENED_MOVED);
    }
    if (use_told(fd, *f, 0, 2, "c", OPENED_MOVED)) {
        return 1;
    }
    g = open(at("p/d"), O_CREAT | O_RDWR, 0600);
    if (g < 0 ||
        syscall(SYS_renameat2, AT_FDCWD, at("p/d"), AT_FDCWD, at("q/c"), SWAP_NAMES) != 0) {
        return fail(OPENED_EXCHANGED);
    }
    return use_told(fd, *f, 0, 1, "d", OPENED_EXCHANGED) ||
           use_told(fd, g, 1, 2, "c", OPENED_EXCHANGED);
}

/** The checks of `opened` whose names are removed, on the instance `fd`, with
 * the file "p/d" open as `f`, which is closed. Returns 0, or 1 once the failure
 * is reported. */
static int opened_removals(int fd, int f)
{
    static const struct want excl[] = {{1, IN_ATTRIB, "a"}};
    int g;

    if (link(at("p/d"), at("q/e")) != 0 || (g = open(at("q/e"), O_RDWR)) < 0) {
        return fail(OPENED_SECOND_NAME);
    }
    if (use_told(fd, g, 1, 2, "e", OPENED_SECOND_NAME)) {
        return 1;
    }
    if (unlink(at("p/d")) != 0) {
        return fail(OPENED_REMOVED);
    }
    if (use_told(fd, f, 1, 1, "d", OPENED_REMOVED)) {
        return 1;
    }
    f = open(at("p/a"), O_CREAT | O_RDWR, 0600);
    if (f < 0 || inotify_add_watch(fd, at("p"), DONE | IN_EXCL_UNLINK) != 1) {
        return fail(OPENED_EXCL_UNLINK);
    }
    if (use_told(fd, f, 0, 1, "a", OPENED_EXCL_UNLINK)) {
        return 1;
    }
    if (unlink(at("p/a")) != 0 || use(f) != 0 || close(f) != 0) {
        return fail(OPENED_EXCL_UNLINK);
    }
    return expect(fd, excl, 1, OPENED_EXCL_UNLINK);
}

/** The check of `opened` of a directory, "p/s", on the instance `fd`. Returns
 * 0, or 1 once the failure is reported. */
static int opened_directory(int fd)
{
    static const struct want moved[] = {{2, IN_ATTRIB | IN_ISDIR, "t"},
                                        {2, IN_CLOSE_NOWRITE | IN_ISDIR, "t"}};
    int f;

    if (mkdir(at("p/s"), 0755) != 0 || (f = open(at("p/s"), O_RDONLY | O_DIRECTORY)) < 0 ||
        rename(at("p/s"), at("q/t")) != 0 || fchmod(f, 0700) != 0 || rmdir(at("q/t")) != 0 ||
        close(f) != 0) {
        return fail(OPENED_DIRECTORY);
    }
    return expect(fd, moved, 2, OPENED_DIRECTORY);
}

/** Check, on an instance of its own and with no other watch, what the watches
 * of two directories hear of descriptors whose files have other names than when
 * they were opened, and remove all it made. Returns 0, or 1 once the failure is
 * reported. */
static int opened(void)
{
    static const char *const files[] = {"p/a", "p/b", "p/d", "q/c", "q/e"};
    static const char *const dirs[] = {"p/s", "q/t", "p", "q"};
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    unsigned int i;
    int f, rc;

    rc = fd < 0 ? fail(OPENED_WATCHES)
                : opened_moves(fd, &f) || opened_removals(fd, f) || opened_directory(fd);
    for (i = 0; i < sizeof files / sizeof files[0]; i++) {
        unlink(at(files[i]));
    }
    for (i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        rmdir(at(dirs[i]));
    }
    close(fd);
    return rc;
}

/** The size of the array `a`, for `expect`. */
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/** On the instance `fd`, the directory "p/s" is read until its end, and once
 * into memory too small for an entry, which each tell it and "p" of a read;
 * then it is removed, and a read of it, now ENOENT, tells nobody, and its watch
 * ends with its close. Returns 0, or 1 once the failure is reported. */
static int read_directory(int fd)
{
    static const struct want reads[] = {
        {1, IN_OPEN | IN_ISDIR, "s"},   {2, IN_OPEN | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""}};
    static const struct want removed[] = {{1, IN_DELETE | IN_ISDIR, "s"}};
    static const struct want closed[] = {{1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
                                         {2, IN_CLOSE_NOWRITE | IN_ISDIR, ""},
                                         {2, IN_DELETE_SELF, ""},
                                         {2, IN_IGNORED, ""}};
    char buf[512] __attribute__((aligned(8)));
    int d;

    if (mkdir(at("p/s"), 0755) != 0 || inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/s"), IN_ALL_EVENTS) != 2 ||
        (d = open(at("p/s"), O_RDONLY | O_DIRECTORY)) < 0 ||
        syscall(SYS_getdents64, d, buf, sizeof buf) <= 0 ||
        syscall(SYS_getdents64, d, buf, sizeof buf) != 0 || lseek(d, 0, SEEK_SET) != 0 ||
        syscall(SYS_getdents64, d, buf, 1) != -1 || errno != EINVAL) {
        return fail(READ_DIRECTORY);
    }
    if (expect(fd, reads, COUNT(reads), READ_DIRECTORY)) {
        return 1;
    }
    if (rmdir(at("p/s")) != 0 || syscall(SYS_getdents64, d, buf, sizeof buf) != -1 ||
        errno != ENOENT) {
        return fail(REMOVED_DIRECTORY);
    }
    if (expect(fd, removed, COUNT(removed), REMOVED_DIRECTORY)) {
        return 1;
    }
    return close(d) != 0 ? fail(REMOVED_DIRECTORY)
                         : expect(fd, closed, COUNT(closed), REMOVED_DIRECTORY);
}

/** On the instance `fd`, the file "p/a" has an extended attribute set and
 * removed through a descriptor and by its path, of which "p" and the file each
 * hear, and not of a read of one or of the removal of one it does not have.
 * Returns 0, or 1 once the failure is reported. */
static int set_attribute(int fd)
{
    static const struct want w[] = {{1, IN_ATTRIB, "a"}, {2, IN_ATTRIB, ""},  {1, IN_ATTRIB, "a"},
                                    {2, IN_ATTRIB, ""},  {1, IN_ATTRIB, "a"}, {2, IN_ATTRIB, ""},
                                    {1, IN_ATTRIB, "a"}, {2, IN_ATTRIB, ""}};
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600);
    char c;

    if (f < 0 || inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 ||
        fsetxattr(f, "user.a", "1", 1, 0) != 0 || fgetxattr(f, "user.a", &c, 1) != 1 ||
        fremovexattr(f, "user.a") != 0 || fremovexattr(f, "user.a") != -1 || errno != ENODATA ||
        setxattr(at("p/a"), "user.b", "2", 1, 0) != 0 || lremovexattr(at("p/a"), "user.b") != 0) {
        return fail(SET_ATTRIBUTE);
    }
    if (expect_as(fd, w, COUNT(w), SET_ATTRIBUTE, APART)) {
        return 1;
    }
    return close(f) != 0 ? fail(SET_ATTRIBUTE) : 0;
}

/** On the instance `fd`, the file "p/a" and its directory are watched with
 * IN_EXCL_UNLINK, and the file is removed: they hear of ftruncate and of
 * O_TRUNC, and not of the write, the open and the closes beside them. Returns
 * 0, or 1 once the failure is reported. */
static int cut_removed(int fd)
{
    static const struct want one[] = {{1, IN_MODIFY, "a"}, {2, IN_MODIFY, ""}};
    static const struct want end[] = {{2, IN_DELETE_SELF, ""}, {2, IN_IGNORED, ""}};
    const uint32_t mask = IN_MODIFY | IN_OPEN | IN_CLOSE | IN_DELETE_SELF | IN_EXCL_UNLINK;
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600), g;
    char again[32];

    if (f < 0 || inotify_add_watch(fd, at("p"), mask) != 1 ||
        inotify_add_watch(fd, at("p/a"), mask) != 2 || unlink(at("p/a")) != 0 ||
        write(f, "xyz", 3) != 3 || ftruncate(f, 1) != 0) {
        return fail(CUT_REMOVED);
    }
    if (expect(fd, one, COUNT(one), CUT_REMOVED)) {
        return 1;
    }
    snprintf(again, sizeof again, "/proc/self/fd/%d", f);
    if ((g = open(again, O_WRONLY | O_TRUNC)) < 0 || close(g) != 0) {
        return fail(CUT_REMOVED);
    }
    if (expect(fd, one, COUNT(one), CUT_REMOVED)) {
        return 1;
    }
    return close(f) != 0 ? fail(CUT_REMOVED) : expect(fd, end, COUNT(end), CUT_REMOVED);
}

/** On the instance `fd`, the watched file "p/a" is removed with two descriptors
 * open on it: its watch ends when the second is closed, after the close.
 * Returns 0, or 1 once the failure is reported. */
static int removed_open(int fd)
{
    static const struct want removed[] = {{2, IN_ATTRIB, ""}, {1, IN_DELETE, "a"}};
    static const struct want closed[] = {{1, IN_CLOSE_WRITE, "a"},
                                         {2, IN_CLOSE_WRITE, ""},
                                         {2, IN_DELETE_SELF, ""},
                                         {2, IN_IGNORED, ""}};
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600), g = open(at("p/a"), O_RDWR);

    if (f < 0 || g < 0 || inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 || unlink(at("p/a")) != 0) {
        return fail(REMOVED_OPEN);
    }
    if (expect(fd, removed, COUNT(removed), REMOVED_OPEN)) {
        return 1;
    }
    if (close(f) != 0) {
        return fail(REMOVED_OPEN);
    }
    if (expect(fd, closed, 2, REMOVED_OPEN)) {
        return 1;
    }
    return close(g) != 0 ? fail(REMOVED_OPEN) : expect(fd, closed, COUNT(closed), REMOVED_OPEN);
}

/** On the instance `fd`, the watched file "p/a" is removed and its descriptor
 * closed while it is mapped: the mapping keeps the open file, so that its close
 * is told and its watch ends at munmap. Returns 0, or 1 once the failure is
 * reported. */
static int removed_mapped(int fd)
{
    static const struct want removed[] = {{1, IN_ATTRIB, ""}};
    static const struct want ended[] = {
        {1, IN_CLOSE_WRITE, ""}, {1, IN_DELETE_SELF, ""}, {1, IN_IGNORED, ""}};
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600);
    void *map = MAP_FAILED;

    if (f < 0 || ftruncate(f, 4096) != 0 ||
        (map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, f, 0)) == MAP_FAILED ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 1 || unlink(at("p/a")) != 0 ||
        close(f) != 0) {
        return fail(REMOVED_MAPPED);
    }
    if (expect(fd, removed, COUNT(removed), REMOVED_MAPPED)) {
        return 1;
    }
    return munmap(map, 4096) != 0 ? fail(REMOVED_MAPPED)
                                  : expect(fd, ended, COUNT(ended), REMOVED_MAPPED);
}

/** On the instance `fd`, "p/b" is renamed over the watched and open "p/a",
 * whose watch ends at its close, under the name it had. Returns 0, or 1 once
 * the failure is reported. */
static int replaced_open(int fd)
{
    static const struct want moved[] = {
        {1, IN_MOVED_FROM, "b"}, {1, IN_MOVED_TO, "a"}, {2, IN_ATTRIB, ""}, {3, IN_MOVE_SELF, ""}};
    static const struct want closed[] = {{1, IN_CLOSE_WRITE, "a"},
                                         {2, IN_CLOSE_WRITE, ""},
                                         {2, IN_DELETE_SELF, ""},
                                         {2, IN_IGNORED, ""}};
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600);

    if (f < 0 || close(open(at("p/b"), O_CREAT | O_RDWR, 0600)) != 0 ||
        inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 ||
        inotify_add_watch(fd, at("p/b"), IN_ALL_EVENTS) != 3 || rename(at("p/b"), at("p/a")) != 0) {
        return fail(REPLACED_OPEN);
    }
    if (expect(fd, moved, COUNT(moved), REPLACED_OPEN)) {
        return 1;
    }
    return close(f) != 0 ? fail(REPLACED_OPEN) : expect(fd, closed, COUNT(closed), REPLACED_OPEN);
}

/** On the instance `fd`, /dev and /dev/full, which was open before, hear of its
 * close. Returns 0, or 1 once the failure is reported. */
static int device_early(int fd)
{
    static const struct want w[] = {{1, IN_CLOSE_NOWRITE, "full"}, {2, IN_CLOSE_NOWRITE, ""}};
    int f = open("/dev/full", O_RDONLY);

    if (f < 0 || inotify_add_watch(fd, "/dev", IN_CLOSE) != 1 ||
        inotify_add_watch(fd, "/dev/full", IN_CLOSE) != 2 || close(f) != 0) {
        return fail(DEVICE_EARLY);
    }
    return expect_as(fd, w, COUNT(w), DEVICE_EARLY, NAMED);
}

/** On the instance `fd`, the directory `dir`, with no watch on its file system,
 * has the directory "s" made in it and opened by its path and as ".", and then
 * hears, as its watch `wd`, of a read and the close of each. The directory "s"
 * is removed. Returns 0, or 1 once the failure is reported. */
static int directory_early_in(int fd, const char *dir, int wd)
{
    struct want w[] = {{0, IN_ACCESS | IN_ISDIR, "s"},
                       {0, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
                       {0, IN_ACCESS | IN_ISDIR, "s"},
                       {0, IN_CLOSE_NOWRITE | IN_ISDIR, "s"}};
    char path[300], buf[512] __attribute__((aligned(8)));
    int back = open(".", O_RDONLY | O_DIRECTORY), d[2] = {-1, -1}, i;

    snprintf(path, sizeof path, "%s/s", dir);
    if (back < 0 || mkdir(path, 0755) != 0 || (d[0] = open(path, O_RDONLY | O_DIRECTORY)) < 0 ||
        chdir(path) != 0 || (d[1] = open(".", O_RDONLY | O_DIRECTORY)) < 0 || fchdir(back) != 0 ||
        close(back) != 0 || inotify_add_watch(fd, dir, IN_ACCESS | IN_CLOSE) != wd) {
        return fail(DIRECTORY_EARLY);
    }
    for (i = 0; i < 4; i++) {
        w[i].wd = wd;
    }
    for (i = 0; i < 2; i++) {
        if (syscall(SYS_getdents64, d[i], buf, sizeof buf) < 0 || close(d[i]) != 0) {
            return fail(DIRECTORY_EARLY);
        }
    }
    return rmdir(path) != 0 ? fail(DIRECTORY_EARLY) : expect(fd, w, COUNT(w), DIRECTORY_EARLY);
}

/** On the instance `fd`, the file "a" of the directory `dir` is watched and
 * removed while it is open, and the watch hears of no write to the next file of
 * that name, which the KRFFS root gives the number of the first. The next file
 * is left, for `alone` to remove. Returns 0, or 1 once the failure is
 * reported. */
static int name_again_in(int fd, const char *dir)
{
    char path[300], buf[1024] __attribute__((aligned(8)));
    uint32_t heard = 0;
    ssize_t n, i;
    int f, g;

    snprintf(path, sizeof path, "%s/a", dir);
    f = open(path, O_CREAT | O_RDWR, 0600);
    if (f < 0 || inotify_add_watch(fd, path, IN_MODIFY) < 0 || unlink(path) != 0 ||
        (g = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600)) < 0 || write(g, "x", 1) != 1 ||
        close(g) != 0) {
        return fail(NAME_AGAIN);
    }
    n = read(fd, buf, sizeof buf);
    for (i = 0; i < n;) {
        const struct inotify_event *ev = (const struct inotify_event *)(buf + i);

        heard |= ev->mask;
        i += (ssize_t)(sizeof *ev + ev->len);
    }
    return (heard & IN_MODIFY) || close(f) != 0 ? fail(NAME_AGAIN) : 0;
}

/** `directory_early_in` on the instance `fd` for "p" and for `HERE`. Returns 0,
 * or 1 once the failure is reported. */
static int directory_early(int fd)
{
    return directory_early_in(fd, at("p"), 1) || directory_early_in(fd, HERE, 2);
}

/** `name_again_in` on the instance `fd` for "p" and for `HERE`. Returns 0, or 1
 * once the failure is reported. */
static int name_again(int fd)
{
    return name_again_in(fd, at("p")) || name_again_in(fd, HERE);
}

/** Run `row` on an instance of its own with the directories "p" and `HERE` made
 * for it, and remove what it made. Returns what it does, or 1 once a failure is
 * reported, as the check `check`. */
static int alone(int (*row)(int fd), int check)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int rc = fd < 0 || mkdir(at("p"), 0755) != 0 || mkdir(HERE, 0755) != 0 ? fail(check) : row(fd);

    close(fd);
    unlink(at("p/a"));
    unlink(at("p/b"));
    unlink(HERE "/a");
    rmdir(at("p/s"));
    rmdir(at("p"));
    rmdir(HERE "/s");
    rmdir(HERE);
    return rc;
}

/** Run each of the rows above. Returns 0, or 1 once a failure is reported. */
static int ends(void)
{
    return alone(read_directory, READ_DIRECTORY) || alone(set_attribute, SET_ATTRIBUTE) ||
           alone(cut_removed, CUT_REMOVED) || alone(removed_open, REMOVED_OPEN) ||
           alone(removed_mapped, REMOVED_MAPPED) || alone(replaced_open, REPLACED_OPEN) ||
           alone(device_early, DEVICE_EARLY) || alone(directory_early, DIRECTORY_EARLY) ||
           alone(name_again, NAME_AGAIN);
}

int main(int argc, char **argv)
{
    int fd, wd;

    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.inotifymusl"));
    dir_path = probe_arg("dir", dir_path);
    mkdir(DIR_PATH, 0755);
    fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC) {
        return fail(INIT1);
    }
    if (register_kept() || events(fd, &wd) || refusals(fd, wd)) {
        return 1;
    }
    close(fd);
    unlink(at("e"));
    unlink(at("f"));
    unlink(at("g"));
    if (opened() || ends()) {
        return 1;
    }
    rmdir(DIR_PATH);
    report_at(CHECKS, NULL);
    printf("INOTIFYMUSL OK\n");
    return 0;
}
