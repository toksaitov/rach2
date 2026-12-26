/**
 * host-deps: utils/vconsole.c utils/gptdisk.c
 * host-deps: tests/host/compat/fixdir_host.c
 *
 * initcheck_hosttest.c: what recovery's check of the volumes that the boot line
 * names records of each end that e2fsck can have, behind the mending of the
 * boot menu.
 *
 * `utils/init.c` is included whole, as the recovery build, over two volumes and
 * a root image in the fixture directory. The execs, mount, umount, kill, sync,
 * reboot and the calls that name files are replaced by the functions below, so
 * that nothing of the host's is run, read or written: a row gives the way
 * e2fsck ends on each of the three, and `e2fsck` and `bootctl` write what they
 * were run on into a log, which the row compares.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fixdir_host.h"

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

/* Ways e2fsck ends that are not a status of its own. */
#define KILLED    (-1)
#define UNSTARTED (-2)

#define ROOT_ID  "33333333-3333-3333-3333-333333333333"
#define DATA_ID  "55555555-5555-5555-5555-555555555555"
#define IMAGE_ID "77777777-7777-7777-7777-777777777777"
#define RETURNS  " rach2.fsckreturn"
#define UNMENDED " unmended" /* `bootctl mend` fails */

/* The boot's line after the two volumes, the ends of e2fsck, and what the
 * check then is to do. */
static const struct row {
    const char *name;
    const char *words;
    int root, data, image; /* e2fsck's status on each, or KILLED or UNSTARTED */
    int restarts;
    const char *log; /* what ran, in order, behind `bootctl mend` */
} rows[] = {
    {"all are mended", RETURNS, 1, 0, 1, 1, "e2fsck root\ne2fsck data\ne2fsck image\nchecked\n"},
    {"an error of e2fsck's own", RETURNS, 8, 0, 0, 1,
     "e2fsck root\ne2fsck data\ne2fsck image\nchecked " ROOT_ID "\n"},
    {"faults on the data volume", RETURNS, 0, 4, 0, 1,
     "e2fsck root\ne2fsck data\nchecked " DATA_ID "\n"},
    {"faults on two", RETURNS, 4, 0, 4, 1,
     "e2fsck root\ne2fsck data\ne2fsck image\nchecked " ROOT_ID "," IMAGE_ID "\n"},
    {"killed on a volume", RETURNS, KILLED, 1, 0, 1, "e2fsck root\ne2fsck data\ne2fsck image\n"},
    {"killed on the image's volume", RETURNS, 0, KILLED, 0, 1, "e2fsck root\ne2fsck data\n"},
    {"not started on the image's volume", RETURNS, 0, UNSTARTED, 0, 1,
     "e2fsck root\ne2fsck data\n"},
    {"killed on the image", RETURNS, 0, 0, KILLED, 1, "e2fsck root\ne2fsck data\ne2fsck image\n"},
    {"not started on the image", RETURNS, 0, 0, UNSTARTED, 1,
     "e2fsck root\ne2fsck data\ne2fsck image\n"},
    {"canceled on a volume", RETURNS, 32, 1, 0, 1, "e2fsck root\ne2fsck data\ne2fsck image\n"},
    {"canceled with repairs made, on the image's volume", RETURNS, 0, 33, 0, 1,
     "e2fsck root\ne2fsck data\n"},
    {"killed beside faults", RETURNS, 4, KILLED, 0, 1,
     "e2fsck root\ne2fsck data\nchecked " ROOT_ID "\n"},
    {"killed in a check at once", "", 0, KILLED, 0, 0, "e2fsck root\ne2fsck data\n"},
    {"mended in a check at once", "", 1, 1, 1, 1, "e2fsck root\ne2fsck data\ne2fsck image\n"},
    {"a boot menu that is not mended", UNMENDED, 0, 1, 0, 1,
     "e2fsck root\ne2fsck data\ne2fsck image\n"},
};

/* The row under way. */
static const struct row *Row;

/** The fixture that stands for the file `path` of the machine; one that is not
 * there for a path the check does not need. */
