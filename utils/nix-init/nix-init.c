/**
 * nix-init: the first program of a NixOS root on Rach2. It makes the early
 * mounts a NixOS generation expects, binds the store and the homes from the
 * data partition, and executes the generation the record names as process 1.
 *
 * The kernel boots the root image with `rach2.rootimage=SPEC:/PATH`, leaves
 * the partition that holds it mounted at /data, and starts /sbin/init, which
 * on that image is this program. A generation's own /init, NixOS's stage 2,
 * makes the early mounts only when /proc/1 is absent, and on Rach2 the kernel
 * has mounted /proc by then, so they are made here. A generation that asks for
 * it gets a root in memory, built again at every boot, in place of the image's,
 * with the paths it names kept on the image. Any input that is missing
 * or damaged ends in one line on the console and a restart, after which the
 * boot entry's failure mark brings up the fallback. No shell is ever started.
 * Readme.md has the record's format and the order of the steps.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../rach2/sys/bootline.h"

extern char **environ;

/* The record, on the root image, that names the generation to start, and the
 * word of the boot line that takes another one: `candidate` or `fallback`,
 * each in a file of the record's name with a dot and that word after it. */
#define RECORD      "/etc/rach2/generation"
#define RECORD_WORD "rach2.generation="
#define RECORD_MAX  (sizeof(RECORD ".candidate"))

/* The file of a generation that asks for a root in memory (Readme.md), the
 * most bytes it may have, the directory of the image the new root is mounted
 * on, and where the image is in the new root. */
#define ROOT_FILE     "rach2-root"
#define ROOT_FILE_MAX 8192
#define NEW_ROOT      "/new-root"
#define IMAGE         "/image"

/* The store and the homes on the data partition, and where they are bound. */
#define DATA_STORE "/data/nix/store"
#define DATA_NIX   "/data/nix"
#define DATA_HOME  "/data/home"

/* A store path: the prefix, a hash of 32 characters of Nix's base-32
 * alphabet, a dash and a name of 1 to 211 characters, as Nix checks it. */
#define STORE_PREFIX   "/nix/store/"
#define HASH_LEN       32
#define NAME_MAX_LEN   211
#define STORE_PATH_MAX (sizeof(STORE_PREFIX) - 1 + HASH_LEN + 1 + NAME_MAX_LEN)

/* Room for a path a generation keeps on the image, and its NUL. */
#define PATH_LEN 256

/* Seconds the reason stays on the screen before the restart. */
#define RESTART_DELAY 10

/**
 * Say `reason: detail` on the console, then restart the machine. The pause
 * lets a person at the screen read the line; the restart is what brings up
 * the fallback. Never returns: process 1 may not exit, so a restart the
 * kernel refuses is asked for again.
 */
static void restart(const char *reason, const char *detail)
{
    fprintf(stderr, "nix-init: %s: %s; restarting\n", reason, detail);
    sync();
    for (;;) {
        sleep(RESTART_DELAY);
        reboot(RB_AUTOBOOT);
        fprintf(stderr, "nix-init: restart: %s\n", strerror(errno));
    }
}

/**
 * Restart for `reason` with `path` and the error `err` as the detail, as
 * `PATH: ERROR`.
 */
static void restart_errno(const char *reason, const char *path, int err)
{
    char detail[STORE_PATH_MAX + 128];

    snprintf(detail, sizeof(detail), "%s: %s", path, strerror(err));
    restart(reason, detail);
}

/**
 * Say whether the `n` bytes at `s` are a store path, `/nix/store/HASH-NAME`:
 * a hash of HASH_LEN characters of Nix's alphabet, and a name of letters,
 * digits and `+-._?=` that does not begin with a dot, as Nix's own check of a
 * store path's name allows.
 */
static int store_path(const char *s, size_t n)
{
    static const char alphabet[] = "0123456789abcdfghijklmnpqrsvwxyz";
    static const char marks[] = "+-._?=";
    size_t prefix = sizeof(STORE_PREFIX) - 1;
    size_t i;

    if (n <= prefix + HASH_LEN + 1 || n > STORE_PATH_MAX || memcmp(s, STORE_PREFIX, prefix) != 0 ||
        s[prefix + HASH_LEN] != '-' || s[prefix + HASH_LEN + 1] == '.') {
        return 0;
    }
    for (i = prefix; i < prefix + HASH_LEN; i++) {
        if (s[i] == '\0' || strchr(alphabet, s[i]) == NULL) {
            return 0;
        }
    }
    for (i = prefix + HASH_LEN + 1; i < n; i++) {
        char c = s[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              (c != '\0' && strchr(marks, c) != NULL))) {
            return 0;
        }
    }
    return 1;
}

