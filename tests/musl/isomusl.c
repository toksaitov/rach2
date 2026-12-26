/**
 * isomusl: check that capabilities, groups, namespaces and the rest of a
 * process's credentials stay apart across fork, setuid and exec, as Linux
 * keeps them.
 *
 * Capabilities: setuid from root to user 1000 under PR_SET_KEEPCAPS keeps
 * the permitted set and empties the effective one, without it empties both,
 * and an exec clears the flag and gives user 1000 nothing. SECBIT_NOROOT,
 * set and locked, holds against a change, is refused to a thread without
 * CAP_SETPCAP, and makes an exec of uid 0 give no capability; under
 * SECBIT_NO_SETUID_FIXUP setuid keeps every capability. A capability taken
 * out of the bounding set is left out of an exec of root, which may then
 * open no raw socket. Each operation asks for its own capability: a thread
 * of uid 0 holding CAP_SYS_TIME alone sets the clock and may neither bind
 * port 81 nor set the host name, and holding CAP_NET_BIND_SERVICE alone it
 * binds the port and may not set the clock; user 1000 that keeps
 * CAP_NET_BIND_SERVICE ambient, as a service manager starts a server,
 * execs an image that binds port 81; and uid 0 without capabilities may
 * not make a device node, set the host name or set the clock.
 *
 * Groups and scripts: setgroups takes 100 groups out of order, which
 * getgroups gives back in order, and 65536, refusing 65537; user 1000 reads
 * a file of mode 0040 by the 100th of its groups and not without it; a
 * child's list is its own; user 1000 may not set it. A #! line of 200 bytes
 * runs, its argument's inner blanks kept; one whose interpreter's name runs
 * past 256 bytes is ENOEXEC; one that names its interpreter by a relative path
 * runs it from the working directory, and is ENOENT in a directory where that
 * path leads nowhere. The interpreter is given the script's path as the exec
 * passed it, or /dev/fd/N and what follows for a descriptor of execveat's,
 * which is ENOENT when the exec closes it. A set-user-ID root interpreter
 * runs with effective uid 0 and AT_SECURE, but under no_new_privs, and a
 * script's own bits give nothing. Five scripts, each the interpreter of the
 * one before, run the program with every path in order, named by the first
 * script; six, or a script that names itself, are ELOOP. An ELF program whose
 * PT_INTERP is a relative path has it from the working directory too, and one
 * whose interpreter is shorter than an ELF header is EIO.
 *
 * Namespaces and isolation: unshare(CLONE_NEWCGROUP) gives a new
 * /proc/self/ns/cgroup and setns returns to the first; a clone with the flag
 * gives the child one of its own; user 1000 needs CLONE_NEWUSER with it. A
 * child's setuid leaves its parent root, and the child may not signal it,
 * read its descriptors in /proc or take one with pidfd_getfd, nor open the
 * pseudoterminal it holds. An exec closes a close-on-exec descriptor only.
 * A seccomp filter holds across setuid, a fork and an exec, and
 * ADDR_NO_RANDOMIZE across an exec of the program, not of its set-user-ID
 * root copy, /musl/isomusl.suid, which the test image stages.
 *
 * Run with a positional argument, the program is the image an exec row
 * runs, and judges itself by the role that argument names, exiting 0 when
 * it holds. With none it runs the rows, prints "ISOMUSL OK" and exits 0, or
 * prints "ISOMUSL FAIL (detail)" and exits 1 at the first failure. User
 * 1000 is the NEW of 1000 when a run gives `ids=OLD:NEW,...`. The rows
 * write etude's report records (../probe_report.h) for the case
 * ETUDE_CASE names, an assertion for each check `checks` lists; a failure
 * leaves the checks after it not run. A child or an image writes none.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"
#include "interpelf.h"

/* _LINUX_CAPABILITY_VERSION_3, whose data is two words: bits 0-31, 32-40. */
#define VERSION_3 0x20080522u
#define FULL0     0xFFFFFFFFu
#define FULL1     0x1FFu

/* The capabilities the rows name. */
#define CAP_SETPCAP_  8
#define CAP_BIND_     10
#define CAP_NET_RAW_  13
#define CAP_SYS_TIME_ 25
#define BIT(c)        (1u << (c))

/* The securebits, as <linux/securebits.h> numbers them. */
#define NOROOT          0x01u
#define NOROOT_LOCKED   0x02u
#define NO_SETUID_FIXUP 0x04u
#define KEEP_CAPS       0x10u

/* The groups the rows give: 70000 to 70099, which no account has; the
 * 100th is past the eight Rach2 kept before and the 32 Linux kept once. */
#define GROUP0     70000u
#define NGROUPS    100
#define FAR_GROUP  (GROUP0 + NGROUPS - 1u)
#define GROUPS_MAX 65536

/* The seccomp filter's numbers: the architecture the program runs as, the
 * call it answers and how, and the classic BPF opcodes. */
#if defined __x86_64__
#define AUDIT_ARCH_SELF 0xC000003Eu /* AUDIT_ARCH_X86_64 */
#else
#define AUDIT_ARCH_SELF 0x40000003u /* AUDIT_ARCH_I386 */
#endif
#define RET_ERRNO    0x00050000u
#define RET_ALLOW    0x7fff0000u
#define LD_W_ABS     0x20
#define JEQ_K        0x15
#define RET_K        0x06
#define FILTER_ERRNO 77

/* The first cgroup namespace's link, by Linux's PROC_CGROUP_INIT_INO. */
#define FIRST_CGROUPNS "cgroup:[4026531835]"

#define SELF_DEFAULT "/musl/isomusl"
#define SUID_COPY    "/musl/isomusl.suid"
#define GROUP_FILE   "/tmp/isomusl.grp"
#define NODE_FILE    "/tmp/isomusl.node"
#define LONG_SCRIPT  "/tmp/isomusl.long"
#define CUT_SCRIPT   "/tmp/isomusl.cut"
#define SELF_SCRIPT  "/tmp/isomusl.self"
#define CWD_SCRIPT   "/tmp/isomusl.cwd"
#define CWD_ELF      "/tmp/isomusl.elf"
#define PATH_NAME    "isomusl.path"
#define PATH_SCRIPT  "/tmp/" PATH_NAME
#define SETID_SCRIPT "/tmp/isomusl.setid"
#define SCRIPT_STEM  "/tmp/isomusl.s"
#define SCRIPTS      6
#define LONG_ARG     "long arg  kept"

