/**
 * host-deps: utils/vconsole.c
 * host-inputs: krffs/manifests/rach2-metal-disk.manifest
 * host-inputs: krffs/manifests/rach2-recovery.manifest
 * host-inputs: krffs/manifests/os-real-gnu.manifest
 * host-inputs: vendor/gnu/ports/wpa_supplicant.sh
 *
 * initpolicy_hosttest.c: init's redirection of its services' output, its
 * SSH policy lines and server arguments, the environment it starts the
 * console's login with, its finding wpa_supplicant and wpa_cli where each
 * image with a Wi-Fi configuration stages them, its reading of the
 * mixer's and the backlights' kept files, which stopped child it continues,
 * which volumes mounted read-only it has recovery check, and what its
 * shutdown reads in /proc/diskstats.
 *
 * `utils/init.c` is included whole, as the metal build with the console
 * login, with fopen, dup2, unlink, fsync, open, mkdir, stat, rename, the
 * execs, fork, waitpid, reboot, kill, sync, access and if_nametoindex
 * replaced by the functions below, so that a row can fail a call, send a
 * signal at a chosen point, see what a child did by its exit status, see
 * whom init signals, give init an image's files and a `wlan0`, save the
 * levels under a scratch /var, and give init volumes and a boot line.
 */
#define _GNU_SOURCE
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <net/if.h>

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

#ifndef RB_HALT_SYSTEM
#define RB_HALT_SYSTEM 0xcdef0123
#endif
#ifndef RB_POWER_OFF
#define RB_POWER_OFF 0x4321fedc
#endif

/* The failures; the dup2 call that fails, 0 for none, and the calls so far;
 * and the pipe the ifup stand-in writes a byte to, or -1. */
static int Failed, Dup_fail, Dup_calls, Notify_fd = -1;
/* The signal a row sends, 0 for none; whether the child sends it before its
 * fork returns; whether the worker's fork fails; whether the fork found the
 * shutdown signals blocked; and the worker's wait status, -1 before it ends. */
static int Network_signal, Early_signal, Fork_fail, Fork_blocked, Network_status;
/* The worker's pid: 0 before its fork, -1 in the worker itself. */
static pid_t Network_pid;
/* The bytes of /etc/rach2/sshd.conf, or NULL for no file. */
static const char *Policy;
static size_t Policy_size;

/** init's reboot: exit 90, which no other path exits with, rather than stop
 * the host. */
static int policy_reboot(int command)
{
    (void)command;
    _exit(90);
}

/**
 * init's fork. For the first fork of a signal row, the worker's, note whether
 * SIGUSR1, SIGUSR2 and SIGTERM are blocked, fail with EAGAIN when `Fork_fail`
 * is set, and with `Early_signal` have the child send itself the signal
 * before the fork returns in it. A fork the host refuses ends the test with
 * status 2.
 */
static pid_t policy_fork(void)
{
    sigset_t mask;
    pid_t pid;
    int worker = Network_signal && Network_pid == 0;

    if (worker) {
        if (sigprocmask(SIG_BLOCK, NULL, &mask) != 0) {
            exit(2);
        }
        Fork_blocked = sigismember(&mask, SIGUSR1) && sigismember(&mask, SIGUSR2) &&
                       sigismember(&mask, SIGTERM);
        if (Fork_fail) {
            errno = EAGAIN;
            return -1;
        }
    }
    pid = fork();
    if (pid < 0) {
        exit(2);
    }
    if (worker) {
        Network_pid = pid ? pid : -1;
        if (pid == 0 && Early_signal && kill(getpid(), Network_signal) != 0) {
            _exit(2);
        }
    }
    return pid;
}

/** init's sync, which its shutdown calls in a child: nothing, since no row
 * waits for the host's disks. */
static void policy_sync(void)
{}

/** init's waitpid: keep the worker's wait status in `Network_status`, which
 * tells whether it ended by a signal or by the reboot stand-in. */
static pid_t policy_waitpid(pid_t pid, int *status, int options)
{
    int result;
    pid_t reaped = waitpid(pid, &result, options);

    if (reaped > 0) {
        if (status) {
            *status = result;
        }
        if (Network_signal && reaped == Network_pid) {
            Network_status = result;
        }
    }
    return reaped;
}

/** init's fopen: a temporary file of `Policy`'s bytes, whatever the path,
 * or NULL when the row has no policy. */
static FILE *policy_fopen(const char *path, const char *mode)
{
    FILE *f;
    (void)path;
    (void)mode;
    if (!Policy) {
        return NULL;
    }
    f = tmpfile();
    if (!f || fwrite(Policy, 1, Policy_size, f) != Policy_size) {
        exit(2);
    }
    rewind(f);
    return f;
}

/** init's dup2, which fails with EBADF on the `Dup_fail`th call, so that a
 * row can fail each redirection in turn. */
static int policy_dup2(int from, int to)
{
    Dup_calls++;
    if (Dup_calls == Dup_fail) {
        errno = EBADF;
        return -1;
    }
    return dup2(from, to);
}

static const char *Settings_fresh, *Settings_pending;
static int Flush_fail, Flush_calls;
/* The directory that has a row's own /var, disk nodes and /proc/cmdline, NULL
 * in a row without them. */
static const char *Row_root;

/** `path`, or, while a row has a `Row_root`, the same path under it when it is
 * /var or below it, a node of a disk or /proc/cmdline, made in `buf` of
 * PATH_MAX bytes. */
