/*
 * holds.c: the holds of the big lock in the calls that install a filter, in
 * what a filter decides, in bpf(2)'s commands and its descriptors' closes, in
 * SO_ATTACH_BPF and in a clone into a group, counted for the calling thread by
 * debugfs's bkl/calls. The init of a guest of ../last-reads/guest.sh. Prints
 * `holds NAME calls holds` for each and powers off.
 */
#define main devbpf_main
#include "tests/cases/machine/devbpf_guest.c"
#undef main
#include "setup.h"
#include <signal.h>
#include <sys/prctl.h>
#include <time.h>

#define TIMES 8

static char text[65536];
static int control;

static void zero(void)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "thread %d", (int)gettid());

    check(write(control, line, (size_t)n) == n, "bkl/calls");
}

/* The holds of call `nr` since `zero`, and its calls in `*calls`. */
static long held(long nr, long *calls)
{
    int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), got = 0, n;
    char *line;

    *calls = 0;
    while ((n = (int)read(fd, text + got, sizeof(text) - 1 - (size_t)got)) > 0) {
        got += n;
    }
    close(fd);
    text[got] = 0;
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        long at, count, wall, holds, us;

        if (sscanf(line, "syscall %ld %ld %ld %ld %ld", &at, &count, &wall, &holds, &us) == 5 &&
            at == nr) {
            *calls = count;
            return holds;
        }
    }
    return 0;
}

static void row(const char *name, long nr)
{
    long calls, holds = held(nr, &calls);

    printf("holds %-28s %4ld calls %4ld holds\n", name, calls, holds);
    fflush(stdout);
}

struct classic {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};

/* Answer call `nr` with `action` from now on, by seccomp(2) or prctl(2). */
static long filter(long nr, uint32_t action, int by_prctl)
{
    struct classic f[] = {
        {0x20, 0, 0, 0}, {0x15, 0, 1, (uint32_t)nr}, {0x06, 0, 0, action}, {0x06, 0, 0, 0x7fff0000u}};
    struct {
        unsigned short len;
        struct classic *f;
    } prog = {4, f};

    return by_prctl ? prctl(PR_SET_SECCOMP, 2, &prog) : syscall(SYS_seccomp, 1, 0, &prog);
}

static void trapped(int sig) { (void)sig; }

static void filters(void)
{
    int i;

    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    zero();
    for (i = 0; i < TIMES; i++) {
        check(filter(SYS_getppid, 0x00050000u | 77, 0) == 0, "seccomp");
    }
    row("seccomp", SYS_seccomp);
    zero();
    for (i = 0; i < TIMES; i++) {
        check(filter(SYS_getppid, 0x00050000u | 77, 1) == 0, "PR_SET_SECCOMP");
    }
    row("prctl PR_SET_SECCOMP", SYS_prctl);
    zero();
    for (i = 0; i < TIMES; i++) {
        check(syscall(SYS_getppid) == -1 && errno == 77, "an errno");
    }
    row("a call a filter fails", SYS_getppid);
    signal(SIGSYS, trapped);
    check(filter(SYS_getpgid, 0x00030000u, 0) == 0, "a trap");
    zero();
    for (i = 0; i < TIMES; i++) {
        syscall(SYS_getpgid, 0);
    }
    row("a call a filter traps", SYS_getpgid);
    check(filter(SYS_getsid, 0x7ff00000u, 0) == 0, "a trace");
    zero();
    for (i = 0; i < TIMES; i++) {
        check(syscall(SYS_getsid, 0) == -1 && errno == ENOSYS, "a trace with no tracer");
    }
    row("a call a filter would trace", SYS_getsid);
}

static void programs(void)
{
    static const uint32_t key = 7;
    uint64_t v = 1;
    int i, map, prog[TIMES], group, sock = socket(AF_INET, SOCK_DGRAM, 0);
    uint32_t id;
    struct {
        uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid,
            set_tid_size, cgroup;
    } a;

    zero();
    for (i = 0; i < TIMES; i++) {
        prog[i] = load_deny();
        check(prog[i] >= 0, "load");
    }
    row("bpf PROG_LOAD", SYS_bpf);
    zero();
    map = map_make(MAP_HASH, 4, 4, 0);
    for (i = 0; i < TIMES; i++) {
        elem(BPF_MAP_UPDATE_ELEM, map, &key, &v, 0);
        elem(BPF_MAP_LOOKUP_ELEM, map, &key, &v, 0);
        elem(BPF_MAP_DELETE_ELEM, map, &key, NULL, 0);
    }
    row("bpf on a map", SYS_bpf);
    check(mkdir(CTR, 0755) == 0, "a group");
    group = group_fd(CTR);
    zero();
    for (i = 0; i < TIMES; i++) {
        check(attach(BPF_PROG_ATTACH, group, prog[0], F_ALLOW_MULTI, -1) == 0, "attach");
        query(group, 0, &id, NULL);
        check(attach(BPF_PROG_DETACH, group, prog[0], 0, -1) == 0, "detach");
    }
    row("bpf on a group", SYS_bpf);
    zero();
    for (i = 0; i < TIMES; i++) {
        close(prog[i]);
    }
    close(map);
    row("close of a program or map", SYS_close);
    map = map_make(MAP_HASH, 4, 4, 0);
    prog[0] = load_sock_filter(map);
    zero();
    for (i = 0; i < TIMES; i++) {
        check(attach_filter(sock, prog[0], sizeof(int)) == 0, "SO_ATTACH_BPF");
    }
    row("setsockopt SO_ATTACH_BPF", SYS_setsockopt);
    memset(&a, 0, sizeof(a));
    a.flags = 0x200000000ull; /* CLONE_INTO_CGROUP */
    a.exit_signal = SIGCHLD;
    a.cgroup = (uint64_t)group;
    zero();
    for (i = 0; i < TIMES; i++) {
        long pid = syscall(435, &a, sizeof(a));

        if (pid == 0) {
            _exit(0);
        }
        check(pid > 0 && waitpid((pid_t)pid, NULL, 0) == pid, "clone3");
    }
    row("clone3 CLONE_INTO_CGROUP", 435);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        return devbpf_main(argc, argv);
    }
    setup();
    mkdir("/sys/kernel/debug", 0755);
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    control = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    check(control >= 0, "debugfs");
    programs();
    filters();
    reboot(RB_POWER_OFF);
    return 0;
}
