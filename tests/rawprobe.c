/**
 * rawprobe: the raw ICMP socket, on which `ping` and `traceroute` are built.
 *
 * A raw socket receives whole IPv4 datagrams of one protocol, header
 * included, and sends a message the caller built, with the header supplied
 * for it. The rows check what a working ping would not notice:
 *
 * * an ordinary user is refused one (EPERM), and one of protocol 0 is
 *   refused too (EPROTONOSUPPORT);
 * * a datagram reaches every raw socket, byte for byte the same, and the
 *   kernel's own ICMP still answers: a kernel that handed each datagram to
 *   one socket would pass a test with a single ping in it;
 * * `IP_TTL`, the one option traceroute sets, is kept and read back, and the
 *   time-exceeded message a hop limit of one draws arrives on both sockets;
 * * `IP_HDRINCL` is refused rather than accepted and ignored;
 * * a message past the largest datagram's 65515 bytes of payload is refused,
 *   and one for an address whose hardware address is not known yet is
 *   accepted, since the request has gone and a datagram promises no delivery;
 * * the queue holds what SO_RCVBUF allows: at its least, 2304 bytes, three
 *   replies of 800 bytes of data of nine are queued, read once
 *   /proc/net/snmp has counted nine ICMP messages received since the queue
 *   was emptied, and 30 seconds of waiting end a wait for replies lost;
 * * eight more raw sockets open at once, and while two children hold full
 *   descriptor tables of sockets a socket still opens and the first raw
 *   socket still receives.
 *
 * For the suite's capture checker (`pcapcheck rawwire`) it also sends raw
 * datagrams with hop limits 1 to 3, datagram sends with 4 to 6, and a message
 * with a wrong checksum, which must cross the wire as written. A stack that
 * ignored IP_TTL or recomputed the checksum would show it only on the wire.
 * Booted with an address and no gateway, it checks the refusals of the
 * first row and then only that a raw send and a datagram send off the subnet
 * are ENETUNREACH.
 *
 * An echo reply is taken once the kernel's own ping has returned with it,
 * and a time-exceeded message is waited for in poll with no timeout; the
 * case's watchdog ends a run in which it never comes.
 *
 * Runs on the test image with QEMU's user network, where 10.0.2.2 is the
 * gateway and answers. A native run (probe_args.h) gives the addresses of
 * its own network: `gateway=A.B.C.D`, a router that answers echoes and sends
 * time-exceeded for a hop limit of one, or else the address of
 * `peer=A.B.C.D:PORT`; `far=A.B.C.D`, an address reached through it, in
 * place of 8.8.8.8; and `empty=A.B.C.D`, an address on the subnet that
 * nobody has, in place of 10.0.2.9. It gives `ids=OLD:NEW,...` for the
 * ordinary user 1000, and `machine=native`, with which the probe leaves out
 * the sends for the capture checker, which only the suite's capture reads.
 * Prints "RAWPROBE START", then "  FAIL: " and the row for each failure,
 * then "RAWPROBE OK" and exits 0, or "RAWPROBE FAIL" and exits with the
 * count of failures. Freestanding; direct system calls (probe.h).
 *
 * Beside its own lines it writes etude's report records (probe_report.h),
 * one assertion for each row, failed by the first of its checks that does
 * not hold. The case is the one ETUDE_CASE names, or else
 * machine.raw.rawprobe, or machine.raw.static on a boot with no gateway;
 * their scenario runs the probe at the debug shell. The branch of the group
 * `capture` says whether the sends for the capture checker were made.
 */

#include "probe.h"
#include "probe_args.h"
#include "probe_report.h"

typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;

#define AF_INET    2
#define SOCK_DGRAM 2
#define SOCK_RAW   3

#define IPPROTO_ICMP 1
#define IPPROTO_RAW  255

#define SOL_IP     0
#define SOL_SOCKET 1
#define SO_RCVBUF  8
#define IP_TTL     2
#define IP_HDRINCL 3

#define POLLIN 0x001

#define EPERM           1
#define EAGAIN          11
#define EMFILE          24
#define EMSGSIZE        90
#define ENOBUFS         105
#define ENETUNREACH     101
#define ENOMEM          12
#define ENOPROTOOPT     92
#define EPROTONOSUPPORT 93

#define MSG_DONTWAIT 0x40

/* The addresses of the network QEMU puts a guest on. */
#define QEMU_GATEWAY    0x0A000202u /* 10.0.2.2, answers */
#define QEMU_OFFSUBNET  0x08080808u /* 8.8.8.8, reached through the gateway */
#define QEMU_UNRESOLVED 0x0A000209u /* 10.0.2.9, on the subnet, nothing there */

/* The addresses the rows use, in host byte order: QEMU's, or those the
 * arguments give (`addresses`). */