/* One 32-bit word of each set, as Linux's __user_cap_data_struct. */
struct cap_data {
    unsigned effective;
    unsigned permitted;
    unsigned inheritable;
};

/* A classic BPF instruction and program, Linux's sock_filter and sock_fprog. */
struct insn {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};

struct fprog {
    uint16_t len;
    struct insn *filter;
};

/* The checks, one assertion each, in the order the program makes them. */
enum {
    KEEPCAPS,
    KEEPCAPS_EXEC,
    SECUREBITS_LOCK,
    NOROOT_EXEC,
    NO_SETUID_FIXUP_,
    BOUNDING_EXEC,
    PER_OPERATION,
    AMBIENT_SERVICE,
    PRIVILEGE_DROP,
    GROUPS_MANY,
    GROUPS_LIMIT,
    GROUPS_ACCESS,
    GROUPS_FORK,
    GROUPS_USER,
    SHEBANG_LONG,
    SHEBANG_CUT,
    SHEBANG_CWD,
    SHEBANG_PATH,
    SHEBANG_SETID,
    SHEBANG_NESTED,
    SHEBANG_LOOP,
    INTERP_CWD,
    INTERP_SHORT,
    CGROUPNS_UNSHARE,
    CGROUPNS_CLONE,
    CGROUPNS_USER,
    UID_FORK,
    FD_PROC,
    FD_EXEC,
    TERMINAL,
    SECCOMP_EXEC,
    PERSONALITY_EXEC,
    CHECKS
};

static const struct {
    const char *id;
    const char *text;
} checks[CHECKS] = {
    {"keepcaps", "setuid under PR_SET_KEEPCAPS did not keep the permitted set alone"},
    {"keepcaps-exec", "an exec kept PR_SET_KEEPCAPS or gave user 1000 a capability"},
    {"securebits-lock", "SECBIT_NOROOT and its lock were not set, kept and guarded"},
    {"noroot-exec", "an exec of uid 0 under SECBIT_NOROOT gave capabilities"},
    {"no-setuid-fixup", "setuid under SECBIT_NO_SETUID_FIXUP did not keep every capability"},
    {"bounding-exec", "an exec of root gave a capability the bounding set had lost"},
    {"per-operation", "a single capability did not allow its operation alone"},
    {"ambient-service", "user 1000 with CAP_NET_BIND_SERVICE ambient could not bind port 81"},
    {"privilege-drop", "uid 0 without capabilities made a node, named the host or set the clock"},
    {"groups-many", "setgroups and getgroups did not keep 100 groups in order"},
    {"groups-limit", "setgroups did not take 65536 groups and refuse 65537"},
    {"groups-access", "the 100th group did not decide a file's access"},
    {"groups-fork", "a child's setgroups changed its parent's list"},
    {"groups-user", "user 1000 set its groups"},
    {"shebang-long", "a #! line of 200 bytes did not run with its argument"},
    {"shebang-cut", "a #! line whose interpreter's name passes 256 bytes was not ENOEXEC"},
    {"shebang-cwd", "a #! line did not take a relative interpreter from the working directory"},
    {"shebang-path", "a script's path did not reach its interpreter as the exec passed it"},
    {"shebang-setid", "set-user-ID bits of a script or its interpreter did not act as on Linux"},
    {"shebang-nested", "five nested scripts did not run the program with every path"},
    {"shebang-loop", "six nested scripts or a script naming itself were not ELOOP"},
    {"interp-cwd", "an ELF program did not take a relative PT_INTERP from the working directory"},
    {"interp-short", "an ELF program whose interpreter ends within its header was not EIO"},
    {"cgroupns-unshare", "unshare and setns of a cgroup namespace did not move the link"},
    {"cgroupns-clone", "a clone with CLONE_NEWCGROUP did not give the child its own namespace"},
    {"cgroupns-user", "user 1000 took a cgroup namespace alone or not with a user namespace"},
    {"uid-fork", "a child's setuid reached its parent, or it signalled the parent"},
    {"fd-proc", "user 1000 reached the descriptors of a root process"},
    {"fd-exec", "an exec did not close the close-on-exec descriptor alone"},
    {"terminal", "user 1000 opened root's pseudoterminal, or root could not"},
    {"seccomp-setuid-exec", "a seccomp filter did not hold across setuid, fork and exec"},
    {"personality-exec", "ADDR_NO_RANDOMIZE did not stay across an exec or leave at a set-id one"},
};

/* The program's own path and user 1000's id. */
static const char *self;
static uid_t user;

/* The lists the group rows give. */
static gid_t many[GROUPS_MAX + 1];

/** Remove what the rows make. */
static void cleanup(void)
{
    char path[64];
    int i;

    unlink(GROUP_FILE);
    unlink(NODE_FILE);
    unlink(LONG_SCRIPT);
    unlink(CUT_SCRIPT);
    unlink(SELF_SCRIPT);
    unlink(CWD_SCRIPT);
    unlink(CWD_ELF);
    unlink(PATH_SCRIPT);
    unlink(SETID_SCRIPT);
    for (i = 1; i <= SCRIPTS; i++) {
        snprintf(path, sizeof(path), "%s%d", SCRIPT_STEM, i);
        unlink(path);
    }
}

/** Report every check before `check` as held, `check` as failed with its
 * text, those after it as not run, and the report's end; with `check`
 * CHECKS, every check held. */
static void report_at(int check)
{
    int i;

    for (i = 0; i < CHECKS; i++) {
        if (i < check) {
            report_pass(checks[i].id);
        } else if (i == check) {
            report_fail(checks[i].id, checks[i].text);
        } else {
            report_notrun(checks[i].id, "an earlier check failed");
        }
    }
    report_end();
}

/** Report the failed check `check`, remove what the rows made, and return
 * 1, the probe's failure status. */
static int fail(int check)
{
    printf("ISOMUSL FAIL (%s)\n", checks[check].text);
    report_at(check);
    cleanup();
    return 1;
}

/** Read the caller's sets into the two words of `d`. 0, or -1. */
static int get_caps(struct cap_data *d)
{
    unsigned h[2] = {VERSION_3, 0};

    memset(d, 0xAA, 2 * sizeof(*d));
    return (int)syscall(SYS_capget, h, d);
}

/** Make the caller's permitted and effective sets the words `p0`, `p1`,
 * `e0` and `e1`, and its inheritable set `i0`. 0, or -1. */
