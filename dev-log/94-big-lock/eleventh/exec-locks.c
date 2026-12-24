/*
 * exec-locks.c: the two locks of an execve, cred_guard_mutex and
 * exec_update_lock, beside every call that takes them, as the init of a guest.
 *
 * First one thread takes each once, so that the lock checker's kernel sees
 * their order: kcmp of a registration in an epoll set, a wait on that set into
 * fresh pages of files on tmpfs, ext2 and KRFFS, and each file and link of
 * /proc/PID. Then three threads call execve on a file with no image, which
 * takes the guard and fails after it, beside a timer's signals and filters for
 * all threads: none may answer EINTR. Last, a process runs one program after
 * the other while three readers ask all of its /proc/PID and a tracer attaches
 * and lets go. timers-graphics/guest.sh boots it, with com1.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>

struct sock_filter { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct sock_fprog { unsigned short len; struct sock_filter *filter; };
#define SECCOMP_RET_ALLOW 0x7fff0000u
#define SECCOMP_SET_MODE_FILTER 1
#define SECCOMP_FILTER_FLAG_TSYNC 1
struct slot { uint32_t efd, tfd, toff; };
static volatile long n_eintr, n_enoexec, n_other, n_alarm, n_tsync, n_tsync_bad;
static volatile int stop;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static long kcmp(pid_t a, pid_t b, int type, unsigned long x, unsigned long y)
{
    return syscall(SYS_kcmp, a, b, type, x, y);
}
/* Every question of the process `p` whose descriptor 3 is a file and 4 a pipe. */
static int ask(pid_t p, long *got)
{
    static const char *const files[] = {"maps", "smaps", "numa_maps", "auxv", "environ", "stat", "syscall",
        "wchan", "mem", "stack", "io", "status", "cmdline", "mountinfo", "fdinfo/3", "task"};
    static const char *const links[] = {"exe", "cwd", "root", "fd/3", "fd/4", "ns/mnt", "ns/pid", "ns/user"};
    static const char *const walks[] = {"cwd/", "root/sbin/init", "root/tmp", "cwd/.."};
    char path[96], buf[4096];
    struct stat st;
    struct iovec me, it;
    unsigned i;
    int fd, bad = 0, pidfd;
    void *head;
    size_t len;

    for (i = 0; i < sizeof files / sizeof *files; i++) {
        sprintf(path, "/proc/%d/%s", p, files[i]);
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
            if (read(fd, buf, sizeof buf) > 0) ++*got;
            close(fd);
        }
    }
    for (i = 0; i < sizeof links / sizeof *links; i++) {
        sprintf(path, "/proc/%d/%s", p, links[i]);
        if (readlink(path, buf, sizeof buf) > 0) ++*got;
        if (stat(path, &st) == 0) ++*got;
        lstat(path, &st);
        access(path, R_OK);
        utimensat(AT_FDCWD, path, NULL, 0);
        if (i == 3) { chmod(path, 0644); chown(path, 0, 0); truncate(path, 5); }
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) { ++*got; close(fd); }
        fd = open(path, O_PATH);
        if (fd >= 0) { ++*got; close(fd); }
    }
    for (i = 0; i < sizeof walks / sizeof *walks; i++) {
        sprintf(path, "/proc/%d/%s", p, walks[i]);
        if (stat(path, &st) == 0) ++*got;
        fd = open(path, O_RDONLY);
        if (fd >= 0) { ++*got; close(fd); }
    }
    sprintf(path, "/proc/%d/cwd/made", p);
    fd = open(path, O_CREAT | O_RDWR, 0600);
    if (fd >= 0) close(fd);
    unlink(path);
    for (i = 0; i < 7; i++) if (kcmp(getpid(), p, i, 3, 3) >= 0) ++*got;
    if (kcmp(p, getpid(), 0, 3, 3) >= 0) ++*got;
    me.iov_base = buf; me.iov_len = 64; it.iov_base = (void *)&errno; it.iov_len = 64;
    if (syscall(SYS_process_vm_readv, p, &me, 1, &it, 1, 0) > 0) ++*got;
    if (syscall(SYS_get_robust_list, p, &head, &len) == 0) ++*got;
    pidfd = syscall(SYS_pidfd_open, p, 0);
    if (pidfd >= 0) {
        fd = syscall(SYS_pidfd_getfd, pidfd, 3, 0);
        if (fd >= 0) { ++*got; close(fd); }
        close(pidfd);
    }
    return bad;
}
/* The set of `p` has descriptor 4: asked by kcmp, then a wait whose answer goes
 * into fresh pages of a file on `dir`. */
