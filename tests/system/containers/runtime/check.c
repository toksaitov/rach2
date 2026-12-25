/* Run OCI containers with runc in a disposable RAM boot, judge what each is
 * given and refused through probe.c, and power off. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define RUNC      "/usr/bin/runc"
#define STATE     "/run/runc"
#define BUNDLES   "/run/bundles"
#define CGROUP    "/sys/fs/cgroup/rach2-runtime"
#define CONSOLE   "/run/console.sock"
/* The TUN device the host holds, which no container may see. */
#define TUNSETIFF 0x400454caU
#define TUN_FLAGS 0x1001 /* IFF_TUN | IFF_NO_PI */

/* The capabilities of `runc spec`'s configuration. */
#define DEFAULT_CAPS "\"CAP_AUDIT_WRITE\", \"CAP_KILL\", \"CAP_NET_BIND_SERVICE\""

/* `runc spec`'s configuration with the root at /ctr, read-only, the host name
 * ctr and a cgroup of the container's name under rach2-runtime. Its fields,
 * in order: terminal, user, args, the capabilities three times, members
 * added to "linux" and the container's name. */
static const char config[] =
    "{\"ociVersion\": \"1.3.0\",\n"
    " \"process\": {\"terminal\": %s, \"user\": %s, \"args\": [%s],\n"
    "  \"env\": [\"PATH=/\"], \"cwd\": \"/\",\n"
    "  \"capabilities\": {\"bounding\": [%s], \"effective\": [%s], \"permitted\": [%s]},\n"
    "  \"rlimits\": [{\"type\": \"RLIMIT_NOFILE\", \"hard\": 1024, \"soft\": 1024}],\n"
    "  \"noNewPrivileges\": true},\n"
    " \"root\": {\"path\": \"/ctr\", \"readonly\": true},\n"
    " \"hostname\": \"ctr\",\n"
    " \"mounts\": [\n"
    "  {\"destination\": \"/proc\", \"type\": \"proc\", \"source\": \"proc\"},\n"
    "  {\"destination\": \"/dev\", \"type\": \"tmpfs\", \"source\": \"tmpfs\",\n"
    "   \"options\": [\"nosuid\", \"strictatime\", \"mode=755\", \"size=65536k\"]},\n"
    "  {\"destination\": \"/dev/pts\", \"type\": \"devpts\", \"source\": \"devpts\",\n"
    "   \"options\": [\"nosuid\", \"noexec\", \"newinstance\", \"ptmxmode=0666\", \"mode=0620\", "
    "\"gid=5\"]},\n"
    "  {\"destination\": \"/dev/shm\", \"type\": \"tmpfs\", \"source\": \"shm\",\n"
    "   \"options\": [\"nosuid\", \"noexec\", \"nodev\", \"mode=1777\", \"size=65536k\"]},\n"
    "  {\"destination\": \"/dev/mqueue\", \"type\": \"mqueue\", \"source\": \"mqueue\",\n"
    "   \"options\": [\"nosuid\", \"noexec\", \"nodev\"]},\n"
    "  {\"destination\": \"/sys\", \"type\": \"sysfs\", \"source\": \"sysfs\",\n"
    "   \"options\": [\"nosuid\", \"noexec\", \"nodev\", \"ro\"]},\n"
    "  {\"destination\": \"/sys/fs/cgroup\", \"type\": \"cgroup\", \"source\": \"cgroup\",\n"
    "   \"options\": [\"nosuid\", \"noexec\", \"nodev\", \"relatime\", \"ro\"]}],\n"
    " \"linux\": {%s\n"
    "  \"cgroupsPath\": \"/rach2-runtime/%s\",\n"
    "  \"resources\": {\"devices\": [{\"allow\": false, \"access\": \"rwm\"}]},\n"
    "  \"namespaces\": [{\"type\": \"pid\"}, {\"type\": \"network\"}, {\"type\": \"ipc\"},\n"
    "   {\"type\": \"uts\"}, {\"type\": \"mount\"}, {\"type\": \"cgroup\"}],\n"
    "  \"maskedPaths\": [\"/proc/asound\", \"/proc/acpi\", \"/proc/interrupts\", "
    "\"/proc/kcore\",\n"
    "   \"/proc/keys\", \"/proc/latency_stats\", \"/proc/timer_list\", "
    "\"/proc/timer_stats\",\n"
    "   \"/proc/sched_debug\", \"/proc/scsi\", \"/sys/firmware\", "
    "\"/sys/devices/virtual/powercap\"],\n"
    "  \"readonlyPaths\": [\"/proc/bus\", \"/proc/fs\", \"/proc/irq\", \"/proc/sys\",\n"
    "   \"/proc/sysrq-trigger\"]}}\n";