/**
 * Read all of `path` into `buf`, of `size` bytes, and return how many bytes
 * it has, or `size` for a file that has as many or more. Restarts for
 * `reason` when it cannot be read.
 */
static size_t read_whole(const char *reason, const char *path, char *buf, size_t size)
{
    size_t used = 0;
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        restart_errno(reason, path, errno);
    }
    while (used < size && (n = read(fd, buf + used, size - used)) != 0) {
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            restart_errno(reason, path, errno);
        }
        used += (size_t)n;
    }
    close(fd);
    return used;
}

/** Restart for `reason`, with `path` and `fault` as the detail. */
static void restart_fault(const char *reason, const char *path, const char *fault)
{
    char detail[STORE_PATH_MAX + 128];

    snprintf(detail, sizeof(detail), "%s: %s", path, fault);
    restart(reason, detail);
}

/**
 * Put in `record` the path of the record this boot takes: the image's own, or
 * the one the last `rach2.generation=` word of the boot line names. Restarts
 * when that word names no record there can be, or the line does not read to
 * the newline the kernel ends it with or has nothing before it, since the
 * image's own would then start in place of the one asked for.
 */
static void choose_record(char record[RECORD_MAX])
{
    char line[BOOT_CMDLINE_MAX];
    char *word, *next;
    size_t n = read_whole("no record", "/proc/cmdline", line, sizeof(line));

    if (n <= 1 || n == sizeof(line) || line[n - 1] != '\n') {
        restart_fault("no record", "/proc/cmdline", "not a whole line");
    }
    line[n - 1] = '\0';
    strcpy(record, RECORD);
    for (word = strtok_r(line, " \t\n", &next); word; word = strtok_r(NULL, " \t\n", &next)) {
        if (strncmp(word, RECORD_WORD, sizeof(RECORD_WORD) - 1) != 0) {
            continue;
        }
        word += sizeof(RECORD_WORD) - 1;
        if (strcmp(word, "candidate") != 0 && strcmp(word, "fallback") != 0) {
            restart("bad record", RECORD_WORD " names neither candidate nor fallback");
        }
        snprintf(record, RECORD_MAX, "%s.%s", RECORD, word);
    }
}

/**
 * Read the record `record` into `out`, which has room for STORE_PATH_MAX + 1
 * bytes, as the generation's store path with its newline removed. Restarts
 * when the record cannot be read or is not exactly one store path and a
 * newline.
 */
static void read_record(const char *record, char *out)
{
    char buf[STORE_PATH_MAX + 2];
    size_t used = read_whole("no record", record, buf, sizeof(buf));

    if (used == 0) {
        restart_fault("bad record", record, "empty");
    }
    if (used == sizeof(buf)) {
        restart_fault("bad record", record, "longer than a store path");
    }
    if (buf[used - 1] != '\n') {
        restart_fault("bad record", record, "no newline at its end");
    }
    if (memchr(buf, '\n', used - 1) != NULL) {
        restart_fault("bad record", record, "more than one line");
    }
    if (!store_path(buf, used - 1)) {
        restart_fault("bad record", record, "not a store path");
    }
    memcpy(out, buf, used - 1);
    out[used - 1] = '\0';
}

/**
 * Make directory `path` with `mode` for a mount, unless it is there. A path
 * that is there and is not a directory is left for the mount to refuse.
 */
static void mount_point(const char *path, mode_t mode)
{
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        restart_errno("cannot mount", path, errno);
    }
}

/**
 * Mount a tmpfs at `target`, made first when it is missing, with the mount
 * flags `flags` and the options `options`. Restarts on a failure.
 */
static void mount_tmpfs(const char *target, unsigned long flags, const char *options)
{
    mount_point(target, 0755);
    if (mount("tmpfs", target, "tmpfs", flags, options) != 0) {
        restart_errno("cannot mount", target, errno);
    }
}

/** Bind `source` on `target`, both there, with MS_REC in `more` for the
 *  mounts below it too. Restarts on a failure. */
static void bind_there(const char *source, const char *target, unsigned long more)
{
    char detail[2 * PATH_LEN + 8];

    if (mount(source, target, NULL, MS_BIND | more, NULL) != 0) {
        snprintf(detail, sizeof(detail), "%s on %s", source, target);
        restart_errno("cannot mount", detail, errno);
    }
}

/** Bind directory `source` on `target`, made first when it is missing. */
static void bind(const char *source, const char *target)
{
    mount_point(target, 0755);
    bind_there(source, target, 0);
}

/**
 * Make what `path` names when it is missing, with the directories above it:
 * an empty regular file when `file` is set and a directory otherwise.
 */
