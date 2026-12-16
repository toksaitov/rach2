/* Exercise connection dumps, reply state, deletion and namespace isolation. */

#include "probe.h"
#include "probe_report.h"

#define AF_INET           2
#define AF_INET6          10
#define AF_NETLINK        16
#define SOCK_STREAM       1
#define SOCK_DGRAM        2
#define SOL_SOCKET        1
#define SO_LINGER         13
#define NETLINK_NETFILTER 12
#define CT_GET            0x101
#define CT_DELETE         0x102
#define CT_NEW            0x100
#define CTA_TIMEOUT       7
#define CTA_ID            12
#define NLMSG_ERROR       2
#define NLMSG_DONE        3
#define CLONE_NEWNET      0x40000000L
#define CLIENT_PORT       40721
#define SERVER_PORT       40722

struct nl_message {
    unsigned len;
    unsigned short type, flags;
    unsigned seq, port;
    unsigned char body[240];
};

/** Open a socket of the given family, type and protocol. */
static int open_socket(int family, int type, int proto)
{
    const unsigned long a[] = {family, type, proto};

    return (int)sock_call(SC_SOCKET, a);
}

/** Fill a socket address for the selected loopback family and port. */
static int loop_address(unsigned char *addr, int family, unsigned port)
{
    unsigned i;

    for (i = 0; i < 28; i++) {
        addr[i] = 0;
    }
    addr[0] = (unsigned char)family;
    addr[2] = (unsigned char)(port >> 8);
    addr[3] = (unsigned char)port;
    if (family == AF_INET) {
        addr[4] = 127;
        addr[7] = 1;
        return 16;
    }
    addr[23] = 1;
    return 28;
}

/** Bind a socket to its own loopback port. */
static int bind_loop(int fd, int family, unsigned port)
{
    unsigned char address[28];
    int len = loop_address(address, family, port);
    const unsigned long a[] = {fd, (unsigned long)address, len};

    return (int)sock_call(SC_BIND, a);
}

/** Send and receive one byte on a UDP pair. */
static int exchange(int from, int to, int family, unsigned port)
{
    unsigned char address[28], byte = 42;
    volatile unsigned char readback = 0;
    int len = loop_address(address, family, port);
    const unsigned long send[] = {from, (unsigned long)&byte, 1, 0, (unsigned long)address, len};
    const unsigned long recv[] = {to, (unsigned long)&readback, 1, 0};

    return sock_call(SC_SENDTO, send) == 1 && sock_call(SC_RECV, recv) == 1 && readback == byte;
}

