/**
 * fpuprobe: the floating-point state of a process, proved from user space.
 *
 * `fpuprobe`: the parent and a forked child each keep their own values in
 * `st(0)`, `st(1)` and `xmm0` to `xmm7`, or to `xmm15` on x86-64, a control
 * word with the rounding mode set to round down, and an MXCSR with
 * flush-to-zero set, and each checks them again and again for half a second
 * while yielding to the other and being preempted by the timer. Then the parent
 * raises a signal whose handler must start with the initial state, clobbers
 * everything it can reach, raises a second signal from inside the first, and
 * returns; the values must be as they were before the signal. A child then sets
 * the same state, and the direction, nested task and alignment check flags,
 * and executes this program with `reset`, which must find the initial state:
 * control word 0x37F, every register tagged empty, MXCSR 0x1F80, the three
 * flags clear.
 * Last, a child's handler sets a reserved bit of MXCSR in the frame the kernel
 * built on its stack and returns through it; the kernel must refuse the
 * frame and the child must die of SIGSEGV.
 *
 * `fpuprobe x87`, for a boot with `rach2.nofxsr`, which only the i686 kernel
 * takes: the same without the XMM registers and MXCSR, since an SSE
 * instruction is an invalid opcode there, and without the damaged frame,
 * since the x87 image has no bit a load can fault on.
 *
 * On x86-64 the probe's own code is compiled to use the general registers
 * alone, so that nothing but the rows' assembly touches an XMM register.
 *
 * The report's branch `save` is the path by which the kernel saves the
 * state, as the probe sees it: xsave where `cpuid` reports OSXSAVE, and
 * otherwise fxsave where a forked child can execute an SSE instruction and
 * fnsave where the instruction kills it with SIGILL. `fpuprobe x87` must
 * find fnsave, and the other modes another path.
 *
 * The child executes this program by the absolute path it was started by,
 * as a native run starts it (probe_args.h), and by /fpuprobe, its path on
 * the test image, when it was started by a name that is not absolute. The
 * mode is the first argument without `=`.
 *
 * Writes etude's report records (probe_report.h) for the case ETUDE_CASE
 * names, guest.fpu.fpuprobe without it, and beside them "FPUPROBE OK" with
 * exit status 0, or "FPUPROBE FAIL: " and the reason with exit status 1. A
 * failed check ends the probe: its assertion fails, those after it are not
 * run, and the report ends.
 */

#include "probe.h"
#include "probe_args.h"
#include "probe_report.h"

#if defined __x86_64__
#pragma GCC target("general-regs-only")
#define NXMM 16
#else
#define NXMM 8
#endif

#define SIGSEGV     11
#define SIGUSR1     10
#define SIGUSR2     12
#define SA_SIGINFO  0x00000004u
#define SA_RESTORER 0x04000000u

struct k_sigaction {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    unsigned mask[2];
};

