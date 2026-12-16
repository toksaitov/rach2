/* The process a container of the runtime check runs: it judges, by mode,
 * what the container gives it and what it is refused, and exits with a code
 * that check.c expects, or 99 at the first unmet assertion. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/* The capabilities runc's default configuration keeps: CAP_KILL (5),
 * CAP_NET_BIND_SERVICE (10) and CAP_AUDIT_WRITE (29). */
#define DEFAULT_CAPS      "0000000020000420"
#define CAP_SYS_ADMIN_BIT 21
#define CAP_KILL_BIT      5
/* The errno check.c's seccomp policy gives mkdir and mkdirat. */
#define SECCOMP_ERRNO     42
#define FAILED            99

static const char *mode = "?";

/** Stop at an unmet assertion, naming it and the last errno. */
static void want(int ok, const char *what)
{
    if (!ok) {
        dprintf(2, "probe: %s: %s: %s\n", mode, what, strerror(errno));
        exit(FAILED);
    }
}

/** Want a call that returned rc to have failed with error. */
static void refused(long rc, int error, const char *what)
{
    if (rc != -1 || errno != error) {
        dprintf(2, "probe: %s: %s: returned %ld, %s, wanted %s\n", mode, what, rc,
                rc == -1 ? strerror(errno) : "no error", strerror(error));
        exit(FAILED);
    }
}

/** Want a privileged call to fail with EPERM, or with ENOSYS where the kernel
 * has no such call at all. */
static void denied(long rc, const char *what)
{
    if (rc == -1 && errno == ENOSYS) {
        dprintf(1, "probe: %s: %s: no such call\n", mode, what);
        return;
    }
    refused(rc, EPERM, what);
}

/** Copy the value of a line "key:\tvalue" of /proc/self/status into out. */
static void status_field(const char *key, char *out, size_t cap)
{
    char buf[4096], *line;
    size_t keylen = strlen(key);
    int fd = open("/proc/self/status", O_RDONLY);
    ssize_t n;

    want(fd >= 0, "open /proc/self/status");
    n = read(fd, buf, sizeof buf - 1);
    want(n > 0, "read /proc/self/status");
    buf[n] = 0;
    close(fd);
    for (line = buf; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (strncmp(line, key, keylen) == 0 && line[keylen] == ':') {
            const char *v = line + keylen + 1;
            size_t len;

            v += strspn(v, " \t");
            len = strcspn(v, "\n");
            want(len < cap, key);
            memcpy(out, v, len);
            out[len] = 0;
            return;
        }
    }
    errno = ENOENT;
    want(0, key);
}

/** Want the field key of /proc/self/status to read value. */
static void status_is(const char *key, const char *value)
{
    char got[128];

    status_field(key, got, sizeof got);
    if (strcmp(got, value) != 0) {
        dprintf(2, "probe: %s: %s is %s, wanted %s\n", mode, key, got, value);
        exit(FAILED);
    }
}

/** Read a small file whole into buf; return its length. */
static size_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    size_t got = 0;
    ssize_t n;

    want(fd >= 0, path);
    while (got < cap - 1 && (n = read(fd, buf + got, cap - 1 - got)) > 0) {
        got += (size_t)n;
    }
    want(n >= 0, path);
    buf[got] = 0;
    close(fd);
    return got;
}

/** The number of entries of /proc that are processes. */
static int processes(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int count = 0;

    want(d != NULL, "opendir /proc");
    while ((e = readdir(d)) != NULL) {
        count += e->d_name[0] >= '1' && e->d_name[0] <= '9';
    }
    closedir(d);
    return count;
}

/** The identity runc gave the process: uid, gid, groups and umask. */
static int probe_user(void)
{
    gid_t groups[8];
    int n = getgroups(8, groups);

    want(getuid() == 1000 && geteuid() == 1000, "uid 1000");
    want(getgid() == 1000 && getegid() == 1000, "gid 1000");
    want(n == 2 && groups[0] == 5 && groups[1] == 1234, "groups 5 and 1234");
    want(umask(0) == 027, "umask 027");
    /* An exec by a user other than root keeps no capability that is not
     * ambient, and runc's configuration gives none. */
    status_is("CapPrm", "0000000000000000");
    status_is("CapEff", "0000000000000000");
    status_is("CapBnd", DEFAULT_CAPS);
    return 0;
}

