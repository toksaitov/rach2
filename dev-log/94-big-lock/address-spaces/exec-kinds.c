/*
 * exec-kinds.c: as process 1 of a guest, what execve(2) makes of a program with
 * set-id bits or file capabilities, of scripts and of calls that fail, one line
 * for each, for a comparison of two kernels. Its first disk is an empty ext2
 * volume. ../timers-graphics/build.sh builds it.
 *
 * Each program is a copy of this one, which prints the rights it runs with. The
 * last line says whether the volume could be unmounted, which an exec that left
 * a file open prevents.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define USER       1000 /* the user that starts the programs */
#define CAP_BIND   10   /* CAP_NET_BIND_SERVICE */
#define CAPS_REV2  0x02000000u
#define CAPS_EFF   1u

/* How a program is started, beside its path. */
enum how { PLAIN, NO_NEW, SHARED, TRACED, NO_BOUND, BAD_ARG, LONG_ARG, SMALL_AS, BY_FD, BY_FD_KEPT };

/** Print the rights the calling program runs with, and its arguments. */
static void show(int argc, char **argv)
{
    unsigned int head[2] = {0x20080522u, 0}, caps[6] = {0};
    int i;

    syscall(SYS_capget, head, caps);
    printf("uid %d/%d, gid %d/%d, secure %lu, caps %x/%x, dumpable %d,", (int)getuid(),
           (int)geteuid(), (int)getgid(), (int)getegid(), getauxval(AT_SECURE), caps[0], caps[1],
           prctl(PR_GET_DUMPABLE));
    for (i = 0; i < argc; i++) {
        printf(" %s", argv[i]);
    }
    printf("\n");
    fflush(stdout);
}

/** Write the file `path` with the text `text` and the mode `mode`. */
static void put(const char *path, const char *text, int mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    write(fd, text, strlen(text));
    fchmod(fd, mode);
    close(fd);
}

/** Copy this program to `path` with the owner `uid` and the mode `mode`. */
static void copy(const char *path, int uid, int mode)
{
    static char buf[65536];
    int in = open("/sbin/init", O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ssize_t n;

    while ((n = read(in, buf, sizeof(buf))) > 0) {
        write(out, buf, n);
    }
    fchown(out, uid, uid);
    fchmod(out, mode);
    close(in);
    close(out);
}

static int idle(void *arg)
{
    (void)arg;
    pause();
    return 0;
}

/** Start `path` as `how` says, in the calling process, and print its error. */
static void start(const char *path, enum how how)
{
    static char stack[16384], long_one[140000];
    char *argv[4] = {(char *)path, "show", NULL, NULL};
    char *envp[1] = {NULL};
    struct rlimit as = {1 << 16, 1 << 16};
    int fd = -1, helper = 0;

    if (how == NO_BOUND) {
        prctl(PR_CAPBSET_DROP, CAP_BIND, 0, 0, 0);
    }
    setresgid(USER, USER, USER);
    setresuid(USER, USER, USER);
    if (how == NO_NEW) {
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    } else if (how == SHARED) {
        helper = clone(idle, stack + sizeof(stack), CLONE_FS | SIGCHLD, NULL);
    } else if (how == BAD_ARG) {
        argv[2] = (char *)8;
    } else if (how == LONG_ARG) {
        memset(long_one, 'a', sizeof(long_one) - 1);
        argv[2] = long_one;
    } else if (how == SMALL_AS) {
        setrlimit(RLIMIT_AS, &as);
    } else if (how == TRACED) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
    } else if (how == BY_FD || how == BY_FD_KEPT) {
        fd = open(path, O_RDONLY | (how == BY_FD ? O_CLOEXEC : 0));
    }
    if (fd >= 0) {
        syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
    } else {
        execve(path, argv, envp);
    }
    printf("%s\n", strerror(errno));
    fflush(stdout);
    if (helper > 0) {
        kill(helper, SIGKILL);
    }
    _exit(0);
}

/** One line: `name`, and what starting `path` as `how` says gives. */
static void kind(const char *name, const char *path, enum how how)
{
    int pid, st;

    printf("kind: %-34s ", name);
    fflush(stdout);
    /* A tracer without rights: the parent of the traced one is no root. */
    if (how == TRACED) {
        pid = fork();
        if (pid == 0) {
            setresgid(USER, USER, USER);
            setresuid(USER, USER, USER);
            pid = fork();
            if (pid == 0) {
                start(path, how);
            }
            while (waitpid(pid, &st, 0) == pid && WIFSTOPPED(st)) {
                ptrace(PTRACE_CONT, pid, 0, 0);
            }
            _exit(0);
        }
    } else {
        pid = fork();
        if (pid == 0) {
            start(path, how);
        }
    }
    waitpid(pid, &st, 0);
}