static int set_caps(unsigned p0, unsigned p1, unsigned e0, unsigned e1, unsigned i0)
{
    unsigned h[2] = {VERSION_3, 0};
    struct cap_data d[2];

    d[0].permitted = p0;
    d[1].permitted = p1;
    d[0].effective = e0;
    d[1].effective = e1;
    d[0].inheritable = i0;
    d[1].inheritable = 0;
    return (int)syscall(SYS_capset, h, d);
}

/** Whether the caller's permitted set is `p0`, `p1` and its effective set
 * `e0`, `e1`. */
static int caps_are(unsigned p0, unsigned p1, unsigned e0, unsigned e1)
{
    struct cap_data d[2];

    return get_caps(d) == 0 && d[0].permitted == p0 && d[1].permitted == p1 &&
           d[0].effective == e0 && d[1].effective == e1;
}

/** Whether `rc`, a call's result, is -1 with errno `e`. */
static int refused(long rc, int e)
{
    return rc == -1 && errno == e;
}

/** Bind a TCP socket to port 81 of the loopback: 1 when it binds, 0 for
 * EACCES and -1 for anything else. */
static int binds_low_port(void)
{
    struct sockaddr_in a;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1, rc;

    if (s < 0) {
        return -1;
    }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)probe_port(81));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rc = bind(s, (struct sockaddr *)&a, sizeof(a));
    close(s);
    return rc == 0 ? 1 : errno == EACCES ? 0 : -1;
}

/** Set the real-time clock to what it reads. 0, or -1. */
static int set_clock(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -2;
    }
    return clock_settime(CLOCK_REALTIME, &ts);
}

/** Set the host name to what it is. 0, or -1. */
static int set_hostname(void)
{
    char name[65];

    memset(name, 0, sizeof(name));
    if (gethostname(name, sizeof(name) - 1) != 0) {
        return -2;
    }
    return sethostname(name, strlen(name));
}

/** Give every id to user 1000, or to `id`: the groups first, while the
 * caller may. 0, or -1. */
static int become(uid_t id)
{
    return setresgid(id, id, id) == 0 && setresuid(id, id, id) == 0 ? 0 : -1;
}

/** Run `fn` in a child, which exits 0 when it returns 1; 1 when the child
 * so exits, else 0. */
static int in_child(int (*fn)(void))
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        return 0;
    }
    if (pid == 0) {
        _exit(fn() ? 0 : 1);
    }
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/** Exec the program at `path` in the role `role`, with the words `a` and
 * `b`, either NULL. Returns only when the exec fails. */
static void exec_role(const char *path, const char *role, const char *a, const char *b)
{
    char *argv[5];

    argv[0] = (char *)path;
    argv[1] = (char *)role;
    argv[2] = (char *)a;
    argv[3] = a ? (char *)b : NULL;
    argv[4] = NULL;
    execv(path, argv);
}

/** Write `text` to `path` with mode `mode`. 0, or -1. */
static int write_file(const char *path, const char *text, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    size_t n = strlen(text);
    int rc;

    if (fd < 0) {
        return -1;
    }
    rc = write(fd, text, n) == (ssize_t)n && fchmod(fd, mode) == 0 ? 0 : -1;
    return close(fd) == 0 ? rc : -1;
}

/** Read the link `path` into `buf` of `cap` bytes, ended. Its length, or
 * -1. */
static int link_of(const char *path, char *buf, size_t cap)
{
    ssize_t n = readlink(path, buf, cap - 1);

    if (n < 0) {
        return -1;
    }
    buf[n] = '\0';
    return (int)n;
}

/* ---- the images the exec rows run ---- */

/** An image of user 1000 after an exec from a kept permitted set: none,
 * and PR_GET_KEEPCAPS cleared. */
static int image_keepcaps(void)
{
    return getuid() != 0 && caps_are(0, 0, 0, 0) && prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) == 0;
}

/** An image of uid 0 under SECBIT_NOROOT: none, and the bits kept. */
static int image_noroot(void)
{
    return getuid() == 0 && geteuid() == 0 && caps_are(0, 0, 0, 0) &&
           prctl(PR_GET_SECUREBITS, 0, 0, 0, 0) == (int)(NOROOT | NOROOT_LOCKED);
}

/** An image of root whose bounding set lost CAP_NET_RAW: every other one,
 * and no raw socket. */
static int image_bset(void)
{
    unsigned w0 = FULL0 & ~BIT(CAP_NET_RAW_);

    return getuid() == 0 && caps_are(w0, FULL1, w0, FULL1) &&
           prctl(PR_CAPBSET_READ, CAP_NET_RAW_, 0, 0, 0) == 0 &&
           refused(socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), EPERM);
}

/** An image of user 1000 that kept CAP_NET_BIND_SERVICE ambient: it alone,
 * effective and permitted, so the port binds and the clock does not set. */
static int image_ambient(void)
{
    return getuid() != 0 && caps_are(BIT(CAP_BIND_), 0, BIT(CAP_BIND_), 0) &&
           prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAP_BIND_, 0, 0) == 1 &&
           binds_low_port() == 1 && refused(set_clock(), EPERM);
}

/** An image whose descriptor `keep` stays open and `gone` was closed. */
static int image_fds(const char *keep, const char *gone)
{
    return keep && gone && fcntl(atoi(keep), F_GETFD) == 0 &&
           refused(fcntl(atoi(gone), F_GETFD), EBADF);
}

/** getppid through syscall(), which sets errno from the filter's answer;
 * musl's getppid, which cannot fail on Linux, returns the raw result. */
static long filtered_getppid(void)
{
    return syscall(SYS_getppid);
}

/** An image of user 1000 under the getppid filter. */
static int image_seccomp(void)
{
    return getuid() != 0 && refused(filtered_getppid(), FILTER_ERRNO) &&
           prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2;
}

/** An image whose persona keeps ADDR_NO_RANDOMIZE, `kept` 1, or lost it,
 * as the set-user-ID root copy, `kept` 0. */
static int image_persona(int kept)
{
    int p = personality(0xffffffff);

    if (p < 0) {
        return 0;
    }
    return kept ? (p & ADDR_NO_RANDOMIZE) != 0 && geteuid() != 0
                : (p & ADDR_NO_RANDOMIZE) == 0 && geteuid() == 0;
}

/** Whether the `n`th word is `want`. */
static int word_is(int n, const char *want)
{
    return probe_word(n) && strcmp(probe_word(n), want) == 0;
}

/** The interpreter of the long #! line, its argument the role: the script's
 * path, then the argument the exec gave. */
static int image_long(void)
{
    return probe_words() == 3 && word_is(2, LONG_SCRIPT) && word_is(3, "x");
}

