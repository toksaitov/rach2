/**
 * mapiomusl: a manual check of a mapped file whose page cannot be read,
 * through the control file of the lag device, /sys/kernel/debug/block/lag
 * (rach2/sys/block/Readme.md).
 *
 * Usage: mapiomusl DEVICE
 *
 * DEVICE is a partition of disk 0 with an ext2 file system, on a boot with
 * `rach2.blocklag` on the line, so that each read of it goes through the lag
 * device. The program mounts it on /tmp/mapio, writes a file there, and
 * mounts it again, so that no page of the file is in memory. Each row maps
 * the file in a child of its own, private or shared, and touches a page no
 * other row's read-around reaches, by a read or by a store:
 *
 * * while the child's reads fail, the touch ends in SIGBUS with BUS_ADRERR
 *   at the address, as on Linux, and a write(2) from the page in EFAULT;
 * * once they pass, the same touch goes through and the page is whole.
 *
 * Then a child with no handler dies of SIGBUS, and a touch past the file's
 * end is SIGBUS too. The lag device's count of failed reads must rise in
 * each row whose reads fail, so that no row passes on a page in memory.
 *
 * It prints MAPIOMUSL OK and exits 0 when every row held, or MAPIOMUSL FAIL
 * with the reason of each that failed and exits 1. Run it as root from the
 * debug shell of a boot with
 *
 *     rach2.blocklag=1 rach2.rescue
 *
 * and at the shell's prompt type
 *
 *     exec /musl/mapiomusl /dev/disk0p1
 */
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE     4096ul
#define STRIDE   64ul /* pages between two rows', past the read-around's 32 */
#define ROWS     6ul
#define PAGES    ((ROWS + 1ul) * STRIDE)
#define DIR      "/tmp/mapio"
#define DATA     DIR "/data"
#define LAG_FILE "/sys/kernel/debug/block/lag"

/* The last fault's signal code and address, and the way back from it. */
static sigjmp_buf back;
static volatile sig_atomic_t fault_signo, fault_code;
static void *volatile fault_addr;

/** Print the failed check `what` of the row `row` and give the row's 1. */
static int miss(const char *row, const char *what)
{
    printf("MAPIOMUSL FAIL (%s: %s)\n", row, what);
    fflush(stdout);
    return 1;
}

/** Write the command `name value` to the lag device; 0 or -1. */
static int lag_set(const char *name, long value)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "%s %ld\n", name, value);
    int fd = open(LAG_FILE, O_WRONLY);
    int rc = fd >= 0 && write(fd, line, (size_t)n) == n ? 0 : -1;

    if (fd >= 0) {
        close(fd);
    }
    return rc;
}

/** The reads the lag device has failed, or -1. */
static long lag_failed(void)
{
    char line[128];
    long v = -1;
    FILE *f = fopen(LAG_FILE, "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, "reads_failed ", 13) == 0) {
            v = strtol(line + 13, NULL, 10);
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

/** The handler of SIGBUS and SIGSEGV: record the fault and go back. */
static void on_fault(int signo, siginfo_t *info, void *context)
{
    (void)context;
    fault_signo = signo;
    fault_code = info->si_code;
    fault_addr = info->si_addr;
    siglongjmp(back, 1);
}

/** The word the file has at word `i` of its page `page`. */
static uint32_t word_of(unsigned long page, unsigned long i)
{
    return (uint32_t)(page * 1024ul + i) * 2654435761u;
}

/** Touch `*at`, by a store of its own word when `store`, else by a read; 0,
 * or the signal it ended in. */
static int touch(volatile uint32_t *at, uint32_t word, int store)
{
    fault_signo = 0;
    if (sigsetjmp(back, 1) == 0) {
        if (store) {
            *at = word;
        } else {
            (void)*at;
        }
    }
    return fault_signo;
}

/** The row `row` in its child: the pages of `page` mapped with `flags`, a
 * `store` or a read. The count of its failed checks. */
static int row_child(const char *row, unsigned long page, int flags, int store)
{
    struct sigaction sa;
    volatile uint32_t *at;
    unsigned long i;
    long failed;
    char *map;
    int fd = open(DATA, O_RDWR), out[2], bad = 0, sent;

    if (fd < 0 || pipe(out) != 0) {
        return miss(row, "the file or a pipe cannot be opened");
    }
    map = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (map == MAP_FAILED) {
        return miss(row, "the file cannot be mapped");
    }
    at = (volatile uint32_t *)(void *)(map + page * PAGE + 64);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);

    failed = lag_failed();
    if (failed < 0 || lag_set("fail_reads", getpid()) != 0) {
        return miss(row, "the lag device does not take fail_reads");
    }
    sent = touch(at, word_of(page, 16), store);
    if (sent != SIGBUS || fault_code != BUS_ADRERR || fault_addr != (void *)(uintptr_t)at) {
        printf("mapiomusl: %s: signal %d code %d at %p, touched %p\n", row, sent, (int)fault_code,
               fault_addr, (void *)(uintptr_t)at);
        bad += miss(row, "a page that cannot be read is not SIGBUS with BUS_ADRERR there");
    }
    errno = 0;
    if (write(out[1], (const void *)(uintptr_t)at, 4) != -1 || errno != EFAULT) {
        bad += miss(row, "a write(2) from the page is not EFAULT");
    }
    if (lag_failed() <= failed) {
        bad += miss(row, "no read failed, so the page was in memory");
    }
    if (lag_set("fail_reads", 0) != 0) {
        return bad + miss(row, "the lag device does not end fail_reads");
    }
    if (touch(at, word_of(page, 16), store) != 0) {
        return bad + miss(row, "the page does not come in once reads pass");
    }
    for (i = 0; i < PAGE / 4ul; i++) {
        if (((volatile uint32_t *)(void *)(map + page * PAGE))[i] != word_of(page, i)) {
            return bad + miss(row, "the page is not whole");
        }
    }
    return bad;
}

/** Run a row in a child (`row_child`); 1 when it failed. */
static int row(const char *name, unsigned long page, int flags, int store)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        _exit(row_child(name, page, flags, store) != 0);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        (void)lag_set("fail_reads", 0);
        return 1;
    }
    printf("mapiomusl: %s: ok\n", name);
    fflush(stdout);
    return 0;
}