static const char *mapped(const char *path, char *buf)
{
    int var = strncmp(path, "/var", 4) == 0 && (path[4] == '/' || path[4] == '\0');

    if (Row_root == NULL ||
        (!var && strncmp(path, "/dev/disk", 9) != 0 && strcmp(path, "/proc/cmdline") != 0)) {
        return path;
    }
    snprintf(buf, PATH_MAX, "%s%s", Row_root, path);
    return buf;
}

/** init's unlink: change only the two scratch paths of the settings row. */
static int policy_unlink(const char *path)
{
    char buf[PATH_MAX];

    if (Settings_fresh &&
        (strcmp(path, Settings_fresh) == 0 || strcmp(path, Settings_pending) == 0)) {
        return unlink(mapped(path, buf));
    }
    return 0;
}

/** init's open, mkdir, stat and rename, which reach `Row_root` (`mapped`). */
static int policy_open(const char *path, int flags, ...)
{
    char buf[PATH_MAX];
    mode_t mode = 0;
    va_list ap;

    if (flags & O_CREAT) {
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return open(mapped(path, buf), flags, mode);
}

/** See policy_open. */
static int policy_mkdir(const char *path, mode_t mode)
{
    char buf[PATH_MAX];

    return mkdir(mapped(path, buf), mode);
}

/** See policy_open. */
static int policy_stat(const char *path, struct stat *st)
{
    char buf[PATH_MAX];

    return stat(mapped(path, buf), st);
}

/** See policy_open. */
static int policy_rename(const char *from, const char *to)
{
    char a[PATH_MAX], b[PATH_MAX];

    return rename(mapped(from, a), mapped(to, b));
}

/** Fail the selected fsync in a replacement, passing every other one. */
static int policy_fsync(int fd)
{
    if (Flush_fail && ++Flush_calls == Flush_fail) {
        errno = EIO;
        return -1;
    }
    return fsync(fd);
}

/**
 * init's execv, which runs ifup: in a signal row, send the signal to the
 * parent, the worker; write a byte to `Notify_fd` when it is open; and exit 0.
 */
static int policy_execv(const char *path, char *const argv[])
{
    char c = 'x';
    (void)path;
    (void)argv;
    if (Network_signal && kill(getppid(), Network_signal) != 0) {
        _exit(2);
    }
    if (Notify_fd >= 0) {
        (void)write(Notify_fd, &c, 1);
    }
    _exit(0);
}

/**
 * Stand in for the console login's exec: the child exits 0 when the first
 * `LOGIN_TIMEOUT` in the environment it passes is `LOGIN_TIMEOUT=0`, the one
 * getenv(3) gives login, and 3 otherwise. In a signal case a child that
 * reaches an exec has outlived the signal, and exits 91 rather than run the
 * host's ssh-keygen or sshd. bootctl exits 1, as when it arms nothing. Any
 * other program is executed by execve.
 */
static int policy_execve(const char *path, char *const argv[], char *const envp[])
{
    int i;

    if (Network_signal) {
        _exit(91);
    }
    if (strcmp(path, "/bin/bootctl") == 0) {
        _exit(1);
    }
    if (strcmp(path, "/bin/login") != 0) {
        return execve(path, argv, envp);
    }
    for (i = 0; envp[i]; i++) {
        if (strncmp(envp[i], "LOGIN_TIMEOUT=", 14) == 0) {
            _exit(strcmp(envp[i], "LOGIN_TIMEOUT=0") == 0 ? 0 : 3);
        }
    }
    _exit(3);
}

/**
 * init's sigtimedwait, which macOS lacks: fail with EAGAIN, as a wait that
 * timed out. Its one caller is init's supervising loop, which no row runs.
 */
static int policy_sigtimedwait(const sigset_t *set, siginfo_t *info, const struct timespec *timeout)
{
    (void)set;
    (void)info;
    (void)timeout;
    errno = EAGAIN;
    return -1;
}

/* The calls init made to kill(2) since a row cleared the count, and the
 * last one's process and signal. */
static int Kill_calls;
static pid_t Kill_pid;
static int Kill_signal;

/** init's kill: record the call and send nothing, since a row's pids are
 * made up and init's other calls signal every process. */
static int policy_kill(pid_t pid, int sig)
{
    Kill_calls++;
    Kill_pid = pid;
    Kill_signal = sig;
    return 0;
}

/* The files of the image a row gives init, by their paths on it; `Staged`
 * is -1 while init sees the host's own files. */
static char Image[256][128];
static int Staged = -1;

/** init's access: whether the row's image has `path`, or the host's answer
 * while no row gives one. */
static int policy_access(const char *path, int mode)
{
    int i;

    if (Staged < 0) {
        return access(path, mode);
    }
    for (i = 0; i < Staged; i++) {
        if (strcmp(Image[i], path) == 0) {
            return 0;
        }
    }
    errno = ENOENT;
    return -1;
}

/** init's if_nametoindex: `wlan0` exists while a row gives an image. */
static unsigned int policy_if_nametoindex(const char *name)
{
    if (Staged < 0) {
        return if_nametoindex(name);
    }
    return strcmp(name, "wlan0") == 0 ? 3 : 0;
}

#define INIT_METAL
#define INIT_CONSOLE_LOGIN
#define access         policy_access
#define if_nametoindex policy_if_nametoindex
#define fopen          policy_fopen
#define dup2           policy_dup2
#define unlink         policy_unlink
#define fsync          policy_fsync
#define execv          policy_execv
#define execve         policy_execve
#define fork           policy_fork
#define _Fork          policy_fork
#define sync           policy_sync
#define waitpid        policy_waitpid
#define reboot         policy_reboot
#define sigtimedwait   policy_sigtimedwait
#define kill           policy_kill
#define open(...)      policy_open(__VA_ARGS__)
#define mkdir(p, m)    policy_mkdir(p, m)
#define stat(p, s)     policy_stat(p, s)
#define rename(a, b)   policy_rename(a, b)
#define main           init_main
#include "init.c"
#undef main
#undef open
#undef mkdir
#undef stat
#undef rename
#undef access
#undef if_nametoindex
#undef fopen
#undef dup2
#undef unlink
#undef fsync
#undef execv
#undef fork
#undef _Fork
#undef sync
#undef waitpid
#undef reboot
#undef kill

/** Keep no stable secret: init_main, whose set-up calls it, is not run here. */
int ip6secret_keep(const char *prog)
{
    (void)prog;
    return 0;
}

/** Count and print a failure when `ok` is false. */
static void check(int ok, const char *name)
{
    if (!ok) {
        fprintf(stderr, "initpolicy-hosttest: fail: %s\n", name);
        Failed++;
    }
}

/** Require init's policy parser to answer `want` for the `len` bytes of
 * `data` as /etc/rach2/sshd.conf, or for no file when `data` is NULL. */
static void policy_case(const char *data, size_t len, int want, const char *name)
{
    Policy = data;
    Policy_size = len;
    check(root_password_login() == want, name);
}

/**
 * Run `service_output` in a child, with `nullfd` as init's /dev/null and
 * `logfd` as its log, -1 for none, and the `fail`th dup2 failing, 0 for
 * none. The child must redirect all three descriptors and exit 0, or exit
 * 126 before it returns; `want` is the status it must exit with.
 */
static void redirect_case(int nullfd, int logfd, int fail, int want)
{
    pid_t pid;
    int status;

    service_null_fd = nullfd;
    service_log_fd = logfd;
    Dup_calls = 0;
    Dup_fail = fail;
    pid = fork();
    if (pid < 0) {
        exit(2);
    }
    if (pid == 0) {
        struct stat a, b;
        char c;
        int ok;

        service_output();
        ok = read(0, &c, 1) == 0 && fstat(1, &a) == 0 && fstat(2, &b) == 0 &&
             a.st_dev == b.st_dev && a.st_ino == b.st_ino;
        _exit(ok ? 0 : 3);
    }
    if (waitpid(pid, &status, 0) != pid) {
        exit(2);
    }
    check(WIFEXITED(status) && WEXITSTATUS(status) == want,
          "service cannot return after redirection failure");
}

/**
 * Run `start_network` with the descriptors and the failing dup2 as
 * `redirect_case` takes them: ifup runs, writing `want` bytes, 1 or 0, to the
 * pipe, and init's own descriptors 0 to 2 are unchanged on every path.
 */
static void network_case(int nullfd, int logfd, int fail, int want)
{
    int fds[2], n;
    struct stat before[3], after;
    char c;

    if (pipe(fds) < 0) {
        exit(2);
    }
    for (n = 0; n < 3; n++) {
        if (fstat(n, &before[n]) != 0) {
            exit(2);
        }
    }
    Notify_fd = fds[1];
    service_null_fd = nullfd;
    service_log_fd = logfd;
    Dup_calls = 0;
    Dup_fail = fail;
    start_network();
    close(fds[1]);
    check(read(fds[0], &c, 1) == want, "network setup requires redirected descriptors");
    close(fds[0]);
    Notify_fd = -1;
    for (n = 0; n < 3; n++) {
        check(fstat(n, &after) == 0 && after.st_dev == before[n].st_dev &&
                  after.st_ino == before[n].st_ino,
              "network keeps init console descriptors");
    }
}

/**
 * Run `start_network` with init's shutdown handlers installed and the host's
 * fork, masks and signal delivery: the signal `sig` arrives before the worker
 * returns from its fork when `early`, and from its ifup child otherwise. The
 * fork must block the shutdown signals, and the signal must end the worker.
 * With `fail` the fork fails. Either way init's mask and handlers must be as
 * they were.
 */
static void network_signal_case(int nullfd, int logfd, int sig, int early, int fail)
{
    static const int signals[] = {SIGUSR1, SIGUSR2, SIGTERM};
    struct sigaction action, saved[3], current;
    sigset_t mask, original, after;
    size_t i;

    if (sigprocmask(SIG_BLOCK, NULL, &original) != 0) {
        exit(2);
    }
    mask = original;
    sigaddset(&mask, SIGALRM);
    memset(&action, 0, sizeof(action));
    action.sa_handler = shutdown_handler;
    sigemptyset(&action.sa_mask);
    for (i = 0; i < 3; i++) {
        sigdelset(&mask, signals[i]);
        if (sigaction(signals[i], &action, &saved[i]) != 0) {
            exit(2);
        }
    }
    if (sigprocmask(SIG_SETMASK, &mask, NULL) != 0) {
        exit(2);
    }
    Network_signal = sig;
    Early_signal = early;
    Fork_fail = fail;
    Fork_blocked = 0;
    Network_status = -1;
    Network_pid = 0;
    service_null_fd = nullfd;
    service_log_fd = logfd;
    Dup_calls = Dup_fail = 0;
    start_network();
    check(Fork_blocked, "network fork blocks shutdown signals");
    if (!fail) {
        check(Network_status != -1 && WIFSIGNALED(Network_status) &&
                  WTERMSIG(Network_status) == sig,
              early ? "early network signal terminates worker" : "ifup signal terminates worker");
    }
    if (sigprocmask(SIG_BLOCK, NULL, &after) != 0) {
        exit(2);
    }
    for (i = 1; i < NSIG; i++) {
        check(sigismember(&mask, (int)i) == sigismember(&after, (int)i),
              "network restores parent signal mask");
    }
    for (i = 0; i < 3; i++) {
        check(sigaction(signals[i], NULL, &current) == 0 && current.sa_handler == shutdown_handler,
              "network preserves parent shutdown handlers");
        if (sigaction(signals[i], &saved[i], NULL) != 0) {
            exit(2);
        }
    }
    if (sigprocmask(SIG_SETMASK, &original, NULL) != 0) {
        exit(2);
    }
    Network_signal = Fork_fail = 0;
}

/**
 * The SSH service's child with init's shutdown handlers installed: a signal
 * it sends itself before its fork returns must end it by the signal's
 * default action once it has default dispositions, where init's handler
 * would call reboot, which exits 90 here. The fork must block the signals,
 * and init's mask and handlers must be as they were.
 */
static void sshd_signal_case(int nullfd, int logfd, int sig)
{
    static const int signals[] = {SIGUSR1, SIGUSR2, SIGTERM};
    struct sigaction action, saved[3], current;
    sigset_t original, after;
    pid_t pid;
    int status = 0;
    size_t i;

    if (sigprocmask(SIG_BLOCK, NULL, &original) != 0) {
        exit(2);
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = shutdown_handler;
    sigemptyset(&action.sa_mask);
    for (i = 0; i < 3; i++) {
        if (sigaction(signals[i], &action, &saved[i]) != 0) {
            exit(2);
        }
    }
    Network_signal = sig;
    Early_signal = 1;
    Fork_fail = Fork_blocked = 0;
    Network_pid = 0;
    service_null_fd = nullfd;
    service_log_fd = logfd;
    Dup_calls = Dup_fail = 0;
    Policy = NULL;
    pid = spawn_sshd();
    check(Fork_blocked, "the SSH service's fork blocks shutdown signals");
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) &&
              WTERMSIG(status) == sig,
          "a shutdown signal ends the SSH service's child, not init's handler");
    if (sigprocmask(SIG_BLOCK, NULL, &after) != 0) {
        exit(2);
    }
    for (i = 1; i < NSIG; i++) {
        check(sigismember(&original, (int)i) == sigismember(&after, (int)i),
              "the SSH service's fork restores init's signal mask");
    }
    for (i = 0; i < 3; i++) {
        check(sigaction(signals[i], NULL, &current) == 0 && current.sa_handler == shutdown_handler,
              "the SSH service's fork keeps init's shutdown handlers");
        if (sigaction(signals[i], &saved[i], NULL) != 0) {
            exit(2);
        }
    }
    Network_signal = Early_signal = 0;
}