static uint32_t gateway_ip, offsubnet_ip, unresolved_ip;

#define ICMP_ECHO_REPLY    0
#define ICMP_ECHO_REQUEST  8
#define ICMP_TIME_EXCEEDED 11

/* The echo request of the queue row: 8 bytes of header and 800 of data,
 * whose reply is 828 bytes with its IPv4 header. Three replies fill a
 * queue of 2304 bytes whatever record of under 324 bytes the kernel keeps
 * beside each: two of them and their records hold less, three alone more. */
#define QUEUE_ECHO 808

struct pollfd_probe {
    int fd;
    short events;
    short revents;
};

/** exit(2); does not return. */
static void sys_exit(int status)
{
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}
/** close(2). */
static int sys_close(int fd)
{
    return syscall1(SYS_CLOSE, fd);
}
/** The socket operation `call` on `args` (`sock_call`), as an int. */
static int socketcall(int call, unsigned long *args)
{
    return (int)sock_call(call, args);
}
/** pipe(2): the two ends in `fds`; 0, or the negative errno. */
static int sys_pipe(int *fds)
{
    return syscall1(SYS_PIPE, (long)fds);
}
/** poll(2), with `timeout` in milliseconds. */
static int sys_poll(struct pollfd_probe *fds, unsigned int n, int timeout)
{
    return syscall3(SYS_POLL, (long)fds, (int)n, timeout);
}
/** Sleep for `ms` milliseconds (nanosleep(2)). */
static void nap_ms(int ms)
{
    long ts[2];

    ts[0] = ms / 1000;
    ts[1] = (ms % 1000) * 1000000;
    /* interval: the ICMP count every 10 ms, and time for each reply */
    syscall3(SYS_NANOSLEEP, (long)ts, 0, 0);
}

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}
/** Write the string `s` to standard output. */
static void say(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
}
/** Write `v` in decimal to standard output. */
static void say_int(int v)
{
    char b[16];
    int i = 15, neg = 0;

    b[i] = '\0';
    if (v < 0) {
        neg = 1;
        v = -v;
    }
    if (v == 0) {
        b[--i] = '0';
    }
    while (v > 0) {
        b[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    if (neg) {
        b[--i] = '-';
    }
    say(b + i);
}

/* The rows that have failed, which is the exit status. */
static int fails = 0;

/* The first check of the current row that failed, or NULL while each held. */
static const char *row_why;

/** Unless `cond`, count a failed row and print "  FAIL: `msg`". */
static void check(int cond, const char *msg)
{
    if (!cond) {
        fails++;
        if (row_why == 0) {
            row_why = msg;
        }
        say("  FAIL: ");
        say(msg);
        say("\n");
    }
}

/** The same, with the value `n` the row got. */
static void check_n(int cond, const char *msg, int n)
{
    if (!cond) {
        fails++;
        if (row_why == 0) {
            row_why = msg;
        }
        say("  FAIL: ");
        say(msg);
        say(" (");
        say_int(n);
        say(")\n");
    }
}

/** Report the path's next assertion, the row just checked: held when each of
 * its checks held, and otherwise failed, naming the first that did not. */
static void row_end(void)
{
    static const char lead[] = "this did not hold: ";
    char why[ETUDE_REPORT_LINE_MAX];
    int n = 0, k = 0;

    if (row_why == 0) {
        report_held();
        return;
    }
    while (lead[n] != '\0') {
        why[n] = lead[n];
        n++;
    }
    while (row_why[k] != '\0' && n < (int)sizeof(why) - 1) {
        why[n++] = row_why[k++];
    }
    why[n] = '\0';
    report_missed(why);
    row_why = 0;
}

/** The 16-bit one's complement checksum an ICMP message carries. */
static uint16_t icmp_checksum(const uint8_t *buf, int len)
{
    uint32_t sum = 0;
    int i;

    for (i = 0; i + 1 < len; i += 2) {
        sum += (uint32_t)((buf[i] << 8) | buf[i + 1]);
    }
    if (i < len) {
        sum += (uint32_t)(buf[i] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xffffu);
}

/** Fill the 16-byte sockaddr_in `out` with `ip` and `port`, both in host
 * order; a raw socket's port is 0. */
static void sockaddr_for(uint8_t *out, uint32_t ip, uint16_t port)
{
    int i;

    for (i = 0; i < 16; i++) {
        out[i] = 0;
    }
    out[0] = AF_INET;
    out[2] = (uint8_t)((port >> 8) & 0xff);
    out[3] = (uint8_t)(port & 0xff);
    out[4] = (uint8_t)((ip >> 24) & 0xff);
    out[5] = (uint8_t)((ip >> 16) & 0xff);
    out[6] = (uint8_t)((ip >> 8) & 0xff);
    out[7] = (uint8_t)(ip & 0xff);
}

/** Open a raw ICMP socket, with `args` as the call's scratch space: the
 * descriptor, or the negative errno. */
static int raw_socket(unsigned long *args)
{
    args[0] = AF_INET;
    args[1] = SOCK_RAW;
    args[2] = IPPROTO_ICMP;
    return socketcall(SC_SOCKET, args);
}

/** Read one waiting datagram without blocking; the length, or the errno. */
static int raw_take(unsigned long *args, int fd, uint8_t *buf, int cap)
{
    args[0] = (uint32_t)fd;
    args[1] = (unsigned long)buf;
    args[2] = (uint32_t)cap;
    args[3] = MSG_DONTWAIT;
    args[4] = 0;
    args[5] = 0;
    return socketcall(SC_RECVFROM, args);
}

/**
 * Take the datagrams waiting on `fd`, without blocking, until one of ICMP
 * type `want`.
 *
 * Returns its length, with the datagram in `buf`, or 0 when the queue holds
 * none. Other ICMP queued before it is taken and skipped, so a reply to
 * something else cannot be mistaken for the message under test.
 *
 * `ip_rx` gives a datagram to every raw socket of its protocol before ICMP
 * sees it, so the reply that ends the kernel's own ping is already queued on
 * each raw socket when the ping returns, and a datagram `wait_for_icmp` saw
 * on one socket is already on the others: neither needs a wait.
 */
static int take_icmp(unsigned long *args, int fd, uint8_t *buf, int cap, int want)
{
    for (;;) {
        int n = raw_take(args, fd, buf, cap);
        int hdr;

        if (n < 0) {
            return 0;
        }
        if (n < 20) {
            continue;
        }
        hdr = (buf[0] & 0x0f) * 4;
        if (n > hdr && buf[hdr] == (uint8_t)want) {
            return n;
        }
    }
}

/**
 * Wait in poll, with no timeout, for a datagram of ICMP type `want` on `fd`,
 * and take it as `take_icmp` does.
 *
 * Returns its length, with the datagram in `buf`, or 0 when poll ends with
 * nothing to read. A message that never comes leaves the probe waiting, and
 * the case's watchdog ends the run.
 */
static int wait_for_icmp(unsigned long *args, int fd, uint8_t *buf, int cap, int want)
{
    struct pollfd_probe pfd;

    for (;;) {
        int n;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (sys_poll(&pfd, 1, -1) != 1 || !(pfd.revents & POLLIN)) {
            return 0;
        }
        n = take_icmp(args, fd, buf, cap, want);
        if (n > 0) {
            return n;
        }
    }
}

/** open(2), read-only. */
static int sys_open_ro(const char *path)
{
    return syscall3(SYS_OPEN, (long)path, (long)0, (long)0);
}

/** read(2). */
static int sys_read(int fd, void *buf, int n)
{
    return syscall3(SYS_READ, (long)fd, (long)buf, (long)n);
}

/** 1 if `needle` occurs in `hay[0..len)`, else 0. */
static int contains(const char *hay, int len, const char *needle)
{
    int nl = 0, i, j;

    while (needle[nl]) {
        nl++;
    }
    for (i = 0; i + nl <= len; i++) {
        for (j = 0; j < nl && hay[i + j] == needle[j]; j++) {
            ;
        }
        if (j == nl) {
            return 1;
        }
    }
    return 0;
}

/* /proc/net/snmp, read by `icmp_in_msgs`. */
static char snmp[2048];

/**
 * The machine's count of ICMP messages received, InMsgs of the Icmp line of
 * /proc/net/snmp, or 0xFFFFFFFF when the file or the line cannot be read.
 * `ip_rx` hands a datagram to the raw sockets before ICMP counts it, so a
 * message counted has been queued, or dropped by a full queue.
 */
static uint32_t icmp_in_msgs(void)
{
    int fd, n = 0, r, i;
    uint32_t v = 0;

    fd = sys_open_ro("/proc/net/snmp");
    if (fd < 0) {
        return 0xFFFFFFFFu;
    }
    while (n < (int)sizeof(snmp) - 1 &&
           (r = sys_read(fd, snmp + n, (int)sizeof(snmp) - 1 - n)) > 0) {
        n += r;
    }
    sys_close(fd);
    for (i = 0; i + 7 < n; i++) {
        if (snmp[i] == '\n' && contains(snmp + i + 1, 6, "Icmp: ") && snmp[i + 7] >= '0' &&
            snmp[i + 7] <= '9') {
            for (i += 7; i < n && snmp[i] >= '0' && snmp[i] <= '9'; i++) {
                v = v * 10 + (uint32_t)(snmp[i] - '0');
            }
            return v;
        }
    }
    return 0xFFFFFFFFu;
}

/**
 * Wait until the machine has counted `count` ICMP messages received since it
 * counted `base`, looking every 10 ms. Returns 1 once they have arrived, and
 * 0 when the count cannot be read. Messages lost leave it waiting, and the
 * case's watchdog ends it.
 */
static int icmp_arrived(uint32_t base, uint32_t count)
{
    uint32_t arrived = base;

    while (arrived != 0xFFFFFFFFu && arrived - base < count) {
        nap_ms(10);
        arrived = icmp_in_msgs();
    }
    return base != 0xFFFFFFFFu && arrived != 0xFFFFFFFFu && arrived - base >= count;
}

/* The boot line, read from /proc/cmdline. */
static char cmdline[512];

/**
 * Whether this boot was given an address and no gateway: the boot line has
 * `rach2.ip=` with an address, not `none`, which leaves the interface to a
 * program such as a DHCP client, and no `rach2.gateway=`.
 *
 * The suite boots the probe both ways. With no route off the subnet the
 * probe checks that the machine says so, and cannot wait for the gateway's
 * answers.
 */
static int booted_without_a_route(void)
{
    int fd, n = 0;

    fd = sys_open_ro("/proc/cmdline");
    if (fd < 0) {
        return 0;
    }
    n = sys_read(fd, cmdline, (int)sizeof(cmdline) - 1);
    sys_close(fd);
    if (n <= 0) {
        return 0;
    }
    cmdline[n] = '\0';
    return contains(cmdline, n, "rach2.ip=") && !contains(cmdline, n, "rach2.ip=none") &&
           !contains(cmdline, n, "rach2.gateway=");
}

static uint8_t frame_a[1600];
static uint8_t frame_b[1600];
static uint8_t icmp[65516];
static uint8_t sa[16];

/**
 * The body of a child of `socket_pressure`: open ordinary datagram sockets,
 * not raw ones, up to the descriptor limit, say on `ready_w` whether its
 * table filled, some held and the last open refused with EMFILE and not for
 * want of memory, and hold them until the parent closes the other end of
 * `release_r`, then let them go. Exits 0 when it held some.
 */
static void fill_and_hold(unsigned long *args, int ready_w, int release_r)
{
    int held = 0;
    int rc;
    char c;

    for (;;) {
        args[0] = AF_INET;
        args[1] = SOCK_DGRAM;
        args[2] = 0;
        rc = socketcall(SC_SOCKET, args);
        if (rc < 0) {
            break;
        }
        held++;
    }
    c = held > 0 && rc == -EMFILE ? 'y' : 'n';
    syscall3(SYS_WRITE, ready_w, (long)&c, 1);
    sys_close(ready_w);
    syscall3(SYS_READ, release_r, (long)&c, 1);
    sys_exit(held > 0 ? 0 : 4);
}

/**
 * Sockets come from the heap, and a process is bounded by its descriptor
 * limit, not by a pool: two children open sockets until their tables are
 * full and hold them, and a socket for this process still opens beside them,
 * and `fd_a`, the raw socket it already has, goes on receiving. Each child
 * says through `ready` that its table is full and holds its sockets until
 * this process closes `release`, so the checks run while both tables are
 * full, however long the children take to fill them.
 */
static void socket_pressure(unsigned long *args, int fd_a)
{
    int kids[2], ready[2] = {-1, -1}, release[2] = {-1, -1};
    int k, n, status, full = 0;
    char c;

    check(sys_pipe(ready) == 0 && sys_pipe(release) == 0,
          "two pipes for the children that fill their tables");
    for (k = 0; k < 2; k++) {
        kids[k] = syscall1(SYS_FORK, 0);
        if (kids[k] == 0) {
            sys_close(ready[0]);
            sys_close(release[1]);
            fill_and_hold(args, ready[1], release[0]);
        }
    }
    sys_close(ready[1]);
    sys_close(release[0]);
    check(kids[0] > 0 && kids[1] > 0, "two children forked to fill their tables");
    for (k = 0; k < 2; k++) {
        c = 0;
        if (syscall3(SYS_READ, ready[0], (long)&c, 1) == 1 && c == 'y') {
            full++;
        }
    }
    check_n(full == 2, "both children filled their tables before the checks", full);

    args[0] = AF_INET;
    args[1] = SOCK_DGRAM;
    args[2] = 0;
    n = socketcall(SC_SOCKET, args);
    check_n(n >= 0, "a socket opens while two others hold a thousand each", n);
    if (n >= 0) {
        sys_close(n);
    }

    /* The raw socket this process opened before still receives. */
    args[0] = gateway_ip;
    n = socketcall(SC_PING, args);
    check_n(n >= 0, "the machine can still reach the gateway", n);
    n = take_icmp(args, fd_a, frame_a, (int)sizeof(frame_a), ICMP_ECHO_REPLY);
    check(n > 0, "and a socket opened before the tables filled still receives");

    sys_close(release[1]);
    sys_close(ready[0]);
    for (k = 0; k < 2; k++) {
        status = -1;
        check(syscall3(SYS_WAITPID, kids[k], (long)&status, 0) == kids[k] && (status & 0x7f) == 0 &&
                  ((status >> 8) & 0xff) == 0,
              "the child that held sockets held some");
    }
    args[0] = AF_INET;
    args[1] = SOCK_DGRAM;
    args[2] = 0;
    n = socketcall(SC_SOCKET, args);
    check_n(n >= 0, "and a socket opens after they are closed", n);
    if (n >= 0) {
        sys_close(n);
    }
}

/**
 * Empty the queue of the raw socket `fd`, and return the machine's count of
 * ICMP messages received then, as `icmp_in_msgs` gives it.
 */
static uint32_t drained(unsigned long *args, int fd)
{
    while (raw_take(args, fd, frame_a, (int)sizeof(frame_a)) > 0) {
        ;
    }
    return icmp_in_msgs();
}

/** The IPv4 address written in dots at the start of `s`, in host byte order,
 * or `fallback` when `s` is NULL or does not begin with one. */
static uint32_t arg_ip(const char *s, uint32_t fallback)
{
    uint32_t ip = 0;
    long part;
    int i;

    for (i = 0; s != 0 && i < 4; i++) {
        part = probe_number(&s);
        if (part < 0 || part > 255 || (i < 3 && *s++ != '.')) {
            return fallback;
        }
        ip = (ip << 8) | (uint32_t)part;
    }
    return s != 0 ? ip : fallback;
}

/** Keep the arguments of the initial stack `sp` (probe_args.h) and set the
 * addresses the rows use from `gateway`, or else `peer`, `far` and `empty`,
 * each QEMU's when it is not given. */
static void addresses(unsigned long *sp)
{
    probe_args((int)sp[0], (char **)(sp + 1));
    gateway_ip = arg_ip(probe_arg("gateway", 0), arg_ip(probe_arg("peer", 0), QEMU_GATEWAY));
    offsubnet_ip = arg_ip(probe_arg("far", 0), QEMU_OFFSUBNET);
    unresolved_ip = arg_ip(probe_arg("empty", 0), QEMU_UNRESOLVED);
}

/** 1 when the IPv4 datagram `ip` comes from the gateway. */
static int from_gateway(const uint8_t *ip)
{
    return ip[12] == (uint8_t)(gateway_ip >> 24) && ip[13] == (uint8_t)(gateway_ip >> 16) &&
           ip[14] == (uint8_t)(gateway_ip >> 8) && ip[15] == (uint8_t)gateway_ip;
}

/**
 * Begin the report of the boot's path and plan its assertions, a row each:
 * the two refusals, then with no route (`routeless`) the two sends off the
 * subnet, and otherwise the rows of the list above, with the branch that
 * says whether the sends for the capture checker are among them. `envp` is
 * the probe's environment.
 */
static void plan_rows(char **envp, int routeless)
{
    report_begin(report_case(envp, routeless ? "machine.raw.static" : "machine.raw.rawprobe"));
    report_plan("unprivileged-refused");
    report_plan("protocol-refused");
    if (routeless) {
        report_plan("raw-unreachable");
        report_plan("dgram-unreachable");
        return;
    }
    report_plan("echo-both");
    report_plan("ttl-exceeded");
    report_plan("hdrincl-refused");
    report_plan("size-refused");
    report_plan("unresolved-accepted");
    report_plan("queue-budget");
    if (!probe_native()) {
        report_plan("wire-sends");
    }
    report_plan("more-sockets");
    report_plan("socket-pressure");
    report_branch("capture", probe_native() ? "left-out" : "sent");
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/**
 * The probe's entry: the rows in the order of the list above, then the
 * socket pressure. The queue row closes the second raw socket, so that one
 * socket counts the replies, and first takes what the earlier rows left
 * queued; the replies to the sends for the capture checker are taken and
 * not read.
 */
void probe_main(unsigned long *sp)
{
    unsigned long args[6];
    int fd_a, fd_b, i, n, m, pid, status, val, routeless;
    volatile int got_ttl;

    addresses(sp);
    say("RAWPROBE START\n");
    routeless = booted_without_a_route();
    plan_rows((char **)(sp + 2 + sp[0]), routeless);

    /* A raw socket is root's, since it reads every ICMP datagram. */
    pid = syscall1(SYS_FORK, 0);
    if (pid == 0) {
        if (syscall1(SYS_SETUID, probe_id(1000)) != 0) {
            sys_exit(2);
        }
        sys_exit(raw_socket(args) == -EPERM ? 0 : 3);
    }
    check(pid > 0, "fork for the unprivileged case");
    status = -1;
    syscall3(SYS_WAITPID, pid, (long)&status, 0);
    check((status & 0x7f) == 0, "the unprivileged case did not die on a signal");
    check(((status >> 8) & 0xff) == 0, "an ordinary user was refused a raw socket");
    row_end();

    /* A raw socket names its protocol. */
    args[0] = AF_INET;
    args[1] = SOCK_RAW;
    args[2] = 0;
    check(socketcall(SC_SOCKET, args) == -EPROTONOSUPPORT,
          "a raw socket of no protocol was refused");
    row_end();

    /* An address and no gateway: no route off the subnet, and no more rows. */
    if (routeless) {
        int fd_r, udp_fd;

        fd_r = raw_socket(args);
        check_n(fd_r >= 0, "a raw socket opens with no route configured", fd_r);
        sockaddr_for(sa, offsubnet_ip, 0);
        for (i = 0; i < 8; i++) {
            icmp[i] = 0;
        }
        icmp[0] = ICMP_ECHO_REQUEST;
        args[0] = (uint32_t)fd_r;
        args[1] = (unsigned long)icmp;
        args[2] = 8;
        args[3] = 0;
        args[4] = (unsigned long)sa;
        args[5] = 16;
        check(socketcall(SC_SENDTO, args) == -ENETUNREACH, "a raw send with no route says so");
        row_end();

        args[0] = AF_INET;
        args[1] = SOCK_DGRAM;
        args[2] = 0;
        udp_fd = socketcall(SC_SOCKET, args);
        check_n(udp_fd >= 0, "a datagram socket opens", udp_fd);
        sockaddr_for(sa, offsubnet_ip, 9);
        args[0] = (uint32_t)udp_fd;
        args[1] = (unsigned long)icmp;
        args[2] = 4;
        args[3] = 0;
        args[4] = (unsigned long)sa;
        args[5] = 16;
        check(socketcall(SC_SENDTO, args) == -ENETUNREACH,
              "and so does a datagram send, which is the same route");
        row_end();
        report_end();
        sys_close(udp_fd);
        sys_close(fd_r);
        if (fails == 0) {
            say("RAWPROBE OK\n");
            sys_exit(0);
        }
        say("RAWPROBE FAIL\n");
        sys_exit(fails);
    }

    fd_a = raw_socket(args);
    fd_b = raw_socket(args);
    check_n(fd_a >= 0, "the first raw socket opens", fd_a);
    check_n(fd_b >= 0, "the second raw socket opens", fd_b);
    if (fd_a < 0 || fd_b < 0) {
        report_stop(row_why);
        say("RAWPROBE FAIL\n");
        sys_exit(1);
    }

    /* One echo reply reaches both sockets and the kernel's own ping. */
    args[0] = gateway_ip;
    /* The ping's result is its round-trip time in ticks, or a negated errno. */
    n = socketcall(SC_PING, args);
    check_n(n >= 0, "the kernel's own ping reached the gateway", n);

    n = take_icmp(args, fd_a, frame_a, (int)sizeof(frame_a), ICMP_ECHO_REPLY);
    m = take_icmp(args, fd_b, frame_b, (int)sizeof(frame_b), ICMP_ECHO_REPLY);
    check(n > 0, "the first socket was given the echo reply");
    check(m > 0, "and so was the second, which is what a tap means");
    if (n > 0 && m > 0) {
        check(n == m, "both were given the same number of bytes");
        if (n == m) {
            int same = 1;
            for (i = 0; i < n; i++) {
                if (frame_a[i] != frame_b[i]) {
                    same = 0;
                }
            }
            check(same, "and the same bytes, not one copy shared out");
        }
        check((frame_a[0] >> 4) == 4, "what arrived is an IPv4 datagram");
        check(frame_a[9] == IPPROTO_ICMP, "of the protocol the socket asked for");
        check(from_gateway(frame_a), "from the address that answered");
    }
    row_end();

    /* A hop limit of one: the first router's time-exceeded reaches both. */
    {
        int udp_fd;

        args[0] = AF_INET;
        args[1] = SOCK_DGRAM;
        args[2] = 0;
        udp_fd = socketcall(SC_SOCKET, args);
        check_n(udp_fd >= 0, "a datagram socket opens", udp_fd);

        val = 1;
        args[0] = (uint32_t)udp_fd;
        args[1] = SOL_IP;
        args[2] = IP_TTL;
        args[3] = (unsigned long)&val;
        args[4] = sizeof(int);
        check(socketcall(SC_SETSOCKOPT, args) == 0, "IP_TTL is accepted");

        /* The kernel writes it through the pointer getsockopt is given. */
        got_ttl = 0;
        n = (int)sizeof(int);
        args[0] = (uint32_t)udp_fd;
        args[1] = SOL_IP;
        args[2] = IP_TTL;
        args[3] = (unsigned long)&got_ttl;
        args[4] = (unsigned long)&n;
        check(socketcall(SC_GETSOCKOPT, args) == 0 && got_ttl == 1,
              "and reported back, so it is kept and not swallowed");

        sockaddr_for(sa, offsubnet_ip, 33434);
        args[0] = (uint32_t)udp_fd;
        args[1] = (unsigned long)icmp;
        args[2] = 4;
        args[3] = 0;
        args[4] = (unsigned long)sa;
        args[5] = 16;
        check(socketcall(SC_SENDTO, args) == 4, "a probe leaves with that hop limit");

        n = wait_for_icmp(args, fd_a, frame_a, (int)sizeof(frame_a), ICMP_TIME_EXCEEDED);
        m = take_icmp(args, fd_b, frame_b, (int)sizeof(frame_b), ICMP_TIME_EXCEEDED);
        check(n > 0, "the hop limit expired and said so");
        check(m > 0, "and the other socket was told as well");
        sys_close(udp_fd);
    }
    row_end();

    /* IP_HDRINCL is refused, not accepted and ignored. */
    val = 1;
    args[0] = (uint32_t)fd_a;
    args[1] = SOL_IP;
    args[2] = IP_HDRINCL;
    args[3] = (unsigned long)&val;
    args[4] = sizeof(int);
    check(socketcall(SC_SETSOCKOPT, args) == -ENOPROTOOPT, "IP_HDRINCL is refused");
    row_end();

    /* A message past the largest datagram is refused by the send itself. */
    sockaddr_for(sa, gateway_ip, 0);
    args[0] = (uint32_t)fd_a;
    args[1] = (unsigned long)icmp;
    args[2] = sizeof(icmp);
    args[3] = 0;
    args[4] = (unsigned long)sa;
    args[5] = 16;
    check(socketcall(SC_SENDTO, args) == -EMSGSIZE,
          "a message past the largest datagram is refused");
    row_end();

    /* A send to a neighbour whose address is not resolved is accepted. */
    for (i = 0; i < 8; i++) {
        icmp[i] = 0;
    }
    icmp[0] = ICMP_ECHO_REQUEST;
    icmp[4] = 0x52;
    icmp[5] = 0x50;
    icmp[6] = 0;
    icmp[7] = 1;
    {
        uint16_t csum = icmp_checksum(icmp, 8);
        icmp[2] = (uint8_t)(csum >> 8);
        icmp[3] = (uint8_t)(csum & 0xff);
    }
    sockaddr_for(sa, unresolved_ip, 0);
    args[0] = (uint32_t)fd_a;
    args[1] = (unsigned long)icmp;
    args[2] = 8;
    args[3] = 0;
    args[4] = (unsigned long)sa;
    args[5] = 16;
    check(socketcall(SC_SENDTO, args) == 8, "a send to an unresolved neighbour is not an error");
    row_end();

    /*
     * Nine replies of 828 bytes to a queue of 2304: each is charged its
     * bytes and its record's, so three are kept, the third taken while the
     * two before it hold less than the budget (QUEUE_ECHO).
     */
    {
        int got = 0, len = 0;
        uint32_t base;

        sys_close(fd_b);
        val = 0;
        args[0] = (uint32_t)fd_a;
        args[1] = SOL_SOCKET;
        args[2] = SO_RCVBUF;
        args[3] = (unsigned long)&val;
        args[4] = sizeof(int);
        check(socketcall(SC_SETSOCKOPT, args) == 0, "SO_RCVBUF is set");
        val = 0;
        len = sizeof(int);
        args[4] = (unsigned long)&len;
        check(socketcall(SC_GETSOCKOPT, args) == 0 && val == 2304,
              "SO_RCVBUF of 0 reads back as its least, 2304");
        base = drained(args, fd_a);
        check(base != 0xFFFFFFFFu, "/proc/net/snmp has the Icmp counts");
        for (i = 0; i < 9; i++) {
            uint16_t csum;

            for (n = 0; n < QUEUE_ECHO; n++) {
                icmp[n] = 0;
            }
            icmp[0] = ICMP_ECHO_REQUEST;
            icmp[4] = 0x52;
            icmp[5] = 0x50;
            icmp[6] = 0;
            icmp[7] = (uint8_t)(i + 1);
            csum = icmp_checksum(icmp, QUEUE_ECHO);
            icmp[2] = (uint8_t)(csum >> 8);
            icmp[3] = (uint8_t)(csum & 0xff);
            sockaddr_for(sa, gateway_ip, 0);
            args[0] = (uint32_t)fd_a;
            args[1] = (unsigned long)icmp;
            args[2] = QUEUE_ECHO;
            args[3] = 0;
            args[4] = (unsigned long)sa;
            args[5] = 16;
            check(socketcall(SC_SENDTO, args) == QUEUE_ECHO, "an echo request leaves");
        }
        check(icmp_arrived(base, 9), "nine ICMP messages reach the socket's queue");
        for (i = 0; i < 12; i++) {
            n = raw_take(args, fd_a, frame_a, (int)sizeof(frame_a));
            if (n <= 0) {
                break;
            }
            got++;
        }
        check_n(got == 3, "a queue of 2304 bytes keeps three replies of 828 and no more", got);
    }
    row_end();

    /* For the capture checker: hop limits 1 to 6 and a wrong checksum. */
    if (!probe_native()) {
        int udp_fd, ttl;

        for (ttl = 1; ttl <= 3; ttl++) {
            uint16_t csum;

            val = ttl;
            args[0] = (uint32_t)fd_a;
            args[1] = SOL_IP;
            args[2] = IP_TTL;
            args[3] = (unsigned long)&val;
            args[4] = sizeof(int);
            check(socketcall(SC_SETSOCKOPT, args) == 0, "the raw socket takes a hop limit");
            for (n = 0; n < 8; n++) {
                icmp[n] = 0;
            }
            icmp[0] = ICMP_ECHO_REQUEST;
            icmp[4] = 0x52;
            icmp[5] = 0x54;
            icmp[6] = 0;
            icmp[7] = (uint8_t)ttl;
            csum = icmp_checksum(icmp, 8);
            icmp[2] = (uint8_t)(csum >> 8);
            icmp[3] = (uint8_t)(csum & 0xff);
            sockaddr_for(sa, gateway_ip, 0);
            args[0] = (uint32_t)fd_a;
            args[1] = (unsigned long)icmp;
            args[2] = 8;
            args[3] = 0;
            args[4] = (unsigned long)sa;
            args[5] = 16;
            check(socketcall(SC_SENDTO, args) == 8, "and sends with it");
            nap_ms(50);
        }

        /* The wrong checksum, which must cross the wire as it was written. */
        for (n = 0; n < 8; n++) {
            icmp[n] = 0;
        }
        icmp[0] = ICMP_ECHO_REQUEST;
        icmp[2] = 0x12;
        icmp[3] = 0x34;
        icmp[4] = 0x52;
        icmp[5] = 0x54;
        icmp[7] = 9;
        args[0] = (uint32_t)fd_a;
        args[1] = (unsigned long)icmp;
        args[2] = 8;
        args[3] = 0;
        args[4] = (unsigned long)sa;
        args[5] = 16;
        check(socketcall(SC_SENDTO, args) == 8, "a message with a wrong checksum sends");
        nap_ms(50);

        args[0] = AF_INET;
        args[1] = SOCK_DGRAM;
        args[2] = 0;
        udp_fd = socketcall(SC_SOCKET, args);
        check_n(udp_fd >= 0, "a datagram socket opens for the hop limits", udp_fd);
        for (ttl = 4; ttl <= 6; ttl++) {
            val = ttl;
            args[0] = (uint32_t)udp_fd;
            args[1] = SOL_IP;
            args[2] = IP_TTL;
            args[3] = (unsigned long)&val;
            args[4] = sizeof(int);
            check(socketcall(SC_SETSOCKOPT, args) == 0, "the datagram socket takes one");
            sockaddr_for(sa, gateway_ip, (uint16_t)(40000 + ttl));
            args[0] = (uint32_t)udp_fd;
            args[1] = (unsigned long)icmp;
            args[2] = 4;
            args[3] = 0;
            args[4] = (unsigned long)sa;
            args[5] = 16;
            check(socketcall(SC_SENDTO, args) == 4, "and sends with it");
            nap_ms(50);
        }
        sys_close(udp_fd);
        while (raw_take(args, fd_a, frame_a, (int)sizeof(frame_a)) > 0) {
            ;
        }
        val = 64;
        args[0] = (uint32_t)fd_a;
        args[1] = SOL_IP;
        args[2] = IP_TTL;
        args[3] = (unsigned long)&val;
        args[4] = sizeof(int);
        socketcall(SC_SETSOCKOPT, args);
        row_end();
    }

    /* Eight more raw sockets open at once beside `fd_a`, each from the heap. */
    {
        int held[8];

        for (i = 0; i < 8; i++) {
            held[i] = raw_socket(args);
            check_n(held[i] >= 0, "a raw socket past the four the table held opens", held[i]);
        }
        for (i = 0; i < 8; i++) {
            if (held[i] >= 0) {
                sys_close(held[i]);
            }
        }
    }
    row_end();

    socket_pressure(args, fd_a);
    row_end();
    report_end();

    sys_close(fd_a);

    if (fails == 0) {
        say("RAWPROBE OK\n");
        sys_exit(0);
    }
    say("RAWPROBE FAIL\n");
    sys_exit(fails);
}