/** A child with no handler touches page `page`, with its reads failing when
 * `fail`; 1 unless it dies of SIGBUS. */
static int row_dies(const char *name, unsigned long page, int fail)
{
    int status = 0, fd;
    volatile char *map;
    pid_t pid = fork();

    if (pid == 0) {
        fd = open(DATA, O_RDONLY);
        map = mmap(NULL, (PAGES + 1ul) * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED || (fail && lag_set("fail_reads", getpid()) != 0)) {
            _exit(2);
        }
        (void)map[page * PAGE];
        _exit(3);
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        return miss(name, "no child");
    }
    (void)lag_set("fail_reads", 0);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGBUS) {
        printf("mapiomusl: %s: status 0x%x\n", name, (unsigned)status);
        return miss(name, "the child did not die of SIGBUS");
    }
    printf("mapiomusl: %s: ok\n", name);
    fflush(stdout);
    return 0;
}

/** Write the file and mount its file system again; 0, or 1 with the reason
 * printed. */
static int prepare(const char *device)
{
    static uint32_t words[PAGE / 4ul];
    unsigned long page, i;
    int fd;

    mkdir("/tmp", 0755);
    mkdir(DIR, 0755);
    if (mount(device, DIR, "ext2", 0, NULL) != 0) {
        return miss("prepare", strerror(errno));
    }
    fd = open(DATA, O_RDWR | O_CREAT | O_TRUNC, 0644);
    for (page = 0; fd >= 0 && page < PAGES; page++) {
        for (i = 0; i < PAGE / 4ul; i++) {
            words[i] = word_of(page, i);
        }
        if (write(fd, words, PAGE) != (ssize_t)PAGE) {
            return miss("prepare", "the file cannot be written");
        }
    }
    if (fd < 0 || fsync(fd) != 0 || close(fd) != 0 || umount(DIR) != 0 ||
        mount(device, DIR, "ext2", 0, NULL) != 0) {
        return miss("prepare", "the file system cannot be mounted again");
    }
    return 0;
}

/** Run every row on the file system of the device `argv[1]`. */
int main(int argc, char **argv)
{
    int bad = 0;

    if (argc != 2) {
        fprintf(stderr, "usage: mapiomusl DEVICE\n");
        return 2;
    }
    if (prepare(argv[1]) != 0) {
        return 1;
    }
    bad += row("private read", STRIDE / 2ul, MAP_PRIVATE, 0);
    bad += row("private store", STRIDE + STRIDE / 2ul, MAP_PRIVATE, 1);
    bad += row_dies("no handler", 2ul * STRIDE + STRIDE / 2ul, 1);
    bad += row_dies("past the end", PAGES, 0);
    /* The shared rows come last: a writable shared mapping gives the file
     * pages of its own from then on. */
    bad += row("shared read", 3ul * STRIDE + STRIDE / 2ul, MAP_SHARED, 0);
    bad += row("shared store", 4ul * STRIDE + STRIDE / 2ul, MAP_SHARED, 1);
    if (umount(DIR) != 0) {
        bad += miss("end", "the file system cannot be unmounted");
    }
    if (bad != 0) {
        return 1;
    }
    printf("MAPIOMUSL OK\n");
    return 0;
}
