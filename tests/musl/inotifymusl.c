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
 * are in, and so is a directory removed since, or at the moment of its open,
 * before the watch or with it there.
 * A file made with the name of a
 * removed one that is open has another number and tells the watch of the
 * removed one nothing. A message queue's file and /dev/mqueue hear of what is
 * done through mq_open's descriptor as of an open file's, after mq_unlink too.
 *
 * The watches of a removed file or directory that nobody has open end before
 * its directory hears of the removal, and those of a file with two removed
 * names with the first name let go of, though the file is open by the other.
 * The reads and writes of a FIFO and of a device are told to its own watches
 * and not to its directory's, and a pseudo-terminal's master tells nothing.
 * Those of a file of /proc or /sys, and the reads of a directory there, are
 * told to both, as on a disk. The watches in /proc of a process that ended hear
 * of the descriptors that were open there, before the watch too, and nothing of
 * the next process with its number, whose directory is watched anew. A
 * truncation by path and a change of attributes, by the file's own path, a
 * symbolic link or the link of /proc/self/fd, are told to the directory the
 * file is in under its name there, and then to the file. execve tells of the
 * open and the reads of a script and of its program, of the script's close and,
 * once the process that runs it ends, of the program's. A program that is open
 * for writing is opened and closed by the execve that refuses it.
 *
 * inotify_init made with inline assembly
 * leaves the caller's EBX, which i386 code keeps its global offset table in, as
 * it was, and on x86-64 its RDI, where inotify_init1 takes its flags.
 *
 * The directory watched is /dev/shm/inotifymusl, or the one the argument
 * `dir=PATH` names, which must be on a tmpfs, as a native run gives it under
 * the case's own, by a relative path (tests/native/Readme.md). A second one,
 * which may be on any file system, is made in the working directory.
 *
 * With the argument `run` the program is the one that the check of execve runs:
 * it writes a byte to its output and ends once it has read from its input.
 *
 * Prints `INOTIFYMUSL OK` and exits 0 on success, and prints
 * `INOTIFYMUSL FAIL (detail)` and exits 1 otherwise. Writes etude's report
 * records (../probe_report.h) for the case ETUDE_CASE names, an assertion for
 * each check `checks` lists; a failure leaves the checks after it not run.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sendfile.h>
#include <sys/uio.h>
#include <sys/wait.h>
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

/* The message queue of `queue_used`. */
#define QUEUE "inotifymusl"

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

/* How `expect_as` compares: NAMED passes over an event under a name that no
 * event wanted has, that of another program's file. */
#define NAMED 1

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
    REMOVED_EARLY,
    REMOVED_RACED,
    RACED_EARLY,
    NAME_AGAIN,
    REMOVED_ORDER,
    TWO_NAMES,
    FIFO_USED,
    DEVICE_USED,
    TABLE_USED,
    QUEUE_USED,
    PROCESS_ENDED,
    PROCESS_BEFORE,
    CUT_BY_PATH,
    CHANGED_BY_LINK,
    PROGRAM_RUN,
    PROGRAM_WRITTEN,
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
    {"removed-early", "a directory opened before the watch and removed"},
    {"removed-raced", "a directory opened while it is removed or replaced"},
    {"raced-early", "a directory opened while it is removed or replaced, and then watched"},
    {"name-again", "a new file with the name of a removed one that is open"},
    {"removed-order", "a file and a directory removed while nobody has them open"},
    {"two-names", "a file whose two names are removed, open by both and by one"},
    {"fifo-used", "a FIFO read and written"},
    {"device-used", "devices read and written"},
    {"table-used", "files and a directory of /proc and /sys read and written"},
    {"queue-used", "a message queue read, removed and closed"},
    {"process-ended", "the directory of a process that ended, whose number another has"},
    {"process-before", "files of a process opened before the watch, closed after its end"},
    {"cut-by-path", "a file truncated by its path and by a link"},
    {"changed-by-link", "a file whose attributes are changed through a link"},
    {"program-run", "a script and its program run by execve"},
    {"program-written", "a program that execve refuses because it is open for writing"},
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

/** Whether the event `ev`, the `i`th read, is the `i`th of the `n` of `w`: 1, 0
 * when that is another event or there is none, and -1 for one that NAMED in
 * `how` passes over. */
static int wanted(const struct inotify_event *ev, const struct want *w, int n, int i, int how)
{
    const char *name = ev->len ? ev->name : "";
    int named = 0, k;

    for (k = 0; k < n; k++) {
        named |= strcmp(name, w[k].name) == 0;
    }
    if ((how & NAMED) && !named) {
        return -1;
    }
    return i < n && ev->wd == w[i].wd && ev->mask == w[i].mask && strcmp(name, w[i].name) == 0;
}

/**
 * Read the queue of `fd` and compare it, as `how` says, with the `n` events of
 * `w`, the cookies of each IN_MOVED_FROM and the IN_MOVED_TO after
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
        k = wanted(ev, w, n, i, how);
        if (k < 0) {
            continue;
        }
        if (k == 0) {
            printf("INOTIFYMUSL FAIL (%s: event %d is wd %d mask %#x name \"%s\")\n", what, i,
                   ev->wd, ev->mask, name);
            report_at(check, what);
            return 1;
        }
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
 * watched, and compare the events queued.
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
                                        {1, IN_OPEN, "a"},
                                        {2, IN_OPEN, ""},
                                        {1, IN_ATTRIB, "a"},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_ACCESS, "a"},
                                        {2, IN_ACCESS, ""},
                                        {1, IN_CLOSE_NOWRITE, "a"},
                                        {2, IN_CLOSE_NOWRITE, ""},
                                        {1, IN_MOVED_FROM, "a"},
                                        {1, IN_MOVED_TO, "b"},
                                        {2, IN_MOVE_SELF, ""},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_CREATE, "c"},
                                        {2, IN_ATTRIB, ""},
                                        {1, IN_DELETE, "c"},
                                        {2, IN_ATTRIB, ""},
                                        {2, IN_DELETE_SELF, ""},
                                        {2, IN_IGNORED, ""},
                                        {1, IN_DELETE, "b"},
                                        {1, IN_CREATE | IN_ISDIR, "d"},
                                        {1, IN_DELETE | IN_ISDIR, "d"}};

        return expect(fd, w, (int)(sizeof w / sizeof w[0]), EVENTS);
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
 * then it is removed, and a read of it, now ENOENT, tells nobody, an open of it
 * by its descriptor's link in /proc is told to both, and its watch ends with
 * its last close. Returns 0, or 1 once the failure is reported. */
