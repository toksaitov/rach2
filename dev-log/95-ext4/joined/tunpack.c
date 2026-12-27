/*
 * tunpack.c: init of a guest in which a TCP peer behind a TUN of the machine
 * itself writes a stream as packets of up to 64 KiB with a segment size, as
 * wireguard-go does, to a socket there.
 *
 * For each round it prints the rate, the packets written, the acknowledgements
 * read back and the bytes that came wrong, one in 997 looked at:
 * `TUN ROUND MiB/s packets N acks N bad N`. It runs on Rach2 and on Linux,
 * whose module it loads from /m/tun.ko. t.rounds=N on the kernel's line sets
 * the rounds.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TOTAL        (256u << 20)
#define MSS          1240u /* a segment of Tailscale's MTU of 1280 */
#define MOST         (52u * MSS)
#define HDR          10u /* the virtio header, then the IPv4 header */
#define HERE         0x0A090001u
#define PEER         0x0A090002u
#define PORT         5001u
#define TUNSETIFF_   0x400454CAu
#define TUN_FLAGS    (0x0001 | 0x1000 | 0x4000) /* a TUN, no packet information, the header */
#define FIN          0x01u
#define SYN          0x02u
#define RST          0x04u
#define PSH          0x08u
#define ACK          0x10u
#define DATA(offset) ((uint8_t)((offset) % 251u))

static int tun, listener;
static unsigned bad;
static uint8_t packet[HDR + 40 + MOST];

