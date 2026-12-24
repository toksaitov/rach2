/*
 * vol.h: a volume that fails when it is told to: a loop device over a sparse
 * copy of a disk on a tmpfs of its own, whose holes take no write once the
 * tmpfs is full.
 */
#include <sys/ioctl.h>
#include <sys/statfs.h>

#define VOL_BLOCKS 256
static struct { long at; char data[4096]; } *vol_image[2];
static int vol_count[2];
struct vol { int loop, back; };

static void must(const char *what, long rc) { if (rc < 0) bad(what, rc, 0); }
/* Read the blocks of /dev/disk`n` that hold anything, once. */
static void vol_read(int n)
{
    static char b[1 << 20], none[4096];
    char p[32];
    long at = 0, got, i;
    int fd;
    if (vol_image[n]) return;
    vol_image[n] = malloc(VOL_BLOCKS * sizeof(*vol_image[n]));
    snprintf(p, sizeof(p), "/dev/disk%d", n);
    must(p, fd = open(p, O_RDONLY | O_CLOEXEC));
    while ((got = read(fd, b, sizeof(b))) > 0)
        for (i = 0; i < got; i += 4096, at += 4096)
            if (memcmp(b + i, none, 4096)) {
                if (vol_count[n] == VOL_BLOCKS) { bad("blocks of the image", at, n); return; }
                vol_image[n][vol_count[n]].at = at;
                memcpy(vol_image[n][vol_count[n]++].data, b + i, 4096);
            }
    must("the image", got);
    close(fd);
}
/* Mount a copy of disk `n`, of `type`, at /l. */
static void vol_make(struct vol *v, int n, const char *type)
{
    int i;
    vol_read(n);
    mkdir("/i", 0755); mkdir("/l", 0755);
    must("mount tmpfs", mount("i", "/i", "tmpfs", 0, "size=8m"));
    must("the image's file", v->back = open("/i/img", O_CREAT | O_RDWR | O_CLOEXEC, 0644));
    for (i = 0; i < vol_count[n]; i++) must("pwrite", pwrite(v->back, vol_image[n][i].data, 4096, vol_image[n][i].at));
    must("ftruncate", ftruncate(v->back, 64 << 20));
    must("/dev/loop0", v->loop = open("/dev/loop0", O_RDWR | O_CLOEXEC));
    must("LOOP_SET_FD", ioctl(v->loop, 0x4C00, v->back));
    must("mount the volume", mount("/dev/loop0", "/l", type, 0, ""));
}
/* Leave no room for a write into a hole. */
static void vol_fill(void)
{
    static char b[1 << 16];
    int fd = open("/i/fill", O_CREAT | O_RDWR | O_CLOEXEC, 0644), n = sizeof(b);
    while (n >= 4096) if (write(fd, b, n) < n) n /= 2;
    close(fd);
}
static void vol_end(struct vol *v)
{
    must("umount the volume", umount("/l"));
    must("LOOP_CLR_FD", ioctl(v->loop, 0x4C01, 0));
    close(v->loop); close(v->back);
    must("umount tmpfs", umount("/i"));
}