/* The seccomp policy of the seccomp part: mkdir fails with errno 42 and sync
 * kills the process. */
static const char seccomp[] =
    "\n  \"seccomp\": {\"defaultAction\": \"SCMP_ACT_ALLOW\",\n"
    "   \"architectures\": [\"SCMP_ARCH_X86_64\", \"SCMP_ARCH_X86\"],\n"
    "   \"syscalls\": [{\"names\": [\"mkdir\", \"mkdirat\"], \"action\": \"SCMP_ACT_ERRNO\", "
    "\"errnoRet\": 42},\n"
    "    {\"names\": [\"sync\"], \"action\": \"SCMP_ACT_KILL_PROCESS\"}]},";

/* What a part changes of the configuration. */
struct shape {
    const char *args;  /* the process's arguments, inside a JSON list */
    const char *user;  /* the process's "user" object; root when NULL */
    const char *caps;  /* its capabilities, inside a JSON list; DEFAULT_CAPS when NULL */
    const char *extra; /* members added to "linux", each with a comma after it */
    int terminal;      /* 1 for a terminal sent to CONSOLE */
};

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "RUNTIME FAIL: %s: %s\n", what, strerror(error));
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Write the configuration of the container name into its bundle. */
static void configure(const char *name, const struct shape *s)
{
    const char *caps = s->caps ? s->caps : DEFAULT_CAPS;
    char path[128];
    int fd;

    snprintf(path, sizeof path, BUNDLES "/%s", name);
    check(mkdir(path, 0700) == 0, path);
    snprintf(path, sizeof path, BUNDLES "/%s/config.json", name);
    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    check(fd >= 0, path);
    dprintf(fd, config, s->terminal ? "true" : "false",
            s->user ? s->user : "{\"uid\": 0, \"gid\": 0}", s->args, caps, caps, caps,
            s->extra ? s->extra : "", name);
    close(fd);
}

/** Start `runc --root STATE` with the arguments up to a NULL, its standard
 * output on out when out is not -1. */
static pid_t runc(int out, const char *first, ...)
{
    const char *argv[16];
    const char *arg;
    va_list ap;
    pid_t pid;
    int n = 0;

    argv[n++] = RUNC;
    argv[n++] = "--root";
    argv[n++] = STATE;
    va_start(ap, first);
    for (arg = first; arg != NULL && n < 15; arg = va_arg(ap, const char *)) {
        argv[n++] = arg;
    }
    va_end(ap);
    argv[n] = NULL;
    pid = fork();
    check(pid >= 0, "fork");
    if (pid == 0) {
        if (out >= 0) {
            dup2(out, 1);
        }
        execv(RUNC, (char *const *)argv);
        _exit(127);
    }
    return pid;
}