/**
 * Require init to start the console's login with its prompt timeout off
 * when init's own environment has `inherited` as `LOGIN_TIMEOUT`, or no
 * `LOGIN_TIMEOUT` when it is null, and to set it in the console's child
 * only, leaving init's own environment, which its other children inherit,
 * as it was.
 */
static void login_case(const char *inherited)
{
    const char *kept;
    int status;
    pid_t pid;

    if (inherited ? setenv("LOGIN_TIMEOUT", inherited, 1) != 0 : unsetenv("LOGIN_TIMEOUT") != 0) {
        exit(2);
    }
    pid = spawn_shell();
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        exit(2);
    }
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "the console login waits without a timeout");
    kept = getenv("LOGIN_TIMEOUT");
    check(inherited ? kept && strcmp(kept, inherited) == 0 : kept == NULL,
          "init's own environment keeps its LOGIN_TIMEOUT");
}

/**
 * Require init's look at the disks, given `text` as /proc/diskstats and the
 * time `now`, to count `done` transfers, and to note `now` as the last time
 * one was done when `moved`, and as the last time one was under way when
 * `busy`, leaving either time alone otherwise.
 */
static void disk_case(const char *text, long long now, unsigned long done, int moved, int busy,
                      const char *name)
{
    long long was_moved = seen.moved, was_busy = seen.busy;
    FILE *f = tmpfile();

    if (!f || fputs(text, f) == EOF || fflush(f) != 0) {
        exit(2);
    }
    diskstats = fileno(f);
    disk_look(now);
    check(seen.done == done && seen.moved == (moved ? now : was_moved) &&
              seen.busy == (busy ? now : was_busy),
          name);
    diskstats = -1;
    disk_look(now + 1);
    check(seen.done == done && seen.moved == (moved ? now : was_moved), "no diskstats, no change");
    fclose(f);
}

