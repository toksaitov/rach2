/* kept.c: what a call that was refused memory left behind for good: a shared
 * mapping with no name, a loop device with no path of its file, the lo of a new
 * network namespace without ::1, and another name for an open file after a
 * rename between two links of it, which changes nothing. Each is judged forty
 * times by what /proc or the device then says. /mnt has an ext4 volume.
 *
 * An init mounts /proc, /sys and /dev and runs it, on a kernel that refuses
 * each request for memory once (loop a's trial kernel of #7242). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 40

/* musl has no copies of linux/loop.h, linux/netlink.h and linux/rtnetlink.h. */
#define LOOP_SET_FD       0x4C00
#define LOOP_CLR_FD       0x4C01
#define LOOP_GET_STATUS64 0x4C05
#define NETLINK_ROUTE     0
#define RTM_NEWLINK       16
#define NLM_F_REQUEST     1
#define NLM_F_ACK         4

struct loop_info64 {
    uint64_t lo_device, lo_inode, lo_rdevice, lo_offset, lo_sizelimit;
    uint32_t lo_number, lo_encrypt_type, lo_encrypt_key_size, lo_flags;
    uint8_t lo_file_name[64], lo_crypt_name[64], lo_encrypt_key[32];
    uint64_t lo_init[2];
};
struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type, nlmsg_flags;
    uint32_t nlmsg_seq, nlmsg_pid;
};
struct ifinfomsg {
    uint8_t ifi_family, pad;
    uint16_t ifi_type;
    int32_t ifi_index;
    uint32_t ifi_flags, ifi_change;
};

/* Whether a line of `path` holds `text`. */
static int holds(const char *path, const char *text)
{
    char line[600];
    FILE *f = fopen(path, "r");
    int found = 0;

    while (f && fgets(line, sizeof line, f)) {
        found |= strstr(line, text) != NULL;
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/* 1 right, 0 wrong, -1 failed. */
static int shm_named(void)
{
    int id = shmget(0x7242, 4096, IPC_CREAT | 0600), ok;
    void *at = shmat(id, NULL, 0);

    if (id < 0 || at == (void *)-1) {
        return -1;
    }
    ok = holds("/proc/self/maps", "/SYSV00007242");
    shmdt(at);
    shmctl(id, IPC_RMID, NULL);
    return ok;
}

static int zero_named(void)
{
    void *at = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int ok;

    if (at == MAP_FAILED) {
        return -1;
    }
    ok = holds("/proc/self/maps", "/dev/zero (deleted)");
    munmap(at, 4096);
    return ok;
}

static int loop_named(void)
{
    struct loop_info64 info;
    int file = open("/tmp/backing", O_RDWR | O_CREAT, 0600), dev = open("/dev/loop0", O_RDWR),
        ok = -1;

    if (file >= 0 && dev >= 0 && ftruncate(file, 65536) == 0 &&
        ioctl(dev, LOOP_SET_FD, file) == 0) {
        memset(&info, 0, sizeof info);
        ok = ioctl(dev, LOOP_GET_STATUS64, &info) == 0 &&
             strcmp((char *)info.lo_file_name, "/tmp/backing") == 0;
        ioctl(dev, LOOP_CLR_FD, 0);
    }
    close(file);
    close(dev);
    return ok;
}

/* Bring the lo of a new network namespace up, by netlink or by an ioctl. */
static int lo_whole(int by_netlink)
{
    int pid = fork(), status;

    if (pid == 0) {
        struct {
            struct nlmsghdr h;
            struct ifinfomsg i;
        } req;
        struct ifreq r;
        int s, rc;

        if (unshare(CLONE_NEWNET) != 0) {
            _exit(2);
        }
        if (by_netlink) {
            char buf[1024];
            s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
            memset(&req, 0, sizeof req);
            req.h.nlmsg_len = sizeof req;
            req.h.nlmsg_type = RTM_NEWLINK;
            req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
            req.i.ifi_index = 1;
            req.i.ifi_flags = req.i.ifi_change = IFF_UP;
            rc = send(s, &req, sizeof req, 0) == sizeof req && recv(s, buf, sizeof buf, 0) >= 20 &&
                 *(int *)(buf + 16) == 0;
        } else {
            s = socket(AF_INET, SOCK_DGRAM, 0);
            memset(&r, 0, sizeof r);
            strcpy(r.ifr_name, "lo");
            r.ifr_flags = IFF_UP;
            rc = ioctl(s, SIOCSIFFLAGS, &r) == 0;
        }
        _exit(!rc ? 2 : holds("/proc/net/if_inet6", "00000000000000000000000000000001") ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    return !WIFEXITED(status) || WEXITSTATUS(status) == 2 ? -1 : WEXITSTATUS(status) == 0;
}
static int lo_ioctl(void)
{
    return lo_whole(0);
}
static int lo_netlink(void)
{
    return lo_whole(1);
}

/* A rename of one link of a file to another changes nothing. */
static int link_kept(const char *dir)
{
    char a[64], b[64], at[32], is[128];
    int f, n, ok;

    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    unlink(a);
    unlink(b);
    f = open(a, O_CREAT | O_RDWR, 0600);
    if (f < 0 || link(a, b) != 0 || rename(a, b) != 0) {
        close(f);
        return -1;
    }
    snprintf(at, sizeof at, "/proc/self/fd/%d", f);
    n = (int)readlink(at, is, sizeof is - 1);
    is[n > 0 ? n : 0] = 0;
    ok = strcmp(is, a) == 0;
    close(f);
    return ok;
}
static int link_tmpfs(void)
{
    return link_kept("/links");
}
static int link_disk(void)
{
    return link_kept("/mnt");
}
static int link_overlay(void)
{
    return link_kept("/ov/m");
}

static void judge(const char *name, int (*one)(void))
{
    int i, wrong = 0, failed = 0;

    for (i = 0; i < ROUNDS; i++) {
        int is = one();
        wrong += is == 0;
        failed += is < 0;
    }
    printf("kept: %-28s %d wrong, %d failed of %d\n", name, wrong, failed, ROUNDS);
    fflush(stdout);
}

int main(void)
{
    mkdir("/links", 0755);
    mount("t", "/links", "tmpfs", 0, NULL);
    mount("/dev/vda", "/mnt", "ext4", 0, NULL);
    mkdir("/ov", 0755);
    mount("t", "/ov", "tmpfs", 0, NULL);
    mkdir("/ov/l", 0755), mkdir("/ov/u", 0755), mkdir("/ov/w", 0755), mkdir("/ov/m", 0755);
    mount("o", "/ov/m", "overlay", 0, "lowerdir=/ov/l,upperdir=/ov/u,workdir=/ov/w");
    judge("shmat's name in maps", shm_named);
    judge("shared memory's name in maps", zero_named);
    judge("a loop device's file", loop_named);
    judge("::1 on lo, by an ioctl", lo_ioctl);
    judge("::1 on lo, by netlink", lo_netlink);
    judge("a name kept on tmpfs", link_tmpfs);
    judge("a name kept on ext4", link_disk);
    judge("a name kept on an overlay", link_overlay);
    return 0;
}
