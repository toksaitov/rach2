/* Exercise cgroup device programs in a disposable RAM boot and power off. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG  "/sys/fs/cgroup"
#define CTR CG "/ctr"
#define SUB CTR "/sub"

/* bpf(2)'s commands, types and flags, from <linux/bpf.h>. */
#define BPF_PROG_LOAD          5
#define BPF_PROG_ATTACH        8
#define BPF_PROG_DETACH        9
#define BPF_PROG_GET_NEXT_ID   11
#define BPF_PROG_GET_FD_BY_ID  13
#define BPF_OBJ_GET_INFO_BY_FD 15
#define BPF_PROG_QUERY         16
#define BPF_MAP_CREATE         0
#define TYPE_CGROUP_SKB        8
#define TYPE_CGROUP_DEVICE     15
#define BPF_CGROUP_DEVICE      6
#define F_ALLOW_OVERRIDE       1
#define F_ALLOW_MULTI          2
#define F_REPLACE              4
#define F_QUERY_EFFECTIVE      1

/* What a probe could open: bit 0 for /dev/null and bit 1 for /dev/zero. */
#define CAN_NULL 1
#define CAN_ZERO 2

struct insn {
    uint8_t code;
    uint8_t regs;
    int16_t off;
    int32_t imm;
};

#define I(code, dst, src, off, imm) {(code), (uint8_t)((dst) | (src) << 4), (off), (imm)}

/* The opcodes the programs use, as runc and systemd emit them. */
#define LDXW   0x61
#define AND32K 0x54
#define RSH32K 0x74
#define MOV32X 0xbc
#define MOV32K 0xb4
#define MOV64K 0xb7
#define MOV64X 0xbf
#define JNEK   0x55
#define JNEX   0x5d
#define JA     0x05
#define EXIT   0x95
#define STXW   0x63
#define CALL   0x85

struct load_attr {
    uint32_t type, cnt;
    uint64_t insns, license;
    uint32_t log_level, log_size;
    uint64_t log_buf;
    uint32_t kern_version, flags;
    char name[16];
};

struct attach_attr {
    uint32_t target, prog, type, flags, replace, relative;
    uint64_t revision;
};

struct query_attr {
    uint32_t target, type, qflags, aflags;
    uint64_t ids;
    uint32_t cnt, pad;
    uint64_t pflags, link_ids, link_flags, revision;
};

struct id_attr {
    uint32_t id, next, open_flags, token;
};

struct info_attr {
    uint32_t fd, len;
    uint64_t info;
};

/** Print the first error and stop the machine. */
static void fail(const char *what)
{
    int error = errno;

    dprintf(2, "DEVBPF FAIL: %s: %s\n", what, strerror(error));
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** End the check at its first unmet assertion. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fail(what);
    }
}

/** Call bpf(2). Return its result, or the negative errno. */
static long bpf(int cmd, void *attr, unsigned int size)
{
    long rc = syscall(SYS_bpf, cmd, attr, size);

    return rc < 0 ? -errno : rc;
}

/** Load a device program. Return its descriptor or the negative errno, with
 * the checker's message in log when given. */
static int load(const struct insn *insns, unsigned int n, char *log, unsigned int cap)
{
    struct load_attr a;

    memset(&a, 0, sizeof(a));
    a.type = TYPE_CGROUP_DEVICE;
    a.cnt = n;
    a.insns = (uintptr_t)insns;
    a.license = (uintptr_t)"MIT";
    if (log) {
        a.log_level = 1;
        a.log_size = cap;
        a.log_buf = (uintptr_t)log;
    }
    strcpy(a.name, "devcheck");
    return (int)bpf(BPF_PROG_LOAD, &a, sizeof(a));
}

/** Load the program runc makes for one rule, "c MAJOR:MINOR rw", with the
 * instructions runc's device filter emits. */
