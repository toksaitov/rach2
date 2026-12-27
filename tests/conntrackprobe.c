/* Exercise connection dumps, reply state, deletion and namespace isolation,
 * and when a namespace's connections are tracked at all: from its first rule
 * that asks about them, which finds a connection opened before it. */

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
/* The ports of the connection that is opened before the tracking begins. */
#define EARLY_CLIENT      40723
#define EARLY_SERVER      40724
/* nf_tables: the batch's ends, a table and a chain made and a table removed,
 * the `inet` family, and the hook after routing with the priority of a
 * source translation. */
#define NFNL_BEGIN        0x10
#define NFNL_END          0x11
#define NFT_NEW_TABLE     0xa00
#define NFT_DEL_TABLE     0xa02
#define NFT_NEW_CHAIN     0xa03
#define NFT_INET          1
#define NFT_POST_ROUTING  4
#define NFT_PRI_SRCNAT    100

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

/* The ports of the rows `dump` counts. */
static unsigned client_port = CLIENT_PORT, server_port = SERVER_PORT;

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
        if (source_port(&m, 1, client_port)) {
            unsigned len = m.len - 20;
            const unsigned char *status = attribute(m.body + 4, &len, 3);
            unsigned i;

            if (!status || len != 4 || (status[3] & 10) != 10 || !source_port(&m, 2, server_port)) {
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

/** Append to the nf_tables batch at `b`, which has `at` bytes, a message of
 * `type` and `flags` for the `inet` family, with sequence `seq`. Returns the
 * batch's bytes; `put_attr` then adds to the message. */
static unsigned put_message(unsigned char *b, unsigned at, unsigned type, unsigned flags,
                            unsigned seq)
{
    unsigned i;

    for (i = 0; i < 20; i++) {
        b[at + i] = 0;
    }
    b[at] = 20;
    b[at + 4] = (unsigned char)type;
    b[at + 5] = (unsigned char)(type >> 8);
    b[at + 6] = (unsigned char)flags;
    b[at + 7] = (unsigned char)(flags >> 8);
    b[at + 8] = (unsigned char)seq;
    b[at + 16] = type == NFNL_BEGIN || type == NFNL_END ? 0 : NFT_INET;
    b[at + 19] = type == NFNL_BEGIN ? 10 : 0; /* the subsystem, nf_tables */
    return at + 20;
}

/** Append an attribute of `type` with the `len` bytes at `data`, padded, to
 * the message that begins at `msg` of the batch `b` of `at` bytes. Returns the
 * batch's bytes. */
static unsigned put_attr(unsigned char *b, unsigned msg, unsigned at, unsigned type,
                         const void *data, unsigned len)
{
    unsigned step = (len + 7u) & ~3u, i;

    for (i = 0; i < step; i++) {
        b[at + i] = i >= 4 && i < len + 4 ? ((const unsigned char *)data)[i - 4] : 0;
    }
    b[at] = (unsigned char)(len + 4);
    b[at + 2] = (unsigned char)type;
    b[at + 3] = (unsigned char)(type >> 8);
    b[msg] = (unsigned char)(b[msg] + step);
    return at + step;
}

/** Send the batch `b` of `len` bytes and read the acknowledgements of its
 * `acks` messages, which begin with sequence `seq`: 1 when each is 0. */
static int batch(int fd, unsigned char *b, unsigned len, unsigned seq, unsigned acks)
{
    unsigned whole = put_message(b, len, NFNL_END, 1, 0), i;
    const unsigned long args[] = {fd, (unsigned long)b, whole, 0};
    struct nl_message ack = {0};

    if (sock_call(SC_SEND, args) != (long)whole) {
        return 0;
    }
    for (i = 0; i < acks; i++) {
        if (!recv_message(fd, &ack, seq + i) || ack.type != NLMSG_ERROR || word(ack.body) != 0 ||
            word(ack.body + 2) != 0) {
            return 0;
        }
    }
    return 1;
}

static const char track_table[] = "ct-probe";

/** Begin the tracking of this namespace's connections of both families, as a
 * user must on Linux, by its first user: an `inet` table with a translating
 * base chain, which has no rule and changes no packet. */
static int track(int fd)
{
    static const char chain[] = "post", kind[] = "nat";
    static const unsigned char point[4] = {0, 0, 0, NFT_POST_ROUTING};
    static const unsigned char priority[4] = {0, 0, 0, NFT_PRI_SRCNAT};
    unsigned char b[200];
    unsigned at = put_message(b, 0, NFNL_BEGIN, 1, 0), msg = at, hook;

    at = put_message(b, at, NFT_NEW_TABLE, 0x405, 201);
    at = put_attr(b, msg, at, 1, track_table, sizeof(track_table));
    msg = at;
    at = put_message(b, at, NFT_NEW_CHAIN, 0x405, 202);
    at = put_attr(b, msg, at, 1, track_table, sizeof(track_table));
    at = put_attr(b, msg, at, 3, chain, sizeof(chain));
    hook = at;
    at = put_attr(b, msg, at, 0x8004, point, 0);
    at = put_attr(b, msg, at, 1, point, 4);
    at = put_attr(b, msg, at, 2, priority, 4);
    b[hook] = (unsigned char)(at - hook);
    at = put_attr(b, msg, at, 7, kind, sizeof(kind));
    return batch(fd, b, at, 201, 2);
}

/** Remove the table of `track`, and with it this namespace's only user of
 * the tracking. */
static int untrack(int fd)
{
    unsigned char b[100];
    unsigned at = put_message(b, 0, NFNL_BEGIN, 1, 0), msg = at;

    at = put_message(b, at, NFT_DEL_TABLE, 5, 203);
    at = put_attr(b, msg, at, 1, track_table, sizeof(track_table));
    return batch(fd, b, at, 203, 1);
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

/** While no rule asks about a connection, exchange UDP datagrams both ways and
 * open a TCP connection on the early ports, `early[0]` its client's end and
 * `early[1]` its server's, and find no row of either. */
static int check_untracked(int nl, int *early)
{
    unsigned char address[28];
    int client = open_socket(AF_INET, SOCK_DGRAM, 0);
    int server = open_socket(AF_INET, SOCK_DGRAM, 0);
    int listener = open_socket(AF_INET, SOCK_STREAM, 0);
    int len = loop_address(address, AF_INET, EARLY_SERVER);
    const unsigned long listen[] = {listener, 1};
    const unsigned long accept[] = {listener, 0, 0};
    struct nl_message row;
    int ok;

    early[0] = open_socket(AF_INET, SOCK_STREAM, 0);
    early[1] = -1;
    ok = client >= 0 && server >= 0 && bind_loop(client, AF_INET, CLIENT_PORT) == 0 &&
         bind_loop(server, AF_INET, SERVER_PORT) == 0 &&
         exchange(client, server, AF_INET, SERVER_PORT) &&
         exchange(server, client, AF_INET, CLIENT_PORT) && dump(nl, AF_INET, &row) == 0;
    syscall1(SYS_CLOSE, client);
    syscall1(SYS_CLOSE, server);
    if (ok) {
        const unsigned long connect[] = {early[0], (unsigned long)address, len};

        ok = listener >= 0 && early[0] >= 0 && bind_loop(listener, AF_INET, EARLY_SERVER) == 0 &&
             sock_call(SC_LISTEN, listen) == 0 && bind_loop(early[0], AF_INET, EARLY_CLIENT) == 0 &&
             sock_call(SC_CONNECT, connect) == 0 &&
             (early[1] = (int)sock_call(SC_ACCEPT, accept)) >= 0;
    }
    syscall1(SYS_CLOSE, listener);
    client_port = EARLY_CLIENT;
    server_port = EARLY_SERVER;
    ok = ok && dump(nl, AF_INET, &row) == 0;
    client_port = CLIENT_PORT;
    server_port = SERVER_PORT;
    return ok;
}

/** Send one byte from the stream socket `from` and receive it on `to`. */
static int stream_byte(int from, int to)
{
    unsigned char byte = 7;
    volatile unsigned char readback = 0;
    const unsigned long send[] = {from, (unsigned long)&byte, 1, 0};
    const unsigned long recv[] = {to, (unsigned long)&readback, 1, 0};

    return sock_call(SC_SEND, send) == 1 && sock_call(SC_RECV, recv) == 1 && readback == byte;
}

/** With the tracking begun, find the connection that was open before it
 * unknown while it is silent, and after a byte each way a row of it with a
 * reply, the sender of its next segment its origin, which can be deleted. */
static int check_pickup(int nl, const int *early)
{
    struct nl_message row;
    int ok;

    client_port = EARLY_CLIENT;
    server_port = EARLY_SERVER;
    ok = dump(nl, AF_INET, &row) == 0 && stream_byte(early[0], early[1]) &&
         stream_byte(early[1], early[0]) && dump(nl, AF_INET, &row) == 1 &&
         delete_flow(nl, &row, 0);
    client_port = CLIENT_PORT;
    server_port = SERVER_PORT;
    return ok;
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

/** The row after the other end's UDP exchange, in the first namespace, that
 * a child in a namespace of its own must not see. */
static int check_isolated(int nl)
{
    int client = open_socket(AF_INET, SOCK_DGRAM, 0);
    int server = open_socket(AF_INET, SOCK_DGRAM, 0);
    struct nl_message row;
    int ok = client >= 0 && server >= 0 && bind_loop(client, AF_INET, CLIENT_PORT) == 0 &&
             bind_loop(server, AF_INET, SERVER_PORT) == 0 &&
             exchange(client, server, AF_INET, SERVER_PORT) &&
             exchange(server, client, AF_INET, CLIENT_PORT) && dump(nl, AF_INET, &row) == 1;

    if (ok) {
        int isolated = check_namespace(nl);

        ok = delete_flow(nl, &row, 0) && isolated;
    }
    syscall1(SYS_CLOSE, client);
    syscall1(SYS_CLOSE, server);
    return ok;
}

/** Run the connection tracking cases as root and report their results. */
void probe_main(unsigned long *sp)
{
    static const char pass[] = "CONNTRACKPROBE OK\n";
    static const char fail[] = "CONNTRACKPROBE FAIL\n";
    static const char *const ids[] = {"untracked", "ipv4", "ipv6", "tcp", "pickup", "namespace"};
    static const char *const whys[] = {
        "a connection had a row before any rule asked about one",
        "the tracking did not begin, or the IPv4 connection dump or deletion failed",
        "IPv6 connection dump or deletion failed",
        "TCP connection dump or deletion failed",
        "a connection opened before the tracking was not picked up from its next segments",
        "connection table accessible from another namespace"};
    char **env = (char **)(sp + 2 + sp[0]);
    int nl = open_socket(AF_NETLINK, SOCK_DGRAM, NETLINK_NETFILTER);
    int early[2] = {-1, -1};
    int tracked = 0, ok = nl >= 0;
    unsigned i;

    report_begin(report_case(env, "guest.default.conntrackprobe"));
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        report_plan(ids[i]);
    }
    for (i = 0; ok && i < sizeof(ids) / sizeof(ids[0]); i++) {
        switch (i) {
        case 0:
            ok = check_untracked(nl, early);
            break;
        case 1:
            ok = tracked = track(nl);
            ok = ok && check_udp(nl, AF_INET);
            break;
        case 2:
            ok = check_udp(nl, AF_INET6);
            break;
        case 3:
            ok = check_tcp(nl);
            break;
        case 4:
            ok = check_pickup(nl, early);
            break;
        default:
            ok = check_isolated(nl);
            break;
        }
        if (ok) {
            report_held();
        } else {
            report_stop(whys[i]);
        }
    }
    if (nl < 0) {
        report_stop(whys[0]);
    }
    syscall1(SYS_CLOSE, early[0]);
    syscall1(SYS_CLOSE, early[1]);
    if (ok) {
        report_end();
    }
    if (tracked && !untrack(nl)) {
        ok = 0; /* the table is left: the exit status says so */
    }
    syscall1(SYS_CLOSE, nl);
    if (ok) {
        syscall3(SYS_WRITE, 1, (long)pass, sizeof(pass) - 1);
    } else {
        syscall3(SYS_WRITE, 2, (long)fail, sizeof(fail) - 1);
    }
    syscall1(SYS_EXIT, ok ? 0 : 1);
}