/** Read the little-endian attribute size or type without alignment. */
static unsigned word(const unsigned char *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

/** Find one bounded netlink attribute, returning its payload and length. */
static const unsigned char *attribute(const unsigned char *p, unsigned *len, unsigned type)
{
    unsigned left = *len;

    while (left >= 4) {
        unsigned size = word(p);
        unsigned aligned = (size + 3u) & ~3u;

        if (size < 4 || aligned > left) {
            break;
        }
        if ((word(p + 2) & 0x3fffu) == type) {
            *len = size - 4;
            return p + 4;
        }
        p += aligned;
        left -= aligned;
    }
    return 0;
}

/** Whether the tuple begins with the test's chosen source port. */
static int source_port(const struct nl_message *m, unsigned tuple, unsigned port)
{
    unsigned len = m->len - 20;
    const unsigned char *p = attribute(m->body + 4, &len, tuple);

    p = p ? attribute(p, &len, 2) : 0;
    p = p ? attribute(p, &len, 2) : 0;
    return p && len == 2 && ((unsigned)p[0] << 8 | p[1]) == port;
}

/** Send one request to the kernel and return its byte count or error. */
static long send_message(int fd, const struct nl_message *m)
{
    const unsigned long args[] = {fd, (unsigned long)m, m->len, 0};

    return sock_call(SC_SEND, args);
}

/** Receive a complete message, with the expected sequence number. */
static int recv_message(int fd, struct nl_message *m, unsigned seq)
{
    const unsigned long args[] = {fd, (unsigned long)m, sizeof(*m), 0};
    long n = sock_call(SC_RECV, args);

    return n >= 20 && n == m->len && m->seq == seq;
}

/** Dump one family and count its rows for the test port. Save the matching
 * row so that deletion uses the kernel's original tuple and ID. */
static int dump(int fd, int family, struct nl_message *match)
{
    static unsigned sequence;
    struct nl_message m;
    unsigned seq = ++sequence;
    int count = 0;

    m.len = 20;
    m.type = CT_GET;
    m.flags = 0x301;
    m.seq = seq;
    m.port = 0;
    m.body[0] = (unsigned char)family;
    m.body[1] = m.body[2] = m.body[3] = 0;
    if (send_message(fd, &m) != 20) {
        return -1;
    }
    for (;;) {
        if (!recv_message(fd, &m, seq)) {
            return -1;
        }
        if (m.type == NLMSG_DONE && word(m.body) == 0 && word(m.body + 2) == 0) {
            return count;
        }
        if (m.type != CT_NEW || m.body[0] != family) {
            return -1;
        }
        if (source_port(&m, 1, CLIENT_PORT)) {
            unsigned len = m.len - 20;
            const unsigned char *status = attribute(m.body + 4, &len, 3);
            unsigned i;

            if (!status || len != 4 || (status[3] & 10) != 10 || !source_port(&m, 2, SERVER_PORT)) {
                return -1;
            }
            for (i = 0; i < m.len; i++) {
                ((unsigned char *)match)[i] = ((const unsigned char *)&m)[i];
            }
            count++;
        }
    }
}

/** Delete one dumped flow and require the given acknowledgement error. */
static int delete_flow(int fd, struct nl_message *m, int error)
{
    struct nl_message ack = {0};
    unsigned value;

    m->type = CT_DELETE;
    m->flags = 5;
    m->seq++;
    m->port = 0;
    if (send_message(fd, m) != m->len || !recv_message(fd, &ack, m->seq) ||
        ack.type != NLMSG_ERROR) {
        return 0;
    }
    value = word(ack.body) | (word(ack.body + 2) << 16);
    return value == (unsigned)error;
}

/** The identifier of a dumped row, CTA_ID, as its bytes lie, or 0 without
 * one. */
static unsigned flow_id(const struct nl_message *m)
{
    unsigned len = m->len - 20;
    const unsigned char *p = attribute(m->body + 4, &len, CTA_ID);

    return p && len == 4 ? word(p) | (word(p + 2) << 16) : 0;
}

/** Give the identifier of a dumped row the attribute type and bytes given. */
static void set_flow_id(struct nl_message *m, unsigned type, unsigned id)
{
    unsigned len = m->len - 20, i;
    unsigned at = (unsigned)(attribute(m->body + 4, &len, CTA_ID) - m->body);

    m->body[at - 2] = (unsigned char)type;
    for (i = 0; i < 4; i++) {
        m->body[at + i] = (unsigned char)(id >> (8 * i));
    }
}

/** Delete the live flow of a dumped row only by its own identifier: another
 * one and zero find no connection and leave the row. */
static int delete_by_id(int nl, int family, struct nl_message *row)
{
    struct nl_message left;
    unsigned id = flow_id(row);

    if (id == 0) {
        return 0;
    }
    set_flow_id(row, CTA_ID, id ^ 0x01000000u);
    if (!delete_flow(nl, row, -2)) {
        return 0;
    }
    set_flow_id(row, CTA_ID, 0);
    if (!delete_flow(nl, row, -2) || dump(nl, family, &left) != 1 || flow_id(&left) != id) {
        return 0;
    }
    set_flow_id(row, CTA_ID, id);
    return delete_flow(nl, row, 0) && delete_flow(nl, row, -2) && dump(nl, family, &left) == 0;
}

/** Delete the live flow of a dumped row by its tuple alone. The identifier
 * becomes a timeout, which a deletion does not read. */
static int delete_by_tuple(int nl, int family, struct nl_message *row)
{
    struct nl_message left;

    if (flow_id(row) == 0) {
        return 0;
    }
    set_flow_id(row, CTA_TIMEOUT, 0);
    return delete_flow(nl, row, 0) && dump(nl, family, &left) == 0;
}

/** Exchange traffic on both directions of one flow and check its dump and
 * its deletion, by its identifier and then, on a second flow, without one. */
static int check_udp(int nl, int family)
{
    int client = open_socket(family, SOCK_DGRAM, 0);
    int server = open_socket(family, SOCK_DGRAM, 0);
    struct nl_message row;
    int ok = client >= 0 && server >= 0 && bind_loop(client, family, CLIENT_PORT) == 0 &&
             bind_loop(server, family, SERVER_PORT) == 0 &&
             exchange(client, server, family, SERVER_PORT) &&
             exchange(server, client, family, CLIENT_PORT) && dump(nl, family, &row) == 1 &&
             delete_by_id(nl, family, &row) && exchange(client, server, family, SERVER_PORT) &&
             exchange(server, client, family, CLIENT_PORT) && dump(nl, family, &row) == 1 &&
             delete_by_tuple(nl, family, &row);

    syscall1(SYS_CLOSE, client);
    syscall1(SYS_CLOSE, server);
    return ok;
}

/** Connect from the client's port to the listener `server`, find the one row
 * of the connection, and reset it. */
static int reset_stream(int nl, int server, struct nl_message *row)
{
    unsigned char address[28];
    static const int linger[2] = {1, 0};
    int client = open_socket(AF_INET, SOCK_STREAM, 0);
    int len = loop_address(address, AF_INET, SERVER_PORT);
    const unsigned long option[] = {client, SOL_SOCKET, SO_LINGER, (unsigned long)linger,
                                    sizeof(linger)};
    const unsigned long connect[] = {client, (unsigned long)address, len};
    const unsigned long accept[] = {server, 0, 0};
    int peer = -1, ok;

    ok = client >= 0 && sock_call(SC_SETSOCKOPT, option) == 0 &&
         bind_loop(client, AF_INET, CLIENT_PORT) == 0 && sock_call(SC_CONNECT, connect) == 0;
    if (ok) {
        peer = (int)sock_call(SC_ACCEPT, accept);
        ok = peer >= 0 && dump(nl, AF_INET, row) == 1;
    }
    syscall1(SYS_CLOSE, client);
    syscall1(SYS_CLOSE, peer);
    return ok;
}

/** Open an IPv4 stream through the loopback stack and check its entry, then
 * open more on the same ports, each at once after the reset of the one
 * before, and find in its place an entry of its own. Some of them share a
 * clock tick, and with it their initial sequence number. */
static int check_tcp(int nl)
{
    int server = open_socket(AF_INET, SOCK_STREAM, 0);
    const unsigned long listen[] = {server, 1};
    struct nl_message rows[2];
    int ok = server >= 0 && bind_loop(server, AF_INET, SERVER_PORT) == 0 &&
             sock_call(SC_LISTEN, listen) == 0 && reset_stream(nl, server, &rows[0]) &&
             flow_id(&rows[0]) != 0;
    int i;

    for (i = 1; ok && i < 16; i++) {
        ok = reset_stream(nl, server, &rows[i & 1]) && flow_id(&rows[i & 1]) != 0 &&
             flow_id(&rows[0]) != flow_id(&rows[1]);
    }
    syscall1(SYS_CLOSE, server);
    return ok && delete_flow(nl, &rows[0], -2) && delete_flow(nl, &rows[1], 0);
}

/** See no copy of the initial namespace's row from another namespace.
 * The inherited control socket must also refuse a request there. */
static int check_namespace(int nl)
{
    int child = (int)syscall0(SYS_FORK);
    int status = 0;

    if (child == 0) {
        struct nl_message row;
        int ok = syscall1(SYS_UNSHARE, CLONE_NEWNET) == 0 && dump(nl, AF_INET, &row) == -1;
        int own = open_socket(AF_NETLINK, SOCK_DGRAM, NETLINK_NETFILTER);

        ok = ok && own >= 0 && dump(own, AF_INET, &row) == 0;
        syscall1(SYS_EXIT, ok ? 0 : 1);
    }
    return child > 0 && syscall4(SYS_WAIT4, child, (long)&status, 0, 0) == child && status == 0;
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Run the connection tracking cases as root and report their results. */
void probe_main(unsigned long *sp)
{
    static const char pass[] = "CONNTRACKPROBE OK\n";
    static const char fail[] = "CONNTRACKPROBE FAIL\n";
    char **env = (char **)(sp + 2 + sp[0]);
    int nl = open_socket(AF_NETLINK, SOCK_DGRAM, NETLINK_NETFILTER);
    struct nl_message row;
    int client, server;
    int ok = 0;

    report_begin(report_case(env, "guest.default.conntrackprobe"));
    report_plan("ipv4");
    report_plan("ipv6");
    report_plan("tcp");
    report_plan("namespace");
    if (nl < 0 || !check_udp(nl, AF_INET)) {
        report_stop("IPv4 connection dump or deletion failed");
    } else {
        report_held();
        if (!check_udp(nl, AF_INET6)) {
            report_stop("IPv6 connection dump or deletion failed");
        } else if (!check_tcp(nl)) {
            report_held();
            report_stop("TCP connection dump or deletion failed");
        } else {
            report_held();
            report_held();
            client = open_socket(AF_INET, SOCK_DGRAM, 0);
            server = open_socket(AF_INET, SOCK_DGRAM, 0);
            ok = client >= 0 && server >= 0 && bind_loop(client, AF_INET, CLIENT_PORT) == 0 &&
                 bind_loop(server, AF_INET, SERVER_PORT) == 0 &&
                 exchange(client, server, AF_INET, SERVER_PORT) &&
                 exchange(server, client, AF_INET, CLIENT_PORT) && dump(nl, AF_INET, &row) == 1;
            if (ok) {
                int isolated = check_namespace(nl);

                ok = delete_flow(nl, &row, 0) && isolated;
            }
            syscall1(SYS_CLOSE, client);
            syscall1(SYS_CLOSE, server);
            if (ok) {
                report_held();
                report_end();
            } else {
                report_stop("connection table accessible from another namespace");
            }
        }
    }
    syscall1(SYS_CLOSE, nl);
    if (ok) {
        syscall3(SYS_WRITE, 1, (long)pass, sizeof(pass) - 1);
    } else {
        syscall3(SYS_WRITE, 2, (long)fail, sizeof(fail) - 1);
    }
    syscall1(SYS_EXIT, ok ? 0 : 1);
}