/** Wait for a child; its exit status, or 128 and the signal that ended it. */
static int finish(pid_t pid)
{
    int status;

    check(waitpid(pid, &status, 0) == pid, "waitpid");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/** Want a status, naming the part when it differs. */
static void status_is(const char *part, int got, int wanted)
{
    if (got != wanted) {
        dprintf(2, "RUNTIME FAIL: %s: exit status %d, wanted %d\n", part, got, wanted);
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** Want the container name's state and cgroup removed. */
static void gone(const char *name)
{
    char path[128];

    snprintf(path, sizeof path, STATE "/%s", name);
    check(access(path, F_OK) == -1 && errno == ENOENT, "the container's state removed");
    snprintf(path, sizeof path, CGROUP "/%s", name);
    check(access(path, F_OK) == -1 && errno == ENOENT, "the container's cgroup removed");
}

/** Run the container name in the foreground to its end; want its status and
 * everything of it removed. */
static void run(const char *name, const struct shape *s, int code)
{
    char bundle[128];

    configure(name, s);
    snprintf(bundle, sizeof bundle, BUNDLES "/%s", name);
    status_is(name, finish(runc(-1, "run", "-b", bundle, name, (char *)NULL)), code);
    gone(name);
}

/** Read from fd until what has been read holds text. */
static void expect(int fd, const char *text)
{
    static char buf[8192];
    size_t got = 0;
    ssize_t n;

    for (;;) {
        n = read(fd, buf + got, sizeof buf - 1 - got);
        if (n <= 0) {
            buf[got] = 0;
            dprintf(2, "RUNTIME FAIL: no \"%s\" in \"%s\"\n", text, buf);
            reboot(RB_POWER_OFF);
            _exit(1);
        }
        got += (size_t)n;
        buf[got] = 0;
        if (strstr(buf, text) != NULL) {
            return;
        }
        if (got == sizeof buf - 1) {
            got = 0;
        }
    }
}

/** The number in a small file, as a PID file holds it. */
static long number(const char *path)
{
    char buf[32];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    check(fd >= 0, path);
    n = read(fd, buf, sizeof buf - 1);
    check(n > 0, path);
    buf[n] = 0;
    close(fd);
    return strtol(buf, NULL, 10);
}

/** Whether a cgroup's cgroup.procs lists pid. */
static int member(const char *group, long pid)
{
    char path[128], buf[512], *line;
    int fd;
    ssize_t n;

    snprintf(path, sizeof path, CGROUP "/%s/cgroup.procs", group);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    check(fd >= 0, path);
    n = read(fd, buf, sizeof buf - 1);
    check(n >= 0, path);
    buf[n] = 0;
    close(fd);
    for (line = buf; *line; line += strcspn(line, "\n") + (line[strcspn(line, "\n")] != 0)) {
        if (strtol(line, NULL, 10) == pid) {
            return 1;
        }
    }
    return 0;
}

/** The number of lines of the host's mount table. */
static int host_mounts(void)
{
    char buf[4096];
    int fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC), count = 0;
    ssize_t n, i;

    check(fd >= 0, "/proc/self/mountinfo");
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        for (i = 0; i < n; i++) {
            count += buf[i] == '\n';
        }
    }
    close(fd);
    return count;
}

/** Whether `pid`, a name in /proc, is a kernel thread, by the flag
 * PF_KTHREAD of its stat file; 0 for a process that has gone. */
static int kernel_thread(const char *pid)
{
    char path[300], stat[512], *end;
    unsigned int flags = 0;
    ssize_t n;
    int fd;

    snprintf(path, sizeof path, "/proc/%s/stat", pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    n = fd < 0 ? -1 : read(fd, stat, sizeof stat - 1);
    if (fd >= 0) {
        close(fd);
    }
    stat[n > 0 ? n : 0] = 0;
    end = strrchr(stat, ')');
    return end && sscanf(end, ") %*c %*d %*d %*d %*d %*d %u", &flags) == 1 &&
           (flags & 0x00200000u) != 0;
}

/** The number of processes /proc lists, once every exited child is reaped,
 * less the kernel's threads: a work queue makes one more for a work that
 * frees a container's program or mount, and keeps it, as Linux's do. */
static int host_processes(void)
{
    DIR *d;
    struct dirent *e;
    int count = 0;

    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
    d = opendir("/proc");
    check(d != NULL, "opendir /proc");
    while ((e = readdir(d)) != NULL) {
        count += e->d_name[0] >= '1' && e->d_name[0] <= '9' && !kernel_thread(e->d_name);
    }
    closedir(d);
    return count;
}

/** The pseudo-terminal's master runc sends to CONSOLE, or -1 when runc ends
 * the connection without one. */
static int console_master(int listener)
{
    char name[256];
    union {
        struct cmsghdr align;
        char space[CMSG_SPACE(sizeof(int))];
    } control;
    struct iovec iov = {name, sizeof name};
    struct msghdr msg;
    struct cmsghdr *c;
    int conn = accept4(listener, NULL, NULL, SOCK_CLOEXEC), fd;

    check(conn >= 0, "accept the console");
    memset(&msg, 0, sizeof msg);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.space;
    msg.msg_controllen = sizeof control.space;
    if (recvmsg(conn, &msg, MSG_CMSG_CLOEXEC) <= 0) {
        close(conn);
        return -1;
    }
    c = CMSG_FIRSTHDR(&msg);
    check(c != NULL && c->cmsg_type == SCM_RIGHTS, "a descriptor with the console");
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    close(conn);
    return fd;
}

/** A container on a terminal of its own, made by `runc create` and started
 * by `runc start`: type a line at it and want its answer and status. */
static void part_terminal(void)
{
    static const struct shape shape = {"\"/probe\", \"tty\"", NULL, NULL, NULL, 1};
    struct sockaddr_un sun = {AF_UNIX, CONSOLE};
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), master;
    pid_t create;
    long inner;

    check(listener >= 0, "socket");
    check(bind(listener, (struct sockaddr *)&sun, sizeof sun) == 0, "bind " CONSOLE);
    check(listen(listener, 1) == 0, "listen");
    configure("tty", &shape);
    create = runc(-1, "create", "--console-socket", CONSOLE, "--pid-file", "/run/tty.pid", "-b",
                  BUNDLES "/tty", "tty", (char *)NULL);
    master = console_master(listener);
    /* runc's error, when it sent none, is on the console once it ends. */
    status_is("runc create", finish(create), 0);
    check(master >= 0, "receive the console");
    close(listener);
    inner = number("/run/tty.pid");
    status_is("runc start", finish(runc(-1, "start", "tty", (char *)NULL)), 0);
    expect(master, "tty: ready");
    check(write(master, "hello\n", 6) == 6, "type at the terminal");
    expect(master, "tty: got hello");
    /* The container's process outlived runc create, so it is process 1's. */
    status_is("tty", finish((pid_t)inner), 3);
    close(master);
    status_is("runc delete", finish(runc(-1, "delete", "tty", (char *)NULL)), 0);
    gone("tty");
}

/** Signals: one runc kill sends, which the process's handler takes, and one
 * runc run passes on, which ends it. */
static void part_signals(void)
{
    static const struct shape shape = {"\"/probe\", \"signals\"", NULL, NULL, NULL, 0};
    int out[2];
    pid_t pid;

    configure("signals", &shape);
    check(pipe2(out, O_CLOEXEC) == 0, "pipe");
    pid = runc(out[1], "run", "--pid-file", "/run/signals.pid", "-b", BUNDLES "/signals", "signals",
               (char *)NULL);
    close(out[1]);
    expect(out[0], "ready\n");
    check(member("signals", number("/run/signals.pid")), "the container's process in its cgroup");
    status_is("runc kill USR1", finish(runc(-1, "kill", "signals", "USR1", (char *)NULL)), 0);
    expect(out[0], "usr1\n");
    check(kill(pid, SIGTERM) == 0, "SIGTERM to runc run");
    status_is("signals", finish(pid), 43);
    close(out[0]);
    gone("signals");
}

/** Exit statuses: the process's own, and 128 and the signal that killed it. */
static void part_exit(void)
{
    static const struct shape seven = {"\"/probe\", \"exit\", \"7\"", NULL, NULL, NULL, 0};
    static const struct shape hang = {"\"/probe\", \"hang\"", NULL, NULL, NULL, 0};
    int out[2];
    pid_t pid;

    run("exit", &seven, 7);
    configure("hang", &hang);
    check(pipe2(out, O_CLOEXEC) == 0, "pipe");
    pid = runc(out[1], "run", "-b", BUNDLES "/hang", "hang", (char *)NULL);
    close(out[1]);
    expect(out[0], "ready\n");
    status_is("runc kill KILL", finish(runc(-1, "kill", "hang", "KILL", (char *)NULL)), 0);
    status_is("hang", finish(pid), 128 + SIGKILL);
    close(out[0]);
    gone("hang");
}

/** A TUN device of the host's, which no container's interfaces may show. */
static int host_interface(void)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);

    check(fd >= 0, "/dev/net/tun");
    memset(&ifr, 0, sizeof ifr);
    strcpy(ifr.ifr_name, "rt0");
    ifr.ifr_flags = TUN_FLAGS;
    check(ioctl(fd, TUNSETIFF, &ifr) == 0, "TUNSETIFF rt0");
    check(if_nametoindex("rt0") > 0, "rt0 in the host");
    return fd;
}