/** End the process with `status`; it does not return. */
static void sys_exit(int status)
{
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/** Write `s` and a newline to standard output. */
static void puts(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
    syscall3(SYS_WRITE, 1, (long)"\n", 1);
}

/** Print "FPUPROBE FAIL: " and `why`, report it, and exit 1. */
static void fail(const char *why)
{
    syscall3(SYS_WRITE, 1, (long)"FPUPROBE FAIL: ", 15);
    puts(why);
    report_stop(why);
    sys_exit(1);
}

struct timeval {
    long sec;
    long usec;
};

/** The time of day in milliseconds, modulo 2^32. */
static unsigned now_ms(void)
{
    struct timeval tv;
    syscall2(SYS_GETTIMEOFDAY, (long)&tv, 0);
    return (unsigned)tv.sec * 1000u + (unsigned)tv.usec / 1000u;
}

/* 0 for `fpuprobe x87` and `reset-x87`, which run no SSE instruction. */
static int with_sse = 1;

/** The x87 control word. */
static unsigned read_cw(void)
{
    unsigned short w = 0;

    __asm__ __volatile__("fnstcw %0" : "=m"(w));
    return w;
}

/** The MXCSR register. */
static unsigned read_mxcsr(void)
{
    unsigned m = 0;

    __asm__ __volatile__("stmxcsr %0" : "=m"(m));
    return m;
}

/* One process's values: two doubles for the x87 stack and a row of four
 * words for each XMM register, all derived from a seed. */
struct values {
    unsigned st0[2];
    unsigned st1[2];
    unsigned xmm[NXMM][4];
};

/** Fill `v` with values derived from `seed`. */
static void make_values(struct values *v, unsigned seed)
{
    int i, j;

    v->st0[0] = seed * 0x9E3779B1u;
    v->st0[1] = 0x40000000u | (seed & 0xFFFFu);
    v->st1[0] = ~seed;
    v->st1[1] = 0x40100000u | ((seed * 7u) & 0xFFFFu);
    for (i = 0; i < NXMM; i++) {
        for (j = 0; j < 4; j++) {
            v->xmm[i][j] = seed * 0x01000193u + (unsigned)(i * 4 + j) * 0x100001B3u;
        }
    }
}

#define CW_ROUND_DOWN 0x077Fu /* the initial 0x37F with RC = 01 */
#define CW_INITIAL    0x037Fu
#define MXCSR_INITIAL 0x1F80u
#define MXCSR_FLUSH   0x9F80u /* the initial with FZ set */

/** Reset the x87 unit, load the control word `cw` and push st(1) and st(0)
 * of `v`; with SSE, load `mxcsr` and the XMM registers of `v` too. */
static void load_values(const struct values *v, unsigned cw, unsigned mxcsr)
{
    unsigned short w = (unsigned short)cw;

    __asm__ __volatile__("fninit; fldcw %0" : : "m"(w));
    __asm__ __volatile__("fldl %0; fldl %1" : : "m"(v->st1), "m"(v->st0));
    if (with_sse) {
        __asm__ __volatile__("ldmxcsr %0" : : "m"(mxcsr));
        __asm__ __volatile__(
            "movups %0, %%xmm0; movups %1, %%xmm1; movups %2, %%xmm2; movups %3, %%xmm3"
            :
            : "m"(v->xmm[0]), "m"(v->xmm[1]), "m"(v->xmm[2]), "m"(v->xmm[3]));
        __asm__ __volatile__(
            "movups %0, %%xmm4; movups %1, %%xmm5; movups %2, %%xmm6; movups %3, %%xmm7"
            :
            : "m"(v->xmm[4]), "m"(v->xmm[5]), "m"(v->xmm[6]), "m"(v->xmm[7]));
#if defined __x86_64__
        __asm__ __volatile__(
            "movups %0, %%xmm8; movups %1, %%xmm9; movups %2, %%xmm10; movups %3, %%xmm11"
            :
            : "m"(v->xmm[8]), "m"(v->xmm[9]), "m"(v->xmm[10]), "m"(v->xmm[11]));
        __asm__ __volatile__(
            "movups %0, %%xmm12; movups %1, %%xmm13; movups %2, %%xmm14; movups %3, %%xmm15"
            :
            : "m"(v->xmm[12]), "m"(v->xmm[13]), "m"(v->xmm[14]), "m"(v->xmm[15]));
#endif
    }
}

/** The values in the registers, read without changing them: the x87 stack
 * is stored and loaded back, so the tags stay as they were. `*mxcsr` is 0
 * without SSE. */
static void read_values(struct values *v, unsigned *cw, unsigned *mxcsr)
{
    unsigned short w = 0;
    unsigned m = 0;

    __asm__ __volatile__("fnstcw %0" : "=m"(w));
    __asm__ __volatile__("fstpl %0; fstpl %1; fldl %1; fldl %0" : "=m"(v->st0), "=m"(v->st1));
    *cw = w;
    if (with_sse) {
        __asm__ __volatile__("stmxcsr %0" : "=m"(m));
        __asm__ __volatile__(
            "movups %%xmm0, %0; movups %%xmm1, %1; movups %%xmm2, %2; movups %%xmm3, %3"
            : "=m"(v->xmm[0]), "=m"(v->xmm[1]), "=m"(v->xmm[2]), "=m"(v->xmm[3]));
        __asm__ __volatile__(
            "movups %%xmm4, %0; movups %%xmm5, %1; movups %%xmm6, %2; movups %%xmm7, %3"
            : "=m"(v->xmm[4]), "=m"(v->xmm[5]), "=m"(v->xmm[6]), "=m"(v->xmm[7]));
#if defined __x86_64__
        __asm__ __volatile__(
            "movups %%xmm8, %0; movups %%xmm9, %1; movups %%xmm10, %2; movups %%xmm11, %3"
            : "=m"(v->xmm[8]), "=m"(v->xmm[9]), "=m"(v->xmm[10]), "=m"(v->xmm[11]));
        __asm__ __volatile__(
            "movups %%xmm12, %0; movups %%xmm13, %1; movups %%xmm14, %2; movups %%xmm15, %3"
            : "=m"(v->xmm[12]), "=m"(v->xmm[13]), "=m"(v->xmm[14]), "=m"(v->xmm[15]));
#endif
    }
    *mxcsr = m;
}

/** Compare the registers with `want`, `cw` and `mxcsr`: NULL when they
 * agree, else the name of the first that differs. */
static const char *compare(const struct values *want, unsigned cw, unsigned mxcsr)
{
    struct values got;
    unsigned got_cw, got_mxcsr;
    int i, j;

    read_values(&got, &got_cw, &got_mxcsr);
    if (got_cw != cw) {
        return "the control word";
    }
    if (got.st0[0] != want->st0[0] || got.st0[1] != want->st0[1]) {
        return "st(0)";
    }
    if (got.st1[0] != want->st1[0] || got.st1[1] != want->st1[1]) {
        return "st(1)";
    }
    if (with_sse) {
        if (got_mxcsr != mxcsr) {
            return "MXCSR";
        }
        for (i = 0; i < NXMM; i++) {
            for (j = 0; j < 4; j++) {
                if (got.xmm[i][j] != want->xmm[i][j]) {
                    return "an XMM register";
                }
            }
        }
    }
    return 0;
}

/** Check for `ms` milliseconds while yielding, so the other process runs
 * between checks and the timer preempts the spins. Returns the first
 * failure, or NULL. */
static const char *hold(const struct values *v, unsigned cw, unsigned mxcsr, unsigned ms)
{
    unsigned start = now_ms();
    const char *why;
    volatile unsigned spin;

    while (now_ms() - start < ms) {
        why = compare(v, cw, mxcsr);
        if (why) {
            return why;
        }
        syscall1(SYS_SCHED_YIELD, 0);
        for (spin = 0; spin < 20000u; spin++) {
        }
    }
    return 0;
}

extern void sig_restorer(void);
PROBE_RT_RESTORER(sig_restorer);

/** Install `h` for `signo` with SA_SIGINFO and the restorer; fail when the
 * call fails. */
static void install(int signo, void (*h)(int))
{
    struct k_sigaction ka;

    ka.handler = h;
    /* SA_SIGINFO asks for the rt frame, which the restorer returns from. */
    ka.flags = SA_SIGINFO | SA_RESTORER;
    ka.restorer = sig_restorer;
    ka.mask[0] = 0;
    ka.mask[1] = 0;
    if (syscall4(SYS_RT_SIGACTION, signo, (long)&ka, 0, 8) != 0) {
        fail("rt_sigaction");
    }
}

static volatile int handlers_ran;
static volatile const char *handler_fault;

/** A handler: it records a fault in `handler_fault` unless it starts with
 * the initial state, and leaves behind values the interrupted code must not
 * see. For SIGUSR1 it raises SIGUSR2 from inside and checks that its own
 * values come back. */
static void clobber_handler(int sig)
{
    struct values junk;

    if (read_cw() != CW_INITIAL) {
        handler_fault = "the handler did not start with the initial control word";
    }
    if (with_sse && read_mxcsr() != MXCSR_INITIAL) {
        handler_fault = "the handler did not start with the initial MXCSR";
    }
    make_values(&junk, 0xDEAD0000u + (unsigned)sig);
    load_values(&junk, 0x0F7Fu, 0x7F80u);
    handlers_ran++;
    if (sig == SIGUSR1) {
        syscall2(SYS_KILL, syscall1(SYS_GETPID, 0), SIGUSR2);
        /* The inner handler returned, and the outer one's values are back. */
        if (compare(&junk, 0x0F7Fu, 0x7F80u)) {
            handler_fault = "the outer handler did not get its state back from the inner one";
        }
    }
}

static int damage_pipe[2];

#if defined __x86_64__
/**
 * Damage MXCSR in the saved floating-point image.
 *
 * The handler of an SA_SIGINFO signal is given the ucontext as its third
 * argument. Its `uc_mcontext` starts 40 bytes in, and its `fpstate` word,
 * 184 bytes further, is the address of the `_fpstate_64`, the `fxsave64`
 * image, with MXCSR 24 bytes into it. A byte goes down the pipe after the
 * write, so that the parent counts the child's SIGSEGV only once the frame
 * was damaged.
 */
static void damage_siginfo_handler(int sig, void *info, void *ucontext)
{
    unsigned char *uc = ucontext;
    unsigned char *fpstate = *(unsigned char **)(uc + 40 + 184);
    unsigned mxcsr;
    int k;

    (void)sig;
    (void)info;
    for (k = 0; k < 4; k++) {
        ((unsigned char *)&mxcsr)[k] = fpstate[24 + k];
    }
    mxcsr |= 0x80000000u;
    for (k = 0; k < 4; k++) {
        fpstate[24 + k] = ((unsigned char *)&mxcsr)[k];
    }
    syscall3(SYS_WRITE, damage_pipe[1], (long)"d", 1);
}

/* The handler as install takes it; its SA_SIGINFO call passes the other two
 * arguments in RSI and RDX. */
#define damage_handler ((void (*)(int))(void (*)(void))damage_siginfo_handler)
#else
/**
 * Damage MXCSR in the saved floating-point image.
 *
 * The frame the kernel built starts where the handler's stack pointer was
 * at entry, which is one word above the saved frame pointer. It is Linux's
 * rt frame: the return address, the signal number, the siginfo and ucontext
 * pointers, the 128-byte siginfo, and the ucontext at byte 144. The
 * ucontext's `uc_mcontext` starts 20 bytes in, and its `fpstate` word, 76
 * bytes further, is the address of the `_fpstate_32`, whose `fxsave`
 * image starts at byte 112 with MXCSR 24 bytes into it. A byte goes down the
 * pipe after the write, so that the parent counts the child's SIGSEGV only
 * once the frame was damaged.
 */
static void damage_handler(int sig)
{
    unsigned char *frame = (unsigned char *)((unsigned *)__builtin_frame_address(0) + 1);
    unsigned char *uc = *(unsigned char **)(frame + 12);
    unsigned char *fpstate;
    unsigned mxcsr;
    int k;

    (void)sig;
    if (uc != frame + 144) {
        puts("FPUPROBE FAIL: the ucontext is not where Linux's rt frame puts it");
        sys_exit(1);
    }
    fpstate = *(unsigned char **)(uc + 20 + 76);
    for (k = 0; k < 4; k++) {
        ((unsigned char *)&mxcsr)[k] = fpstate[112 + 24 + k];
    }
    mxcsr |= 0x80000000u;
    for (k = 0; k < 4; k++) {
        fpstate[112 + 24 + k] = ((unsigned char *)&mxcsr)[k];
    }
    syscall3(SYS_WRITE, damage_pipe[1], (long)"d", 1);
}
#endif

/** The parent and a forked child start with the parent's state, then each
 * keeps its own for half a second of switches between them. */
static void run_switches(void)
{
    struct values mine, before;
    int pid, status;
    const char *why;

    /* Both sides of the fork have the parent's state before either loads. */
    make_values(&before, 0x0F0Fu);
    load_values(&before, CW_ROUND_DOWN, MXCSR_FLUSH);
    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork");
    }
    why = compare(&before, CW_ROUND_DOWN, MXCSR_FLUSH);
    if (why) {
        syscall3(SYS_WRITE, 1, (long)"FPUPROBE FAIL: across fork: ", 28);
        puts(why);
        sys_exit(1);
    }
    make_values(&mine, pid == 0 ? 0x1111u : 0x2222u);
    load_values(&mine, CW_ROUND_DOWN, MXCSR_FLUSH);
    why = hold(&mine, CW_ROUND_DOWN, MXCSR_FLUSH, 500u);
    if (pid == 0) {
        if (why) {
            syscall3(SYS_WRITE, 1, (long)"FPUPROBE FAIL: the child lost ", 30);
            puts(why);
            sys_exit(1);
        }
        sys_exit(0);
    }
    if (why) {
        syscall3(SYS_WRITE, 1, (long)"FPUPROBE FAIL: the parent lost ", 31);
        puts(why);
        sys_exit(1);
    }
    if (syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid || status != 0) {
        fail("the child's state across switches");
    }
}