int main(int argc, char **argv)
{
    unsigned int cap[5] = {CAPS_REV2 | CAPS_EFF, 1u << CAP_BIND, 0, 0, 0};
    char path[64], text[96];
    int i, fd;

    if (argc > 1) {
        show(argc, argv);
        return 0;
    }
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        mknod("/dev/vda", S_IFBLK | 0600, makedev(254, 0));
        mount("/dev/vda", "/mnt", "ext2", 0, NULL);
    }
    chmod("/mnt", 0755);
    copy("/mnt/plain", 0, 0755);
    copy("/mnt/suid", 0, 04755);
    copy("/mnt/sgid", 0, 02755);
    copy("/mnt/unreadable", 0, 0711);
    copy("/mnt/caps", 0, 0755);
    if (setxattr("/mnt/caps", "security.capability", cap, sizeof(cap), 0) != 0) {
        printf("kind: setxattr: %s\n", strerror(errno));
    }
    put("/mnt/s0", "#!/mnt/plain\n", 0755);
    put("/mnt/suids", "#!/mnt/suid one two\n", 04755);
    for (i = 1; i < 7; i++) {
        snprintf(path, sizeof(path), "/mnt/s%d", i);
        snprintf(text, sizeof(text), "#!/mnt/s%d level%d\n", i - 1, i);
        put(path, text, 0755);
    }
    put("/mnt/lost", "#!/mnt/none\n", 0755);
    put("/mnt/dir", "#!/mnt\n", 0755);
    put("/mnt/noexec", "#!/mnt/text\n", 0755);
    put("/mnt/text", "text\n", 0755);
    put("/mnt/nointerp", "#! \n", 0755);
    kind("a program", "/mnt/plain", PLAIN);
    kind("one of the root", "/sbin/init", PLAIN);
    kind("set-uid", "/mnt/suid", PLAIN);
    kind("set-gid", "/mnt/sgid", PLAIN);
    kind("not readable", "/mnt/unreadable", PLAIN);
    kind("capabilities", "/mnt/caps", PLAIN);
    kind("set-uid, no_new_privs", "/mnt/suid", NO_NEW);
    kind("capabilities, no_new_privs", "/mnt/caps", NO_NEW);
    kind("set-uid, shared directories", "/mnt/suid", SHARED);
    kind("set-uid, traced", "/mnt/suid", TRACED);
    kind("capabilities, withheld", "/mnt/caps", NO_BOUND);
    kind("capabilities, a bad argument", "/mnt/caps", BAD_ARG);
    kind("a set-uid script", "/mnt/suids", PLAIN);
    for (i = 0; i < 7; i++) {
        snprintf(path, sizeof(path), "/mnt/s%d", i);
        snprintf(text, sizeof(text), "scripts, %d", i + 1);
        kind(text, path, PLAIN);
    }
    kind("a script by descriptor", "/mnt/s0", BY_FD);
    kind("a script by a kept descriptor", "/mnt/s0", BY_FD_KEPT);
    kind("a program by descriptor", "/mnt/plain", BY_FD);
    kind("a script without its interpreter", "/mnt/lost", PLAIN);
    kind("a script of a directory", "/mnt/dir", PLAIN);
    kind("a script of a text", "/mnt/noexec", PLAIN);
    kind("a script that names nothing", "/mnt/nointerp", PLAIN);
    kind("a text", "/mnt/text", PLAIN);
    kind("a text, a bad argument", "/mnt/text", BAD_ARG);
    kind("a program, a bad argument", "/mnt/plain", BAD_ARG);
    kind("a program, a long argument", "/mnt/plain", LONG_ARG);
    kind("a program, a small RLIMIT_AS", "/mnt/plain", SMALL_AS);
    fd = open("/mnt/text", O_WRONLY);
    printf("kind: a write of a refused program: %s\n", fd < 0 ? strerror(errno) : "open");
    close(fd);
    printf("kind: the unmount: %s\n", umount("/mnt") != 0 ? strerror(errno) : "done");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
