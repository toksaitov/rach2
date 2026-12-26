/* wset.c: the init of a guest that runs wsetmusl on /dev/disk0, says memory's
 * counts each two seconds beside it, and powers off. */
#define main test_main
#include "tests/musl/wsetmusl.c"
#undef main
#include <sys/reboot.h>
#include <time.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void)
{
    double t0 = now(), last = 0;
    pid_t pid;
    int st, fd;
    long scan = 0, steal = 0, a, b;
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/tmp", 01777);
    if (access("/proc/cmdline", R_OK)) mount("proc", "/proc", "proc", 0, 0);
    mlockall(MCL_CURRENT);
    fd = open("/proc/self/oom_score_adj", O_WRONLY); if (fd >= 0) { write(fd, "-1000", 5); close(fd); }
    pid = fork();
    if (pid == 0) {
        char *av[] = { "wsetmusl", "/dev/disk0", 0 };
        fd = open("/proc/self/oom_score_adj", O_WRONLY); if (fd >= 0) { write(fd, "0", 1); close(fd); }
        munlockall(); setvbuf(stdout, 0, _IOLBF, 0);
        exit(test_main(2, av));
    }
    while (waitpid(pid, &st, WNOHANG) != pid) {
        if (now() - last >= 2) { last = now(); a = field("/proc/vmstat", "pgscan_file"); b = field("/proc/vmstat", "pgsteal_file");
            printf("S %.1f free %ld kB, scanned %ld, taken %ld, oom_kill %ld\n", now() - t0, field("/proc/meminfo", "MemFree"), a - scan, b - steal, vmstat("oom_kill")); fflush(stdout); scan = a; steal = b; }
        usleep(100000);
    }
    printf("END %.1f s: %s %d, oom_kill %ld\n", now() - t0, WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st), vmstat("oom_kill"));
    fflush(stdout); sync(); reboot(RB_POWER_OFF); for (;;) pause();
}
