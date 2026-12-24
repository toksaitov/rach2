/* One process's changes through an overlay whose layers are both on the ext2
 * disk, and the same on the disk itself, each named on the console with the
 * time: what reaches the disk, and when, is read from the log of its writes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
static void must(int ok, const char *w)
{
    if (!ok) {
        printf("ovwrites: stop: %s %s\n", w, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}
static int mark; /* each step ends with a write of its number to the disk's first unused place */
static void step(const char *name)
{
    int fd = open("/tmp/back/marks", O_CREAT | O_RDWR, 0600);
    char b[16];
    sprintf(b, "%d\n", ++mark);
    must(fd >= 0 && pwrite(fd, b, strlen(b), 0) > 0 && fsync(fd) == 0, "mark");
    close(fd);
    printf("step %d %s\n", mark, name);
}
static void put(const char *name, int bytes, int sync_)
{
    static char b[8192];
    int fd = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644), n;
    memset(b, 'x', sizeof(b));
    must(fd >= 0, name);
    for (n = 0; n < bytes; n += (int)sizeof(b))
        must(write(fd, b, bytes - n < (int)sizeof(b) ? (size_t)(bytes - n) : sizeof(b)) > 0, name);
    if (sync_)
        must(fsync(fd) == 0, "fsync");
    close(fd);
}
static void changes(const char *at)
{
    char a[96], b[96];
    int fd, i;
    char *p;
    snprintf(a, 96, "%s/copy", at);
    fd = open(a, O_RDWR);
    must(fd >= 0, a);
    step("open for writing");
    must(pwrite(fd, "hello", 5, 100) == 5, a);
    step("write");
    must(fsync(fd) == 0, a);
    step("fsync");
    must(ftruncate(fd, 5000) == 0 && fdatasync(fd) == 0, a);
    step("truncate, fdatasync");
    p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    must(p != MAP_FAILED, "mmap");
    p[4000] = 'm';
    must(msync(p, 8192, MS_SYNC) == 0 && munmap(p, 8192) == 0, "msync");
    close(fd);
    step("shared store, msync");
    snprintf(a, 96, "%s/chmod", at);
    must(chmod(a, 0600) == 0, a);
    step("chmod");
    must(setxattr(a, "user.x", "y", 1, 0) == 0, a);
    step("attribute");
    for (i = 0; i < 5; i++) {
        snprintf(a, 96, "%s/gone-%d", at, i);
        must(unlink(a) == 0, a);
    }
    step("five removals");
    snprintf(a, 96, "%s/move", at);
    snprintf(b, 96, "%s/moved", at);
    must(rename(a, b) == 0, a);
    step("rename");
    must(rename(b, a) == 0, a);
    step("rename back");
    snprintf(a, 96, "%s/dir", at);
    must(mkdir(a, 0755) == 0, a);
    step("mkdir");
    snprintf(b, 96, "%s/dir/file", at);
    put(b, 20000, 1);
    step("make, write, fsync");
    snprintf(a, 96, "%s/dir/link", at);
    must(link(b, a) == 0 && unlink(b) == 0 && unlink(a) == 0, a);
    step("link, two removals");
    snprintf(a, 96, "%s/dir", at);
    must(rmdir(a) == 0, a);
    step("rmdir");
    snprintf(a, 96, "%s/old", at);
    snprintf(b, 96, "%s/old/one", at);
    must(unlink(b) == 0 && rmdir(a) == 0, a);
    step("remove an old directory");
    snprintf(a, 96, "%s/symbolic", at);
    must(symlink("to", a) == 0, a);
    step("symlink");
    snprintf(a, 96, "%s/gone-1", at);
    put(a, 100, 0);
    step("make over a removed name");
    fd = open(at, O_RDONLY | O_DIRECTORY);
    must(fsync(fd) == 0 && syncfs(fd) == 0, "sync");
    close(fd);
    step("sync");
}
int main(void)
{
    static const char *roots[] = {"/tmp/back/low", "/tmp/back/plain"};
    char a[96];
    int i, r;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/tmp/back", 0755);
    mkdir("/tmp/merged", 0755);
    must(mount("/dev/disk0", "/tmp/back", "ext2", 0, NULL) == 0, "disk");
    must(!mkdir("/tmp/back/up", 0755) && !mkdir("/tmp/back/work", 0755), "layers");
    for (r = 0; r < 2; r++) {
        must(mkdir(roots[r], 0755) == 0, roots[r]);
        snprintf(a, 96, "%s/copy", roots[r]);
        put(a, 30000, 0);
        setxattr(a, "user.a", "b", 1, 0);
        snprintf(a, 96, "%s/chmod", roots[r]);
        put(a, 100, 0);
        snprintf(a, 96, "%s/move", roots[r]);
        put(a, 9000, 0);
        snprintf(a, 96, "%s/old", roots[r]);
        must(mkdir(a, 0755) == 0, a);
        snprintf(a, 96, "%s/old/one", roots[r]);
        put(a, 10, 0);
        for (i = 0; i < 5; i++) {
            snprintf(a, 96, "%s/gone-%d", roots[r], i);
            put(a, 10, 0);
        }
    }
    sync();
    step("made");
    must(mount("overlay", "/tmp/merged", "overlay", 0,
               "lowerdir=/tmp/back/low,upperdir=/tmp/back/up,workdir=/tmp/back/work") == 0, "overlay");
    step("mounted");
    changes("/tmp/merged");
    must(umount("/tmp/merged") == 0, "unmount");
    step("unmounted");
    changes("/tmp/back/plain");
    must(umount("/tmp/back") == 0, "unmount");
    printf("OVWRITES OK\n");
    reboot(RB_POWER_OFF);
    return 0;
}