/**
 * Require the SSH server's argument vector to be `want`, argument for
 * argument, with its NULL where `want` has it, and its program to be
 * `/usr/sbin/sshd` for OpenSSH and `/bin/dropbearmulti` for Dropbear:
 * OpenSSH's `sshd` started by its absolute path, in the foreground, with its
 * log on standard error and `PermitRootLogin` deciding root's password, and
 * Dropbear with `-g` unless the policy permits root's password.
 */
static void sshd_case(int openssh, int password_login, const char *const *want, const char *name)
{
    char *argv[8];
    const char *program = sshd_command(openssh, password_login, argv);
    int same = 1;
    int i;

    for (i = 0; same && want[i] != NULL; i++) {
        same = argv[i] != NULL && strcmp(argv[i], want[i]) == 0;
    }
    check(strcmp(program, openssh ? "/usr/sbin/sshd" : "/bin/dropbearmulti") == 0, name);
    check(same && argv[i] == NULL, name);
}

/** Add `path` to the row's image. */
static void stage(const char *path)
{
    if (Staged >= (int)(sizeof(Image) / sizeof(Image[0])) || strlen(path) >= sizeof(Image[0])) {
        fprintf(stderr, "initpolicy-hosttest: image too large at %s\n", path);
        exit(2);
    }
    snprintf(Image[Staged++], sizeof(Image[0]), "%s", path);
}