static int load_rule(int major, int minor)
{
    const struct insn p[] = {
        I(LDXW, 2, 1, 0, 0),    I(AND32K, 2, 0, 0, 0xffff), I(LDXW, 3, 1, 0, 0),
        I(RSH32K, 3, 0, 0, 16), I(LDXW, 4, 1, 4, 0),        I(LDXW, 5, 1, 8, 0),
        I(JNEK, 2, 0, 7, 2),    I(MOV32X, 1, 3, 0, 0),      I(AND32K, 1, 0, 0, 6),
        I(JNEX, 1, 3, 4, 0),    I(JNEK, 4, 0, 3, major),    I(JNEK, 5, 0, 2, minor),
        I(MOV32K, 0, 0, 0, 1),  I(EXIT, 0, 0, 0, 0),        I(MOV32K, 0, 0, 0, 0),
        I(EXIT, 0, 0, 0, 0),
    };

    return load(p, sizeof(p) / sizeof(p[0]), NULL, 0);
}

/** Load a program that refuses every device. */
static int load_deny(void)
{
    const struct insn p[] = {I(MOV64K, 0, 0, 0, 0), I(EXIT, 0, 0, 0, 0)};

    return load(p, 2, NULL, 0);
}

/** Open a directory of the cgroup tree. */
static int group_fd(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);

    check(fd >= 0, path);
    return fd;
}

/** Attach or detach a program. Return 0 or the negative errno. */
static long attach(int cmd, int group, int prog, unsigned int flags, int replace)
{
    struct attach_attr a;

    memset(&a, 0, sizeof(a));
    a.target = (uint32_t)group;
    a.prog = (uint32_t)prog;
    a.type = BPF_CGROUP_DEVICE;
    a.flags = flags;
    a.replace = (uint32_t)replace;
    return bpf(cmd, &a, sizeof(a));
}

/** Query a group's programs, as runc does, with room for 64 ids. Return the
 * count, the first id in *first and the attach flags in *flags. */
static int query(int group, unsigned int qflags, uint32_t *first, uint32_t *flags)
{
    struct query_attr a;
    uint32_t ids[64];

    memset(&a, 0, sizeof(a));
    memset(ids, 0, sizeof(ids));
    a.target = (uint32_t)group;
    a.type = BPF_CGROUP_DEVICE;
    a.qflags = qflags;
    a.ids = (uintptr_t)ids;
    a.cnt = 64;
    check(bpf(BPF_PROG_QUERY, &a, sizeof(a)) == 0, "query");
    if (first) {
        *first = ids[0];
    }
    if (flags) {
        *flags = a.aflags;
    }
    return (int)a.cnt;
}

/** What the caller can open now, CAN_ bits; exits 100 on an unexpected
 * error. */
static int can_open(void)
{
    int bits = 0, fd;

    fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        bits |= CAN_NULL;
        close(fd);
    } else if (errno != EPERM) {
        _exit(100);
    }
    fd = open("/dev/zero", O_RDONLY);
    if (fd >= 0) {
        bits |= CAN_ZERO;
        close(fd);
    } else if (errno != EPERM) {
        _exit(101);
    }
    return bits;
}

/**
 * Run a probe in group `path`: a child the parent moves there, which then
 * changes its user to `uid` when it is not 0, and execs this program to
 * probe when `do_exec` is set. Return what it could open.
 */
static int probe(const char *path, uid_t uid, int do_exec)
{
    char procs[128], pid[16];
    int go[2], status, fd;
    pid_t child;
    char c;

    check(pipe(go) == 0, "pipe");
    child = fork();
    check(child >= 0, "fork probe");
    if (child == 0) {
        close(go[1]);
        if (read(go[0], &c, 1) != 1) {
            _exit(102);
        }
        if (uid != 0 && setuid(uid) != 0) {
            _exit(103);
        }
        if (do_exec) {
            execl("/sbin/init", "init", "probe", (char *)NULL);
            _exit(104);
        }
        _exit(can_open());
    }
    close(go[0]);
    snprintf(procs, sizeof(procs), "%s/cgroup.procs", path);
    snprintf(pid, sizeof(pid), "%d\n", (int)child);
    fd = open(procs, O_WRONLY);
    check(fd >= 0 && write(fd, pid, strlen(pid)) == (ssize_t)strlen(pid), "move probe");
    close(fd);
    check(write(go[1], "g", 1) == 1, "start probe");
    close(go[1]);
    check(waitpid(child, &status, 0) == child && WIFEXITED(status), "reap probe");
    check(WEXITSTATUS(status) < 100, "probe error");
    return WEXITSTATUS(status);
}

