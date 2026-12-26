/**
 * suidmusl: check the set-id exec through the ported musl: libc sees the ids
 * and the AT_SECURE flag the kernel sets on a set-id exec, and the kernel
 * ignores the set-id bit when a process without root could change the new
 * image.
 *
 * Run with no argument, the program forks a child, drops it to uid 1000, and
 * execs the setuid-root copy of itself (`/musl/suidmusl.suid`) with the
 * argument `child`. That instance, entered through the C runtime, checks that
 * getresuid reports real 1000 and effective and saved 0, that
 * getauxval(AT_SECURE) is 1, and that the saved uid lets it shed root to euid
 * 1000 and take it back. A child that asks for the probe's trace while it is
 * root gets the same; one that asks once it is uid 1000 is traced with that
 * uid's rights, though the tracer is root, and execs the copy with the argument
 * `plain`, below. A child traced by a helper that is uid 1000 too, and one
 * such a helper makes with CLONE_FS, sharing its directories and umask,
 * exec the copy with the argument `plain`, which must find every id 1000,
 * AT_SECURE still 1, as on Linux, and itself dumpable. A child that is uid
 * 1000 execs the execute-only copy, mode 0111 (`/musl/suidmusl.xonly`), with
 * the argument `xonly`, which must find itself not dumpable, since its caller
 * may not read it; a helper that is uid 1000, tracing such a child, must get
 * EIO from PTRACE_PEEKTEXT at the exec's stop. The parent relays each status.
 *
 * Prints "SUIDMUSL OK" on success, "SUIDMUSL FAIL ..." otherwise. etude's
 * report (probe_report.h), for the case ETUDE_CASE names, comes from the
 * parent alone and has an assertion for each row in order: `exec`,
 * `traced-root`, `traced-user`, `clone-fs`, `xonly` and `xonly-peek`. The
 * first failure fails its assertion and leaves the rest not run. Linked
 * against the ported musl.
 *
 * Uid and gid 1000 are the NEW of 1000 when a native run gives
 * `ids=OLD:NEW,...` (tests/native/Readme.md); the parent passes that argument
 * on to each copy after its mode.
 */

#define _GNU_SOURCE /* getresuid, setresuid, setresgid, clone */
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>

#define SUID_COPY  "/musl/suidmusl.suid"
#define XONLY_COPY "/musl/suidmusl.xonly"

/* The uid and gid the copies run as, 1000 or its native NEW. */
#define USER_ID ((uid_t)probe_id(1000))

/* The `ids` argument a copy is given after its mode, or NULL without one. */
static char ids_text[256];
static char *ids_arg;

/**
 * Check, in the setuid-root copy run by uid 1000, that the real uid is 1000,
 * the effective and saved uids are 0, AT_SECURE is 1, and the saved uid lets
 * the process set its effective uid to 1000 and back to 0. Returns 0 when all
 * hold, and 1 after printing the failure.
 */
static int run_child(void)
{
    uid_t r, e, s;

    if (getresuid(&r, &e, &s) != 0) {
        printf("SUIDMUSL FAIL (getresuid)\n");
        return 1;
    }
    if (r != USER_ID || e != 0 || s != 0) {
        printf("SUIDMUSL FAIL (ids r=%ld e=%ld s=%ld)\n", (long)r, (long)e, (long)s);
        return 1;
    }
    if (getauxval(AT_SECURE) != 1) {
        printf("SUIDMUSL FAIL (AT_SECURE not 1)\n");
        return 1;
    }
    if (seteuid(USER_ID) != 0 || geteuid() != USER_ID || seteuid(0) != 0 || geteuid() != 0) {
        printf("SUIDMUSL FAIL (saved-id dance)\n");
        return 1;
    }
    return 0;
}

/**
 * Check, in a copy whose set-id bit the kernel ignored, that every uid is
 * 1000, AT_SECURE is 1, as Linux leaves it, and the process is dumpable.
 * Returns 0 when all hold, and 1 after printing the failure.
 */
static int run_plain(void)
{
    uid_t r, e, s;

    if (getresuid(&r, &e, &s) != 0 || r != USER_ID || e != USER_ID || s != USER_ID) {
        printf("SUIDMUSL FAIL (the set-id bit applied: e=%ld s=%ld)\n", (long)e, (long)s);
        return 1;
    }
    if (getauxval(AT_SECURE) != 1 || prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 1) {
        printf("SUIDMUSL FAIL (AT_SECURE not 1, or not dumpable, with the bit ignored)\n");
        return 1;
    }
    return 0;
}

/**
 * Check, in the execute-only copy, which its caller may run and not read,
 * that every uid is 1000 and the process is not dumpable. Returns 0 when both
 * hold, and 1 after printing the failure.
 */
static int run_xonly(void)
{
    uid_t r, e, s;

    if (getresuid(&r, &e, &s) != 0 || r != USER_ID || e != USER_ID || s != USER_ID) {
        printf("SUIDMUSL FAIL (the execute-only copy's ids)\n");
        return 1;
    }
    if (prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 0) {
        printf("SUIDMUSL FAIL (the execute-only copy is dumpable)\n");
        return 1;
    }
    return 0;
}

/** Set every uid and gid of the calling process to `USER_ID`; 0, or -1. */
static int drop(void)
{
    uid_t id = USER_ID;

    return setresgid(id, id, id) == 0 && setresuid(id, id, id) == 0 ? 0 : -1;
}