/** Add to the row's image the files and texts the manifest `manifest` stages,
 * as the image tools read its `file`, `optional-file` and `text` lines. */
static void stage_manifest(const char *manifest)
{
    char line[4096], kind[32], mode[32], path[128];
    FILE *f = fopen(manifest, "r");

    if (!f) {
        fprintf(stderr, "initpolicy-hosttest: cannot read %s\n", manifest);
        exit(2);
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%31s %31s %127s", kind, mode, path) == 3 &&
            (strcmp(kind, "file") == 0 || strcmp(kind, "optional-file") == 0 ||
             strcmp(kind, "text") == 0)) {
            stage(path);
        }
    }
    fclose(f);
}

/** Add to the row's image wpa_supplicant and wpa_cli where the GNU root's
 * port, `port`, installs them: the directory its `BINDIR=` names. */
static void stage_gnu_port(const char *port)
{
    char line[4096], dir[96], path[128];
    const char *at;
    FILE *f = fopen(port, "r");

    dir[0] = '\0';
    if (!f) {
        fprintf(stderr, "initpolicy-hosttest: cannot read %s\n", port);
        exit(2);
    }
    while (!dir[0] && fgets(line, sizeof(line), f)) {
        at = strstr(line, "BINDIR=");
        if (at) {
            snprintf(dir, sizeof(dir), "%.*s", (int)strcspn(at + 7, " \t\n\\"), at + 7);
        }
    }
    fclose(f);
    if (!dir[0]) {
        fprintf(stderr, "initpolicy-hosttest: no BINDIR in %s\n", port);
        exit(2);
    }
    snprintf(path, sizeof(path), "%s/wpa_supplicant", dir);
    stage(path);
    snprintf(path, sizeof(path), "%s/wpa_cli", dir);
    stage(path);
}

/** Check that init, given the image of `manifest`, and of the GNU port
 * `port` when it is not a null pointer, follows `wlan0` with the programs
 * the image stages. */
static void wifi_case(const char *manifest, const char *port, const char *name)
{
    Staged = 0;
    stage_manifest(manifest);
    if (port) {
        stage_gnu_port(port);
    }
    check(wifi_wanted(), name);
    Staged = -1;
}

/** Run the rows: the policy parser's boundaries, the SSH server's
 * arguments, every redirection failure, the signal rows, the login's
 * environment and the Wi-Fi programs of each image. 0 when every check
 * passed, 1 otherwise. */
/** Write the `n` bytes of `text` to the file `path`. */
static void put_file(const char *path, const char *text, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    check(fd >= 0 && write(fd, text, n) == (ssize_t)n, "kept: a file of the row written");
    if (fd >= 0) {
        close(fd);
    }
}

/**
 * Check the mixer's channel lines and its optional mute record. Both the
 * largest valid record and a record with too many digits are tried.
 */
static void mute_rows(void)
{
    char mute[MUTE_RECORD_MAX];
    int levels[MIXER_CHANNELS], has;

    check(parse_mixer("vol 5:6\npcm 100:0\nmute 40:41\n", levels, mute, &has) == 0 &&
              levels[0] == (5 | 6 << 8) && levels[4] == 100 && levels[1] == -1 && has &&
              strcmp(mute, "40:41\n") == 0,
          "kept: the mixer's levels and its record of a mute in one file");
    check(parse_mixer("vol 0:0\nmute none\n", levels, mute, &has) == 0 && has && mute[0] == '\0' &&
              levels[0] == 0,
          "kept: mute none is no record");
    check(parse_mixer("vol 1:1\n", levels, mute, &has) == 0 && !has && mute[0] == '\0',
          "kept: an older init's file has no mute line");
    check(parse_mixer("vol 1:1\nmute 40\n", levels, mute, &has) != 0 &&
              parse_mixer("vol 1:1\nmute 101:0\n", levels, mute, &has) != 0,
          "kept: a mute line cut short or out of range is malformed");
    check(parse_mixer("vol 0:0\nmute 100:100\n", levels, mute, &has) == 0 &&
              strcmp(mute, "100:100\n") == 0 &&
              parse_mixer("vol 0:0\nmute 0000000001:0\n", levels, mute, &has) != 0,
          "kept: a mute record must fit including its terminator");
    check(mute_record("40:41\n") && !mute_record("40:41") && !mute_record("101:0\n") &&
              !mute_record("4:4\nx"),
          "kept: a record of a mute is L:R and a newline alone");
}