/** Processes, files, mounts, capabilities and calls of the host that a
 * container is refused, with a host process for it to look for. */
static void part_refuse(void)
{
    struct shape shape = {NULL, NULL, NULL, NULL, 0};
    char args[64];
    pid_t host = fork();

    check(host >= 0, "fork");
    if (host == 0) {
        for (;;) {
            pause();
        }
    }
    snprintf(args, sizeof args, "\"/probe\", \"refuse\", \"%d\"", (int)host);
    shape.args = args;
    run("refuse", &shape, 0);
    check(kill(host, SIGKILL) == 0, "end the host process");
    status_is("host process", finish(host), 128 + SIGKILL);
}

/** Want nothing left of any container: no state, no cgroup, no process and
 * no mount of the host's. */
static void part_cleanup(int processes, int mounts)
{
    char listed[256];
    int out[2];
    pid_t pid;
    ssize_t n;
    DIR *d;
    struct dirent *e;

    check(pipe2(out, O_CLOEXEC) == 0, "pipe");
    pid = runc(out[1], "list", "-q", (char *)NULL);
    close(out[1]);
    n = read(out[0], listed, sizeof listed);
    close(out[0]);
    status_is("runc list", finish(pid), 0);
    check(n == 0, "runc list shows no container");
    d = opendir(STATE);
    check(d != NULL, "opendir " STATE);
    while ((e = readdir(d)) != NULL) {
        check(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0, "an empty " STATE);
    }
    closedir(d);
    check(rmdir(CGROUP) == 0, "remove the emptied rach2-runtime cgroup");
    check(host_processes() == processes, "the processes of the start alone");
    check(host_mounts() == mounts, "the mounts of the start alone");
}

