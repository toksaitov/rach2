/*
 * execrace.c: the init of a guest whose processes run programs at once, now
 * that execve takes no big lock: a set-id program whose mode changes beside the
 * exec, one run by a process whose other thread leaves the shared directories,
 * one run by a thread that takes its leader's place while others look the
 * process up and fork, two of the KRFFS root run together and unlinked while
 * they run, a program that changes places with another, and the ways a program
 * may be named on the three types of file system.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <sys/time.h>
#ifdef SYS_setresuid32
#define SETRESUID SYS_setresuid32
#define SETRESGID SYS_setresgid32
#else
#define SETRESUID SYS_setresuid
#define SETRESGID SYS_setresgid
#endif
#define RAN 20 /* the end of a program that found all right */

extern char **environ;
#define TABLE 262144
static const unsigned char table[TABLE] = {[0 ... TABLE - 1] = 0x5a};

/* What a program run by a row does, by its first word that begins with @. */
static int ran(const char *what, char **argv)
{
    int i, wrong = 0;
    if (!strcmp(what, "@eid")) return geteuid() == 0 ? RAN : 10;
    if (!strcmp(what, "@run")) return RAN;
    if (!strcmp(what, "@table")) {
        char c = 'r';
        write(8, &c, 1);
        read(9, &c, 1);
        for (i = 0; i < TABLE; i += 512) wrong += table[i] != 0x5a;
        return wrong ? 21 : RAN;
    }
    if (!strcmp(what, "@lead")) {
        struct timespec t = {2, 0};
        sigset_t s;
        sigemptyset(&s); sigaddset(&s, SIGALRM);
        if (getpid() != atoi(argv[1]) || syscall(SYS_gettid) != getpid()) return 22;
        return sigtimedwait(&s, NULL, &t) == SIGALRM ? RAN : 23;
    }
    return 24;
}

static int copy(const char *to, int mode, int tail)
{
    static char b[65536];
    int in = open("/proc/self/exe", O_RDONLY | O_CLOEXEC), n;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    while ((n = read(in, b, sizeof(b))) > 0)
        if (write(out, b, n) != n) { bad("copy", n, tail); break; }
    if (tail) write(out, &tail, 1);
    close(in); close(out);
    return chmod(to, mode);
}
static void leave_root(void)
{
    syscall(SETRESGID, 1000, 1000, 1000);
    syscall(SETRESUID, 1000, 1000, 1000);
}
static int end_of(pid_t p)
{
    int st;
    return waitpid(p, &st, 0) != p ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}
static void run(const char *path, const char *what)
{
    char *a[] = {(char *)what, NULL};
    execve(path, a, environ);
    _exit(errno == EACCES ? 30 : 100 + errno % 100);
}

/* The mode goes between 0755 and 04750, whose set-id bit is for the group: a
 * user outside it runs the program as itself or not at all. */
static void r_setid(void)
{
    pid_t p[3];
    int k, i, alive;
    mkdir("/tmp/s", 0755);
    copy("/tmp/s/prog", 0755, 0);
    for (k = 0; k < 3; k++)
        if ((p[k] = fork()) == 0) {
            leave_root();
            for (i = 0; i < rounds * 2; i++) {
                pid_t c = vfork();
                int e;
                if (c == 0) run("/tmp/s/prog", "@eid");
                e = end_of(c);
                if (e != 10 && e != 30) bad("the end of a program kept out of root's", e, i);
            }
            _exit(0);
        }
    for (alive = 3, i = 0; alive; i++) {
        chmod("/tmp/s/prog", 0755); spin(i * 7 % 2000);
        chmod("/tmp/s/prog", 04750); spin(i * 13 % 2000);
        if (waitpid(-1, NULL, WNOHANG) > 0) alive--;
    }
}

/* A thread leaves the directories it shares with the one that runs a set-id
 * program: no process but this one shares them, so the program is root's. */
static volatile int come;
static void *f_leave(void *arg)
{
    __sync_fetch_and_add(&come, 1);
    while (come < 2) spin(1);
    spin((long)arg * 37 % 4000);
    if (unshare(CLONE_FS) != 0) bad("unshare", 0, 0);
    for (;;) pause();
    return NULL;
}
static void r_share(void)
{
    pid_t p[3];
    int k, i;
    mkdir("/tmp/s", 0755);
    copy("/tmp/s/suid", 04755, 0);
    for (k = 0; k < 3; k++)
        if ((p[k] = fork()) == 0) {
            leave_root();
            for (i = 0; i < rounds * 2; i++) {
                pid_t c = fork();
                int e;
                if (c == 0) {
                    pthread_t t;
                    come = 0;
                    pthread_create(&t, NULL, f_leave, (void *)(long)(i + k));
                    __sync_fetch_and_add(&come, 1);
                    while (come < 2) spin(1);
                    spin(i * 11 % 3000);
                    run("/tmp/s/suid", "@eid");
                }
                e = end_of(c);
                if (e != RAN) bad("the end of root's program", e, i);
            }
            _exit(0);
        }
    for (k = 0; k < 3; k++) end_of(p[k]);
}