/** The interpreter that a #! line names by a relative path: the script's path,
 * then the argument the exec gave. */
static int image_cwd(void)
{
    return probe_words() == 3 && word_is(2, CWD_SCRIPT) && word_is(3, "x");
}

/** Whether the process's comm is `want`. */
static int comm_is(const char *want)
{
    char comm[17];

    memset(comm, 0, sizeof(comm));
    return prctl(PR_GET_NAME, comm, 0, 0, 0) == 0 && strcmp(comm, want) == 0;
}

/** The interpreter of the script PATH_SCRIPT: the script's path is the one the
 * exec gave after it, and comm the next. */
static int image_path(void)
{
    return probe_words() == 4 && word_is(2, probe_word(3)) && comm_is(probe_word(4));
}

/** The interpreter of the script SETID_SCRIPT, run by user 1000: with effective
 * uid 0 for the word "root", as a set-user-ID program has it, and as the user
 * for "user". */
static int image_setid(void)
{
    int root = word_is(3, "root");

    return probe_words() == 3 && word_is(2, SETID_SCRIPT) && getuid() != 0 &&
           geteuid() == (root ? 0 : getuid()) && getauxval(AT_SECURE) == (unsigned long)root &&
           prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == !root;
}

/** The interpreter of the ELF program CWD_ELF, which the process is. */
static int image_interp(void)
{
    char exe[64];

    return probe_words() == 1 && link_of("/proc/self/exe", exe, sizeof(exe)) > 0 &&
           strcmp(exe, CWD_ELF) == 0;
}

/** The program at the end of scripts 2 to SCRIPTS: their paths, last
 * first, then the argument the exec gave, and comm the first script's
 * name. */
static int image_chain(void)
{
    char path[64], comm[32];
    int fd, i, n;

    if (probe_words() != SCRIPTS + 1 || !word_is(SCRIPTS + 1, "x")) {
        return 0;
    }
    for (i = 2; i <= SCRIPTS; i++) {
        snprintf(path, sizeof(path), "%s%d", SCRIPT_STEM, SCRIPTS + 2 - i);
        if (!word_is(i, path)) {
            return 0;
        }
    }
    fd = open("/proc/self/comm", O_RDONLY);
    n = fd < 0 ? -1 : (int)read(fd, comm, sizeof(comm) - 1);
    if (fd >= 0) {
        close(fd);
    }
    if (n <= 0) {
        return 0;
    }
    comm[n] = '\0';
    return strcmp(comm, "isomusl.s2\n") == 0;
}

/** Judge the image by `role`: 0 when it holds, 1 when not, 2 for a role
 * the program does not have. */
static int judge_image(const char *role)
{
    int ok;

    if (strcmp(role, "keepcaps") == 0) {
        ok = image_keepcaps();
    } else if (strcmp(role, "noroot") == 0) {
        ok = image_noroot();
    } else if (strcmp(role, "bset") == 0) {
        ok = image_bset();
    } else if (strcmp(role, "ambient") == 0) {
        ok = image_ambient();
    } else if (strcmp(role, "fds") == 0) {
        ok = image_fds(probe_word(2), probe_word(3));
    } else if (strcmp(role, "seccomp") == 0) {
        ok = image_seccomp();
    } else if (strcmp(role, "persona-kept") == 0) {
        ok = image_persona(1);
    } else if (strcmp(role, "persona-cleared") == 0) {
        ok = image_persona(0);
    } else if (strcmp(role, LONG_ARG) == 0) {
        ok = image_long();
    } else if (strcmp(role, "cwd") == 0) {
        ok = image_cwd();
    } else if (strcmp(role, "path") == 0) {
        ok = image_path();
    } else if (strcmp(role, "setid") == 0) {
        ok = image_setid();
    } else if (strcmp(role, "interp") == 0) {
        ok = image_interp();
    } else if (strcmp(role, "chain") == 0) {
        ok = image_chain();
    } else {
        return 2;
    }
    return ok ? 0 : 1;
}

/* ---- capabilities ---- */

/** setuid to user 1000 under PR_SET_KEEPCAPS: the permitted set stays. */
static int keepcaps_kept(void)
{
    return prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) == 0 && prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) == 1 &&
           become(user) == 0 && caps_are(FULL0, FULL1, 0, 0);
}

/** setuid to user 1000 without it: nothing stays. */
static int keepcaps_lost(void)
{
    return become(user) == 0 && caps_are(0, 0, 0, 0);
}

/** The keepcaps row: setuid with and without PR_SET_KEEPCAPS, each in a
 * child. */
static int row_keepcaps(void)
{
    return in_child(keepcaps_kept) && in_child(keepcaps_lost);
}

/** The child of the keepcaps-exec row: keep the permitted set, then exec
 * the program in the role "keepcaps". */
static int keepcaps_exec(void)
{
    if (keepcaps_kept()) {
        exec_role(self, "keepcaps", NULL, NULL);
    }
    return 0;
}

/** The keepcaps-exec row. */
static int row_keepcaps_exec(void)
{
    return in_child(keepcaps_exec);
}

/** SECBIT_NOROOT set and locked, its change refused, and a thread without
 * CAP_SETPCAP refused another bit. */
static int securebits_lock(void)
{
    return prctl(PR_SET_SECUREBITS, NOROOT | NOROOT_LOCKED, 0, 0, 0) == 0 &&
           prctl(PR_GET_SECUREBITS, 0, 0, 0, 0) == (int)(NOROOT | NOROOT_LOCKED) &&
           refused(prctl(PR_SET_SECUREBITS, NOROOT_LOCKED, 0, 0, 0), EPERM) &&
           set_caps(FULL0, FULL1, FULL0 & ~BIT(CAP_SETPCAP_), FULL1, 0) == 0 &&
           refused(prctl(PR_SET_SECUREBITS, NOROOT | NOROOT_LOCKED | KEEP_CAPS, 0, 0, 0), EPERM);
}

/** The securebits-lock row, in a child. */
static int row_securebits_lock(void)
{
    return in_child(securebits_lock);
}

/** The child of the noroot-exec row: lock SECBIT_NOROOT and exec the
 * program in the role "noroot". */
static int noroot_exec(void)
{
    if (prctl(PR_SET_SECUREBITS, NOROOT | NOROOT_LOCKED, 0, 0, 0) == 0) {
        exec_role(self, "noroot", NULL, NULL);
    }
    return 0;
}

/** The noroot-exec row. */
static int row_noroot_exec(void)
{
    return in_child(noroot_exec);
}