/** A signal and a nested one, each of whose handlers starts with the
 * initial state and clobbers it; the probe's state is back afterwards. */
static void run_signals(void)
{
    struct values mine;
    const char *why;

    install(SIGUSR1, clobber_handler);
    install(SIGUSR2, clobber_handler);
    make_values(&mine, 0x3333u);
    load_values(&mine, CW_ROUND_DOWN, MXCSR_FLUSH);
    syscall2(SYS_KILL, syscall1(SYS_GETPID, 0), SIGUSR1);
    if (handlers_ran != 2) {
        fail("the nested handler did not run");
    }
    if (handler_fault) {
        fail((const char *)handler_fault);
    }
    why = compare(&mine, CW_ROUND_DOWN, MXCSR_FLUSH);
    if (why) {
        syscall3(SYS_WRITE, 1, (long)"FPUPROBE FAIL: after the signal: ", 33);
        puts(why);
        sys_exit(1);
    }
}

/* The flags of the flags register that execve must not hand on: DF, NT, AC. */
#define FLAGS_LEFT 0x44400ul

/** Set FLAGS_LEFT and execute `path` with `argv` and no environment. The
 * flags are set by the instruction before the call, since the compiler's code
 * may not run with them; it returns, with them clear, when the exec fails. */
static void exec_with_flags(const char *path, char **argv)
{
    long r = SYS_EXECVE;

#if defined __x86_64__
    __asm__ __volatile__("leaq -128(%%rsp), %%rsp\n\t" /* past the red zone */
                         "pushfq\n\t"
                         "orq %4, (%%rsp)\n\t"
                         "popfq\n\t"
                         "syscall\n\t"
                         "pushq $2\n\t"
                         "popfq\n\t"
                         "leaq 128(%%rsp), %%rsp"
                         : "+a"(r)
                         : "D"(path), "S"(argv), "d"(0l), "i"(FLAGS_LEFT)
                         : "rcx", "r11", "memory", "cc");
#else
    __asm__ __volatile__("pushfl\n\t"
                         "orl %4, (%%esp)\n\t"
                         "popfl\n\t"
                         "int $0x80\n\t"
                         "pushl $2\n\t"
                         "popfl"
                         : "+a"(r)
                         : "b"(path), "c"(argv), "d"(0l), "i"(FLAGS_LEFT)
                         : "memory", "cc");
#endif
}

