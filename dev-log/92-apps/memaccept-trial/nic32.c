/*
 * nic32: compare what a 32-bit program reads of a network card with what
 * the 64-bit ip(8) shows, for the memory list's trial (nic.sh).
 *
 *   nic32 NAME HWADDR FLAGS INDEX [IPV4]
 *
 * Reads the card NAME by the SIOCGIF ioctls and if_nametoindex(3), and
 * prints for each whether it matches the argument. No answer is printed,
 * since the record is public. The exit status is 0 when each matches, 1
 * when one does not and 2 for a usage error.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

/* The flags that ip(8) names and the ioctl gives. */
#define SHOWN                                                                                      \
    (IFF_UP | IFF_BROADCAST | IFF_LOOPBACK | IFF_POINTOPOINT | IFF_NOARP | IFF_PROMISC |           \
     IFF_MULTICAST)

static int bad;

/** Print the verdict on `what`, whose call returned `rc`, negative with
 * errno set for a failure, and whose answer is the expected one when `same`. */
static void row(const char *what, int rc, int same)
{
    if (rc < 0) {
        printf("nic32: %s: FAIL: %s\n", what, strerror(errno));
    } else {
        printf("nic32: %s: %s\n", what, same ? "matches" : "FAIL: differs");
    }
    bad |= rc < 0 || !same;
}

/** Make the request `request` for the card `name` into `r`; ioctl's answer. */
static int ask(int fd, const char *name, unsigned long request, struct ifreq *r)
{
    memset(r, 0, sizeof(*r));
    strncpy(r->ifr_name, name, IFNAMSIZ - 1);
    return ioctl(fd, request, r);
}

int main(int argc, char **argv)
{
    struct ifreq r;
    const unsigned char *m = (const unsigned char *)r.ifr_hwaddr.sa_data;
    char hw[18];
    unsigned index, want;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), rc;

    if (argc < 5 || argc > 6 || fd < 0) {
        fputs("usage: nic32 NAME HWADDR FLAGS INDEX [IPV4]\n", stderr);
        return 2;
    }
    want = (unsigned)strtoul(argv[4], NULL, 10);
    printf("nic32: a %u-bit program\n", (unsigned)sizeof(void *) * 8);
    rc = ask(fd, argv[1], SIOCGIFHWADDR, &r);
    snprintf(hw, sizeof(hw), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    row("hardware address by ioctl", rc, strcmp(hw, argv[2]) == 0);
    rc = ask(fd, argv[1], SIOCGIFFLAGS, &r);
    row("flags by ioctl", rc,
        ((unsigned)(unsigned short)r.ifr_flags & SHOWN) == strtoul(argv[3], NULL, 10));
    rc = ask(fd, argv[1], SIOCGIFINDEX, &r);
    row("index by ioctl", rc, (unsigned)r.ifr_ifindex == want);
    index = if_nametoindex(argv[1]);
    row("index by if_nametoindex", index != 0 ? 0 : -1, index == want);
    if (argc > 5) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)&r.ifr_addr;

        rc = ask(fd, argv[1], SIOCGIFADDR, &r);
        row("IPv4 address by ioctl", rc, a->sin_addr.s_addr == inet_addr(argv[5]));
    }
    printf("nic32: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
