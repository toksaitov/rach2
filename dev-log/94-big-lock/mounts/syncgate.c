/* syncgate.c: process 1 of a guest whose kernel syncgate.py holds in an unmount.
 * Three files of the volume /dev/disk1 have old bytes on the medium and new
 * ones in memory: `a` by a write, `b` and `c` by a shared mapping that has
 * ended, whose release wrote `b` into the cache and could not write `c`. A
 * child unmounts the volume while the thread `cutter` calls sync(2), at whose
 * return the machine stops, or with the word `off` powers off. With the word
 * `copy` a process in another namespace has a copy of the mount, which goes
 * with it, and opens a file there without a pause, and the unmount is tried
 * until it finds none open. What of the new bytes the disk then has,
 * syncgate_guest.py reads. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIZE 65536

static char bytes[SIZE];

static void die(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    fflush(stdout);
    reboot(RB_POWER_OFF);
}

static void put(const char *name, int c)
{
    int fd = open(name, O_CREAT | O_RDWR, 0644);

    memset(bytes, c, SIZE);
    if (fd < 0 || pwrite(fd, bytes, SIZE, 0) != SIZE || (c == 'o' && fsync(fd)) || close(fd)) die(name);
}

static void store(const char *name, const char *as)
{
    int fd = open(name, O_RDWR);
    char *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (fd < 0 || p == MAP_FAILED) die(name);
    memset(p, 'N', SIZE);
    prctl(PR_SET_NAME, as);
    if (munmap(p, SIZE) || close(fd)) die(name);
}

/* Open a file of the copy again and again, and say through `fd` that the copy
 * is there. */
static void copy(int fd)
{
    int f;

    if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL)) die("copy");
    if ((f = open("/m/a", O_RDONLY)) < 0 || close(f) || write(fd, "", 1) != 1) die("copy's file");
    for (;;) {
        if ((f = open("/m/a", O_RDONLY)) >= 0) close(f);
    }
}

int main(void)
{
    int up[2];
    char line[1000] = "";
    FILE *f;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755), mkdir("/m", 0755);
    if (mount(NULL, "/", NULL, MS_REC | MS_SHARED, NULL)) die("shared");
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("/dev/disk1", "/m", "ext2", 0, NULL)) die("mount");
    if ((f = fopen("/proc/cmdline", "r")) && fgets(line, sizeof(line), f)) fclose(f);
    put("/m/a", 'o'), put("/m/b", 'o'), put("/m/c", 'o');
    sync();
    if (strstr(line, " copy")) {
        if (pipe(up)) die("pipe");
        if (!fork()) copy(up[1]);
        if (read(up[0], line + sizeof(line) - 1, 1) != 1) die("copy");
    }
    put("/m/a", 'N'), store("/m/b", "other"), store("/m/c", "storer");
    if (!fork()) {
        prctl(PR_SET_NAME, "other");
        do {
            errno = 0;
        } while (umount("/m") && errno == EBUSY && strstr(line, " copy"));
        printf("the unmount: %s\n", strerror(errno));
        for (;;) pause();
    }
    prctl(PR_SET_NAME, "cutter");
    if (strstr(line, " off")) reboot(RB_POWER_OFF);
    sync();
    die("the machine went on");
    return 1;
}