/** The child of the no-setuid-fixup row: setuid to user 1000 under
 * SECBIT_NO_SETUID_FIXUP keeps every capability, and the port binds. */
static int no_setuid_fixup(void)
{
    return prctl(PR_SET_SECUREBITS, NO_SETUID_FIXUP, 0, 0, 0) == 0 && become(user) == 0 &&
           caps_are(FULL0, FULL1, FULL0, FULL1) && binds_low_port() == 1;
}

/** The no-setuid-fixup row. */
static int row_no_setuid_fixup(void)
{
    return in_child(no_setuid_fixup);
}

/** The child of the bounding-exec row: drop CAP_NET_RAW from the bounding
 * set and exec the program in the role "bset". */
static int bounding_exec(void)
{
    if (prctl(PR_CAPBSET_DROP, CAP_NET_RAW_, 0, 0, 0) == 0 &&
        prctl(PR_CAPBSET_READ, CAP_NET_RAW_, 0, 0, 0) == 0) {
        exec_role(self, "bset", NULL, NULL);
    }
    return 0;
}

/** The bounding-exec row. */
static int row_bounding_exec(void)
{
    return in_child(bounding_exec);
}

/** uid 0 with CAP_SYS_TIME alone, then CAP_NET_BIND_SERVICE alone. */
static int per_operation(void)
{
    unsigned both = BIT(CAP_SYS_TIME_) | BIT(CAP_BIND_);

    return set_caps(both, 0, BIT(CAP_SYS_TIME_), 0, 0) == 0 && set_clock() == 0 &&
           binds_low_port() == 0 && refused(set_hostname(), EPERM) &&
           set_caps(both, 0, BIT(CAP_BIND_), 0, 0) == 0 && binds_low_port() == 1 &&
           refused(set_clock(), EPERM);
}

/** The per-operation row, in a child. */
static int row_per_operation(void)
{
    return in_child(per_operation);
}

/** User 1000 keeps CAP_NET_BIND_SERVICE permitted, inheritable and ambient,
 * and execs the program. */
static int ambient_service(void)
{
    unsigned b = BIT(CAP_BIND_);

    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) == 0 && become(user) == 0 &&
        set_caps(b, 0, b, 0, b) == 0 &&
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_BIND_, 0, 0) == 0) {
        exec_role(self, "ambient", NULL, NULL);
    }
    return 0;
}

/** The ambient-service row. */
static int row_ambient_service(void)
{
    return in_child(ambient_service);
}

/** The child of the privilege-drop row: uid 0 with no capability is refused
 * mknod, sethostname and clock_settime. */
static int privilege_drop(void)
{
    long rc;

    if (set_caps(0, 0, 0, 0, 0) != 0) {
        return 0;
    }
    rc = mknod(NODE_FILE, S_IFCHR | 0600, makedev(1, 3));
    if (rc == 0) {
        unlink(NODE_FILE);
    }
    return refused(rc, EPERM) && refused(set_hostname(), EPERM) && refused(set_clock(), EPERM);
}

/** The privilege-drop row. */
static int row_privilege_drop(void)
{
    return in_child(privilege_drop);
}

/* ---- groups ---- */

/** Give the first `n` of the groups, last first. 0, or -1. */
static int give_groups(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        many[i] = (gid_t)(GROUP0 + (unsigned)(n - 1 - i));
    }
    return setgroups((size_t)n, many);
}

/** The child of the groups-many row: 100 groups given out of order come
 * back in order. */
static int groups_many(void)
{
    static gid_t back[NGROUPS];
    int i;

    if (give_groups(NGROUPS) != 0 || getgroups(0, NULL) != NGROUPS ||
        getgroups(NGROUPS, back) != NGROUPS) {
        return 0;
    }
    for (i = 0; i < NGROUPS; i++) {
        if (back[i] != (gid_t)(GROUP0 + (unsigned)i)) {
            return 0;
        }
    }
    return 1;
}

/** The groups-many row. */
static int row_groups_many(void)
{
    return in_child(groups_many);
}

/** The child of the groups-limit row: 65537 groups are EINVAL and 65536
 * are taken. */
static int groups_limit(void)
{
    int i;

    for (i = 0; i <= GROUPS_MAX; i++) {
        many[i] = (gid_t)(GROUP0 + (unsigned)i);
    }
    return refused(setgroups(GROUPS_MAX + 1, many), EINVAL) && setgroups(GROUPS_MAX, many) == 0 &&
           getgroups(0, NULL) == GROUPS_MAX;
}

/** The groups-limit row. */
static int row_groups_limit(void)
{
    return in_child(groups_limit);
}

/** User 1000 with every group opens the file of mode 0040. */
static int groups_access_with(void)
{
    int fd;

    if (give_groups(NGROUPS) != 0 || become(user) != 0) {
        return 0;
    }
    fd = open(GROUP_FILE, O_RDONLY);
    if (fd >= 0) {
        close(fd);
    }
    return fd >= 0;
}

/** User 1000 with every group but the 100th may not. */
static int groups_access_without(void)
{
    if (give_groups(NGROUPS) != 0 || setgroups(NGROUPS - 1, many + 1) != 0 || become(user) != 0) {
        return 0;
    }
    return refused(open(GROUP_FILE, O_RDONLY), EACCES);
}

/** The groups-access row: a file of group FAR_GROUP and mode 0040, opened
 * by user 1000 with that group and without it. */
