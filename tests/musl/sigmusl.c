/**
 * sigmusl: check signal delivery through the ported musl, end to end.
 *
 * It checks four things. First, a plain SIGUSR1 handler installed with
 * sigaction and no flags runs when the signal is raised to the process, and
 * control resumes after it. musl gives such a handler the restorer
 * `__restore`, which makes the legacy sigreturn (119) on i386; x86-64 has no
 * legacy sigreturn, and there musl's `__restore_rt` makes rt_sigreturn (15).
 * Second, a signal blocked with sigprocmask stays pending instead of running,
 * and is delivered once unblocked, and one set may be both the mask to block
 * and the place of the old mask. Third, the default action terminates: a
 * child that calls abort with no handler is reaped as killed by SIGABRT.
 * Fourth, an SA_SIGINFO handler finds the interrupted context in Linux's
 * layout: the code selector the program runs with and a stack pointer in the
 * saved registers,
 * the floating-point state's address, the mask from before the handler, and a
 * siginfo with the code of raise's tkill and the sender's pid. A handler that
 * finds the user code selector, the stack pointer or the floating-point state
 * missing prints the context and ends the program itself, since a return
 * through that frame would restore no registers and fault before any report.
 *
 * "SIGMUSL OK" means each of these worked through libc: sigaction, the signal
 * mask, delivery on the return from a system call, musl's restorer, raise and
 * abort, and the signal encoding of the wait status. A "SIGMUSL FAIL" line
 * names the step that failed, and the program exits 1. It is linked
 * statically against the ported musl; see `tests/musl/build.sh`.
 *
 * Writes etude's report records (../probe_report.h) for the case ETUDE_CASE
 * names, an assertion for each check, in `check_ids`; a failure leaves the
 * checks after it not run. A handler that ends the program fails `ucontext`
 * and leaves the two checks of the siginfo before it not run.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <ucontext.h>

#include "../probe_report.h"

/*
 * The saved registers a handler checks, by each architecture's index into
 * gregs: the code segment, which on x86-64 is the low 16 bits of the word
 * that also has gs and fs, and the stack pointer. The selector is compared
 * with the one the program runs with, since it depends on the kernel: an
 * i386 program has 0x1B on Rach2's i686 kernel, 0x73 on Linux's i386 kernel
 * and 0x23, __USER32_CS, on an x86-64 kernel of either.
 */
#if defined __x86_64__
#define CTX_CS  REG_CSGSFS
#define CTX_SP  REG_RSP
#define SP_NAME "rsp"
#else
#define CTX_CS  REG_CS
#define CTX_SP  REG_ESP
#define SP_NAME "esp"
#endif

/* The checks, one assertion each, in the order the program makes them. */
#define CHECKS 15

static const char *const check_ids[CHECKS] = {"sigaction",
                                              "raise",
                                              "handler-ran",
                                              "block",
                                              "held-while-blocked",
                                              "unblock",
                                              "delivered-on-unblock",
                                              "mask-in-place",
                                              "fork",
                                              "waitpid",
                                              "sigabrt",
                                              "siginfo-sigaction",
                                              "siginfo-delivery",
                                              "siginfo-code",
                                              "ucontext"};

/* What the handlers saw; context_cs is the low 16 bits of the saved CS. */
static volatile sig_atomic_t handler_ran;
static volatile sig_atomic_t handler_sig;
static volatile sig_atomic_t info_signo;
static volatile sig_atomic_t info_code;
static volatile sig_atomic_t info_pid;
static volatile unsigned long context_cs;
static volatile unsigned long context_esp;
static volatile unsigned long context_fpregs;
static volatile int context_mask_has_usr1;

/* The code selector the program runs with, which a saved context holds. */
static unsigned long user_cs;

/** The code selector the caller runs with. */
static unsigned long running_cs(void)
{
    unsigned short cs;

    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    return cs;
}

/** Record delivery to the plain handler. */
static void usr1_handler(int sig)
{
    handler_ran = 1;
    handler_sig = sig;
}

/**
 * Write the context's report with write(2), as `run_context` prints it, and
 * end the program with status 1. The handler calls it for a frame it cannot
 * return through.
 */