/**
 * Fork a child that drops to uid 1000, asks to be traced by the caller when
 * `traced` is nonzero, before the drop when it is 2, and execs the copy at
 * `path` with the argument `mode`.
 * A traced child is continued past the SIGTRAP its exec stops with. Returns
 * the child's exit status, or 1 when the fork, the stop or the wait fails.
 */
static int exec_copy(const char *path, const char *mode, int traced)
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        if ((traced == 2 && ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0) || drop() != 0 ||
            (traced == 1 && ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0)) {
            _exit(1);
        }
        execl(path, "suidmusl", mode, ids_arg, (char *)0);
        _exit(1);
    }
    if (traced && (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) ||
                   WSTOPSIG(status) != SIGTRAP || ptrace(PTRACE_CONT, pid, NULL, NULL) != 0)) {
        return 1;
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 1;
    }
    return WEXITSTATUS(status);
}

/**
 * Run the setuid-root copy as `plain` in a child traced by the caller, which
 * `as_user` has made uid 1000. Returns the child's status, or 1.
 */
static int traced_row(void)
{
    return exec_copy(SUID_COPY, "plain", 1);
}

/* The stack of the CLONE_FS child of `shared_row`. */
static char clone_stack[16384] __attribute__((aligned(16)));

/** Exec the setuid-root copy as `plain`; the CLONE_FS child of `shared_row`. */
static int exec_plain(void *arg)
{
    (void)arg;
    execl(SUID_COPY, "suidmusl", "plain", ids_arg, (char *)0);
    return 1;
}

/**
 * Run the setuid-root copy as `plain` in a child made with CLONE_FS, which
 * shares the caller's working directory, root and umask; the caller is uid
 * 1000 under `as_user`. Returns the child's exit status, or 1.
 */
static int shared_row(void)
{
    pid_t pid = clone(exec_plain, clone_stack + sizeof(clone_stack), CLONE_FS | SIGCHLD, NULL);
    int status;

    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 1;
    }
    return WEXITSTATUS(status);
}

/**
 * Run `row` in a forked helper that has dropped to uid 1000. Returns the
 * helper's exit status, which is what `row` returned, or 1.
 */
static int as_user(int (*row)(void))
{
    pid_t pid = fork();
    int status;

    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        _exit(drop() != 0 ? 1 : row());
    }
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return 1;
    }
    return WEXITSTATUS(status);
}

/**
 * Check that a tracer that is uid 1000, the caller under `as_user`, cannot
 * read the execute-only copy: at the exec's stop, PTRACE_PEEKTEXT of the
 * copy's text must fail with EIO. The address read is that of `exec_copy`,
 * since the copy is this program. Returns 0 when the read fails so, and 1
 * otherwise; the child is killed either way.
 */
static int xonly_peek_row(void)
{
    pid_t pid = fork();
    int status, ok;
    long word;

    if (pid < 0) {
        return 1;
    }
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0) {
            _exit(1);
        }
        execl(XONLY_COPY, "suidmusl", "xonly", ids_arg, (char *)0);
        _exit(1);
    }
    if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP) {
        return 1;
    }
    errno = 0;
    word = ptrace(PTRACE_PEEKTEXT, pid, (void *)exec_copy, NULL);
    ok = word == -1 && errno == EIO;
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return ok ? 0 : 1;
}

/**
 * Run as the copy named by the argument `child`, `plain` or `xonly`, or with
 * no argument run every row and print the result.
 */
int main(int argc, char **argv)
{
    probe_args(argc, argv);
    if (probe_arg("ids", NULL) != NULL) {
        snprintf(ids_text, sizeof(ids_text), "ids=%s", probe_arg("ids", NULL));
        ids_arg = ids_text;
    }
    if (argc >= 2 && strcmp(argv[1], "child") == 0) {
        return run_child();
    }
    if (argc >= 2 && strcmp(argv[1], "plain") == 0) {
        return run_plain();
    }
    if (argc >= 2 && strcmp(argv[1], "xonly") == 0) {
        return run_xonly();
    }
    report_begin(report_case(environ, "guest.default.suidmusl"));
    report_plan("exec");
    report_plan("traced-root");
    report_plan("traced-user");
    report_plan("clone-fs");
    report_plan("xonly");
    report_plan("xonly-peek");
    if (exec_copy(SUID_COPY, "child", 0) != 0) {
        printf("SUIDMUSL FAIL (child status)\n");
        report_stop("child status");
        return 1;
    }
    report_held();
    if (exec_copy(SUID_COPY, "child", 2) != 0 || exec_copy(SUID_COPY, "plain", 1) != 0) {
        printf("SUIDMUSL FAIL (the exec traced by root)\n");
        report_stop("the exec traced by root");
        return 1;
    }
    report_held();
    if (as_user(traced_row) != 0) {
        printf("SUIDMUSL FAIL (the exec traced by uid 1000)\n");
        report_stop("the exec traced by uid 1000");
        return 1;
    }
    report_held();
    if (as_user(shared_row) != 0) {
        printf("SUIDMUSL FAIL (the exec whose directories uid 1000 shares)\n");
        report_stop("the exec whose directories uid 1000 shares");
        return 1;
    }
    report_held();
    if (exec_copy(XONLY_COPY, "xonly", 0) != 0) {
        printf("SUIDMUSL FAIL (the execute-only copy)\n");
        report_stop("the execute-only copy");
        return 1;
    }
    report_held();
    if (as_user(xonly_peek_row) != 0) {
        printf("SUIDMUSL FAIL (a uid 1000 tracer read the execute-only copy)\n");
        report_stop("a uid 1000 tracer read the execute-only copy");
        return 1;
    }
    report_held();
    report_end();
    printf("SUIDMUSL OK\n");
    return 0;
}
