/*
 * pinned: a seal against writing of a memfd whose page a device may still
 * write: one an io_uring has as a registered buffer after its mapping is gone,
 * which Linux keeps pinned and Rach2 takes back at the unmap, and one of a
 * udmabuf.
 * Run as init of a guest, or under another pid on Linux.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static void seal(int fd, const char *when)
{
    int rc = fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE);

    printf("pinned: %-28s %s, seals %d\n", when, rc < 0 ? strerror(errno) : "sealed",
           fcntl(fd, F_GET_SEALS));
}

static void udmabuf(void)
{
    struct {
        unsigned fd, flags;
        unsigned long long offset, size;
    } make;
    int fd = memfd_create("u", MFD_ALLOW_SEALING), dev, buf;

    ftruncate(fd, 65536);
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    dev = open("/dev/udmabuf", O_RDWR);
    make.fd = (unsigned)fd;
    make.flags = 1;
    make.offset = 0;
    make.size = 65536;
    buf = dev < 0 ? -1 : ioctl(dev, _IOW('u', 0x42, make), &make);
    printf("pinned: the udmabuf %s\n", buf < 0 ? strerror(errno) : "is made");
    seal(fd, "a udmabuf's:");
    close(buf);
    seal(fd, "the udmabuf gone:");
    close(dev);
    close(fd);
}

int main(void)
{
    unsigned params[30];
    struct iovec v;
    int fd = memfd_create("p", MFD_ALLOW_SEALING), ring;
    char *m;

    memset(params, 0, sizeof(params));
    ftruncate(fd, 65536);
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    m[8192] = 1;
    ring = (int)syscall(425, 4, params);
    v.iov_base = m + 8192;
    v.iov_len = 4096;
    printf("pinned: the ring %s, the buffer %s\n", ring < 0 ? strerror(errno) : "is made",
           syscall(427, ring, 0, &v, 1) != 0 ? strerror(errno) : "is registered");
    seal(fd, "mapped and pinned:");
    munmap(m, 65536);
    seal(fd, "pinned:");
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    printf("pinned: a mapping after the refusal: %s\n", m == MAP_FAILED ? strerror(errno) : "made");
    if (m != MAP_FAILED) {
        munmap(m, 65536);
    }
    syscall(427, ring, 1, NULL, 0);
    seal(fd, "neither:");
    if (getpid() == 1) {
        mkdir("/dev", 0755);
        mount("dev", "/dev", "devtmpfs", 0, NULL);
    }
    udmabuf();
    printf("pinned: end\n");
    fflush(stdout);
    if (getpid() == 1) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
