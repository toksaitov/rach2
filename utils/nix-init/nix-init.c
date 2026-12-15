/**
 * nix-init: the first program of a NixOS root on Rach2. It makes the early
 * mounts a NixOS generation expects, binds the store and the homes from the
 * data partition, and executes the generation the record names as process 1.
 *
 * The kernel boots the root image with `rach2.rootimage=SPEC:/PATH`, leaves
 * the partition that holds it mounted at /data, and starts /sbin/init, which
 * on that image is this program. A generation's own /init, NixOS's stage 2,
 * makes the early mounts only when /proc/1 is absent, and on Rach2 the kernel
 * has mounted /proc by then, so they are made here. Any input that is missing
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
#include <unistd.h>

extern char **environ;

/* The record, on the root image, that names the generation to start. */
#define RECORD "/etc/rach2/generation"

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
 * Read the record into `out`, which has room for STORE_PATH_MAX + 1 bytes,
 * as the generation's store path with its newline removed. Restarts when
 * the record cannot be read or is not exactly one store path and a newline.
 */
static void read_record(char *out)
{
    char buf[STORE_PATH_MAX + 2];
    size_t used = 0;
    ssize_t n;
    int fd = open(RECORD, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        restart_errno("no record", RECORD, errno);
    }
    while (used < sizeof(buf) && (n = read(fd, buf + used, sizeof(buf) - used)) != 0) {
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            restart_errno("no record", RECORD, errno);
        }
        used += (size_t)n;
    }
    close(fd);
    if (used == 0) {
        restart("bad record", RECORD ": empty");
    }
    if (used == sizeof(buf)) {
        restart("bad record", RECORD ": longer than a store path");
    }
    if (buf[used - 1] != '\n') {
        restart("bad record", RECORD ": no newline at its end");
    }
    if (memchr(buf, '\n', used - 1) != NULL) {
        restart("bad record", RECORD ": more than one line");
    }
    if (!store_path(buf, used - 1)) {
        restart("bad record", RECORD ": not a store path");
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

/** Bind directory `source` on `target`, made first when it is missing. */
static void bind(const char *source, const char *target)
{
    char detail[64];

    mount_point(target, 0755);
    if (mount(source, target, NULL, MS_BIND, NULL) != 0) {
        snprintf(detail, sizeof(detail), "%s on %s", source, target);
        restart_errno("cannot mount", detail, errno);
    }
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
 * Check the record and the store, make the early mounts and the binds, and
 * become the generation's /init. As any process but 1 it changes nothing and
 * exits 2, so that a run by hand cannot restart the machine.
 */
int main(int argc, char **argv)
{
    char generation[STORE_PATH_MAX + 1];
    char init[STORE_PATH_MAX + sizeof("/init")];

    (void)argc;
    if (getpid() != 1) {
        fprintf(stderr, "nix-init: not process 1; it is the first program of a NixOS root\n");
        return 2;
    }
    read_record(generation);
    need_directory("no store", DATA_STORE);

    /* NixOS's early mounts that the kernel has not made: /proc, /dev,
     * /dev/shm, /dev/pts and /sys are its own. /run/keys is tmpfs in place
     * of ramfs, which Rach2 lacks. The options are NixOS's defaults. */
    mount_tmpfs("/run", MS_NOSUID | MS_NODEV | MS_STRICTATIME, "mode=755,size=25%");
    mount_tmpfs("/run/keys", MS_NOSUID | MS_NODEV, "mode=750");
    bind(DATA_NIX, "/nix");
    bind(DATA_HOME, "/home");

    check_generation(generation, init, sizeof(init));
    start(init, argv);
    return 1;
}