static const char *mapped(const char *path)
{
    static const struct {
        const char *path, *name;
    } files[] = {{"/proc/cmdline", "line"},
                 {"/dev/disk0p3", "root"},
                 {"/dev/disk0p5", "data"},
                 {"/tmp/data/root.img", "image"}};
    size_t i;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (strcmp(path, files[i].path) == 0) {
            return fix_path(files[i].name);
        }
    }
    return fix_path("none");
}

/** init's open, of `mapped` files alone and never to make one. */
static int check_open(const char *path, int flags, ...)
{
    return open(mapped(path), flags & ~(O_CREAT | O_TRUNC));
}

/** init's access: recovery has e2fsck and no desktop. */
static int check_access(const char *path, int mode)
{
    (void)mode;
    return strcmp(path, "/sbin/e2fsck") == 0 ? 0 : -1;
}

/** Add the line `word` and `what` to the log, in a child of init's. */
static void put_log(const char *word, const char *what)
{
    char line[256];
    int fd = open(fix_path("log"), O_WRONLY | O_CREAT | O_APPEND, 0600);
    int n = snprintf(line, sizeof(line), "%s%s%s\n", word, *what != '\0' ? " " : "", what);

    if (fd < 0 || write(fd, line, (size_t)n) != n) {
        _exit(99);
    }
    close(fd);
}

/** init's execve and execv: e2fsck ends as the row says of the file it is
 * given, `bootctl checked` succeeds, and `bootctl mend` too unless the row's
 * words have UNMENDED, each with its line in the log. Any
 * other program ends the child with 98 and is not started. */
static int check_execve(const char *path, char *const argv[], char *const envp[])
{
    const char *name;
    int end;

    (void)envp;
    if (strcmp(path, "/bin/bootctl") == 0 && strcmp(argv[1], "mend") == 0 && argv[2] == NULL) {
        put_log("mend", "");
        _exit(strstr(Row->words, UNMENDED) != NULL ? 1 : 0);
    }
    if (strcmp(path, "/bin/bootctl") == 0 && strcmp(argv[1], "checked") == 0) {
        put_log("checked", argv[2] != NULL ? argv[2] : "");
        _exit(0);
    }
    if (strcmp(path, "/sbin/e2fsck") != 0) {
        _exit(98);
    }
    name = strrchr(mapped(argv[2]), '/') + 1;
    put_log("e2fsck", name);
    end = strcmp(name, "root") == 0   ? Row->root
          : strcmp(name, "data") == 0 ? Row->data
                                      : Row->image;
    if (end == UNSTARTED) {
        errno = ENOMEM;
        return -1;
    }
    if (end == KILLED) {
        (void)raise(SIGKILL);
    }
    _exit(end);
}

/** init's mount: the data volume alone, by its node. */
static int check_mount(const char *source, const char *target, const char *type,
                       unsigned long flags, const void *data)
{
    (void)type;
    (void)flags;
    (void)data;
    return strcmp(source, "/dev/disk0p5") == 0 && strcmp(target, "/tmp/data") == 0 ? 0 : -1;
}

/** init's umount: `check_mount` mounted nothing. */
static int check_umount(const char *target)
{
    (void)target;
    return 0;
}

/** init's mkdir, which makes nothing: the image's place is a fixture. */
static int check_mkdir(const char *path, mode_t mode)
{
    (void)path;
    (void)mode;
    return 0;
}

/** init's kill: no process is there. */
static int check_kill(pid_t pid, int sig)
{
    (void)pid;
    (void)sig;
    errno = ESRCH;
    return -1;
}

/** init's unlink: no file is there. */
static int check_unlink(const char *path)
{
    (void)path;
    errno = ENOENT;
    return -1;
}

/** init's rename: no file is there. */
static int check_rename(const char *from, const char *to)
{
    (void)from;
    (void)to;
    errno = ENOENT;
    return -1;
}

/** init's sync, which leaves the host's disks alone. */
static void check_sync(void)
{}

/** init's reboot: exit 90, which no other path exits with. */
static int check_reboot(int command)
{
    (void)command;
    _exit(90);
}

/** init's sigtimedwait, whose one caller no row runs. */
static int check_sigtimedwait(const sigset_t *set, siginfo_t *info, const struct timespec *timeout)
{
    (void)set;
    (void)info;
    (void)timeout;
    errno = EAGAIN;
    return -1;
}