static int row_groups_access(void)
{
    int fd = open(GROUP_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int ok = fd >= 0 && write(fd, "g\n", 2) == 2 && fchown(fd, 0, FAR_GROUP) == 0 &&
             fchmod(fd, 0040) == 0;

    if (fd >= 0) {
        close(fd);
    }
    ok = ok && in_child(groups_access_with) && in_child(groups_access_without);
    unlink(GROUP_FILE);
    return ok;
}

/** A child that sets one group of its own. */
static int groups_one(void)
{
    gid_t g = GROUP0;

    return setgroups(1, &g) == 0 && getgroups(0, NULL) == 1;
}

/** The child of the groups-fork row: its child's setgroups leaves its
 * list of 100. */
static int groups_fork(void)
{
    return give_groups(NGROUPS) == 0 && in_child(groups_one) && getgroups(0, NULL) == NGROUPS;
}

/** The groups-fork row. */
static int row_groups_fork(void)
{
    return in_child(groups_fork);
}

/** The child of the groups-user row: user 1000 may not set its groups. */
static int groups_user(void)
{
    gid_t g = GROUP0;

    return become(user) == 0 && refused(setgroups(1, &g), EPERM);
}

/** The groups-user row. */
static int row_groups_user(void)
{
    return in_child(groups_user);
}

/* ---- #! scripts ---- */

/** The path of the program with `dots` "./" after its first slash, so that
 * the name grows without a file of its own. */
static void dotted(char *out, size_t cap, int dots)
{
    size_t n = 0;
    int i;

    out[n++] = '/';
    for (i = 0; i < dots && n + 2 < cap; i++) {
        out[n++] = '.';
        out[n++] = '/';
    }
    snprintf(out + n, cap - n, "%s", self + 1);
}

/** The child of the shebang-long row: exec the long script with "x". */
static int shebang_long(void)
{
    char *argv[3] = {LONG_SCRIPT, "x", NULL};

    execv(LONG_SCRIPT, argv);
    return 0;
}

/** The shebang-long row: a #! line of over 200 bytes that names the
 * program by a dotted path, with an argument of inner blanks. */
static int row_shebang_long(void)
{
    char line[400], name[300];
    int ok;

    dotted(name, sizeof(name), 90);
    snprintf(line, sizeof(line), "#!%s  %s  \n", name, LONG_ARG);
    ok = strlen(line) > 200 && strlen(line) < 256 && write_file(LONG_SCRIPT, line, 0755) == 0 &&
         in_child(shebang_long);
    unlink(LONG_SCRIPT);
    return ok;
}

/** The child of the shebang-cut row: the exec is ENOEXEC. */
static int shebang_cut(void)
{
    char *argv[3] = {CUT_SCRIPT, "x", NULL};

    execv(CUT_SCRIPT, argv);
    return errno == ENOEXEC;
}

/** The shebang-cut row: a #! line whose interpreter's name passes 256
 * bytes. */
static int row_shebang_cut(void)
{
    char line[400], name[350];
    int ok;

    dotted(name, sizeof(name), 150);
    snprintf(line, sizeof(line), "#!%s\n", name);
    ok = strlen(line) > 257 && write_file(CUT_SCRIPT, line, 0755) == 0 && in_child(shebang_cut);
    unlink(CUT_SCRIPT);
    return ok;
}

/** The first child of the shebang-cwd row: exec the script in the root, from
 * where its relative path leads to the program. */
static int shebang_cwd(void)
{
    char *argv[3] = {CWD_SCRIPT, "x", NULL};

    if (chdir("/") == 0) {
        execv(CWD_SCRIPT, argv);
    }
    return 0;
}

/** The second child: in /tmp the path leads nowhere. */
static int shebang_elsewhere(void)
{
    char *argv[3] = {CWD_SCRIPT, "x", NULL};

    return chdir("/tmp") == 0 && refused(execv(CWD_SCRIPT, argv), ENOENT);
}

/** The shebang-cwd row: a #! line that names the program by its path without
 * the first slash. */
static int row_shebang_cwd(void)
{
    char line[128];
    int ok;

    snprintf(line, sizeof(line), "#!%s cwd\n", self + 1);
    ok = write_file(CWD_SCRIPT, line, 0755) == 0 && in_child(shebang_cwd) &&
         in_child(shebang_elsewhere);
    unlink(CWD_SCRIPT);
    return ok;
}

/** The first child of the shebang-path row: exec the script by "./" and its
 * name from its directory. */
static int path_dotted(void)
{
    char *argv[4] = {"z", "./" PATH_NAME, PATH_NAME, NULL};

    if (chdir("/tmp") == 0) {
        execv(argv[1], argv);
    }
    return 0;
}

/** Exec the script by execveat from a descriptor with the flags `flags`: that
 * of its directory and its name, or the script's own for `itself`, when the
 * image has the name of the program that runs. Returns only when it fails. */
static void path_exec_at(int itself, int flags)
{
    const char *base = strrchr(self, '/');
    char want[64];
    char *argv[4] = {"z", want, PATH_NAME, NULL};
    int fd = open(itself ? PATH_SCRIPT : "/tmp", O_PATH | flags);

    snprintf(want, sizeof(want), itself ? "/dev/fd/%d" : "/dev/fd/%d/" PATH_NAME, fd);
    if (itself) {
        argv[2] = (char *)(base ? base + 1 : self);
    }
    syscall(SYS_execveat, fd, itself ? "" : PATH_NAME, argv, environ, itself ? AT_EMPTY_PATH : 0);
}

/** The second child: by its directory's descriptor. */
static int path_dir(void)
{
    path_exec_at(0, 0);
    return 0;
}

/** The third: by its own. */
static int path_own(void)
{
    path_exec_at(1, 0);
    return 0;
}

/** The fourth: both are ENOENT when the exec closes the descriptor. */
static int path_closed(void)
{
    path_exec_at(0, O_CLOEXEC);
    if (errno != ENOENT) {
        return 0;
    }
    path_exec_at(1, O_CLOEXEC);
    return errno == ENOENT;
}

/** The shebang-path row. */
static int row_shebang_path(void)
{
    char line[128];
    int ok;

    snprintf(line, sizeof(line), "#!%s path\n", self);
    ok = write_file(PATH_SCRIPT, line, 0755) == 0 && in_child(path_dotted) && in_child(path_dir) &&
         in_child(path_own) && in_child(path_closed);
    unlink(PATH_SCRIPT);
    return ok;
}

/** Exec the script SETID_SCRIPT as user 1000, whose image is to judge itself
 * by `who`. Returns only when it fails. */
static void setid_exec(const char *who)
{
    char *argv[3] = {"z", (char *)who, NULL};

    if (become(user) == 0) {
        execv(SETID_SCRIPT, argv);
    }
}

/** The interpreter's set-user-ID bit gives effective uid 0. */
static int setid_root(void)
{
    setid_exec("root");
    return 0;
}

/** No bit gives anything. */
static int setid_user(void)
{
    setid_exec("user");
    return 0;
}

/** The interpreter's bit under no_new_privs gives nothing. */
static int setid_no_new_privs(void)
{
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) {
        setid_exec("user");
    }
    return 0;
}

/** The shebang-setid row: a script whose interpreter is the set-user-ID root
 * copy, then a set-user-ID root script whose interpreter is the program. */
static int row_shebang_setid(void)
{
    char line[128];
    int ok;

    ok = write_file(SETID_SCRIPT, "#!" SUID_COPY " setid\n", 0755) == 0 && in_child(setid_root) &&
         in_child(setid_no_new_privs);
    snprintf(line, sizeof(line), "#!%s setid\n", self);
    ok = ok && write_file(SETID_SCRIPT, line, 04755) == 0 && in_child(setid_user);
    unlink(SETID_SCRIPT);
    return ok;
}