static void make_path(const char *path, int file)
{
    char part[PATH_LEN];
    size_t i;
    int fd;

    for (i = 1; path[i] != '\0'; i++) {
        if (path[i] == '/') {
            memcpy(part, path, i);
            part[i] = '\0';
            mount_point(part, 0755);
        }
    }
    if (!file) {
        mount_point(path, 0755);
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        restart_errno("cannot mount", path, errno);
    }
    close(fd);
}

/**
 * Keep `path` of the root in memory on the image: bind the image's own file
 * or directory of that name on it, both made when they are missing.
 */
static void keep(const char *path, int file)
{
    char source[PATH_LEN + sizeof(IMAGE)];

    snprintf(source, sizeof(source), "%s%s", IMAGE, path);
    make_path(source, file);
    make_path(path, file);
    bind_there(source, path, 0);
}

/** Whether `path` is an absolute path with no empty, `.` or `..` part, no
 *  longer than `keep` takes. */
static int plain_path(const char *path)
{
    const char *p;

    if (path[0] != '/' || path[1] == '\0' || strlen(path) >= PATH_LEN) {
        return 0;
    }
    for (p = path; *p != '\0'; p++) {
        if (*p == '/' && (p[1] == '\0' || p[1] == '/' ||
                          (p[1] == '.' && (p[2] == '\0' || p[2] == '/' ||
                                           (p[2] == '.' && (p[3] == '\0' || p[3] == '/')))))) {
            return 0;
        }
    }
    return 1;
}

/**
 * Judge line `line` of a root file: its first line, when `first` is set, is
 * `size=N`, `N` a number and `K`, `M`, `G` or `%`, and each other one is
 * `dir PATH` or `file PATH`.
 */
static int root_line(const char *line, int first)
{
    size_t n;

    if (first) {
        n = strncmp(line, "size=", 5) == 0 ? strspn(line + 5, "0123456789") : 0;
        return n > 0 && n < 10 && line[5 + n] != '\0' && strchr("KMG%", line[5 + n]) != NULL &&
               line[6 + n] == '\0';
    }
    return (strncmp(line, "dir ", 4) == 0 && plain_path(line + 4)) ||
           (strncmp(line, "file ", 5) == 0 && plain_path(line + 5));
}

/**
 * Make the tmpfs of `size`, `size=N`, the root: with the kernel's own mounts
 * and the data partition bound into it, and the image, which was the root, at
 * IMAGE. The kernel's mounts that stay below the image are let go of, as far
 * as the kernel lets them go, since the new root has its own.
 */
static void new_root(const char *size)
{
    static const char *const kept[] = {"/proc", "/sys", "/dev", "/data"};
    char options[40], path[40];
    size_t i;

    snprintf(options, sizeof(options), "mode=755,%.20s", size);
    mount_tmpfs(NEW_ROOT, 0, options);
    for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", NEW_ROOT, kept[i]);
        mount_point(path, 0755);
        bind_there(kept[i], path, MS_REC);
    }
    mount_point(NEW_ROOT IMAGE, 0755);
    if (syscall(SYS_pivot_root, NEW_ROOT, NEW_ROOT IMAGE) != 0 || chdir("/") != 0) {
        restart_errno("cannot mount", NEW_ROOT " as the root", errno);
    }
    for (i = 0; i + 1 < sizeof(kept) / sizeof(kept[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", IMAGE, kept[i]);
        (void)umount2(path, MNT_DETACH);
    }
}

/**
 * When the generation `generation` has a root file, replace the image by a
 * root in memory and keep the paths the file names on the image; a generation
 * with none keeps the image as its root. The records' directory is kept
 * always. Every line is judged before anything is mounted.
 * Restarts on a fault.
 */
static void rebuild_root(const char *generation)
{
    static char text[ROOT_FILE_MAX];
    char path[STORE_PATH_MAX + sizeof("/" ROOT_FILE)];
    char *line, *end;
    struct stat st;
    size_t used;

    snprintf(path, sizeof(path), "%s/" ROOT_FILE, generation);
    if (lstat(path, &st) != 0 && errno == ENOENT) {
        return;
    }
    used = read_whole("bad generation", path, text, sizeof(text));
    if (used == 0 || used == sizeof(text) || text[used - 1] != '\n') {
        restart_fault("bad generation", path, "empty, cut short or too long");
    }
    for (line = text; line < text + used; line = end + 1) {
        end = memchr(line, '\n', (size_t)(text + used - line));
        *end = '\0';
        if (!root_line(line, line == text)) {
            restart_fault("bad generation", path, line);
        }
    }
    if (umount2("/nix", 0) != 0) {
        restart_errno("cannot mount", "/nix", errno);
    }
    new_root(text);
    keep("/etc/rach2", 0);
    for (line = text + strlen(text) + 1; line < text + used; line += strlen(line) + 1) {
        if (line[0] == 'd') {
            keep(line + 4, 0);
        } else {
            keep(line + 5, 1);
        }
    }
    bind(DATA_NIX, "/nix");
    fprintf(stderr, "nix-init: root in memory, %s; the image is at " IMAGE "\n", text);
}

/**
 * Restart unless `path` is a directory, for `reason`; `stat` follows links,
 * as the walk to a store path through /nix does.
 */
static void need_directory(const char *reason, const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        restart_errno(reason, path, errno);
    }
    if (!S_ISDIR(st.st_mode)) {
        restart_errno(reason, path, ENOTDIR);
    }
}