/** Try each flush of a save with only a fallback on disk, then retry. */
static void kept_failures(int dir_fd, const char *kept, const char *fresh, const char *pending)
{
    char text[24];
    int from_fresh, rc, step;

    Settings_fresh = fresh;
    Settings_pending = pending;
    for (step = 1; step <= 3; step++) {
        Flush_calls = 0;
        Flush_fail = step;
        rc = replace_file(dir_fd, kept, fresh, pending, "42\n", 3);
        Flush_fail = 0;
        check(rc < 0 && Flush_calls == step, "kept: a failed flush fails the save");
        check(read_text(fresh, text, sizeof(text)) == 3 && strcmp(text, "37\n") == 0,
              "kept: a failed flush preserves the only durable copy");
    }
    check(replace_file(dir_fd, kept, fresh, pending, "42\n", 3) == 0 &&
              read_kept(kept, fresh, text, sizeof(text), &from_fresh) == 3 && !from_fresh &&
              strcmp(text, "42\n") == 0 && read_text(fresh, text, sizeof(text)) < 0 &&
              errno == ENOENT,
          "kept: a durable replacement gives up the fallback");
    Settings_fresh = Settings_pending = NULL;
}

/** Read the fallback a stopped KRFFS rename can leave, then try a save. */
static void kept_rows(void)
{
    const char *tmp = getenv("TMPDIR");
    char dir[PATH_MAX], kept[PATH_MAX + 8], fresh[PATH_MAX + 8], pending[PATH_MAX + 8], text[24];
    int from_fresh, dir_fd;

    snprintf(dir, sizeof(dir), "%s/initkept.XXXXXX", tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
    if (mkdtemp(dir) == NULL) {
        check(0, "kept: a directory for the row made");
        return;
    }
    snprintf(kept, sizeof(kept), "%s/b", dir);
    snprintf(fresh, sizeof(fresh), "%s/b.new", dir);
    snprintf(pending, sizeof(pending), "%s/b.tmp", dir);
    check(read_kept(kept, fresh, text, sizeof(text), &from_fresh) < 0,
          "kept: neither file is no level");
    put_file(fresh, "37\n", 3);
    check(read_kept(kept, fresh, text, sizeof(text), &from_fresh) == 3 && from_fresh &&
              strcmp(text, "37\n") == 0,
          "kept: the replacement read when the file is missing");
    put_file(fresh, "3", 1);
    check(read_kept(kept, fresh, text, sizeof(text), &from_fresh) < 0,
          "kept: a replacement cut short is not read");
    put_file(kept, "40\n", 3);
    check(read_kept(kept, fresh, text, sizeof(text), &from_fresh) == 3 && !from_fresh &&
              strcmp(text, "40\n") == 0,
          "kept: the file read while it is there, its replacement not");
    put_file(fresh, "37\n", 3);
    check(unlink(kept) == 0, "kept: leave only the fallback");
    dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        kept_failures(dir_fd, kept, fresh, pending);
        close(dir_fd);
    } else {
        check(0, "kept: the row's directory opened");
    }
    (void)unlink(kept);
    (void)unlink(fresh);
    (void)unlink(pending);
    check(rmdir(dir) == 0, "kept: the row's files removed");
}

/** Write `text` as the level of the save row's backlight, at `level`. */
static void set_level(const char *level, const char *text)
{
    put_file(level, text, strlen(text));
}

/** Whether the save row's kept file, under `var`, holds `want`. */
static int kept_holds(const char *var, const char *want)
{
    char path[PATH_MAX + 32], text[24];

    snprintf(path, sizeof(path), "%s/var/lib/backlight/b", var);
    return read_text(path, text, sizeof(text)) >= 0 && strcmp(text, want) == 0;
}

/**
 * Save a backlight's level under a scratch /var: a save whose final
 * directory flush fails, after its rename put the new level in the file,
 * leaves the level unsaved, so that a level set back to the one saved
 * before is written again, not skipped as unchanged.
 */