/** Write scripts 1 to SCRIPTS, each the interpreter of the one before and
 * the last run by the program in the role "chain", and the script that
 * names itself. 0, or -1. */
static int write_scripts(void)
{
    char path[64], line[128];
    int i;

    for (i = 1; i <= SCRIPTS; i++) {
        snprintf(path, sizeof(path), "%s%d", SCRIPT_STEM, i);
        if (i < SCRIPTS) {
            snprintf(line, sizeof(line), "#!%s%d\n", SCRIPT_STEM, i + 1);
        } else {
            snprintf(line, sizeof(line), "#!%s chain\n", self);
        }
        if (write_file(path, line, 0755) != 0) {
            return -1;
        }
    }
    return write_file(SELF_SCRIPT, "#!" SELF_SCRIPT "\n", 0755);
}

/** The child of the shebang-nested row: exec script 2, the first of five. */
static int shebang_nested(void)
{
    char *argv[3] = {SCRIPT_STEM "2", "x", NULL};

    execv(argv[0], argv);
    return 0;
}

/** The shebang-nested row. */
static int row_shebang_nested(void)
{
    return write_scripts() == 0 && in_child(shebang_nested);
}

/** The child of the shebang-loop row: six scripts, then the script that
 * names itself, are each ELOOP. */
static int shebang_loop(void)
{
    char *six[3] = {SCRIPT_STEM "1", "x", NULL};
    char *itself[2] = {SELF_SCRIPT, NULL};

    execv(six[0], six);
    if (errno != ELOOP) {
        return 0;
    }
    execv(itself[0], itself);
    return errno == ELOOP;
}

/** The shebang-loop row. */
static int row_shebang_loop(void)
{
    return in_child(shebang_loop);
}

/** The first child of the interp-cwd row: exec the ELF program in the root. */
static int interp_cwd(void)
{
    if (chdir("/") == 0) {
        exec_role(CWD_ELF, "interp", NULL, NULL);
    }
    return 0;
}

/** The second child: in /tmp the interpreter's path leads nowhere. */
static int interp_elsewhere(void)
{
    if (chdir("/tmp") != 0) {
        return 0;
    }
    exec_role(CWD_ELF, "interp", NULL, NULL);
    return errno == ENOENT;
}

/** The interp-cwd row: an ELF program whose PT_INTERP is this program's path
 * without the first slash. */
static int row_interp_cwd(void)
{
    int ok =
        write_elf(CWD_ELF, self + 1) == 0 && in_child(interp_cwd) && in_child(interp_elsewhere);

    unlink(CWD_ELF);
    return ok;
}

/** The child of the interp-short row: the exec is EIO. */
static int interp_short(void)
{
    exec_role(CWD_ELF, "interp", NULL, NULL);
    return errno == EIO;
}

/** The interp-short row: an ELF program whose interpreter is a script of a few
 * bytes. */
static int row_interp_short(void)
{
    int ok = write_file(CWD_SCRIPT, "#!/\n", 0755) == 0 && write_elf(CWD_ELF, CWD_SCRIPT) == 0 &&
             in_child(interp_short);

    unlink(CWD_SCRIPT);
    unlink(CWD_ELF);
    return ok;
}

/* ---- the cgroup namespace ---- */

/** The child of the cgroupns-unshare row: unshare a cgroup namespace and
 * return to the first by setns. */
static int cgroupns_unshare(void)
{
    char first[64], other[64], back[64];
    int fd = open("/proc/self/ns/cgroup", O_RDONLY);

    return fd >= 0 && link_of("/proc/self/ns/cgroup", first, sizeof(first)) > 0 &&
           strcmp(first, FIRST_CGROUPNS) == 0 && unshare(CLONE_NEWCGROUP) == 0 &&
           link_of("/proc/self/ns/cgroup", other, sizeof(other)) > 0 &&
           strncmp(other, "cgroup:[", 8) == 0 && strcmp(other, first) != 0 &&
           setns(fd, CLONE_NEWCGROUP) == 0 &&
           link_of("/proc/self/ns/cgroup", back, sizeof(back)) > 0 && strcmp(back, first) == 0;
}

/** The cgroupns-unshare row. */
static int row_cgroupns_unshare(void)
{
    return in_child(cgroupns_unshare);
}

/** The cgroupns-clone row: a child cloned with CLONE_NEWCGROUP reads a
 * link of its own, and its parent's stays. */
