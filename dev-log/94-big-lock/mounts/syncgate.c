/* syncgate.c: process 1 of a guest whose kernel syncgate.py holds in an unmount.
 * Three files of the volume /dev/disk1 have old bytes on the medium and new
 * ones in memory: `a` by a write, `b` and `c` by a shared mapping that has
 * ended, whose release wrote `b` into the cache and could not write `c`. A
 * child unmounts the volume while the thread `cutter` calls sync(2), at whose
 * return the machine stops, or with the word `off` powers off. What of the
 * new bytes the disk then has, syncgate_guest.py reads. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

int main(void)
{
    char line[1000] = "";
    FILE *f;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755), mkdir("/m", 0755);
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("/dev/disk1", "/m", "ext2", 0, NULL)) die("mount");
    if ((f = fopen("/proc/cmdline", "r")) && fgets(line, sizeof(line), f)) fclose(f);
    put("/m/a", 'o'), put("/m/b", 'o'), put("/m/c", 'o');
    sync();
    put("/m/a", 'N'), store("/m/b", "other"), store("/m/c", "storer");
    if (!fork()) {
        prctl(PR_SET_NAME, "other");
        errno = 0;
        umount("/m");
        printf("the unmount: %s\n", strerror(errno));
        for (;;) pause();
    }
    prctl(PR_SET_NAME, "cutter");
    if (strstr(line, " off")) reboot(RB_POWER_OFF);
    sync();
    die("the machine went on");
    return 1;
}