/** Raise a capability in the effective set by capset. */
static long raise_effective(int bit)
{
    /* Version 3's header, then two of effective, permitted, inheritable. */
    uint32_t head[2] = {0x20080522, 0};
    uint32_t data[6];

    want(syscall(SYS_capget, head, data) == 0, "capget");
    data[bit / 32 * 3] |= 1u << (bit % 32);
    return syscall(SYS_capset, head, data);
}

/** The capabilities of runc's default configuration, and calls they refuse. */
static int probe_caps(void)
{
    struct sockaddr_in sin;
    int fd;

    status_is("CapInh", "0000000000000000");
    status_is("CapPrm", DEFAULT_CAPS);
    status_is("CapEff", DEFAULT_CAPS);
    status_is("CapBnd", DEFAULT_CAPS);
    status_is("CapAmb", "0000000000000000");
    status_is("NoNewPrivs", "1");
    denied(sethostname("x", 1), "sethostname without CAP_SYS_ADMIN");
    denied(mknod("/dev/shm/node", S_IFCHR | 0600, makedev(1, 3)), "mknod without CAP_MKNOD");
    fd = open("/dev/shm/owned", O_CREAT | O_WRONLY, 0600);
    want(fd >= 0, "create /dev/shm/owned");
    denied(fchown(fd, 1000, 1000), "fchown without CAP_CHOWN");
    close(fd);
    denied(setuid(1000), "setuid without CAP_SETUID");
    denied(raise_effective(CAP_SYS_ADMIN_BIT), "capset raising CAP_SYS_ADMIN");
    denied(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_KILL_BIT, 0, 0),
           "raise CAP_KILL as ambient");
    denied(prctl(PR_CAPBSET_DROP, CAP_KILL_BIT, 0, 0, 0), "drop from the bounding set");
    fd = socket(AF_INET, SOCK_STREAM, 0);
    want(fd >= 0, "socket");
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(80);
    want(bind(fd, (struct sockaddr *)&sin, sizeof sin) == 0,
         "bind port 80 with CAP_NET_BIND_SERVICE");
    close(fd);
    return 0;
}

/** Process 1 of its own PID namespace, its own host name and cgroup root. */
static int probe_namespaces(void)
{
    char buf[256], name[64];
    pid_t child;
    int status;

    want(getpid() == 1, "process 1");
    want(getppid() == 0, "no parent");
    want(processes() == 1, "/proc lists the container's process alone");
    want(slurp("/proc/1/cmdline", buf, sizeof buf) == sizeof "/probe\0namespaces" &&
             memcmp(buf, "/probe\0namespaces", sizeof "/probe\0namespaces") == 0,
         "/proc/1/cmdline");
    want(gethostname(name, sizeof name) == 0 && strcmp(name, "ctr") == 0, "host name ctr");
    slurp("/proc/self/cgroup", buf, sizeof buf);
    want(strcmp(buf, "0::/\n") == 0, "cgroup namespace root");
    child = fork();
    want(child >= 0, "fork");
    if (child == 0) {
        /* Process 1 takes no signal it has no handler for from its own
         * namespace, SIGKILL included. */
        want(getppid() == 1, "child of process 1");
        want(kill(1, SIGTERM) == 0, "SIGTERM to process 1");
        want(kill(1, SIGKILL) == 0, "SIGKILL to process 1");
        _exit(0);
    }
    want(processes() >= 2, "/proc lists the child");
    want(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
         "child's exit");
    want(processes() == 1, "/proc after the child");
    return 0;
}

