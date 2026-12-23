/*
 * exec-swap: a manual check, run as init, that a program starts with its data
 * whole while memory is taken back beside its execve. The loader reads the last
 * page of the data into a frame it has mapped (`elf_fill`,
 * rach2/sys/proc/elf.c). Reclaim leaves that page alone while its address has no
 * region, and once it has one, by the regions' lock, which the call holds to
 * write (`exec_space`, rach2/sys/syscall_proc.c).
 *
 * Four processes, in a memory group kept at 8 MiB beside one that writes 32 MiB
 * again and again, each start this program again and again from an ext2 volume,
 * and it looks at its data. In the kernel under test the call names the page's
 * frame and waits 40 ms, and the next reclaim tries that frame first. Needs
 * /dev/disk0, an ext2 volume, and /dev/disk1, a swap area; prints the counts and
 * "exec-swap: done", and powers the machine off.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096
#define WORDS  (8 * PAGE / (int)sizeof(int))
#define VALUE  0x5a5a5a5a
#define TIME_S 6
#define MIB    (1024 * 1024)
#define GROUP  "/sys/fs/cgroup/starts"
#define SELF   "/mnt/exec-swap"

/* What the program looks at: pages of its file that it may write, in the
 * section whose last page the loader reads itself. */
static int data[WORDS] = {[0 ... WORDS - 1] = VALUE};

/** Write `text` to the file `path`; whether it was taken whole. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY), ok;

    if (fd < 0) {
        return 0;
    }
    ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    close(fd);
    return ok;
}

/** Move the calling process into the group. */
static void join(void)
{
    char text[16];

    snprintf(text, sizeof(text), "%d", (int)getpid());
    if (!put(GROUP "/cgroup.procs", text)) {
        _exit(2);
    }
}

/** Copy the running program to SELF; 0, or -1. */
static int copy_self(void)
{
    static char buf[65536];
    int in = open("/sbin/init", O_RDONLY), out = open(SELF, O_WRONLY | O_CREAT, 0755);
    ssize_t n = -1;

    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, n) != n) {
            return -1;
        }
    }
    close(in);
    close(out);
    return n == 0 ? 0 : -1;
}

/** Start the program until the time is up; the starts go to `*starts`, those
 * that ended otherwise than with 0 to `*wrong`. */
static void loop(unsigned int *starts, unsigned int *wrong)
{
    time_t end = time(NULL) + TIME_S;
    int status;
    pid_t pid;

    join();
    while (time(NULL) < end) {
        pid = fork();
        if (pid == 0) {
            execl(SELF, SELF, "look", (char *)NULL);
            _exit(3);
        }
        status = -1;
        waitpid(pid, &status, 0);
        ++*starts;
        *wrong += status != 0;
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    unsigned int *count;
    char *p;
    int i, bad = 0;
    pid_t eater;

    if (argc > 1) {
        for (i = 0; i < WORDS; i++) {
            bad |= ((volatile int *)data)[i] != VALUE;
        }
        return bad;
    }
    count = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 || copy_self() != 0 ||
        swapon("/dev/disk1", 0) != 0 || !put("/sys/fs/cgroup/cgroup.subtree_control", "+memory") ||
        mkdir(GROUP, 0755) != 0 || !put(GROUP "/memory.high", "8388608")) {
        printf("exec-swap: set-up: %s\n", strerror(errno));
    }
    eater = fork();
    if (eater == 0) {
        join();
        p = mmap(NULL, 32 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (;;) {
            for (i = 0; i < 32 * MIB; i += PAGE) {
                p[i]++;
            }
        }
    }
    for (i = 0; i < 4; i++) {
        if (fork() == 0) {
            loop(&count[2 * i], &count[2 * i + 1]);
        }
    }
    for (i = 0; i < 4; i++) {
        wait(NULL);
    }
    kill(eater, 9);
    printf("exec-swap: %u starts, %u wrong\nexec-swap: done\n", count[0] + count[2] + count[4] + count[6],
           count[1] + count[3] + count[5] + count[7]);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