static void context_fail(void)
{
    char line[128];
    int n =
        snprintf(line, sizeof(line),
                 "SIGMUSL FAIL: ucontext cs=0x%lx " SP_NAME "=0x%lx fpregs=0x%lx usr1-masked=%d\n",
                 context_cs, context_esp, context_fpregs, context_mask_has_usr1);

    if (n > 0) {
        (void)write(1, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
    }
    report_notrun("siginfo-delivery", "the handler ended the program");
    report_notrun("siginfo-code", "the handler ended the program");
    report_fail("ucontext", "the context lacks the user code selector, stack pointer or FP state");
    report_end();
    _exit(1);
}

/**
 * Record the siginfo and the parts of the context the kernel fills, and end
 * the program with the report when the registers a return restores are not
 * there.
 */
static void info_handler(int sig, siginfo_t *info, void *context)
{
    const ucontext_t *uc = context;

    handler_ran = 1;
    handler_sig = sig;
    info_signo = info->si_signo;
    info_code = info->si_code;
    info_pid = info->si_pid;
    context_cs = (unsigned long)uc->uc_mcontext.gregs[CTX_CS] & 0xFFFFu;
    context_esp = (unsigned long)uc->uc_mcontext.gregs[CTX_SP];
    context_fpregs = (unsigned long)uc->uc_mcontext.fpregs;
    context_mask_has_usr1 = sigismember(&uc->uc_sigmask, SIGUSR1);
    if (context_cs != user_cs || context_esp == 0 || context_fpregs == 0) {
        context_fail();
    }
}

/**
 * Check musl's SA_SIGINFO arguments and the return through `__restore_rt`.
 * Returns 0, or 1 after the failure is printed.
 */
static int run_context(void)
{
    struct sigaction sa = {0};

    user_cs = running_cs();
    sa.sa_sigaction = info_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("SIGMUSL FAIL: sigaction siginfo\n");
        report_stop("sigaction siginfo");
        return 1;
    }
    report_held();
    handler_ran = 0;
    handler_sig = 0;
    if (raise(SIGUSR1) != 0 || handler_ran != 1 || handler_sig != SIGUSR1 ||
        info_signo != SIGUSR1) {
        printf("SIGMUSL FAIL: siginfo delivery\n");
        report_stop("siginfo delivery");
        return 1;
    }
    report_held();
    /* raise() is tkill on the caller, so the siginfo says SI_TKILL (-6). */
    if (info_code != -6 || info_pid != getpid()) {
        printf("SIGMUSL FAIL: siginfo code=%d pid=%d\n", (int)info_code, (int)info_pid);
        report_stop("the siginfo code is not SI_TKILL or its pid not the sender's");
        return 1;
    }
    report_held();
    if (context_cs != user_cs || context_esp == 0 || context_fpregs == 0 || context_mask_has_usr1) {
        printf("SIGMUSL FAIL: ucontext cs=0x%lx " SP_NAME "=0x%lx fpregs=0x%lx usr1-masked=%d\n",
               context_cs, context_esp, context_fpregs, context_mask_has_usr1);
        report_stop("the ucontext selector, stack pointer, FP state or mask is wrong");
        return 1;
    }
    report_held();
    return 0;
}

/** Begin the report of the case ETUDE_CASE names, and plan its checks. */
static void begin_report(void)
{
    int i;

    report_begin(report_case(environ, "guest.default.sigmusl"));
    for (i = 0; i < CHECKS; i++) {
        report_plan(check_ids[i]);
    }
}

/** Check the mask: SIGUSR1, whose handler is installed, waits while it is
 * blocked and runs once it is not, and one set serves as the new mask and as
 * the place of the old one. Return 0 when all of it held. */
static int run_mask(void)
{
    sigset_t mask;

    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) {
        printf("SIGMUSL FAIL: sigprocmask block\n");
        report_stop("sigprocmask block");
        return 1;
    }
    report_held();
    handler_ran = 0;
    handler_sig = 0;
    raise(SIGUSR1);
    if (handler_ran != 0) {
        printf("SIGMUSL FAIL: blocked signal delivered\n");
        report_stop("blocked signal delivered");
        return 1;
    }
    report_held();
    if (sigprocmask(SIG_UNBLOCK, &mask, NULL) != 0) {
        printf("SIGMUSL FAIL: sigprocmask unblock\n");
        report_stop("sigprocmask unblock");
        return 1;
    }
    report_held();
    if (handler_ran != 1 || handler_sig != SIGUSR1) {
        printf("SIGMUSL FAIL: pending signal not delivered on unblock (ran=%d sig=%d)\n",
               (int)handler_ran, (int)handler_sig);
        report_stop("pending signal not delivered on unblock");
        return 1;
    }
    report_held();

    /* The new mask is read before the old one is written over it. */
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &mask, &mask) != 0 || sigismember(&mask, SIGUSR2) ||
        sigprocmask(SIG_SETMASK, &mask, &mask) != 0 || !sigismember(&mask, SIGUSR2)) {
        printf("SIGMUSL FAIL: one set as the new mask and the old\n");
        report_stop("one set as the new mask and the old");
        return 1;
    }
    report_held();
    return 0;
}

/** Check delivery, masking, termination and the full context argument. */
int main(void)
{
    struct sigaction sa;
    pid_t pid;
    int status = 0;

    begin_report();

    /* Handler runs on a raised signal, and control resumes after it. */
    sa.sa_handler = usr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("SIGMUSL FAIL: sigaction\n");
        report_stop("sigaction");
        return 1;
    }
    report_held();

    handler_ran = 0;
    handler_sig = 0;
    if (raise(SIGUSR1) != 0) {
        printf("SIGMUSL FAIL: raise\n");
        report_stop("raise");
        return 1;
    }
    report_held();
    if (handler_ran != 1 || handler_sig != SIGUSR1) {
        printf("SIGMUSL FAIL: handler did not run (ran=%d sig=%d)\n", (int)handler_ran,
               (int)handler_sig);
        report_stop("handler did not run");
        return 1;
    }
    report_held();

    if (run_mask() != 0) {
        return 1;
    }

    /* Default action terminates: an abort()ing child is killed by SIGABRT. */
    pid = fork();
    if (pid < 0) {
        printf("SIGMUSL FAIL: fork\n");
        report_stop("fork");
        return 1;
    }
    if (pid == 0) {
        abort();
        _exit(0); /* not reached */
    }
    report_held();

    if (waitpid(pid, &status, 0) != pid) {
        printf("SIGMUSL FAIL: waitpid\n");
        report_stop("waitpid");
        return 1;
    }
    report_held();
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
        printf("SIGMUSL FAIL: child not killed by SIGABRT (status=0x%x)\n", status);
        report_stop("child not killed by SIGABRT");
        return 1;
    }
    report_held();

    if (run_context() != 0) {
        return 1;
    }
    report_end();
    printf("SIGMUSL OK (handler ran for sig %d, child killed by SIGABRT %d, context %u bytes)\n",
           handler_sig, SIGABRT, (unsigned)sizeof(ucontext_t));
    return 0;
}