static void save_rows(void)
{
    const char *tmp = getenv("TMPDIR");
    char dir[PATH_MAX], var[PATH_MAX + 8], level[PATH_MAX + 16], path[PATH_MAX + 64];
    struct backlight *b = &backlights[0];
    int total;

    snprintf(dir, sizeof(dir), "%s/initsave.XXXXXX", tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
    if (mkdtemp(dir) == NULL) {
        check(0, "save: a directory for the row made");
        return;
    }
    snprintf(var, sizeof(var), "%s/var", dir);
    check(mkdir(var, 0755) == 0, "save: the scratch /var made");
    Row_root = dir;
    Settings_fresh = BACKLIGHT_KEPT "/b.new";
    Settings_pending = BACKLIGHT_KEPT "/b.tmp";
    /* init keeps the level's path in 128 bytes, fewer than a TMPDIR may
     * have, so init is given the path under /var that Row_root maps. */
    snprintf(level, sizeof(level), "%s/level", var);
    snprintf(b->level, sizeof(b->level), "/var/level");
    snprintf(b->kept, sizeof(b->kept), BACKLIGHT_KEPT "/b");
    snprintf(b->fresh, sizeof(b->fresh), "%s", Settings_fresh);
    snprintf(b->pending, sizeof(b->pending), "%s", Settings_pending);
    b->saved[0] = '\0';
    backlight_count = 1;
    set_level(level, "40\n");
    save_backlights(0);
    check(kept_holds(dir, "40\n") && strcmp(b->saved, "40\n") == 0, "save: a level saved");
    /* Count a whole save's flushes, to fail the last of the next one. */
    set_level(level, "42\n");
    Flush_fail = 1000;
    Flush_calls = 0;
    save_backlights(0);
    total = Flush_calls;
    check(kept_holds(dir, "42\n") && strcmp(b->saved, "42\n") == 0 && total > 0,
          "save: a level changed saved");
    set_level(level, "43\n");
    Flush_fail = total;
    Flush_calls = 0;
    save_backlights(0);
    Flush_fail = 0;
    check(Flush_calls == total && kept_holds(dir, "43\n") && b->saved[0] == '\0',
          "save: a failed final flush, after the rename, leaves the level unsaved");
    set_level(level, "42\n");
    save_backlights(0);
    check(kept_holds(dir, "42\n") && strcmp(b->saved, "42\n") == 0,
          "save: the level saved before is written again after the failed save");
    backlight_count = 0;
    Row_root = NULL;
    Settings_fresh = Settings_pending = NULL;
    snprintf(path, sizeof(path), "%s/var/lib/backlight/b", dir);
    (void)unlink(path);
    snprintf(path, sizeof(path), "%s/var/lib/backlight", dir);
    (void)rmdir(path);
    snprintf(path, sizeof(path), "%s/var/lib", dir);
    (void)rmdir(path);
    (void)unlink(level);
    (void)rmdir(var);
    check(rmdir(dir) == 0, "save: the row's files removed");
}

/**
 * init's answer to a stopped child: the console session is continued, and a
 * daemon init adopted, such as a DHCP client another process stopped, is
 * left stopped and signalled nothing.
 */
static void stopped_rows(void)
{
    Kill_calls = 0;
    stopped_child(41, 41);
    check(Kill_calls == 1 && Kill_pid == 41 && Kill_signal == SIGCONT,
          "stopped: the console session is continued");
    Kill_calls = 0;
    stopped_child(112, 41);
    check(Kill_calls == 0, "stopped: an adopted daemon stays stopped");
    stopped_child(112, -1);
    check(Kill_calls == 0, "stopped: a child stays stopped while no session runs");
}

/** Make the node `name` under `dir` a partition with the superblock of an ext4
 * volume whose journal waits for its replay and whose UUID is 16 bytes `id`. */
static void put_volume(const char *dir, const char *name, int id)
{
    char path[PATH_MAX + 32], volume[EXTSUPER_AT + EXTSUPER_BYTES];
    char *sb = volume + EXTSUPER_AT;

    memset(volume, 0, sizeof(volume));
    memcpy(sb + 56, "\x53\xef\x01", 3); /* s_magic, and s_state with the valid bit */
    sb[76] = 1;                         /* s_rev_level */
    sb[EXTSUPER_COMPAT] = EXTSUPER_HAS_JOURNAL;
    sb[EXTSUPER_INCOMPAT] = 0x40 | EXTSUPER_FILETYPE | EXTSUPER_NEEDS_RECOVERY; /* extents */
    memset(sb + 104, id, 16);                                                   /* s_uuid */
    snprintf(path, sizeof(path), "%s/dev/%s", dir, name);
    put_file(path, volume, sizeof(volume));
}

/**
 * The volumes init names to recovery's e2fsck, of three that are mounted
 * read-only with a journal to replay, by a /proc/mounts as the kernel writes
 * it: the root, which the kernel mounts with `noload` when its journal does
 * not replay, and a volume without the option, but not a volume that fstab
 * mounts with it.
 */
static void unclean_rows(void)
{
    static const char mounts[] = "/dev/disk0p3 / ext4 ro,relatime,norecovery 0 0\n"
                                 "/dev/disk0p5 /mnt/linux ext4 ro,relatime,norecovery 0 0\n"
                                 "/dev/disk0p6 /data ext4 ro,relatime 0 0\n";
    static const char *const files[] = {"dev/disk0p3", "dev/disk0p5", "dev/disk0p6",
                                        "proc/cmdline"};
    const char *tmp = getenv("TMPDIR");
    char dir[PATH_MAX], path[PATH_MAX + 32];
    unsigned i;

    snprintf(dir, sizeof(dir), "%s/initfsck.XXXXXX", tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
    if (mkdtemp(dir) == NULL) {
        check(0, "fsck: a directory for the row made");
        return;
    }
    snprintf(path, sizeof(path), "%s/dev", dir);
    check(mkdir(path, 0755) == 0, "fsck: the scratch /dev made");
    snprintf(path, sizeof(path), "%s/proc", dir);
    check(mkdir(path, 0755) == 0, "fsck: the scratch /proc made");
    put_volume(dir, "disk0p3", 0x33);
    put_volume(dir, "disk0p5", 0x55);
    put_volume(dir, "disk0p6", 0x66);
    snprintf(path, sizeof(path), "%s/proc/cmdline", dir);
    put_file(path, "rach2.slot=candidate\n", 21);
    Row_root = dir;
    Policy = mounts;
    Policy_size = sizeof(mounts) - 1;
    check_list[0] = '\0';
    check_unclean_volumes();
    check(strstr(check_list, "33333333-3333-3333-3333-333333333333") != NULL,
          "fsck: a root the kernel mounted with noload is checked");
    check(strstr(check_list, "55555555-5555-5555-5555-555555555555") == NULL,
          "fsck: a volume fstab mounts with noload is left alone");
    check(strstr(check_list, "66666666-6666-6666-6666-666666666666") != NULL,
          "fsck: a volume left read-only without noload is checked");
    check_list[0] = '\0';
    Policy = NULL;
    Row_root = NULL;
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        (void)unlink(path);
    }
    snprintf(path, sizeof(path), "%s/dev", dir);
    (void)rmdir(path);
    snprintf(path, sizeof(path), "%s/proc", dir);
    (void)rmdir(path);
    check(rmdir(dir) == 0, "fsck: the row's files removed");
}

int main(void)
{
    static const int signals[] = {SIGUSR1, SIGUSR2, SIGTERM};
    static const char *const openssh_barred[] = {
        "/usr/sbin/sshd", "-D", "-e", "-o", "PermitRootLogin=prohibit-password", NULL};
    static const char *const openssh_permitted[] = {"/usr/sbin/sshd",      "-D", "-e", "-o",
                                                    "PermitRootLogin=yes", NULL};
    static const char *const dropbear_barred[] = {
        "dropbearmulti", "dropbear", "-F", "-R", "-g", "-p", "22", NULL};
    static const char *const dropbear_permitted[] = {
        "dropbearmulti", "dropbear", "-F", "-R", "-p", "22", NULL};
    char longline[300];
    int nullfd, logfd, i;
    FILE *log;

    policy_case("root-password-login yes\n", 24, 1, "exact SSH policy accepted");
    policy_case("root-password-login yes", 23, 1, "SSH policy at EOF accepted");
    policy_case("root-password-login yes \t\r\v\f\n", 29, 1, "trailing whitespace accepted");
    policy_case("root-password-login yes anything\n", 32, 0, "SSH trailing text rejected");
    policy_case("root-password-login yesterday\n", 29, 0, "SSH prefix rejected");
    policy_case("root-password-login yes\0junk\n", 29, 0, "SSH NUL suffix rejected");
    policy_case(NULL, 0, 0, "missing SSH policy disabled");
    memset(longline, ' ', sizeof(longline));
    memcpy(longline, "root-password-login yes", 23);
    policy_case(longline, sizeof(longline), 1, "long trailing whitespace accepted");
    longline[299] = 'x';
    policy_case(longline, sizeof(longline), 0, "late SSH suffix rejected");
    memset(longline, '#', sizeof(longline));
    memcpy(longline + 127, "root-password-login yes\n", 24);
    policy_case(longline, sizeof(longline), 0, "SSH fragments cannot become lines");
    sshd_case(1, 0, openssh_barred, "OpenSSH bars root's password without the policy");
    sshd_case(1, 1, openssh_permitted, "OpenSSH permits root's password with the policy");
    sshd_case(0, 0, dropbear_barred, "Dropbear bars root's password without the policy");
    sshd_case(0, 1, dropbear_permitted, "Dropbear permits root's password with the policy");
    nullfd = open("/dev/null", O_RDWR);
    log = tmpfile();
    if (nullfd < 0 || !log) {
        exit(2);
    }
    logfd = fileno(log);
    redirect_case(nullfd, logfd, 0, 0);
    redirect_case(nullfd, -1, 0, 0);
    redirect_case(-1, logfd, 0, 126);
    redirect_case(-1, -1, 0, 126);
    for (i = 1; i <= 3; i++) {
        redirect_case(nullfd, logfd, i, 126);
    }
    network_case(nullfd, logfd, 0, 1);
    network_case(-1, logfd, 0, 0);
    for (i = 1; i <= 3; i++) {
        network_case(nullfd, logfd, i, 0);
    }
    for (i = 0; i < 3; i++) {
        network_signal_case(nullfd, logfd, signals[i], 0, 0);
        network_signal_case(nullfd, logfd, signals[i], 1, 0);
    }
    network_signal_case(nullfd, logfd, SIGTERM, 0, 1);
    for (i = 0; i < 3; i++) {
        sshd_signal_case(nullfd, logfd, signals[i]);
    }
    disk_case("   3       0 disk0 10 0 80 4 5 0 40 8 0 12 12\n"
              "   3       1 disk0p1 7 0 56 4 5 0 40 8 0 12 12\n",
              1000, 27, 1, 0, "the transfers done of every disk are counted");
    disk_case("   3       0 disk0 10 0 80 4 5 0 40 8 1 12 12\n"
              "   3       1 disk0p1 7 0 56 4 5 0 40 8 1 12 12\n",
              2000, 27, 0, 1, "a transfer under way is seen, and is none done");
    disk_case("   3       0 disk0 10 0 80 4 6 0 48 9 2 12 12\n"
              "   3       1 disk0p1 7 0 56 4 6 0 48 9 0 12 12\n",
              3000, 29, 1, 1, "a write done and one under way are both seen");
    login_case(NULL);
    login_case("60");
    wifi_case("krffs/manifests/rach2-metal-disk.manifest", NULL,
              "the installed musl system runs its wpa_supplicant");
    wifi_case("krffs/manifests/rach2-recovery.manifest", NULL,
              "the recovery system runs its wpa_supplicant");
    wifi_case("krffs/manifests/os-real-gnu.manifest", "vendor/gnu/ports/wpa_supplicant.sh",
              "the GNU root runs its wpa_supplicant");
    mute_rows();
    kept_rows();
    save_rows();
    stopped_rows();
    unclean_rows();
    fclose(log);
    close(nullfd);
    printf("initpolicy-hosttest: result: %s\n", Failed ? "fail" : "pass");
    return Failed ? 1 : 0;
}