/**
 * Check the generation `generation` and write the path of its /init into
 * `init`, of `size` bytes. The generation is a directory whose `init` is an
 * executable regular file, NixOS's stage 2, and which was built with no
 * initrd: one built for an initrd keeps its stage 2 in `prepare-root`, for
 * the initrd to run, and has systemd itself as `init`, which started here
 * would come up with no activation. Restarts on a fault.
 */
static void check_generation(const char *generation, char *init, size_t size)
{
    char path[STORE_PATH_MAX + sizeof("/prepare-root")];
    char detail[STORE_PATH_MAX + 128];
    struct stat st;

    need_directory("no generation", generation);
    snprintf(init, size, "%s/init", generation);
    if (stat(init, &st) != 0 || access(init, X_OK) != 0) {
        restart_errno("no generation", init, errno);
    }
    if (!S_ISREG(st.st_mode)) {
        restart_errno("no generation", init, S_ISDIR(st.st_mode) ? EISDIR : EACCES);
    }
    snprintf(path, sizeof(path), "%s/prepare-root", generation);
    if (lstat(path, &st) == 0) {
        snprintf(detail, sizeof(detail), "%s: built for an initrd, so its init is systemd",
                 generation);
        restart("bad generation", detail);
    }
}

/**
 * Start the generation's /init, `init`, as this process, with `argv` as its
 * arguments past the first and the environment the kernel gave. Returns
 * only to restart.
 */
static void start(char *init, char **argv)
{
    fprintf(stderr, "nix-init: starting %s\n", init);
    argv[0] = init;
    execve(init, argv, environ);
    restart_errno("cannot start", init, errno);
}

/**
 * Restart when the kernel mounted the image read-only, as it does one whose
 * check at the mount met a fault: no generation comes up on it, and the
 * restart leads to the fallback, which runs e2fsck on it (`bootctl return`).
 */
static void need_writable_root(void)
{
    if (access("/", W_OK) != 0) {
        restart_errno("no root", "/", errno);
    }
}

/**
 * Remove the kernel's /dev/log, a link to where BusyBox's syslogd listens:
 * systemd makes its own there, to journald's socket, and keeps one it finds,
 * so every message of syslog(3) would be lost. A failure is said and no more,
 * since the system comes up without the log.
 */
static void free_log_name(void)
{
    if (unlink("/dev/log") != 0 && errno != ENOENT) {
        fprintf(stderr, "nix-init: /dev/log stays: %s\n", strerror(errno));
    }
}

/**
 * Check the root, the record, the store and the generation, make the root in
 * memory when the generation asks for one, then the early mounts and the
 * binds, and become the generation's /init. As any process but 1 it changes
 * nothing and exits 2, so that a run by hand cannot restart the machine.
 */
int main(int argc, char **argv)
{
    char record[RECORD_MAX];
    char generation[STORE_PATH_MAX + 1];
    char init[STORE_PATH_MAX + sizeof("/init")];

    (void)argc;
    if (getpid() != 1) {
        fprintf(stderr, "nix-init: not process 1; it is the first program of a NixOS root\n");
        return 2;
    }
    need_writable_root();
    choose_record(record);
    read_record(record, generation);
    need_directory("no store", DATA_STORE);
    bind(DATA_NIX, "/nix");
    check_generation(generation, init, sizeof(init));
    rebuild_root(generation);

    /* NixOS's early mounts that the kernel has not made: /proc, /dev,
     * /dev/shm, /dev/pts and /sys are its own. /run/keys is tmpfs in place
     * of ramfs, which Rach2 lacks. The options are NixOS's defaults. */
    mount_tmpfs("/run", MS_NOSUID | MS_NODEV | MS_STRICTATIME, "mode=755,size=25%");
    mount_tmpfs("/run/keys", MS_NOSUID | MS_NODEV, "mode=750");
    bind(DATA_HOME, "/home");
    free_log_name();
    start(init, argv);
    return 1;
}
