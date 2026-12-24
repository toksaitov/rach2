/*
 * end-reclaim: a manual check, run as init, that the end of an address space,
 * which runs without the big lock (`mm_put`, rach2/sys/mm/mm.c), keeps apart
 * from who finds the space without being its user: reclaim, by a record of
 * the reverse map (`rmap_unmap_as`, rach2/sys/mm/rmap.c), and the write-back
 * of a file, by the file's list of spaces (`paging_wrprotect_spaces`,
 * rach2/sys/mm/paging.c).
 *
 * Four processes, in a memory group kept below the size of one file, each
 * start a child again and again that maps the file, reads every page and
 * ends; every second one maps it shared and stores into some pages what they
 * hold. A fault of one child reclaims pages that others map, some of them
 * ending, while the first process syncs the file. Every page must hold what
 * was written there. In the kernel under test a wait before `mm_end` takes
 * the regions' lock, one under it, and one of reclaim at a space with no user
 * left make them meet. Mounts /dev/disk0, an ext2 volume, prints the counts
 * and "end-reclaim: done", and powers the machine off.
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096
#define PAGES  2048
#define TIME_S 6
#define GROUP  "/sys/fs/cgroup/ends"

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

/** Fork a child that reads the file `fd` through a mapping and ends; 1 when
 * it found every page right. */
static int one(int fd, int flags)
{
    int status = 0;
    pid_t pid = fork();

    if (pid == 0) {
        int shared = flags == MAP_SHARED;
        volatile int *at =
            mmap(NULL, PAGES * PAGE, PROT_READ | (shared ? PROT_WRITE : 0), flags, fd, 0);
        int i, wrong = at == MAP_FAILED;

        for (i = 0; !wrong && i < PAGES; i++) {
            wrong = at[i * (PAGE / (int)sizeof(int))] != i + 1;
            if (shared && i % 64 == 0) {
                at[i * (PAGE / (int)sizeof(int))] = i + 1;
            }
        }
        _exit(wrong);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && status == 0;
}

/** Start children until the time is up: the exit status is 1 when one was
 * wrong, and the number of them goes to `*count`. */
static void loop(int fd, int me, unsigned int *count)
{
    time_t end = time(NULL) + TIME_S;
    char text[16];
    int right = 1;

    snprintf(text, sizeof(text), "%d", (int)getpid());
    if (!put(GROUP "/cgroup.procs", text)) {
        _exit(2);
    }
    while (time(NULL) < end) {
        right &= one(fd, (count[me] + (unsigned int)me) % 2 ? MAP_SHARED : MAP_PRIVATE);
        count[me]++;
    }
    _exit(!right);
}

int main(void)
{
    static int page[PAGE / sizeof(int)];
    unsigned int *count = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char events[256] = "";
    unsigned int syncs = 0;
    int fd, i, status, bad = 0;
    pid_t ended;

    mkdir("/mnt", 0755);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    (void)mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        printf("end-reclaim: mount: %s\n", strerror(errno));
    }
    fd = open("/mnt/pages", O_RDWR | O_CREAT, 0600);
    for (i = 0; i < PAGES; i++) {
        page[0] = i + 1;
        bad |= write(fd, page, PAGE) != PAGE;
    }
    fsync(fd);
    (void)put("/sys/fs/cgroup/cgroup.subtree_control", "+memory");
    if (bad || mkdir(GROUP, 0755) != 0 || !put(GROUP "/memory.high", "5242880")) {
        printf("end-reclaim: set-up: %s\n", strerror(errno));
    }
    /* The cache's pages go out, so that the group pays for them. */
    (void)put("/proc/sys/vm/drop_caches", "3");
    for (i = 0; i < 4; i++) {
        if (fork() == 0) {
            loop(fd, i, count);
        }
    }
    while ((ended = waitpid(-1, &status, WNOHANG)) >= 0) {
        bad |= ended > 0 ? status : 0;
        bad |= fsync(fd);
        syncs++;
    }
    i = open(GROUP "/memory.events", O_RDONLY);
    if (i >= 0 && read(i, events, sizeof(events) - 1) > 0) {
        for (i = 0; events[i]; i++) {
            events[i] = events[i] == '\n' ? ' ' : events[i];
        }
    }
    printf("end-reclaim: %u children, %u syncs, status 0x%x; %s\nend-reclaim: done\n",
           count[0] + count[1] + count[2] + count[3], syncs, (unsigned int)bad, events);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