static int read_directory(int fd)
{
    static const struct want reads[] = {
        {1, IN_OPEN | IN_ISDIR, "s"},   {2, IN_OPEN | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""},
        {1, IN_ACCESS | IN_ISDIR, "s"}, {2, IN_ACCESS | IN_ISDIR, ""}};
    static const struct want removed[] = {{1, IN_DELETE | IN_ISDIR, "s"},
                                          {1, IN_OPEN | IN_ISDIR, "s"},
                                          {2, IN_OPEN | IN_ISDIR, ""},
                                          {1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
                                          {2, IN_CLOSE_NOWRITE | IN_ISDIR, ""}};
    static const struct want closed[] = {{1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
                                         {2, IN_CLOSE_NOWRITE | IN_ISDIR, ""},
                                         {2, IN_DELETE_SELF, ""},
                                         {2, IN_IGNORED, ""}};
    char buf[512] __attribute__((aligned(8)));
    char link[32];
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
    snprintf(link, sizeof link, "/proc/self/fd/%d", d);
    if (rmdir(at("p/s")) != 0 || syscall(SYS_getdents64, d, buf, sizeof buf) != -1 ||
        errno != ENOENT || close(open(link, O_RDONLY | O_DIRECTORY)) != 0) {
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
    if (expect(fd, w, COUNT(w), SET_ATTRIBUTE)) {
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

/** On the instance `fd`, the watched file "a" of the directory `dir`, whose
 * watch becomes `wd`, is removed with two descriptors open on it: its watch
 * ends when the second is closed, after the close. Returns 0, or 1 once the
 * failure is reported. */
static int removed_open_in(int fd, const char *dir, int wd)
{
    const struct want removed[] = {{wd + 1, IN_ATTRIB, ""}, {wd, IN_DELETE, "a"}};
    const struct want closed[] = {{wd, IN_CLOSE_WRITE, "a"},
                                  {wd + 1, IN_CLOSE_WRITE, ""},
                                  {wd + 1, IN_DELETE_SELF, ""},
                                  {wd + 1, IN_IGNORED, ""}};
    char path[300];
    int f, g;

    snprintf(path, sizeof path, "%s/a", dir);
    f = open(path, O_CREAT | O_RDWR, 0600);
    g = open(path, O_RDWR);
    if (f < 0 || g < 0 || inotify_add_watch(fd, dir, IN_ALL_EVENTS) != wd ||
        inotify_add_watch(fd, path, IN_ALL_EVENTS) != wd + 1 || unlink(path) != 0) {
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

/** `removed_open_in` on the instance `fd` for "p" and for `HERE`. Returns 0, or
 * 1 once the failure is reported. */
static int removed_open(int fd)
{
    return removed_open_in(fd, at("p"), 1) || removed_open_in(fd, HERE, 3);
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

/** On the instance `fd`, the file "b" of the directory `dir`, whose watch
 * becomes `wd`, is renamed over the watched and open "a", whose watch ends at
 * its close, under the name it had. Returns 0, or 1 once the failure is
 * reported. */
static int replaced_open_in(int fd, const char *dir, int wd)
{
    const struct want moved[] = {{wd, IN_MOVED_FROM, "b"},
                                 {wd, IN_MOVED_TO, "a"},
                                 {wd + 1, IN_ATTRIB, ""},
                                 {wd + 2, IN_MOVE_SELF, ""}};
    const struct want closed[] = {{wd, IN_CLOSE_WRITE, "a"},
                                  {wd + 1, IN_CLOSE_WRITE, ""},
                                  {wd + 1, IN_DELETE_SELF, ""},
                                  {wd + 1, IN_IGNORED, ""}};
    char a[300], b[300];
    int f;

    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    f = open(a, O_CREAT | O_RDWR, 0600);
    if (f < 0 || close(open(b, O_CREAT | O_RDWR, 0600)) != 0 ||
        inotify_add_watch(fd, dir, IN_ALL_EVENTS) != wd ||
        inotify_add_watch(fd, a, IN_ALL_EVENTS) != wd + 1 ||
        inotify_add_watch(fd, b, IN_ALL_EVENTS) != wd + 2 || rename(b, a) != 0) {
        return fail(REPLACED_OPEN);
    }
    if (expect(fd, moved, COUNT(moved), REPLACED_OPEN)) {
        return 1;
    }
    return close(f) != 0 ? fail(REPLACED_OPEN) : expect(fd, closed, COUNT(closed), REPLACED_OPEN);
}

/** `replaced_open_in` on the instance `fd` for "p" and for `HERE`. Returns 0,
 * or 1 once the failure is reported. */
static int replaced_open(int fd)
{
    return replaced_open_in(fd, at("p"), 1) || replaced_open_in(fd, HERE, 4);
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

/** On the instance `fd`, with no watch on its file system, a directory that two
 * descriptors are open on is renamed to "p/s" and removed, and the next "p/s",
 * open too, is replaced by a rename; then "p" is watched, and hears of what is
 * done through each descriptor under the last name its directory had. Returns
 * 0, or 1 once the failure is reported. */
static int removed_early(int fd)
{
    static const struct want w[] = {
        {1, IN_ATTRIB | IN_ISDIR, "s"}, {1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
        {1, IN_ATTRIB | IN_ISDIR, "s"}, {1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"},
        {1, IN_ATTRIB | IN_ISDIR, "s"}, {1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"}};
    int d[3], i;

    if (mkdir(at("p/r"), 0755) != 0 || (d[0] = open(at("p/r"), O_RDONLY | O_DIRECTORY)) < 0 ||
        (d[1] = open(at("p/r"), O_RDONLY | O_DIRECTORY)) < 0 || rename(at("p/r"), at("p/s")) != 0 ||
        rmdir(at("p/s")) != 0 || mkdir(at("p/s"), 0755) != 0 ||
        (d[2] = open(at("p/s"), O_RDONLY | O_DIRECTORY)) < 0 || mkdir(at("p/t"), 0755) != 0 ||
        rename(at("p/t"), at("p/s")) != 0 || inotify_add_watch(fd, at("p"), DONE) != 1) {
        return fail(REMOVED_EARLY);
    }
    for (i = 0; i < 3; i++) {
        if (fchmod(d[i], 0700) != 0 || close(d[i]) != 0) {
            return fail(REMOVED_EARLY);
        }
    }
    return expect(fd, w, COUNT(w), REMOVED_EARLY);
}

/* What `raced` shares with the process that removes: the round to make,
 * the last one made and its errno, how long to wait first, and whether to
 * rename "p/t" over the directory in place of its rmdir. */
struct race {
    volatile int go, done, error;
    int wait, replace;
};

/* The rounds of `raced` for each of the two removals. */
#define RACES 3000

/** Pass a time that `n` measures, without the kernel. */
static void idle(int n)
{
    volatile int i;

    for (i = 0; i < n; i++) {
    }
}

/** Remove "p/s" once in each round of `r`, until one below 0. Does not
 * return. */
static void race_remover(struct race *r)
{
    int round = 0;

    for (;;) {
        while (r->go == round) {
            sched_yield();
        }
        round = r->go;
        if (round < 0) {
            _exit(0);
        }
        idle(r->wait);
        r->error = (r->replace ? rename(at("p/t"), at("p/s")) : rmdir(at("p/s"))) != 0 ? errno : 0;
        __sync_synchronize();
        r->done = round;
    }
}

/** Open "p/s" into `*f` while the process of `r` removes it, or puts another
 * directory in its place, in round `round`; `*f` is -1 when the open finds
 * none. Returns 0, or 1 once the failure is reported, as the check `check`. */
static int race_open(struct race *r, int round, int *f, int check)
{
    int error;

    if (mkdir(at("p/s"), 0755) != 0 || (r->replace && mkdir(at("p/t"), 0755) != 0)) {
        return fail(check);
    }
    r->wait = round * 7 % 300;
    __sync_synchronize();
    r->go = round;
    idle(round * 13 % 500);
    *f = open(at("p/s"), O_RDONLY | O_DIRECTORY);
    error = *f < 0 ? errno : 0;
    while (r->done != round) {
        sched_yield();
    }
    errno = r->error ? r->error : error;
    return r->error || (*f < 0 && (error != ENOENT || r->replace)) ? fail(check) : 0;
}

/** A round of `race_open` with "p" watched by the instance `fd`, which is told
 * of the open and of the close, the directory removed by then or not, and of
 * nothing when the open finds none. Returns 0, or 1 once the failure is
 * reported. */
static int race_watched(int fd, struct race *r, int round)
{
    static const struct want w[] = {{1, IN_OPEN | IN_ISDIR, "s"},
                                    {1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"}};
    int f, told;

    if (race_open(r, round, &f, REMOVED_RACED)) {
        return 1;
    }
    if (f >= 0 && close(f) != 0) {
        return fail(REMOVED_RACED);
    }
    if (f >= 0 && expect(fd, w, COUNT(w), REMOVED_RACED)) {
        return 1;
    }
    return ioctl(fd, FIONREAD, &told) != 0 || told != 0 ? fail(REMOVED_RACED) : 0;
}

/** A round of `race_open` with no watch on the file system, after which an
 * instance of its own watches "p" and is told of the close. Returns 0, or 1
 * once the failure is reported. */
static int race_unwatched(int fd, struct race *r, int round)
{
    static const struct want w[] = {{1, IN_CLOSE_NOWRITE | IN_ISDIR, "s"}};
    int f, late, rc;

    (void)fd;
    if (race_open(r, round, &f, RACED_EARLY)) {
        return 1;
    }
    if (f < 0) {
        return 0;
    }
    late = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_add_watch(late, at("p"), IN_CLOSE) != 1 || close(f) != 0) {
        return fail(RACED_EARLY);
    }
    rc = expect(late, w, COUNT(w), RACED_EARLY);
    close(late);
    return rc;
}

/** Another process removes the directory "p/s" at the moment it is opened, by
 * an rmdir and by a rename of another over it, in the rounds of `one`, which
 * gets the instance `fd`. Returns 0, or 1 once the failure is reported, as the
 * check `check`. */
static int raced(int fd, int (*one)(int fd, struct race *r, int round), int check)
{
    struct race *r =
        mmap(NULL, sizeof *r, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int round, status, rc = 0;
    pid_t pid;

    if (r == MAP_FAILED || (pid = fork()) < 0) {
        return fail(check);
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        race_remover(r);
    }
    for (round = 1; round <= 2 * RACES && !rc; round++) {
        r->replace = round > RACES;
        rc = one(fd, r, round);
        if (!rc && r->replace && rmdir(at("p/s")) != 0) {
            rc = fail(check);
        }
    }
    r->go = -1;
    if (waitpid(pid, &status, 0) != pid && !rc) {
        rc = fail(check);
    }
    rmdir(at("p/t"));
    munmap(r, sizeof *r);
    return rc;
}

/** `raced` with "p" watched by the instance `fd`. Returns what it does. */
static int removed_raced(int fd)
{
    if (inotify_add_watch(fd, at("p"), IN_OPEN | IN_CLOSE) != 1) {
        return fail(REMOVED_RACED);
    }
    return raced(fd, race_watched, REMOVED_RACED);
}

/** `raced` with "p" watched only after each open. Returns what it does. */
static int raced_early(int fd)
{
    return raced(fd, race_unwatched, RACED_EARLY);
}

/** On the instance `fd`, the file "a" of the directory `dir` is watched and
 * removed while it is open: the next file of that name has another number, and
 * the watch hears of no write to it. The next file is left, for `alone` to
 * remove. Returns 0, or 1 once the failure is reported. */
static int name_again_in(int fd, const char *dir)
{
    char path[300], buf[1024] __attribute__((aligned(8)));
    struct stat old, new;
    uint32_t heard = 0;
    ssize_t n, i;
    int f, g;

    snprintf(path, sizeof path, "%s/a", dir);
    f = open(path, O_CREAT | O_RDWR, 0600);
    if (f < 0 || inotify_add_watch(fd, path, IN_MODIFY) < 0 || unlink(path) != 0 ||
        (g = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600)) < 0 || write(g, "x", 1) != 1 ||
        fstat(f, &old) != 0 || fstat(g, &new) != 0 || old.st_ino == new.st_ino || close(g) != 0) {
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

/** On the instance `fd`, the directory `dir`, on whose file system no watch is,
 * has a file "a" and a directory "s", all three watched, the first as `wd`,
 * and both are removed while nobody has them open: the watches of each end
 * before `dir` hears that it is gone. Returns 0, or 1 once the failure is
 * reported. */
static int removed_order_in(int fd, const char *dir, int wd)
{
    struct want w[] = {{1, IN_ATTRIB, ""},
                       {1, IN_DELETE_SELF, ""},
                       {1, IN_IGNORED, ""},
                       {0, IN_DELETE, "a"},
                       {2, IN_DELETE_SELF, ""},
                       {2, IN_IGNORED, ""},
                       {0, IN_DELETE | IN_ISDIR, "s"}};
    char file[300], sub[300];
    int i;

    snprintf(file, sizeof file, "%s/a", dir);
    snprintf(sub, sizeof sub, "%s/s", dir);
    if (close(open(file, O_CREAT | O_WRONLY, 0600)) != 0 || mkdir(sub, 0755) != 0 ||
        inotify_add_watch(fd, dir, IN_ALL_EVENTS) != wd ||
        inotify_add_watch(fd, file, IN_ALL_EVENTS) != wd + 1 ||
        inotify_add_watch(fd, sub, IN_ALL_EVENTS) != wd + 2 || unlink(file) != 0 ||
        rmdir(sub) != 0) {
        return fail(REMOVED_ORDER);
    }
    for (i = 0; i < COUNT(w); i++) {
        w[i].wd += wd;
    }
    return expect(fd, w, COUNT(w), REMOVED_ORDER);
}

/** `removed_order_in` on the instance `fd` for "p" and for `HERE`. Returns 0,
 * or 1 once the failure is reported. */
static int removed_order(int fd)
{
    return removed_order_in(fd, at("p"), 1) || removed_order_in(fd, HERE, 4);
}

/** On the instance `fd`, the watched file "p/a" has the second name "p/b", and
 * both are removed. While it is open by both, the first close ends its watch,
 * and "p" alone hears of the other; while it is open by "p/a" alone, the
 * removal of "p/b" ends it. Returns 0, or 1 once the failure is reported. */
static int two_names(int fd)
{
    static const struct want both[] = {{2, IN_ATTRIB, ""},       {1, IN_DELETE, "a"},
                                       {2, IN_ATTRIB, ""},       {1, IN_DELETE, "b"},
                                       {1, IN_CLOSE_WRITE, "b"}, {2, IN_CLOSE_WRITE, ""},
                                       {2, IN_DELETE_SELF, ""},  {2, IN_IGNORED, ""},
                                       {1, IN_MODIFY, "a"},      {1, IN_CLOSE_WRITE, "a"}};
    static const struct want one[] = {
        {3, IN_ATTRIB, ""},  {1, IN_DELETE, "a"}, {3, IN_ATTRIB, ""},      {3, IN_DELETE_SELF, ""},
        {3, IN_IGNORED, ""}, {1, IN_DELETE, "b"}, {1, IN_CLOSE_WRITE, "a"}};
    int f, g;

    f = open(at("p/a"), O_CREAT | O_RDWR, 0600);
    if (f < 0 || link(at("p/a"), at("p/b")) != 0 || (g = open(at("p/b"), O_RDWR)) < 0 ||
        inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 || unlink(at("p/a")) != 0 ||
        unlink(at("p/b")) != 0 || close(g) != 0 || write(f, "x", 1) != 1 || close(f) != 0) {
        return fail(TWO_NAMES);
    }
    if (expect(fd, both, COUNT(both), TWO_NAMES)) {
        return 1;
    }
    if (inotify_add_watch(fd, at("p"), IN_DELETE | IN_CLOSE) != 1 ||
        (f = open(at("p/a"), O_CREAT | O_RDWR, 0600)) < 0 || link(at("p/a"), at("p/b")) != 0 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 3 || unlink(at("p/a")) != 0 ||
        unlink(at("p/b")) != 0 || close(f) != 0) {
        return fail(TWO_NAMES);
    }
    return expect(fd, one, COUNT(one), TWO_NAMES);
}

/** On the instance `fd`, the FIFO "p/a" is written and read by each of write,
 * read, writev and readv, has nothing to read, and is sent the file "p/b": its
 * own watch hears of what was done, and "p" of the read of "p/b" and of the
 * closes. Returns 0, or 1 once the failure is reported. */
static int fifo_used(int fd)
{
    static const struct want w[] = {
        {2, IN_MODIFY, ""},         {2, IN_ACCESS, ""},       {2, IN_MODIFY, ""},
        {2, IN_ACCESS, ""},         {1, IN_ACCESS, "b"},      {2, IN_MODIFY, ""},
        {1, IN_CLOSE_NOWRITE, "b"}, {1, IN_CLOSE_WRITE, "a"}, {2, IN_CLOSE_WRITE, ""}};
    char text[4] = "abc";
    struct iovec v;
    off_t from = 0;
    int f, g;

    v.iov_base = text;
    v.iov_len = 3;
    if (mkfifo(at("p/a"), 0600) != 0 || (f = open(at("p/a"), O_RDWR | O_NONBLOCK)) < 0 ||
        (g = open(at("p/b"), O_CREAT | O_WRONLY, 0600)) < 0 || write(g, "xyz", 3) != 3 ||
        close(g) != 0 || (g = open(at("p/b"), O_RDONLY)) < 0 ||
        inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 || write(f, text, 3) != 3 ||
        read(f, text, 3) != 3 || writev(f, &v, 1) != 3 || readv(f, &v, 1) != 3 ||
        read(f, text, 1) != -1 || errno != EAGAIN || sendfile(f, g, &from, 3) != 3 ||
        close(g) != 0 || close(f) != 0) {
        return fail(FIFO_USED);
    }
    return expect(fd, w, COUNT(w), FIFO_USED);
}

/** On the instance `fd`, /dev/zero is written, /dev/full read and then written,
 * which fails, and a pseudo-terminal's master opened and closed: the devices'
 * own watches hear of the write and the read, and /dev of neither. Returns 0,
 * or 1 once the failure is reported. */
static int device_used(int fd)
{
    static const struct want w[] = {{1, IN_OPEN, "zero"},        {2, IN_OPEN, ""},
                                    {1, IN_OPEN, "full"},        {3, IN_OPEN, ""},
                                    {2, IN_MODIFY, ""},          {3, IN_ACCESS, ""},
                                    {1, IN_CLOSE_WRITE, "zero"}, {2, IN_CLOSE_WRITE, ""},
                                    {1, IN_CLOSE_WRITE, "full"}, {3, IN_CLOSE_WRITE, ""}};
    char c = 0;
    int f, g, m;

    if (inotify_add_watch(fd, "/dev", IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, "/dev/zero", IN_ALL_EVENTS) != 2 ||
        inotify_add_watch(fd, "/dev/full", IN_ALL_EVENTS) != 3 ||
        inotify_add_watch(fd, "/dev/ptmx", IN_ALL_EVENTS) != 4 ||
        (f = open("/dev/zero", O_RDWR)) < 0 || (g = open("/dev/full", O_RDWR)) < 0 ||
        write(f, &c, 1) != 1 || read(g, &c, 1) != 1 || write(g, &c, 1) != -1 || errno != ENOSPC ||
        (m = open("/dev/ptmx", O_RDWR | O_NOCTTY)) < 0 || close(m) != 0 || close(f) != 0 ||
        close(g) != 0) {
        return fail(DEVICE_USED);
    }
    return expect_as(fd, w, COUNT(w), DEVICE_USED, NAMED);
}

/** On the instance `fd`, this process's comm, which was open before, is read
 * and closed, opened with O_TRUNC, written its own name and closed, and the
 * directory of the processors in /sys and a file in it are read: each file's
 * directory and its own watch hear of all of it, as of a file on a disk.
 * Returns 0, or 1 once the failure is reported. */
static int table_used(int fd)
{
    static const struct want w[] = {{1, IN_ACCESS, "comm"},
                                    {2, IN_ACCESS, ""},
                                    {1, IN_CLOSE_NOWRITE, "comm"},
                                    {2, IN_CLOSE_NOWRITE, ""},
                                    {1, IN_OPEN, "comm"},
                                    {2, IN_OPEN, ""},
                                    {1, IN_MODIFY, "comm"},
                                    {2, IN_MODIFY, ""},
                                    {1, IN_MODIFY, "comm"},
                                    {2, IN_MODIFY, ""},
                                    {1, IN_CLOSE_WRITE, "comm"},
                                    {2, IN_CLOSE_WRITE, ""},
                                    {3, IN_OPEN | IN_ISDIR, ""},
                                    {3, IN_ACCESS | IN_ISDIR, ""},
                                    {3, IN_OPEN, "possible"},
                                    {4, IN_OPEN, ""},
                                    {3, IN_ACCESS, "possible"},
                                    {4, IN_ACCESS, ""},
                                    {3, IN_CLOSE_NOWRITE, "possible"},
                                    {4, IN_CLOSE_NOWRITE, ""},
                                    {3, IN_CLOSE_NOWRITE | IN_ISDIR, ""}};
    static const char cpus[] = "/sys/devices/system/cpu";
    char name[16], buf[512] __attribute__((aligned(8)));
    int f = open("/proc/self/comm", O_RDONLY), g, d;
    ssize_t n;

    if (f < 0 || inotify_add_watch(fd, "/proc/self", IN_ALL_EVENTS) != 1 ||
        inotify_add_watch(fd, "/proc/self/comm", IN_ALL_EVENTS) != 2 ||
        inotify_add_watch(fd, cpus, IN_ALL_EVENTS) != 3 ||
        inotify_add_watch(fd, "/sys/devices/system/cpu/possible", IN_ALL_EVENTS) != 4 ||
        (n = read(f, name, sizeof name)) <= 1 || close(f) != 0 ||
        (g = open("/proc/self/comm", O_WRONLY | O_TRUNC)) < 0 ||
        write(g, name, (size_t)n - 1) != n - 1 || close(g) != 0 ||
        (d = open(cpus, O_RDONLY | O_DIRECTORY)) < 0 ||
        syscall(SYS_getdents64, d, buf, sizeof buf) <= 0 ||
        (f = open("/sys/devices/system/cpu/possible", O_RDONLY)) < 0 ||
        read(f, buf, sizeof buf) <= 0 || close(f) != 0 || close(d) != 0) {
        return fail(TABLE_USED);
    }
    return expect_as(fd, w, COUNT(w), TABLE_USED, NAMED);
}

/** On the instance `fd`, the queue `QUEUE` is made and opened by mq_open, read
 * and, while it is open, removed by mq_unlink and changed: /dev/mqueue and the
 * queue's file hear of each, and the watch of the file ends at the close.
 * Returns 0, or 1 once the failure is reported. */
static int queue_used(int fd)
{
    static const struct want w[] = {
        {1, IN_CREATE, QUEUE},   {1, IN_OPEN, QUEUE},     {1, IN_ACCESS, QUEUE},
        {2, IN_ACCESS, ""},      {2, IN_ATTRIB, ""},      {1, IN_DELETE, QUEUE},
        {1, IN_ATTRIB, QUEUE},   {2, IN_ATTRIB, ""},      {1, IN_CLOSE_WRITE, QUEUE},
        {2, IN_CLOSE_WRITE, ""}, {2, IN_DELETE_SELF, ""}, {2, IN_IGNORED, ""}};
    mqd_t q;
    char c;

    mq_unlink("/" QUEUE);
    errno = 0;
    if (inotify_add_watch(fd, "/dev/mqueue", IN_ALL_EVENTS) != 1 ||
        (q = mq_open("/" QUEUE, O_CREAT | O_EXCL | O_RDWR, 0600, NULL)) == (mqd_t)-1) {
        return fail(QUEUE_USED);
    }
    if (inotify_add_watch(fd, "/dev/mqueue/" QUEUE, IN_ALL_EVENTS) != 2 || read(q, &c, 1) != 1 ||
        mq_unlink("/" QUEUE) != 0 || fchmod(q, 0400) != 0 || mq_close(q) != 0) {
        mq_unlink("/" QUEUE);
        return fail(QUEUE_USED);
    }
    return expect_as(fd, w, COUNT(w), QUEUE_USED, NAMED);
}

/** Have the next process take the number `pid`: 0, or -1 with errno. */
static int number_next(pid_t pid)
{
    char last[16];
    int f = open("/proc/sys/kernel/ns_last_pid", O_WRONLY), n, rc;

    if (f < 0) {
        return -1;
    }
    n = snprintf(last, sizeof last, "%d", (int)pid - 1);
    rc = write(f, last, (size_t)n) == n ? 0 : -1;
    close(f);
    return rc;
}

/** A process that waits to be killed, with the number `pid` unless that is 0,
 * asked for again when another process takes it first: its number, or -1 with
 * errno. It shares the descriptors, so that a close here is the last. */
static pid_t waiting(pid_t pid)
{
    pid_t made;
    int tries;

    for (tries = 0; tries < 100; tries++) {
        if (pid != 0 && number_next(pid) != 0) {
            return -1;
        }
        made = (pid_t)syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
        if (made == 0) {
            for (;;) {
                pause();
            }
        }
        if (made < 0 || pid == 0 || made == pid) {
            return made;
        }
        kill(made, SIGKILL);
        waitpid(made, NULL, 0);
    }
    errno = EAGAIN;
    return -1;
}

/** On the instance `fd`, the directory in /proc of a process and its comm are
 * watched, and comm is opened. The process ends and another takes its number,
 * whose comm is read: the watches hear nothing of that, a watch of the same
 * path is a new one, and the close of the old descriptor is told to the old
 * ones. A caller that may not choose a process's number is not judged.
 * Returns 0, or 1 once the failure is reported. */
static int process_ended(int fd)
{
    static const struct want w[] = {{1, IN_OPEN, "comm"},          {2, IN_OPEN, ""},
                                    {3, IN_OPEN, "comm"},          {3, IN_CLOSE_NOWRITE, "comm"},
                                    {1, IN_CLOSE_NOWRITE, "comm"}, {2, IN_CLOSE_NOWRITE, ""}};
    char dir[32], comm[40], name[16];
    pid_t pid = waiting(0), next;
    int early, late = -1, ok, why;

    snprintf(dir, sizeof dir, "/proc/%d", (int)pid);
    snprintf(comm, sizeof comm, "%s/comm", dir);
    ok = pid > 0 && inotify_add_watch(fd, dir, IN_ALL_EVENTS) == 1 &&
         inotify_add_watch(fd, comm, IN_ALL_EVENTS) == 2;
    early = open(comm, O_RDONLY);
    why = errno;
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    errno = why;
    if (!ok || early < 0) {
        return fail(PROCESS_ENDED);
    }
    next = waiting(pid);
    if (next < 0 && (errno == EACCES || errno == EPERM)) {
        printf("inotifymusl: process-ended: not judged: no right to choose a number\n");
        close(early);
        return 0;
    }
    ok = next == pid && (late = open(comm, O_RDONLY)) >= 0 && read(late, name, sizeof name) > 0 &&
         close(late) == 0 && inotify_add_watch(fd, dir, IN_ALL_EVENTS) == 3 &&
         (late = open(comm, O_RDONLY)) >= 0 && close(late) == 0 && close(early) == 0;
    why = errno;
    if (next > 0) {
        kill(next, SIGKILL);
        waitpid(next, NULL, 0);
    }
    errno = why;
    return ok ? expect_as(fd, w, COUNT(w), PROCESS_ENDED, NAMED) : fail(PROCESS_ENDED);
}

/** The comm of a process, its fdinfo of `fd` and its directory in /proc are
 * opened, and only then the directory, comm and the directory fdinfo are
 * watched on the instance `fd`. The process ends, another takes its number, and
 * the same of that one is watched: each close is told to the watches of the
 * process that the descriptor was opened of, and that of its directory to
 * /proc, and nothing to those of the next one. A caller that may not choose a
 * process's number is not judged. Returns 0, or 1 once the failure is
 * reported. */
static int process_before(int fd)
{
    char number[12], name[12], dir[32], comm[40], info[40], file[56];
    const struct want w[] = {{2, IN_CLOSE_NOWRITE, "comm"},
                             {3, IN_CLOSE_NOWRITE, ""},
                             {4, IN_CLOSE_NOWRITE, name},
                             {1, IN_CLOSE_NOWRITE | IN_ISDIR, number},
                             {2, IN_CLOSE_NOWRITE | IN_ISDIR, ""}};
    pid_t pid = waiting(0), next;
    int f, d, i, ok, why;

    snprintf(number, sizeof number, "%d", (int)pid);
    snprintf(name, sizeof name, "%d", fd);
    snprintf(dir, sizeof dir, "/proc/%s", number);
    snprintf(comm, sizeof comm, "%s/comm", dir);
    snprintf(info, sizeof info, "%s/fdinfo", dir);
    snprintf(file, sizeof file, "%s/%s", info, name);
    ok = pid > 0 && (f = open(comm, O_RDONLY)) >= 0 && (d = open(dir, O_RDONLY)) >= 0 &&
         (i = open(file, O_RDONLY)) >= 0 && inotify_add_watch(fd, "/proc", IN_CLOSE) == 1 &&
         inotify_add_watch(fd, dir, IN_ALL_EVENTS) == 2 &&
         inotify_add_watch(fd, comm, IN_ALL_EVENTS) == 3 &&
         inotify_add_watch(fd, info, IN_ALL_EVENTS) == 4;
    why = errno;
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    errno = why;
    if (!ok) {
        return fail(PROCESS_BEFORE);
    }
    next = waiting(pid);
    if (next < 0 && (errno == EACCES || errno == EPERM)) {
        printf("inotifymusl: process-before: not judged: no right to choose a number\n");
        close(f);
        close(d);
        close(i);
        return 0;
    }
    ok = next == pid && inotify_add_watch(fd, dir, IN_ALL_EVENTS) == 5 &&
         inotify_add_watch(fd, comm, IN_ALL_EVENTS) == 6 &&
         inotify_add_watch(fd, info, IN_ALL_EVENTS) == 7 && close(f) == 0 && close(i) == 0 &&
         close(d) == 0;
    why = errno;
    if (next > 0) {
        kill(next, SIGKILL);
        waitpid(next, NULL, 0);
    }
    errno = why;
    return ok ? expect_as(fd, w, COUNT(w), PROCESS_BEFORE, NAMED) : fail(PROCESS_BEFORE);
}

/** Make the file "p/a" and the symbolic link "p/s/k" to it, and watch "p", the
 * file and "p/s" on the instance `fd` as 1, 2 and 3: the file's descriptor, or
 * -1 with errno. */
static int linked(int fd)
{
    int f = open(at("p/a"), O_CREAT | O_RDWR, 0600);

    return f >= 0 && mkdir(at("p/s"), 0755) == 0 && symlink("../a", at("p/s/k")) == 0 &&
                   inotify_add_watch(fd, at("p"), IN_ALL_EVENTS) == 1 &&
                   inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) == 2 &&
                   inotify_add_watch(fd, at("p/s"), IN_ALL_EVENTS) == 3
               ? f
               : -1;
}

/** On the instance `fd`, the file "p/a" is truncated by its path, by the link
 * "p/s/k" and by its descriptor's link in /proc: "p" and the file hear of each.
 * Returns 0, or 1 once the failure is reported. */
static int cut_by_path(int fd)
{
    static const struct want w[] = {{1, IN_MODIFY, "a"}, {2, IN_MODIFY, ""},  {1, IN_MODIFY, "a"},
                                    {2, IN_MODIFY, ""},  {1, IN_MODIFY, "a"}, {2, IN_MODIFY, ""}};
    char again[32];
    int f = linked(fd);

    snprintf(again, sizeof again, "/proc/self/fd/%d", f);
    if (f < 0 || truncate(at("p/a"), 9) != 0 || truncate(at("p/s/k"), 5) != 0 ||
        truncate(again, 1) != 0) {
        return fail(CUT_BY_PATH);
    }
    if (expect(fd, w, COUNT(w), CUT_BY_PATH)) {
        return 1;
    }
    return close(f) != 0 ? fail(CUT_BY_PATH) : 0;
}

/** On the instance `fd`, the mode, the owner, a time and an extended attribute
 * of the file "p/a" are changed through the link "p/s/k", of which "p" and the
 * file hear, and the owner of the link itself, of which "p/s" does. Returns 0,
 * or 1 once the failure is reported. */
static int changed_by_link(int fd)
{
    static const struct want w[] = {{1, IN_ATTRIB, "a"}, {2, IN_ATTRIB, ""},  {1, IN_ATTRIB, "a"},
                                    {2, IN_ATTRIB, ""},  {1, IN_MODIFY, "a"}, {2, IN_MODIFY, ""},
                                    {1, IN_ATTRIB, "a"}, {2, IN_ATTRIB, ""},  {3, IN_ATTRIB, "k"}};
    static const struct timespec written[2] = {{0, UTIME_OMIT}, {1, 0}};
    int f = linked(fd);

    if (f < 0 || chmod(at("p/s/k"), 0640) != 0 || chown(at("p/s/k"), getuid(), getgid()) != 0 ||
        utimensat(AT_FDCWD, at("p/s/k"), written, 0) != 0 ||
        setxattr(at("p/s/k"), "user.a", "1", 1, 0) != 0 ||
        lchown(at("p/s/k"), getuid(), getgid()) != 0) {
        return fail(CHANGED_BY_LINK);
    }
    if (expect(fd, w, COUNT(w), CHANGED_BY_LINK)) {
        return 1;
    }
    return close(f) != 0 ? fail(CHANGED_BY_LINK) : 0;
}

/** Copy this program to "p/a" and make "p/b" a script that it runs, with the
 * argument `run`: 0, or -1 with errno. */
static int script_made(void)
{
    static char buf[65536];
    char line[300];
    int from = open("/proc/self/exe", O_RDONLY), to = open(at("p/a"), O_CREAT | O_WRONLY, 0700);
    int n = snprintf(line, sizeof line, "#!%s run\n", at("p/a"));
    ssize_t got = -1;

    while (from >= 0 && to >= 0 && (got = read(from, buf, sizeof buf)) > 0) {
        if (write(to, buf, (size_t)got) != got) {
            return -1;
        }
    }
    if (got != 0 || close(from) != 0 || close(to) != 0 ||
        (to = open(at("p/b"), O_CREAT | O_WRONLY, 0700)) < 0) {
        return -1;
    }
    return write(to, line, (size_t)n) == n ? close(to) : -1;
}

/** What the program does with the argument `run`: tell that it runs, and end
 * once its input is closed. */
static int run(void)
{
    char c = 0;

    return write(1, &c, 1) == 1 && read(0, &c, 1) == 0 ? 0 : 1;
}

/** On the instance `fd`, a child runs the script "p/b" by execve and the
 * program "p/a" with it, which is removed meanwhile: "p" and the program's own
 * watch hear of its open and reads, "p" of the script's open and close, and
 * once the child has ended both hear of the program's close, with which its
 * watch ends. A child whose execve fails ends with the call's errno. Returns 0,
 * or 1 once the failure is reported. */
static int program_run(int fd)
{
    static const struct want begun[] = {{1, IN_OPEN, "b"},
                                        {1, IN_OPEN, "a"},
                                        {2, IN_OPEN, ""},
                                        {2, IN_ACCESS, ""},
                                        {1, IN_CLOSE_NOWRITE, "b"}};
    static const struct want ended[] = {{2, IN_ATTRIB, ""},         {1, IN_DELETE, "a"},
                                        {1, IN_CLOSE_NOWRITE, "a"}, {2, IN_CLOSE_NOWRITE, ""},
                                        {2, IN_DELETE_SELF, ""},    {2, IN_IGNORED, ""}};
    int in[2], out[2], status = 0, ran;
    pid_t child;
    char c;

    if (script_made() != 0 || pipe(in) != 0 || pipe(out) != 0 ||
        inotify_add_watch(fd, at("p"), IN_OPEN | IN_CLOSE | IN_DELETE) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 || (child = fork()) < 0) {
        return fail(PROGRAM_RUN);
    }
    if (child == 0) {
        if (close(in[1]) == 0 && dup2(in[0], 0) == 0 && dup2(out[1], 1) == 1) {
            execl(at("p/b"), "b", (char *)NULL);
        }
        _exit(errno);
    }
    close(in[0]);
    close(out[1]);
    ran = read(out[0], &c, 1) == 1;
    if (ran) {
        status = expect(fd, begun, COUNT(begun), PROGRAM_RUN);
    }
    if (ran && status == 0 && unlink(at("p/a")) != 0) {
        status = fail(PROGRAM_RUN);
    }
    close(in[1]);
    close(out[0]);
    if (waitpid(child, &in[0], 0) != child || (status == 0 && in[0] != 0)) {
        errno = ran ? errno : WEXITSTATUS(in[0]);
        return status ? 1 : fail(PROGRAM_RUN);
    }
    return status || expect(fd, ended, COUNT(ended), PROGRAM_RUN);
}

/** Whether execve refuses `path` in a child with ETXTBSY: 0, or -1 with the
 * errno it ended with, 0 when it ran the program. That has no output then, and
 * so ends at once. */
static int refused(const char *path)
{
    int status = 0;
    pid_t child = fork();

    if (child == 0) {
        close(0);
        close(1);
        execl(path, path, "run", (char *)NULL);
        _exit(errno);
    }
    if (child < 0 || waitpid(child, &status, 0) != child) {
        return -1;
    }
    errno = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
    return errno == ETXTBSY ? 0 : -1;
}

/** On the instance `fd`, execve is refused for the program "p/a", which is open
 * for writing, and then for the script "p/b" that names it: each time "p" and
 * the program's own watch hear that it was opened and closed, and "p" of the
 * script's open before, and of its close ahead of the program's, since Linux
 * closes the files of a call that failed last first. Returns 0, or 1 once the
 * failure is reported. */
static int program_written(int fd)
{
    static const struct want w[] = {{1, IN_OPEN, "a"},          {2, IN_OPEN, ""},
                                    {1, IN_CLOSE_NOWRITE, "a"}, {2, IN_CLOSE_NOWRITE, ""},
                                    {1, IN_OPEN, "b"},          {1, IN_OPEN, "a"},
                                    {2, IN_OPEN, ""},           {1, IN_CLOSE_NOWRITE, "b"},
                                    {1, IN_CLOSE_NOWRITE, "a"}, {2, IN_CLOSE_NOWRITE, ""}};
    int f, rc;

    if (script_made() != 0 || (f = open(at("p/a"), O_WRONLY)) < 0 ||
        inotify_add_watch(fd, at("p"), IN_OPEN | IN_CLOSE) != 1 ||
        inotify_add_watch(fd, at("p/a"), IN_ALL_EVENTS) != 2 || refused(at("p/a")) != 0 ||
        refused(at("p/b")) != 0) {
        return fail(PROGRAM_WRITTEN);
    }
    rc = expect(fd, w, COUNT(w), PROGRAM_WRITTEN);
    close(f);
    return rc;
}

/** Run `row` on an instance of its own with the directories "p" and `HERE` made
 * for it, and remove what it made. Returns what it does, or 1 once a failure is
 * reported, as the check `check`. */
static int alone(int (*row)(int fd), int check)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int rc = 1;

    if (fd < 0 || mkdir(at("p"), 0755) != 0 || mkdir(HERE, 0755) != 0) {
        fail(check);
    } else {
        errno = 0; /* the row before removed names that were not there */
        rc = row(fd);
    }
    close(fd);
    unlink(at("p/a"));
    unlink(at("p/b"));
    unlink(HERE "/a");
    unlink(HERE "/b");
    unlink(at("p/s/k"));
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
           alone(removed_early, REMOVED_EARLY) || alone(removed_raced, REMOVED_RACED) ||
           alone(raced_early, RACED_EARLY) || alone(name_again, NAME_AGAIN) ||
           alone(removed_order, REMOVED_ORDER) || alone(two_names, TWO_NAMES) ||
           alone(fifo_used, FIFO_USED) || alone(device_used, DEVICE_USED) ||
           alone(table_used, TABLE_USED) || alone(queue_used, QUEUE_USED) ||
           alone(process_ended, PROCESS_ENDED) || alone(process_before, PROCESS_BEFORE) ||
           alone(cut_by_path, CUT_BY_PATH) || alone(changed_by_link, CHANGED_BY_LINK) ||
           alone(program_run, PROGRAM_RUN) || alone(program_written, PROGRAM_WRITTEN);
}

int main(int argc, char **argv)
{
    int fd, wd;

    if (argc > 1 && strcmp(argv[1], "run") == 0) {
        return run();
    }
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