/** The flags register. */
static unsigned long read_flags(void)
{
    unsigned long f;

#if defined __x86_64__
    __asm__ __volatile__("leaq -128(%%rsp), %%rsp; pushfq; popq %0; leaq 128(%%rsp), %%rsp"
                         : "=r"(f));
#else
    __asm__ __volatile__("pushfl; popl %0" : "=r"(f));
#endif
    return f;
}

/** A child sets the state and FLAGS_LEFT and executes this program, /fpuprobe
 * on the test image, with `reset` or `reset-x87`, which must exit 0; it exits 2
 * when the exec fails. */
static void run_exec(void)
{
    struct values mine;
    int pid, status;

    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork for exec");
    }
    if (pid == 0) {
        char *argv[3];

        make_values(&mine, 0x4444u);
        load_values(&mine, CW_ROUND_DOWN, MXCSR_FLUSH);
        argv[0] = (char *)"fpuprobe";
        argv[1] = (char *)(with_sse ? "reset" : "reset-x87");
        argv[2] = 0;
        exec_with_flags(probe_self("/fpuprobe"), argv);
        sys_exit(2);
    }
    if (syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid || status != 0) {
        fail("exec did not reset the state");
    }
}

static unsigned char env[28]; /* what fnstenv writes: the x87 environment */