#define INIT_METAL
#define INIT_RECOVERY
#define access       check_access
#define execve       check_execve
#define execv(p, a)  check_execve(p, a, NULL)
#define _Fork        fork
#define mount        check_mount
#define umount       check_umount
#define kill         check_kill
#define unlink       check_unlink
#define sync         check_sync
#define reboot       check_reboot
#define sigtimedwait check_sigtimedwait
#define open(...)    check_open(__VA_ARGS__)
#define mkdir(p, m)  check_mkdir(p, m)
#define rename(a, b) check_rename(a, b)
#define main         init_main
#include "init.c"
#undef main
#undef open
#undef mkdir
#undef rename
#undef access
#undef execve
#undef execv
#undef mount
#undef umount
#undef kill
#undef unlink
#undef sync
#undef reboot

/** Keep no stable secret: init_main, whose set-up calls it, is not run here. */
int ip6secret_keep(const char *prog)
{
    (void)prog;
    return 0;
}

/** Write the `n` bytes `text` into the fixture `name`; ends the test when they
 * do not go in. */
static void put_file(const char *name, const void *text, size_t n)
{
    FILE *f = fopen(fix_path(name), "wb");

    if (f == NULL || fwrite(text, 1, n, f) != n || fclose(f) != 0) {
        fprintf(stderr, "initcheck_hosttest: %s was not made\n", name);
        exit(1);
    }
}

/** Make the fixture `name` a volume of ext4 whose UUID is 16 bytes `id`. */
static void put_volume(const char *name, int id)
{
    char volume[EXTSUPER_AT + EXTSUPER_BYTES];
    char *sb = volume + EXTSUPER_AT;

    memset(volume, 0, sizeof(volume));
    memcpy(sb + 56, "\x53\xef\x02", 3); /* s_magic, and s_state with the error bit */
    sb[76] = 1;                         /* s_rev_level */
    sb[EXTSUPER_COMPAT] = EXTSUPER_HAS_JOURNAL;
    sb[EXTSUPER_INCOMPAT] = 0x40 | EXTSUPER_FILETYPE; /* extents */
    memset(sb + 104, id, 16);                         /* s_uuid */
    put_file(name, volume, sizeof(volume));
}

/** Run the check of the row `r` in a child. Returns 1 when it did not do as the
 * row says, else 0. */
static int run(const struct row *r)
{
    char line[512], log[512];
    int status, bad;
    size_t n;
    pid_t pid;
    FILE *f;

    n = (size_t)snprintf(line, sizeof(line),
                         "rach2.root=ram rach2.fsck=" ROOT_ID "," DATA_ID "%s"
                         " rach2.fsckimage=" DATA_ID ":/root.img\n",
                         r->words);
    put_file("line", line, n);
    put_file("log", "", 0);
    Row = r;
    pid = fork();
    if (pid == 0) {
        check_named_volumes();
        _exit(0);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        fprintf(stderr, "initcheck_hosttest: no child for the check\n");
        exit(1);
    }
    f = fopen(fix_path("log"), "rb");
    n = f != NULL ? fread(log, 1, sizeof(log) - 1, f) : 0;
    log[n] = '\0';
    if (f != NULL) {
        fclose(f);
    }
    bad = !WIFEXITED(status) || WEXITSTATUS(status) != (r->restarts ? 90 : 0) ||
          strncmp(log, "mend\n", 5) != 0 || strcmp(log + 5, r->log) != 0;
    if (bad) {
        fprintf(stderr, "  FAIL: %s: ended with 0x%x after\n%s", r->name, (unsigned)status, log);
    }
    return bad;
}

/** Run the rows. Returns 1 when one failed, else 0. */
int main(void)
{
    unsigned i;
    int fails = 0;

    put_volume("root", 0x33);
    put_volume("data", 0x55);
    put_volume("image", 0x77);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fails += run(&rows[i]);
    }
    if (fails == 0) {
        fix_passed();
    }
    printf("initcheck_hosttest: %s\n", fails ? "FAIL" : "pass");
    return fails != 0;
}