/** Whether a mount point of the container is one runc's configuration made. */
static int expected_mount(const char *point)
{
    static const char *const points[] = {
        "/",
        "/proc",
        "/dev",
        "/dev/pts",
        "/dev/shm",
        "/dev/mqueue",
        "/sys",
        "/sys/fs/cgroup",
        "/proc/acpi",
        "/proc/asound",
        "/proc/interrupts",
        "/proc/kcore",
        "/proc/keys",
        "/proc/latency_stats",
        "/proc/timer_list",
        "/proc/timer_stats",
        "/proc/sched_debug",
        "/sys/firmware",
        "/sys/devices/virtual/powercap",
        "/proc/scsi",
        "/proc/bus",
        "/proc/fs",
        "/proc/irq",
        "/proc/sys",
        "/proc/sysrq-trigger",
    };
    size_t i;

    for (i = 0; i < sizeof points / sizeof points[0]; i++) {
        if (strcmp(point, points[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/** Check every line of /proc/self/mountinfo; return whether "/" is
 * read-only. */
static int check_mountinfo(void)
{
    static char buf[16384];
    char *line, *next;
    int root_ro = -1;

    slurp("/proc/self/mountinfo", buf, sizeof buf);
    for (line = buf; *line; line = next) {
        char point[256], opts[256];

        next = strchr(line, '\n');
        want(next != NULL, "mountinfo line");
        *next++ = 0;
        want(sscanf(line, "%*s %*s %*s %*s %255s %255s", point, opts) == 2, "mountinfo fields");
        if (!expected_mount(point)) {
            dprintf(2, "probe: %s: a mount runc did not make: %s\n", mode, line);
            exit(FAILED);
        }
        if (strcmp(point, "/") == 0) {
            root_ro = strncmp(opts, "ro", 2) == 0 && (opts[2] == ',' || opts[2] == 0);
        }
    }
    want(root_ro >= 0, "a root mount");
    return root_ro;
}

/** Want a write of a file the configuration makes read-only refused, where
 * the kernel has the file. */
static void read_only(const char *path)
{
    if (access(path, F_OK) == 0) {
        refused(open(path, O_WRONLY), EROFS, path);
    }
}

/** Want the /proc/self/fd link of an O_PATH descriptor of `path` to name
 * `path`, from the container's root. */
static void path_link_is(const char *path)
{
    char link[32], got[256];
    ssize_t n;
    int fd = open(path, O_PATH | O_CLOEXEC);

    want(fd >= 0, path);
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    n = readlink(link, got, sizeof got - 1);
    want(n > 0, link);
    got[n] = 0;
    if (strcmp(got, path) != 0) {
        dprintf(2, "probe: %s: the link of %s names %s\n", mode, path, got);
        exit(FAILED);
    }
    close(fd);
}

/** Only the mounts the configuration names, read-only where it says so. */
static int probe_mounts(void)
{
    struct stat st;
    DIR *d;
    struct dirent *e;

    want(check_mountinfo() == 1, "root read-only");
    refused(mkdir("/made", 0755), EROFS, "mkdir on the read-only root");
    read_only("/proc/sys/kernel/hostname");
    read_only("/proc/sysrq-trigger");
    refused(mkdir("/sys/fs/cgroup/made", 0755), EROFS, "mkdir in the read-only cgroup tree");
    if (stat("/proc/kcore", &st) == 0) {
        want(S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3), "/proc/kcore masked by /dev/null");
    }
    want(stat("/proc/interrupts", &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3),
         "/proc/interrupts masked by /dev/null");
    path_link_is("/proc/uptime");
    d = opendir("/proc/acpi");
    if (d != NULL) {
        while ((e = readdir(d)) != NULL) {
            want(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0, "/proc/acpi empty");
        }
        closedir(d);
    }
    want(mkdir("/dev/shm/made", 0755) == 0, "mkdir in /dev/shm");
    denied(mount("tmpfs", "/dev/shm/made", "tmpfs", 0, NULL), "mount");
    denied(umount2("/proc/acpi", MNT_DETACH), "umount");
    return 0;
}

/** A network namespace of its own: lo and nothing else. */
static int probe_network(void)
{
    struct if_nameindex *names = if_nameindex(), *n;
    struct sockaddr_in sin;
    int fd, count = 0;

    want(names != NULL, "if_nameindex");
    for (n = names; n->if_index != 0; n++) {
        if (strcmp(n->if_name, "lo") != 0) {
            dprintf(2, "probe: %s: an interface of the host: %s\n", mode, n->if_name);
            exit(FAILED);
        }
        count++;
    }
    if_freenameindex(names);
    want(count == 1, "lo");
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    want(fd >= 0, "socket");
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(9);
    sin.sin_addr.s_addr = htonl(0xc0000201);
    refused(connect(fd, (struct sockaddr *)&sin, sizeof sin), ENETUNREACH, "a route out");
    close(fd);
    return 0;
}

/** A terminal of its own: /dev/pts/0 of a private devpts, controlling the
 * session; echo the line check.c types and exit 3. */
static int probe_tty(void)
{
    char *name = ttyname(0), line[64];
    DIR *d;
    struct dirent *e;
    ssize_t n;

    want(isatty(0) && isatty(1) && isatty(2), "a terminal on 0, 1 and 2");
    want(name != NULL && strcmp(name, "/dev/pts/0") == 0, "/dev/pts/0");
    want(tcgetsid(0) == getpid() && getsid(0) == getpid(), "the terminal controls the session");
    d = opendir("/dev/pts");
    want(d != NULL, "opendir /dev/pts");
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0 &&
            strcmp(e->d_name, "0") != 0 && strcmp(e->d_name, "ptmx") != 0) {
            dprintf(2, "probe: %s: a terminal not its own: /dev/pts/%s\n", mode, e->d_name);
            exit(FAILED);
        }
    }
    closedir(d);
    dprintf(1, "tty: ready\n");
    n = read(0, line, sizeof line - 1);
    want(n > 0, "read the terminal");
    line[n] = 0;
    line[strcspn(line, "\r\n")] = 0;
    dprintf(1, "tty: got %s\n", line);
    return 3;
}

/** Answer SIGUSR1 on standard output, for check.c to read. */
static void on_usr1(int signo)
{
    (void)signo;
    write(1, "usr1\n", 5);
}

/** End with status 43 on SIGTERM, which runc run passes on. */
static void on_term(int signo)
{
    (void)signo;
    _exit(43);
}

/** Take SIGUSR1 by its handler, and exit 43 on SIGTERM. */
static _Noreturn void probe_signals(void)
{
    signal(SIGUSR1, on_usr1);
    signal(SIGTERM, on_term);
    write(1, "ready\n", 6);
    for (;;) {
        pause();
    }
}

/** Wait for a signal that has no handler. */
static _Noreturn void probe_hang(void)
{
    write(1, "ready\n", 6);
    for (;;) {
        pause();
    }
}

/** The policy of check.c: mkdir fails with errno 42 and sync kills. */
static int probe_seccomp(void)
{
    pid_t child;
    int status, fd;

    status_is("Seccomp", "2");
    refused(mkdir("/dev/shm/made", 0755), SECCOMP_ERRNO, "mkdir under the policy");
    fd = open("/dev/shm/made", O_CREAT | O_WRONLY, 0600);
    want(fd >= 0, "create a file outside the policy");
    close(fd);
    child = fork();
    want(child >= 0, "fork");
    if (child == 0) {
        sync();
        _exit(0);
    }
    want(waitpid(child, &status, 0) == child, "waitpid");
    want(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS, "sync killed by SIGSYS");
    return 0;
}

/** Make device nodes with CAP_MKNOD; open only those the device program lets
 * through. */
static int probe_devices(void)
{
    int fd;

    want(mknod("/dev/xmem", S_IFCHR | 0600, makedev(1, 1)) == 0, "mknod /dev/xmem");
    refused(open("/dev/xmem", O_RDONLY), EPERM, "open /dev/mem's number");
    want(mknod("/dev/xsda", S_IFBLK | 0600, makedev(8, 0)) == 0, "mknod /dev/xsda");
    refused(open("/dev/xsda", O_RDONLY), EPERM, "open a disk's number");
    want(mknod("/dev/xnull", S_IFCHR | 0666, makedev(1, 3)) == 0, "mknod /dev/xnull");
    fd = open("/dev/xnull", O_RDWR);
    want(fd >= 0 && write(fd, "x", 1) == 1, "write /dev/null's number");
    close(fd);
    return 0;
}

/** What the container is refused of the host: its processes, files, mounts,
 * privileged calls and namespaces. */
static int probe_refuse(pid_t host)
{
    /* A struct file_handle of 8 bytes of type 1, FILEID_INO32_GEN. */
    unsigned int fh[4] = {8, 1, 0, 0};
    struct stat root, up;
    struct timeval tv;
    char path[32];
    int fd;

    refused(kill(host, 0), ESRCH, "signal a host process");
    refused(ptrace(PTRACE_ATTACH, host, 0, 0), ESRCH, "trace a host process");
    snprintf(path, sizeof path, "/proc/%d", (int)host);
    refused(open(path, O_RDONLY), ENOENT, "a host process in /proc");
    refused(open("/usr/bin/runc", O_RDONLY), ENOENT, "a host file");
    want(stat("/", &root) == 0 && stat("/..", &up) == 0, "stat / and /..");
    want(root.st_dev == up.st_dev && root.st_ino == up.st_ino, "/.. is /");
    want(chdir("/../../..") == 0, "chdir up");
    refused(open("usr/bin/runc", O_RDONLY), ENOENT, "a host file above the root");
    denied(syscall(SYS_open_by_handle_at, AT_FDCWD, fh, O_RDONLY), "open_by_handle_at");
    denied(chroot("/dev"), "chroot");
    denied(syscall(SYS_pivot_root, ".", "."), "pivot_root");
    denied(unshare(CLONE_NEWNS), "unshare a mount namespace");
    fd = open("/proc/1/ns/mnt", O_RDONLY);
    want(fd >= 0, "open its own mount namespace");
    denied(setns(fd, CLONE_NEWNS), "setns");
    close(fd);
    denied(reboot(RB_DISABLE_CAD), "reboot");
    want(gettimeofday(&tv, NULL) == 0, "gettimeofday");
    denied(settimeofday(&tv, NULL), "settimeofday");
    denied(syscall(SYS_init_module, NULL, 0UL, ""), "init_module");
    denied(syscall(SYS_delete_module, "x", 0), "delete_module");
    denied(syscall(SYS_kexec_load, 0UL, 0UL, NULL, 0UL), "kexec_load");
    denied(syscall(SYS_swapon, "/dev/null", 0), "swapon");
    denied(syscall(SYS_acct, NULL), "acct");
    denied(syscall(SYS_iopl, 3), "iopl");
    denied(syscall(SYS_ioperm, 0x80UL, 1UL, 1), "ioperm");
    denied(syscall(SYS_bpf, 5, NULL, 0), "bpf");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        return FAILED;
    }
    mode = argv[1];
    if (strcmp(mode, "user") == 0) {
        return probe_user();
    }
    if (strcmp(mode, "caps") == 0) {
        return probe_caps();
    }
    if (strcmp(mode, "namespaces") == 0) {
        return probe_namespaces();
    }
    if (strcmp(mode, "mounts") == 0) {
        return probe_mounts();
    }
    if (strcmp(mode, "network") == 0) {
        return probe_network();
    }
    if (strcmp(mode, "tty") == 0) {
        return probe_tty();
    }
    if (strcmp(mode, "signals") == 0) {
        probe_signals();
    }
    if (strcmp(mode, "hang") == 0) {
        probe_hang();
    }
    if (strcmp(mode, "exit") == 0 && argc == 3) {
        return atoi(argv[2]);
    }
    if (strcmp(mode, "seccomp") == 0) {
        return probe_seccomp();
    }
    if (strcmp(mode, "devices") == 0) {
        return probe_devices();
    }
    if (strcmp(mode, "refuse") == 0 && argc == 3) {
        return probe_refuse((pid_t)atoi(argv[2]));
    }
    dprintf(2, "probe: unknown mode %s\n", mode);
    return FAILED;
}