static void sets(const char *dir)
{
    int ep = epoll_create1(0), pp[2], fd, k;
    struct epoll_event ev = {EPOLLIN, {0}}, *out;
    struct slot s;
    char path[64], other[64];
    pid_t c;
    long r1, r2;

    if (pipe(pp) != 0) return;
    write(pp[1], "x", 1);
    epoll_ctl(ep, EPOLL_CTL_ADD, pp[0], &ev);
    c = fork();
    if (c == 0) { pause(); _exit(0); }
    s.efd = ep; s.tfd = pp[0]; s.toff = 0;
    r1 = kcmp(getpid(), c, 7, pp[0], (unsigned long)&s);
    r2 = kcmp(c, getpid(), 7, pp[1], (unsigned long)&s);
    printf("set on %s: same %ld (0), other %ld (1..3)", dir, r1, r2);
    r1 = kcmp(getpid(), c, 7, pp[0], 8);
    printf(", bad address %ld errno %d (-1 14)", r1, errno);
    r1 = kcmp(getpid(), 999999, 7, pp[0], 8);
    printf(", no process %ld errno %d (-1 3)\n", r1, errno);
    for (k = 0; k < 4; k++) {
        sprintf(path, "%s/ev%d", dir, k);
        sprintf(other, "%s/ew%d", dir, k);
        fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
        ftruncate(fd, 8192);
        rename(path, other);
        out = mmap(NULL, 8192, PROT_READ | PROT_WRITE, k & 1 ? MAP_PRIVATE : MAP_SHARED, fd, 0);
        if (out == MAP_FAILED) { printf("mmap on %s: errno %d\n", dir, errno); continue; }
        r1 = epoll_wait(ep, out + 340, 4, 0);
        if (r1 != 1) printf("wait into %s: %ld errno %d\n", dir, r1, errno);
        munmap(out, 8192);
        close(fd);
        unlink(other);
    }
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    close(ep); close(pp[0]); close(pp[1]);
}
static void on_alarm(int s) { (void)s; n_alarm++; }
/* A program with no image: the call takes the guard and fails after it. */
static void *failing(void *arg)
{
    char *av[] = {"x", NULL}, *ev[] = {NULL};
    (void)arg;
    while (!stop) {
        execve("/tmp/none", av, ev);
        if (errno == EINTR) n_eintr++;
        else if (errno == ENOEXEC) n_enoexec++;
        else n_other++;
    }
    return NULL;
}
static void *filters(void *arg)
{
    struct sock_filter f[] = {{6, 0, 0, SECCOMP_RET_ALLOW}};
    struct sock_fprog pr = {1, f};
    int i;
    (void)arg;
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    for (i = 0; i < 40 && !stop; i++) {
        if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &pr) == 0) n_tsync++;
        else n_tsync_bad++;
        usleep(50000);
    }
    return NULL;
}
static void *sleeper(void *arg) { (void)arg; for (;;) pause(); return NULL; }