int main(void)
{
    static const struct shape user = {
        "\"/probe\", \"user\"",
        "{\"uid\": 1000, \"gid\": 1000, \"umask\": 23, \"additionalGids\": [5, 1234]}", NULL, NULL,
        0};
    static const struct shape caps = {"\"/probe\", \"caps\"", NULL, NULL, NULL, 0};
    static const struct shape namespaces = {"\"/probe\", \"namespaces\"", NULL, NULL, NULL, 0};
    static const struct shape mounts = {"\"/probe\", \"mounts\"", NULL, NULL, NULL, 0};
    static const struct shape network = {"\"/probe\", \"network\"", NULL, NULL, NULL, 0};
    static const struct shape filtered = {"\"/probe\", \"seccomp\"", NULL, NULL, seccomp, 0};
    static const struct shape devices = {"\"/probe\", \"devices\"", NULL,
                                         DEFAULT_CAPS ", \"CAP_MKNOD\"", NULL, 0};
    char name[64], after[64];
    int processes, host_mount_count, tun;

    check(mount("tmpfs", "/run", "tmpfs", 0, "mode=0755") == 0, "mount /run");
    check(mkdir(BUNDLES, 0700) == 0, BUNDLES);
    tun = host_interface();
    check(gethostname(name, sizeof name) == 0, "gethostname");
    processes = host_processes();
    host_mount_count = host_mounts();

    run("user", &user, 0);
    dprintf(1, "RUNTIME user: ok\n");
    run("caps", &caps, 0);
    dprintf(1, "RUNTIME capabilities: ok\n");
    run("namespaces", &namespaces, 0);
    check(gethostname(after, sizeof after) == 0 && strcmp(name, after) == 0,
          "the host's name kept");
    dprintf(1, "RUNTIME namespaces: ok\n");
    run("mounts", &mounts, 0);
    check(host_mounts() == host_mount_count, "the host's mounts kept");
    dprintf(1, "RUNTIME mounts: ok\n");
    run("network", &network, 0);
    dprintf(1, "RUNTIME network: ok\n");
    part_terminal();
    dprintf(1, "RUNTIME terminal: ok\n");
    part_signals();
    dprintf(1, "RUNTIME signals: ok\n");
    part_exit();
    dprintf(1, "RUNTIME exit: ok\n");
    run("seccomp", &filtered, 0);
    dprintf(1, "RUNTIME seccomp: ok\n");
    run("devices", &devices, 0);
    dprintf(1, "RUNTIME devices: ok\n");
    part_refuse();
    dprintf(1, "RUNTIME refused: ok\n");
    part_cleanup(processes, host_mount_count);
    dprintf(1, "RUNTIME cleanup: ok\n");
    close(tun);
    dprintf(1, "RUNTIME OK\n");
    reboot(RB_POWER_OFF);
    return 0;
}