static int row_cgroupns_clone(void)
{
    char before[64], after[64];
    long pid;
    int status;

    if (link_of("/proc/self/ns/cgroup", before, sizeof(before)) <= 0) {
        return 0;
    }
    pid = syscall(SYS_clone, CLONE_NEWCGROUP | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        char own[64];

        _exit(link_of("/proc/self/ns/cgroup", own, sizeof(own)) > 0 &&
                      strncmp(own, "cgroup:[", 8) == 0 && strcmp(own, before) != 0
                  ? 0
                  : 1);
    }
    return pid > 0 && waitpid((pid_t)pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0 && link_of("/proc/self/ns/cgroup", after, sizeof(after)) > 0 &&
           strcmp(after, before) == 0;
}

/** The child of the cgroupns-user row: user 1000 needs CLONE_NEWUSER with
 * CLONE_NEWCGROUP. */
static int cgroupns_user(void)
{
    char own[64];

    return become(user) == 0 && refused(unshare(CLONE_NEWCGROUP), EPERM) &&
           unshare(CLONE_NEWUSER | CLONE_NEWCGROUP) == 0 &&
           link_of("/proc/self/ns/cgroup", own, sizeof(own)) > 0 &&
           strcmp(own, FIRST_CGROUPNS) != 0;
}

/** The cgroupns-user row. */
static int row_cgroupns_user(void)
{
    return in_child(cgroupns_user);
}

/* ---- isolation ---- */

/** The child of the uid-fork row: as user 1000 it signals itself and not
 * its parent. */
static int uid_fork(void)
{
    return become(user) == 0 && refused(kill(getppid(), 0), EPERM) && kill(getpid(), 0) == 0;
}

/** The uid-fork row: the parent's ids stay 0. */
static int row_uid_fork(void)
{
    return in_child(uid_fork) && getuid() == 0 && geteuid() == 0;
}

/** User 1000 reaches neither its parent's descriptors in /proc nor one by
 * pidfd_getfd, and reads its own descriptor's link. */
static int fd_proc(void)
{
    char path[64], link[128];
    pid_t parent = getppid();
    int pidfd, own;

    if (become(user) != 0) {
        return 0;
    }
    snprintf(path, sizeof(path), "/proc/%d/fd/1", (int)parent);
    if (!refused(link_of(path, link, sizeof(link)), EACCES) ||
        !refused(open(path, O_RDONLY), EACCES)) {
        return 0;
    }
    pidfd = (int)syscall(SYS_pidfd_open, parent, 0);
    if (pidfd < 0 || !refused(syscall(SYS_pidfd_getfd, pidfd, 1, 0), EPERM)) {
        return 0;
    }
    own = open("/dev/null", O_RDONLY);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", own);
    return own >= 0 && link_of(path, link, sizeof(link)) > 0 && strcmp(link, "/dev/null") == 0;
}

/** The fd-proc row. */
static int row_fd_proc(void)
{
    return in_child(fd_proc);
}

/** The child of the fd-exec row: open a descriptor with FD_CLOEXEC and one
 * without, and exec the program in the role "fds" with their numbers. */
static int fd_exec(void)
{
    char keep[16], gone[16];
    int k = open("/dev/null", O_RDONLY);
    int g = open("/dev/null", O_RDONLY | O_CLOEXEC);

    if (k < 0 || g < 0) {
        return 0;
    }
    snprintf(keep, sizeof(keep), "%d", k);
    snprintf(gone, sizeof(gone), "%d", g);
    exec_role(self, "fds", keep, gone);
    return 0;
}

/** The fd-exec row. */
static int row_fd_exec(void)
{
    return in_child(fd_exec);
}

/* The slave of the pseudoterminal root holds. */
static char pts_path[64];

/** User 1000 may not open the slave root holds. */
static int terminal_user(void)
{
    return become(user) == 0 && refused(open(pts_path, O_RDWR | O_NOCTTY), EACCES);
}

/** Root opens it. */
static int terminal_root(void)
{
    int fd = open(pts_path, O_RDWR | O_NOCTTY);

    if (fd >= 0) {
        close(fd);
    }
    return fd >= 0;
}

/** The terminal row: a pseudoterminal root makes and unlocks. */
static int row_terminal(void)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char *name;
    int ok;

    if (m < 0) {
        return 0;
    }
    name = grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL;
    ok = name != NULL && strlen(name) < sizeof(pts_path);
    if (ok) {
        strcpy(pts_path, name);
        ok = in_child(terminal_user) && in_child(terminal_root);
    }
    close(m);
    return ok;
}

/** Install the filter that answers getppid of this program's architecture
 * with FILTER_ERRNO. 0, or -1. */
static int filter_getppid(void)
{
    struct insn prog[6] = {
        {LD_W_ABS, 0, 0, 4},
        {JEQ_K, 0, 3, AUDIT_ARCH_SELF},
        {LD_W_ABS, 0, 0, 0},
        {JEQ_K, 0, 1, (uint32_t)SYS_getppid},
        {RET_K, 0, 0, RET_ERRNO | FILTER_ERRNO},
        {RET_K, 0, 0, RET_ALLOW},
    };
    struct fprog fp;

    fp.len = 6;
    fp.filter = prog;
    return (int)syscall(SYS_seccomp, 1, 0, &fp);
}

/** A child under the filter. */
static int seccomp_fork(void)
{
    return refused(filtered_getppid(), FILTER_ERRNO);
}

/** The child of the seccomp-setuid-exec row: under no_new_privs, install
 * the filter, change to user 1000, fork, and exec the program in the role
 * "seccomp". */
static int seccomp_exec(void)
{
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && filter_getppid() == 0 && become(user) == 0 &&
        refused(filtered_getppid(), FILTER_ERRNO) && in_child(seccomp_fork)) {
        exec_role(self, "seccomp", NULL, NULL);
    }
    return 0;
}

/** The seccomp-setuid-exec row. */
static int row_seccomp_exec(void)
{
    return in_child(seccomp_exec);
}

/** A child that execs the program in the role "persona-kept". */
static int persona_kept(void)
{
    exec_role(self, "persona-kept", NULL, NULL);
    return 0;
}

/** The child of the personality-exec row: user 1000 sets
 * ADDR_NO_RANDOMIZE, runs the program in a child, and execs the set-user-ID
 * root copy in the role "persona-cleared". */
static int persona_exec(void)
{
    if (become(user) == 0 && personality(ADDR_NO_RANDOMIZE) >= 0 && in_child(persona_kept)) {
        exec_role(SUID_COPY, "persona-cleared", NULL, NULL);
    }
    return 0;
}

/** The personality-exec row. */
static int row_personality_exec(void)
{
    return in_child(persona_exec);
}

/* The rows, in the order of the checks. */
static int (*const rows[CHECKS])(void) = {
    row_keepcaps,        row_keepcaps_exec, row_securebits_lock, row_noroot_exec,
    row_no_setuid_fixup, row_bounding_exec, row_per_operation,   row_ambient_service,
    row_privilege_drop,  row_groups_many,   row_groups_limit,    row_groups_access,
    row_groups_fork,     row_groups_user,   row_shebang_long,    row_shebang_cut,
    row_shebang_cwd,     row_shebang_path,  row_shebang_setid,   row_shebang_nested,
    row_shebang_loop,    row_interp_cwd,    row_interp_short,    row_cgroupns_unshare,
    row_cgroupns_clone,  row_cgroupns_user, row_uid_fork,        row_fd_proc,
    row_fd_exec,         row_terminal,      row_seccomp_exec,    row_personality_exec,
};

/** Run the isolation checks, or judge the exec child's image when the
 * probe arguments name a check. Returns 0 on success or 1 on failure. */
int main(int argc, char **argv)
{
    int i;

    probe_args(argc, argv);
    if (probe_words() > 0) {
        return judge_image(probe_word(1));
    }
    report_begin(report_case(environ, "guest.default.isomusl"));
    self = probe_self(SELF_DEFAULT);
    user = (uid_t)probe_id(1000);
    if (getuid() != 0) {
        printf("ISOMUSL FAIL (the probe needs root)\n");
        report_stop("the probe needs root");
        return 1;
    }
    for (i = 0; i < CHECKS; i++) {
        fflush(stdout);
        if (!rows[i]()) {
            return fail(i);
        }
    }
    cleanup();
    report_at(CHECKS);
    printf("ISOMUSL OK\n");
    return 0;
}