/** The one's complement sum of the `n` bytes at `p`, folded, begun at `s`. */
static uint32_t sum(const uint8_t *p, uint32_t n, uint32_t s)
{
    uint32_t i;

    for (i = 0; i + 1 < n; i += 2) {
        s += (uint32_t)p[i] << 8 | p[i + 1];
    }
    while (s >> 16) {
        s = (s & 0xFFFFu) + (s >> 16);
    }
    return s;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/** Write the peer's packet from `port` with `len` bytes of data, which lie in
 * place, its checksum left to the kernel. A SYN has the options of the MSS and
 * of a window scale of 7. */
static void out(uint32_t port, uint32_t seq, uint32_t ack, uint32_t flags, uint32_t len)
{
    static const uint8_t options[8] = {2, 4, MSS >> 8, MSS & 255, 1, 3, 3, 7};
    uint8_t *ip = packet + HDR, *tcp = ip + 20;
    uint32_t tcp_len = 20 + len;

    memset(packet, 0, HDR + 40);
    if (flags & SYN) {
        memcpy(tcp + 20, options, sizeof(options));
        tcp_len += sizeof(options);
    }
    packet[0] = 1;  /* the checksum is wanted, */
    packet[6] = 20; /* from the TCP header on, */
    packet[8] = 16; /* at its field */
    if (len > MSS) {
        packet[1] = 1; /* TCP over IPv4, in segments of MSS */
        packet[2] = 40;
        packet[4] = MSS & 255;
        packet[5] = MSS >> 8;
    }
    ip[0] = 0x45;
    put16(ip + 2, 20 + tcp_len);
    ip[6] = 0x40;
    ip[8] = 64;
    ip[9] = 6;
    put32(ip + 12, PEER);
    put32(ip + 16, HERE);
    put16(ip + 10, ~sum(ip, 20, 0));
    put16(tcp, port);
    put16(tcp + 2, PORT);
    put32(tcp + 4, seq);
    put32(tcp + 8, ack);
    tcp[12] = flags & SYN ? 0x70 : 0x50;
    tcp[13] = (uint8_t)flags;
    put16(tcp + 14, 0xFFFF);
    put16(tcp + 16, sum(ip + 12, 8, 6 + tcp_len));
    if (write(tun, packet, HDR + 20 + tcp_len) != (ssize_t)(HDR + 20 + tcp_len)) {
        printf("TUN write: %s\n", strerror(errno));
    }
}

/** Read the stream of one connection to its end. */
static void *reader(void *arg)
{
    static uint8_t buf[1 << 18];
    int s = accept(listener, NULL, NULL);
    uint32_t got = 0;
    ssize_t n, i;

    while ((n = read(s, buf, sizeof(buf))) > 0) {
        for (i = 0; i < n; i += 997) {
            bad += buf[i] != DATA(got + (uint32_t)i);
        }
        got += (uint32_t)n;
    }
    if (got != TOTAL) {
        printf("TUN short: %u\n", got);
    }
    close(s);
    return arg;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** The window scale among the options of the TCP header at `tcp`. */
static uint32_t scale_of(const uint8_t *tcp)
{
    const uint8_t *o = tcp + 20, *end = tcp + (tcp[12] >> 4) * 4;

    while (o < end && *o != 0 && *o != 3) {
        o += *o == 1 || o[1] == 0 ? 1 : o[1];
    }
    return o < end && *o == 3 ? o[2] : 0;
}

/** One connection: the handshake, the stream as fast as the window lets it go,
 * and the FIN. */
static void round_of(int round)
{
    uint32_t port = 20000u + (uint32_t)round, first = 1001, irs = 0;
    uint32_t sent = 0, una = 0, window = 0, scale = 0, acks = 0, packets = 0, n, i;
    double since = 0;
    pthread_t t;
    int up = 0;

    pthread_create(&t, NULL, reader, NULL);
    out(port, first - 1, 0, SYN, 0);
    while (una != TOTAL) {
        struct pollfd p = {tun, POLLIN, 0};
        uint8_t in[2048];
        const uint8_t *tcp = in + HDR + 20;
        int room;

        n = TOTAL - sent < MOST ? TOTAL - sent : MOST;
        if (up && sent == una && n > window) {
            n = window - window % MSS; /* a first window below one packet */
        }
        room = up && n != 0 && sent + n - una <= window;
        if (poll(&p, 1, room ? 0 : 1000) > 0 && read(tun, in, sizeof(in)) >= (ssize_t)HDR + 40 &&
            in[HDR] == 0x45 && in[HDR + 9] == 6 && ((uint32_t)tcp[2] << 8 | tcp[3]) == port) {
            window = ((uint32_t)tcp[14] << 8 | tcp[15]) << scale;
            if (tcp[13] & RST) {
                printf("TUN reset\n");
                break;
            }
            if (tcp[13] & SYN) {
                irs = get32(tcp + 4) + 1;
                scale = scale_of(tcp);
                out(port, first, irs, ACK, 0);
                since = now();
                up = 1;
            } else {
                una = get32(tcp + 8) - first;
                acks++;
            }
            continue;
        }
        if (room) {
            for (i = 0; i < n; i++) {
                packet[HDR + 40 + i] = DATA(sent + i);
            }
            out(port, first + sent, irs, sent + n == TOTAL ? ACK | PSH : ACK, n);
            sent += n;
            packets++;
        }
    }
    printf("TUN %d %.1f MiB/s packets %u acks %u bad %u\n", round, (TOTAL >> 20) / (now() - since),
           packets, acks, bad);
    out(port, first + sent, irs, ACK | FIN, 0);
    pthread_join(t, NULL);
}

/** Make the TUN, 10.9.0.1/24, up. */
static void make_tun(void)
{
    struct sockaddr_in a = {AF_INET, 0, {0}, {0}};
    struct ifreq r;
    int s = open("/m/tun.ko", O_RDONLY);

    if (s >= 0) {
        syscall(SYS_finit_module, s, "", 0);
        close(s);
    }
    tun = open("/dev/net/tun", O_RDWR);
    memset(&r, 0, sizeof(r));
    memcpy(r.ifr_name, "tun0", 5);
    r.ifr_flags = TUN_FLAGS;
    if (tun < 0 || ioctl(tun, TUNSETIFF_, &r) != 0) {
        printf("TUN set: %s\n", strerror(errno));
    }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    a.sin_addr.s_addr = htonl(HERE);
    memcpy(&r.ifr_addr, &a, sizeof(a));
    ioctl(s, SIOCSIFADDR, &r);
    a.sin_addr.s_addr = htonl(0xFFFFFF00u);
    memcpy(&r.ifr_netmask, &a, sizeof(a));
    ioctl(s, SIOCSIFNETMASK, &r);
    r.ifr_flags = IFF_UP | IFF_RUNNING;
    ioctl(s, SIOCSIFFLAGS, &r);
    close(s);
}

int main(void)
{
    struct sockaddr_in a = {AF_INET, htons(PORT), {htonl(HERE)}, {0}};
    char words[1024] = "";
    const char *w;
    int fd, i, rounds = 3;

    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    if (open("/dev/console", O_RDWR) == 0) {
        dup2(0, 1);
        dup2(0, 2);
    }
    fd = open("/proc/cmdline", O_RDONLY);
    if (read(fd, words, sizeof(words) - 1) > 0 && (w = strstr(words, "t.rounds=")) != NULL) {
        rounds = atoi(w + 9);
    }
    close(fd);
    make_tun();
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(listener, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(listener, 5) != 0) {
        printf("TUN listen: %s\n", strerror(errno));
    }
    for (i = 0; i < rounds; i++) {
        round_of(i);
    }
    reboot(RB_POWER_OFF);
    return 0;
}
