/*
 * eio: calls that answered EIO when one request for memory was refused: swapon
 * of a file on ext4 and of a disk, at the read of the header; the open of a
 * passthrough file of FUSE, at the open of its backing file; and the unmount of
 * a file system below a stick that was pulled out. Each is made twice, on a
 * kernel with eio.patch, which with `eio.once` on its line refuses the first
 * request of each place and no later one, and logs it.
 *
 * Run as init by eio.sh. Powers off.
 */
#define _GNU_SOURCE
#include "../../94-big-lock/other-volumes/fuse.h"

#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/swap.h>
#include <sys/wait.h>

#define SWAP_BYTES (8u << 20)

struct backing { int32_t fd; uint32_t flags; uint64_t padding; };
#define BACKING_OPEN _IOW(229, 1, struct backing)

static int wrong;

/* A row: what the call `what` answered at first and when made again. */
static void row(const char *what, int first, int again)
{
    printf("EIO %-24s first: %s, again: %s\n", what, first ? strerror(first) : "ok",
           again ? strerror(again) : "ok");
    wrong += first != 0 || again != 0;
}

/* Make `path` a file to swap to. 0 or -1. */
static int swap_file(const char *path)
{
    static char page[4096];
    uint32_t *info = (uint32_t *)(void *)(page + 1024), i;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600), rc = 0;

    info[0] = 1;
    info[1] = SWAP_BYTES / 4096 - 1;
    memcpy(page + 4086, "SWAPSPACE2", 10);
    for (i = 0; rc == 0 && i < SWAP_BYTES / 4096; i++) {
        rc = write(fd, page, 4096) == 4096 ? 0 : -1;
        memset(page, 0, sizeof(page));
    }
    rc |= fsync(fd);
    close(fd);
    return rc;
}

static void swaps(const char *what, const char *path)
{
    int first = swapon(path, 0) == 0 ? 0 : errno, again;

    if (first == 0) {
        swapoff(path);
    }
    again = swapon(path, 0) == 0 ? 0 : errno;
    if (again == 0) {
        swapoff(path);
    }
    row(what, first, again);
}

/* Open the passthrough file /u/f twice with `flags`. */
static void opens(const char *what, int flags)
{
    int fd = open("/u/f", flags), first = fd >= 0 ? 0 : errno, again;

    if (fd >= 0) {
        close(fd);
    }
    fd = open("/u/f", flags);
    again = fd >= 0 ? 0 : errno;
    if (fd >= 0) {
        close(fd);
    }
    row(what, first, again);
}

static void passthrough(void)
{
    struct fctl *c = mmap(NULL, sizeof(*c), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    struct backing m = {0, 0, 0};
    struct stat st;
    char opt[96];
    pid_t server;
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);

    c->valid = 3600;
    c->flags = 1u << 30; /* INIT_EXT */
    c->flags2 = 1u << 5; /* PASSTHROUGH */
    c->depth = 1;
    c->oflags = 1u << 7; /* FOPEN_PASSTHROUGH */
    strcpy(c->back, "/tmp/back");
    m.fd = open(c->back, O_RDWR | O_CREAT, 0644);
    snprintf(opt, sizeof(opt), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    server = fork();
    if (server == 0) {
        fserve(fd, c);
        _exit(0);
    }
    if (mount("fuse", "/u", "fuse", 0, opt) != 0 || stat("/u/f", &st) != 0) {
        printf("EIO fuse: %s\n", strerror(errno));
        wrong++;
    }
    c->backing = (uint32_t)ioctl(fd, BACKING_OPEN, &m);
    opens("open of passthrough", O_RDWR);
    umount2("/u", MNT_DETACH);
    kill(server, SIGKILL);
    waitpid(server, NULL, 0);
}

static void pulled(void)
{
    struct stat st;
    int i, first, again = 0;

    for (i = 0; i < 200 && mount("/dev/disk2", "/a", "ext4", 0, NULL) != 0; i++) {
        usleep(50000);
    }
    mkdir("/a/b", 0755);
    if (mount("t", "/a/b", "tmpfs", 0, NULL) != 0) {
        printf("EIO below the stick: %s\n", strerror(errno));
        wrong++;
        return;
    }
    printf("EIO pull\n");
    for (i = 0; i < 400 && (stat("/a/none", &st) == 0 || errno != EIO); i++) {
        usleep(50000);
    }
    first = umount("/a/b") == 0 ? 0 : errno;
    if (first != 0) {
        again = umount("/a/b") == 0 ? 0 : errno;
    }
    row("umount below the stick", first, again);
    umount2("/a", MNT_DETACH);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/a", 0755);
    mkdir("/u", 0755);
    mkdir("/v", 0755);
    mount("d", "/dev", "devtmpfs", 0, NULL);
    if (mount("/dev/disk0", "/v", "ext4", 0, NULL) != 0 || swap_file("/v/swap") != 0) {
        printf("EIO the volume: %s\n", strerror(errno));
        wrong++;
    }
    swaps("swapon of a file", "/v/swap");
    swaps("swapon of a disk", "/dev/disk1");
    passthrough();
    pulled();
    umount("/v");
    printf("EIO end: %d wrong\n", wrong);
    reboot(RB_POWER_OFF);
    return 0;
}