/* A thread that does not lead runs a program: the process keeps its number for
 * whoever looks, its new image leads, and the alarm set before comes. */
static void *f_lead(void *arg)
{
    char n[16], *a[] = {"@lead", n, NULL};
    snprintf(n, sizeof(n), "%d", getpid());
    execve("/tmp/s/prog", a, environ);
    _exit(100 + errno % 100);
}
static void r_leader(void)
{
    pid_t p[4], c;
    int k, i;
    mkdir("/tmp/s", 0755);
    copy("/tmp/s/prog", 0755, 0);
    if ((p[3] = fork()) == 0)
        for (;;) if ((c = fork()) == 0) _exit(0); else waitpid(c, NULL, 0);
    for (k = 0; k < 3; k++)
        if ((p[k] = fork()) == 0) {
            sigset_t s;
            char path[32], b[64];
            sigemptyset(&s); sigaddset(&s, SIGALRM);
            sigprocmask(SIG_BLOCK, &s, NULL);
            for (i = 0; i < rounds / 2; i++) {
                int e, t = 0;
                siginfo_t info;
                if ((c = fork()) == 0) {
                    struct itimerval v = {{0, 0}, {0, 20000}};
                    pthread_t th;
                    setitimer(ITIMER_REAL, &v, NULL);
                    pthread_create(&th, NULL, f_lead, NULL);
                    for (;;) pause();
                }
                snprintf(path, sizeof(path), "/proc/%d/stat", c);
                do {
                    if (kill(c, 0) != 0) bad("kill of a live process", c, t);
                    if (getpgid(c) < 0) bad("getpgid of a live process", c, t);
                    if (syscall(SYS_sched_getscheduler, c) < 0) bad("sched_getscheduler of a live process", c, t);
                    if (slurp(path, b, sizeof(b)) <= 0 || atoi(b) != c) bad("the stat of a live process", c, t);
                    info.si_pid = 0; t++;
                } while (waitid(P_PID, c, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == 0);
                e = end_of(c);
                if (e != RAN) bad("the end of a program that took the lead", e, i);
            }
            _exit(0);
        }
    for (k = 0; k < 3; k++) end_of(p[k]);
    kill(p[3], SIGKILL);
    end_of(p[3]);
}

/* Programs of the KRFFS root are run together, unlinked while they run and
 * their places written over: each still has its own bytes. */
static void r_unlinked(void)
{
    static char fill[600000];
    int i, k;
    memset(fill, 0xaa, sizeof(fill));
    for (i = 0; i < rounds / 4; i++) {
        int ready[2], go[2], fd;
        pid_t p[2];
        char c;
        copy("/a", 0755, 0); copy("/b", 0755, 0);
        pipe(ready); pipe(go);
        for (k = 0; k < 2; k++)
            if ((p[k] = fork()) == 0) {
                dup2(ready[1], 8); dup2(go[0], 9);
                close(ready[0]); close(go[1]);
                meet(2, i);
                run(k ? "/b" : "/a", "@table");
            }
        close(ready[1]); close(go[0]);
        if (read(ready[0], &c, 1) != 1 || read(ready[0], &c, 1) != 1) bad("a program of the root", i, errno);
        unlink("/a"); unlink("/b");
        fd = open("/x", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (write(fd, fill, sizeof(fill)) != sizeof(fill)) bad("the write over them", i, 0);
        close(fd);
        write(go[1], "gg", 2);
        for (k = 0; k < 2; k++) {
            int e = end_of(p[k]);
            if (e != RAN) bad("the end of an unlinked program", e, i);
        }
        close(ready[0]); close(go[1]);
        unlink("/x");
    }
}

/* Two programs change places while others run them by one name. */
static void r_swap(void)
{
    pid_t p[3];
    int k, i, alive;
    mkdir("/tmp/s", 0755);
    copy("/tmp/s/x", 0755, 'x'); copy("/tmp/s/y", 0755, 'y');
    for (k = 0; k < 3; k++)
        if ((p[k] = fork()) == 0) {
            for (i = 0; i < rounds * 2; i++) {
                pid_t c = vfork();
                int e;
                if (c == 0) run("/tmp/s/x", "@run");
                if ((e = end_of(c)) != RAN) bad("the end of a program that moves", e, i);
            }
            _exit(0);
        }
    for (alive = 3, i = 0; alive; i++) {
        syscall(SYS_renameat2, AT_FDCWD, "/tmp/s/x", AT_FDCWD, "/tmp/s/y", 2);
        spin(i * 7 % 900);
        if (waitpid(-1, NULL, WNOHANG) > 0) alive--;
    }
}

/* The ways to name a program, in a directory of each type, of which the KRFFS
 * root takes no links: what each answers. */
static int way(const char *dir, int w)
{
    char path[64], *a[] = {"@run", NULL};
    pid_t c = fork();
    if (c == 0) {
        int fd;
        chdir(dir);
        snprintf(path, sizeof(path), "%s/p", dir);
        fd = open(path, O_RDONLY | (w == 3 ? O_CLOEXEC : 0));
        switch (w) {
        case 0: execve(path, a, environ); break;
        case 1: execve("p", a, environ); break;
        case 2: case 3: syscall(SYS_execveat, fd, "", a, environ, AT_EMPTY_PATH); break;
        case 4: snprintf(path, sizeof(path), "/proc/self/fd/%d", fd); execve(path, a, environ); break;
        case 5: execve("/proc/self/exe", a, environ); break;
        case 6: execve("l", a, environ); break;
        case 7: execve("#", a, environ); break;
        case 8: syscall(SYS_execveat, AT_FDCWD, "l", a, environ, AT_SYMLINK_NOFOLLOW); break;
        case 9: execve("p/", a, environ); break;
        case 10: execve(".", a, environ); break;
        case 11: execve("none", a, environ); break;
        case 12: execve("n", a, environ); break;
        case 13: execve("/dev/null", a, environ); break;
        case 14: fd = open("w", O_WRONLY); execve("w", a, environ); break;
        case 15: execve("/proc/self/cwd/p", a, environ); break;
        }
        _exit(errno == ENOENT ? 40 : errno == ENOTDIR ? 41 : errno == EACCES ? 42 : errno == ELOOP ? 43 : errno == ETXTBSY ? 44 : 99);
    }
    return end_of(c);
}
static void f_ways(int me)
{
    static const unsigned char want[] = {RAN, RAN, RAN, RAN, RAN, RAN, RAN, RAN, 43, 41, 42, 40, 42, 42, 44, RAN};
    static const char *const dirs[] = {"/tmp/w", "/w", "/mnt/w", "/tmp/w"};
    int i, w, e;
    for (i = 0; i < rounds / 20 + 1; i++)
        for (w = 0; w < 16; w++)
            if ((e = way(dirs[me], w)) != (me == 1 && (w == 6 || w == 8) ? 40 : want[w])) bad(dirs[me], w, e);
}
static void r_ways(void)
{
    static const char *const dirs[] = {"/tmp/w", "/w", "/mnt/w"};
    int k;
    mount("/dev/disk0", "/mnt", "ext2", 0, NULL);
    for (k = 0; k < 3; k++) {
        char line[64];
        int fd;
        mkdir(dirs[k], 0755); chdir(dirs[k]);
        copy("p", 0755, 0); copy("n", 0644, 0); copy("w", 0755, 0); if (symlink("p", "l") != 0 && (k != 1 || errno != EPERM)) bad("a link", k, errno);
        fd = open("#", O_WRONLY | O_CREAT | O_TRUNC, 0755);
        write(fd, line, snprintf(line, sizeof(line), "#! %s/%s @run\n", dirs[k], k == 1 ? "p" : "l"));
        close(fd);
    }
    chdir("/");
    crew(f_ways);
    for (k = 0; k < 3; k++) {
        chdir(dirs[k]);
        unlink("p"); unlink("n"); unlink("w"); unlink("l"); unlink("#");
        chdir("/"); rmdir(dirs[k]);
    }
    umount2("/mnt", 0);
}

int main(int argc, char **argv)
{
    static const struct row rows[] = {
        {"setid", r_setid}, {"share", r_share}, {"leader", r_leader},
        {"unlinked", r_unlinked}, {"swap", r_swap}, {"ways", r_ways},
    };
    if (argv[0][0] == '@') return ran(argv[0], argv);
    if (argc > 1 && argv[1][0] == '@') return ran(argv[1], argv + 1);
    return crew_main("execrace", rows, sizeof(rows) / sizeof(rows[0]));
}