/** The `reset` run after the exec: exit 0 when the state is a fresh image's,
 * the initial control word, an empty stack (the tag word all ones through
 * fnstenv), with SSE the initial MXCSR, and FLAGS_LEFT clear; 3, 4, 5 or 6 for
 * the first that differs. */
static void run_reset(void)
{
    unsigned short cw, tags;

    __asm__ __volatile__("fnstenv %0" : "=m"(env));
    cw = (unsigned short)(env[0] | (env[1] << 8));
    tags = (unsigned short)(env[8] | (env[9] << 8));
    if (cw != CW_INITIAL) {
        sys_exit(3);
    }
    if (tags != 0xFFFFu) {
        sys_exit(4);
    }
    if (with_sse && read_mxcsr() != MXCSR_INITIAL) {
        sys_exit(5);
    }
    if ((read_flags() & FLAGS_LEFT) != 0) {
        sys_exit(6);
    }
    sys_exit(0);
}

/** A child whose handler damages MXCSR in its frame dies of SIGSEGV when the
 * handler returns. */
static void run_damaged(void)
{
    int pid, status;
    char byte = 0;

    if (syscall1(SYS_PIPE, (long)damage_pipe) != 0) {
        fail("pipe for the damaged frame");
    }
    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork for the damaged frame");
    }
    if (pid == 0) {
        install(SIGUSR1, damage_handler);
        syscall2(SYS_KILL, syscall1(SYS_GETPID, 0), SIGUSR1);
        puts("FPUPROBE FAIL: the damaged frame was restored");
        sys_exit(6);
    }
    if (syscall3(SYS_READ, damage_pipe[0], (long)&byte, 1) != 1 || byte != 'd') {
        fail("the handler did not report the frame damaged");
    }
    if (syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid) {
        fail("waitpid for the damaged frame");
    }
    if ((status & 0x7F) != SIGSEGV) {
        fail("the damaged frame did not kill the child with SIGSEGV");
    }
}