/** The checker refuses programs it cannot prove safe. */
static void check_refusals(void)
{
    const struct insn back[] = {I(MOV64K, 0, 0, 0, 0), I(JA, 0, 0, -2, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn dead[] = {I(MOV64K, 0, 0, 0, 0), I(EXIT, 0, 0, 0, 0), I(MOV64K, 0, 0, 0, 1),
                                I(EXIT, 0, 0, 0, 0)};
    const struct insn unset[] = {I(EXIT, 0, 0, 0, 0)};
    const struct insn two[] = {I(MOV64K, 0, 0, 0, 2), I(EXIT, 0, 0, 0, 0)};
    const struct insn wild[] = {I(LDXW, 0, 2, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn past[] = {I(LDXW, 0, 1, 12, 0), I(AND32K, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn store[] = {I(MOV64K, 0, 0, 0, 0), I(STXW, 1, 0, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn call[] = {I(CALL, 0, 0, 0, 1), I(EXIT, 0, 0, 0, 0)};
    const struct insn leak[] = {I(MOV64X, 0, 1, 0, 0), I(EXIT, 0, 0, 0, 0)};
    const struct insn open_end[] = {I(MOV64K, 0, 0, 0, 0)};
    const struct insn sel[] = {I(LDXW, 2, 1, 0, 0), I(JNEK, 2, 0, 1, 0), I(MOV64K, 0, 0, 0, 2),
                               I(EXIT, 0, 0, 0, 0)};
    struct load_attr a;
    char log[128];

    check(load(back, 3, NULL, 0) == -EINVAL, "refuse a back jump");
    check(load(dead, 4, NULL, 0) == -EINVAL, "refuse an unreachable instruction");
    check(load(unset, 1, NULL, 0) == -EACCES, "refuse an unset R0");
    check(load(two, 2, NULL, 0) == -EINVAL, "refuse a return of 2");
    check(load(wild, 2, NULL, 0) == -EACCES, "refuse a load through an unset register");
    check(load(past, 3, NULL, 0) == -EACCES, "refuse a load past the context");
    check(load(store, 3, NULL, 0) == -EINVAL, "refuse a store");
    check(load(call, 2, NULL, 0) == -EINVAL, "refuse a helper call");
    check(load(leak, 2, NULL, 0) == -EACCES, "refuse a return of the context");
    check(load(open_end, 1, NULL, 0) == -EINVAL, "refuse a program without an exit");
    check(load(sel, 4, NULL, 0) == -EACCES, "refuse an unset R0 on one path");
    memset(log, 'x', sizeof(log));
    check(load(two, 2, log, sizeof(log)) == -EINVAL && strncmp(log, "insn 1: ", 8) == 0 &&
              memchr(log, 0, sizeof(log)) != NULL,
          "write the reason to the log");
    memset(&a, 0, sizeof(a));
    a.type = TYPE_CGROUP_SKB;
    a.cnt = 2;
    a.insns = (uintptr_t)two;
    a.license = (uintptr_t)"GPL";
    check(bpf(BPF_PROG_LOAD, &a, sizeof(a)) == -EINVAL, "refuse another program type");
    check(bpf(BPF_MAP_CREATE, &a, sizeof(a)) == -EINVAL, "refuse a map");
}

/** An unprivileged caller may not load, attach or query. */
static void check_unprivileged(int group)
{
    pid_t child = fork();
    int status;

    check(child >= 0, "fork unprivileged");
    if (child == 0) {
        struct query_attr q;

        if (setuid(1000) != 0) {
            _exit(1);
        }
        memset(&q, 0, sizeof(q));
        q.target = (uint32_t)group;
        q.type = BPF_CGROUP_DEVICE;
        _exit(load_deny() == -EPERM && bpf(BPF_PROG_QUERY, &q, sizeof(q)) == -EPERM ? 0 : 1);
    }
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "refuse an unprivileged caller");
}

/** The program a descriptor names is the one the id finds, and its
 * information is a device program's. */
static void check_ids(uint32_t id)
{
    uint64_t addr;
    struct id_attr ida;
    struct info_attr ia;
    uint8_t info[232];
    struct insn insns[16];
    uint32_t v;
    int fd;

    memset(&ida, 0, sizeof(ida));
    ida.id = id;
    fd = (int)bpf(BPF_PROG_GET_FD_BY_ID, &ida, sizeof(ida));
    check(fd >= 0, "open a program by its id");
    memset(info, 0, sizeof(info));
    v = sizeof(insns);
    memcpy(info + 20, &v, 4);
    addr = (uintptr_t)insns;
    memcpy(info + 32, &addr, sizeof(addr));
    memset(&ia, 0, sizeof(ia));
    ia.fd = (uint32_t)fd;
    ia.len = sizeof(info);
    ia.info = (uintptr_t)info;
    check(bpf(BPF_OBJ_GET_INFO_BY_FD, &ia, sizeof(ia)) == 0, "read a program's information");
    memcpy(&v, info, 4);
    check(v == TYPE_CGROUP_DEVICE, "information gives the type");
    memcpy(&v, info + 4, 4);
    check(v == id, "information gives the id");
    memcpy(&v, info + 20, 4);
    check(v == sizeof(insns) && insns[15].code == EXIT, "information gives the instructions");
    check(strcmp((char *)info + 64, "devcheck") == 0, "information gives the name");
    memset(&ida, 0, sizeof(ida));
    ida.id = id - 1;
    check(bpf(BPF_PROG_GET_NEXT_ID, &ida, sizeof(ida)) == 0 && ida.next == id, "find the next id");
    memset(&ia, 0, sizeof(ia));
    ia.fd = 0;
    ia.len = sizeof(info);
    ia.info = (uintptr_t)info;
    check(bpf(BPF_OBJ_GET_INFO_BY_FD, &ia, sizeof(ia)) == -EINVAL, "refuse information of a file");
    close(fd);
}

int main(int argc, char **argv)
{
    uint32_t id, id2, flags;
    int fd, ctr, sub, rule, zero, deny;

    if (argc > 1 && strcmp(argv[1], "probe") == 0) {
        return can_open();
    }
    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    check_refusals();
    dprintf(1, "devbpf: checker refusals passed\n");

    check(mkdir(CTR, 0755) == 0 && mkdir(SUB, 0755) == 0, "make groups");
    ctr = group_fd(CTR);
    sub = group_fd(SUB);
    check(query(ctr, 0, NULL, &flags) == 0 && flags == 0, "an empty group has no programs");
    check_unprivileged(ctr);

    /* runc's probe for replacement: a replace descriptor of -1 is EBADF. */
    deny = load_deny();
    check(deny >= 0, "load a program that refuses all");
    check(attach(BPF_PROG_ATTACH, -1, deny, F_ALLOW_MULTI | F_REPLACE, -1) == -EBADF,
          "probe replacement with no group");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_ALLOW_MULTI | F_REPLACE, -1) == -EBADF,
          "probe replacement with no old program");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_REPLACE, -1) == -EINVAL,
          "refuse replacement without multi");
    check(attach(BPF_PROG_ATTACH, ctr, deny, F_ALLOW_MULTI | F_ALLOW_OVERRIDE, -1) == -EINVAL,
          "refuse multi with override");
    check(attach(BPF_PROG_ATTACH, 0, deny, F_ALLOW_MULTI, -1) == -EBADF,
          "refuse a target that is no group");
    check(probe(CTR, 0, 0) == (CAN_NULL | CAN_ZERO), "open both without a program");

    rule = load_rule(1, 3);
    check(rule >= 0, "load runc's rule for /dev/null");
    check(attach(BPF_PROG_ATTACH, ctr, rule, F_ALLOW_MULTI, -1) == 0, "attach the rule");
    check(attach(BPF_PROG_ATTACH, ctr, rule, F_ALLOW_MULTI, -1) == -EINVAL,
          "refuse a second attachment of one program");
    check(attach(BPF_PROG_ATTACH, ctr, deny, 0, -1) == -EPERM, "refuse a change of flags");
    check(query(ctr, 0, &id, &flags) == 1 && flags == F_ALLOW_MULTI, "query the rule");
    check_ids(id);
    check(probe(CTR, 0, 0) == CAN_NULL, "refuse /dev/zero by the rule");
    check(probe(CTR, 1000, 1) == CAN_NULL, "refuse /dev/zero after exec and a change of user");
    check(probe(SUB, 0, 0) == CAN_NULL, "a child group inherits the rule");
    check(query(sub, F_QUERY_EFFECTIVE, &id2, NULL) == 1 && id2 == id,
          "the child group's effective program is the parent's");
    check(probe(CG, 0, 0) == (CAN_NULL | CAN_ZERO), "the root is not limited");
    dprintf(1, "devbpf: rule passed\n");

    /* Replace the rule, as runc does on an update, and drop the descriptors:
     * the attachment holds the program. */
    zero = load_rule(1, 5);
    check(zero >= 0, "load the rule for /dev/zero");
    check(attach(BPF_PROG_ATTACH, ctr, zero, F_ALLOW_MULTI | F_REPLACE, rule) == 0,
          "replace the rule");
    check(query(ctr, 0, &id2, NULL) == 1 && id2 != id, "the new rule replaced the old");
    close(rule);
    check(probe(CTR, 0, 0) == CAN_ZERO, "refuse /dev/null after the replacement");
    check(probe(CTR, 1000, 1) == CAN_ZERO, "the replacement holds after exec and a new user");
    dprintf(1, "devbpf: replacement passed\n");

    /* A child group's own program adds to the parent's. */
    check(attach(BPF_PROG_ATTACH, sub, deny, F_ALLOW_MULTI, -1) == 0, "attach to the child");
    check(query(sub, F_QUERY_EFFECTIVE, NULL, NULL) == 2, "two effective programs in the child");
    check(probe(SUB, 0, 0) == 0, "the child's program refuses all");
    check(probe(CTR, 0, 0) == CAN_ZERO, "the child's program leaves the parent alone");
    dprintf(1, "devbpf: child passed\n");

    /* Detach as systemd does. */
    check(attach(BPF_PROG_DETACH, ctr, zero, 0, -1) == 0, "detach the rule");
    check(attach(BPF_PROG_DETACH, ctr, zero, 0, -1) == -ENOENT, "a second detach finds none");
    check(query(ctr, 0, NULL, NULL) == 0, "the parent has no programs");
    check(probe(CTR, 0, 0) == (CAN_NULL | CAN_ZERO), "open both after the detach");
    check(probe(SUB, 0, 0) == 0, "the child still refuses all");
    check(attach(BPF_PROG_DETACH, sub, deny, 0, -1) == 0, "detach from the child");
    check(probe(SUB, 0, 0) == (CAN_NULL | CAN_ZERO), "open both in the emptied child");

    /* A group holding one program without override admits none below. */
    check(attach(BPF_PROG_ATTACH, ctr, deny, 0, -1) == 0, "attach without flags");
    check(attach(BPF_PROG_ATTACH, sub, zero, F_ALLOW_MULTI, -1) == -EPERM,
          "refuse an attachment below one without override");
    check(attach(BPF_PROG_DETACH, ctr, -1, 0, -1) == 0, "detach the lone program by no name");
    close(zero);
    close(deny);
    close(sub);
    close(ctr);
    check(rmdir(SUB) == 0 && rmdir(CTR) == 0, "remove the groups");
    dprintf(1, "DEVBPF OK\n");
    reboot(RB_POWER_OFF);
    fail("power off");
    return 1;
}