/* The process that runs one program after the other, with threads that end. */
static int runner(int left)
{
    char num[16], *av[] = {"/sbin/init", "run", num, NULL}, *ev[] = {"A=b", NULL};
    pthread_t t;
    int i;
    if (left == 0) return 0;
    for (i = 0; i < 2; i++) pthread_create(&t, NULL, sleeper, NULL);
    sprintf(num, "%d", left - 1);
    execve("/sbin/init", av, ev);
    return 9;
}
static pid_t start_runner(void)
{
    char *av[] = {"/sbin/init", "run", "200", NULL}, *ev[] = {NULL};
    pid_t c = fork();
    int pp[2];
    if (c == 0) {
        int fd = open("/tmp/three", O_CREAT | O_RDWR, 0644);
        dup2(fd, 3); pipe(pp); dup2(pp[0], 4); chdir("/tmp/d");
        execve("/sbin/init", av, ev);
        _exit(8);
    }
    return c;
}
static void races(double secs)
{
    long *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    volatile pid_t *target = (volatile pid_t *)(sh + 64);
    double t0 = now();
    long ran = 0, bad = 0;
    pid_t w[4];
    int i, st;

    *target = start_runner();
    for (i = 0; i < 4; i++) {
        w[i] = fork();
        if (w[i] == 0) {
            if (i == 3) {
                for (;;) {
                    pid_t p = *target;
                    if (ptrace(PTRACE_SEIZE, p, 0, 0) == 0) {
                        sh[10]++;
                        /* An ended tracee is ESRCH here and 0 on Linux: it is waited for all the same. */
                        ptrace(PTRACE_INTERRUPT, p, 0, 0); waitpid(p, &st, __WALL);
                        ptrace(PTRACE_DETACH, p, 0, 0);
                    } else sh[11]++;
                }
            }
            for (;;) { ask(*target, &sh[i]); sh[4 + i]++; }
        }
    }
    while (now() - t0 < secs) {
        pid_t p = waitpid(*target, &st, 0);
        if (p > 0) {
            ran++;
            if (st != 0) { bad++; printf("runner ended %x\n", st); }
            *target = start_runner();
        }
    }
    for (i = 0; i < 4; i++) { kill(w[i], SIGKILL); waitpid(w[i], NULL, 0); }
    kill(*target, SIGKILL);
    waitpid(*target, NULL, 0);
    printf("races: %ld runs of 200 programs, %ld bad; asked %ld %ld %ld times, answers %ld %ld %ld; attached %ld, refused %ld\n",
           ran, bad, sh[4], sh[5], sh[6], sh[0], sh[1], sh[2], sh[10], sh[11]);
}
int main(int argc, char **argv)
{
    pthread_t t[4];
    struct sigaction sa;
    struct itimerval it = {{0, 300}, {0, 300}};
    long got = 0;
    pid_t c;
    int fd, i, st;

    if (argc == 3 && !strcmp(argv[1], "run")) return runner(atoi(argv[2]));
    mkdir("/dev", 0755); mkdir("/proc", 0755);
    mount("dev", "/dev", "devtmpfs", 0, "");
    mount("proc", "/proc", "proc", 0, "");
    mount("tmp", "/tmp", "tmpfs", 0, "");
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, "") != 0) printf("ext2: errno %d\n", errno);
    mkdir("/tmp/d", 0755);
    fd = open("/tmp/none", O_CREAT | O_WRONLY, 0755); write(fd, "\177ELFnothing here to run", 23); close(fd);
    sets("/tmp"); sets("/mnt"); sets("/");
    c = start_runner();
    waitpid(c, &st, 0);
    printf("one run of 200 programs: %x\n", st);
    c = fork();
    if (c == 0) {
        fd = open("/mnt/three", O_CREAT | O_RDWR, 0644); dup2(fd, 3); { int q[2]; pipe(q); dup2(q[0], 4); }
        chdir("/mnt"); pause(); _exit(0);
    }
    usleep(100000);
    ask(c, &got);
    printf("a still process gives %ld answers\n", got);
    ptrace(PTRACE_ATTACH, c, 0, 0); waitpid(c, &st, 0); ptrace(PTRACE_DETACH, c, 0, 0);
    kill(c, SIGKILL); waitpid(c, &st, 0);
    c = fork();
    if (c == 0) {
        memset(&sa, 0, sizeof sa); sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, NULL);
        for (i = 0; i < 3; i++) pthread_create(&t[i], NULL, failing, NULL);
        pthread_create(&t[3], NULL, filters, NULL);
        setitimer(ITIMER_REAL, &it, NULL);
        { double t0 = now(); while (now() - t0 < 4) usleep(1000); }
        stop = 1;
        memset(&it, 0, sizeof it); setitimer(ITIMER_REAL, &it, NULL);
        for (i = 0; i < 4; i++) pthread_join(t[i], NULL);
        printf("guard: %ld programs with no image, %ld EINTR (0), %ld other (0), %ld alarms, %ld filters for all, %ld refused (0)\n",
               n_enoexec, n_eintr, n_other, n_alarm, n_tsync, n_tsync_bad);
        fflush(stdout); _exit(0);
    }
    waitpid(c, &st, 0);
    if (st) printf("guard: ended %x\n", st);
    races(15);
    printf("ek: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