#define SIGILL 4

/* The paths by which the kernel saves the state, by the names of the
 * report's alternatives. */
enum { SAVE_XSAVE, SAVE_FXSAVE, SAVE_FNSAVE };
static const char *const save_names[] = {"xsave", "fxsave", "fnsave"};

/**
 * The path by which the kernel saves the state, as user space sees it:
 * XSAVE where `cpuid` reports OSXSAVE; otherwise FXSAVE when a forked child
 * executes an SSE instruction and exits, and FNSAVE when the instruction
 * kills it with SIGILL, since the kernel left SSE off.
 */
static int save_path(void)
{
    unsigned a = 1, b, c = 0, d;
    int pid, status;

    __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if ((c >> 27) & 1u) {
        return SAVE_XSAVE;
    }
    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork for the SSE instruction");
    }
    if (pid == 0) {
        __asm__ __volatile__("xorps %%xmm0, %%xmm0" : : : "memory");
        sys_exit(0);
    }
    if (syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid) {
        fail("waitpid for the SSE instruction");
    }
    if (status == 0) {
        return SAVE_FXSAVE;
    }
    if ((status & 0x7F) != SIGILL) {
        fail("the SSE instruction's child ended neither by exit nor by SIGILL");
    }
    return SAVE_FNSAVE;
}

/** Plan the rows, then report the save path, which `fpuprobe x87` requires
 * to be fnsave and the other modes not. */
static void decide(void)
{
    int path;

    if (!with_sse) {
        report_plan("x87-only");
    }
    report_plan("switches");
    report_plan("signals");
    report_plan("exec");
    if (with_sse) {
        report_plan("damaged");
    }
    path = save_path();
    report_branch("save", save_names[path]);
    if (!with_sse) {
        if (path != SAVE_FNSAVE) {
            fail("an SSE instruction ran where the kernel saves the x87 state alone");
        }
        report_held();
    } else if (path == SAVE_FNSAVE) {
        fail("an SSE instruction is an invalid opcode");
    }
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** The probe, entered with `sp` at argc: `run_reset` when the mode begins
 * with 'r', without SSE for `reset-x87`; otherwise the branch and the rows
 * in order, without SSE when the mode begins with 'x'. */
void probe_main(unsigned long *sp)
{
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    const char *mode;

    probe_args(argc, argv);
    mode = probe_word(1);
    if (mode != 0 && mode[0] == 'r') {
        with_sse = mode[5] == '\0';
        run_reset();
    }
    if (mode != 0 && mode[0] == 'x') {
        with_sse = 0;
    }
    report_begin(report_case(argv + argc + 1, "guest.fpu.fpuprobe"));
    decide();
    run_switches();
    report_held();
    run_signals();
    report_held();
    run_exec();
    report_held();
    if (with_sse) {
        run_damaged();
        report_held();
    }
    report_end();
    puts("FPUPROBE OK");
    sys_exit(0);
}
