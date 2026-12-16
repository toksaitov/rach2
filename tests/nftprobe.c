/* Send nftables table batches and verify generation, dump and rollback. */

#include "probe.h"
#include "probe_report.h"

#define NFT_NEW_TABLE    0xa00u
#define NFT_GET_TABLE    0xa01u
#define NFT_DEL_TABLE    0xa02u
#define NFT_NEW_CHAIN    0xa03u
#define NFT_NEW_RULE     0xa06u
#define NFT_GET_RULE     0xa07u
#define NFT_DEL_RULE     0xa08u
#define NFT_DEL_CHAIN    0xa05u
#define NFT_NEW_SET      0xa09u
#define NFT_GET_SET      0xa0au
#define NFT_NEW_SET_ELEM 0xa0cu
#define NFT_GET_SET_ELEM 0xa0du
#define NFT_DEL_SET_ELEM 0xa0eu
#define NFT_GET_GEN      0xa10u
#define NFT_NEW_GEN      0xa0fu
#define NFNL_BEGIN       16u
#define NFNL_END         17u
#define NLMSG_ERROR      2u
#define NLMSG_DONE       3u

struct message {
    unsigned len;
    unsigned short type, flags;
    unsigned seq, port;
    unsigned char family, version;
    unsigned short resource;
};

struct table {
    struct message header;
    unsigned short len, type;
    char name[8];
};

struct batch {
    struct message begin;
    struct table change;
    struct message end;
};

struct string_attr {
    unsigned short len, type;
    char text[8];
};

struct integer_attr {
    unsigned short len, type;
    unsigned char value[4];
};

struct attribute_header {
    unsigned short len, type;
};

struct payload_expr {
    struct attribute_header list;
    struct string_attr name;
    struct attribute_header data;
    struct integer_attr dest, base, offset, len;
};

struct cmp_expr {
    struct attribute_header list;
    struct attribute_header name;
    char text[4];
    struct attribute_header data;
    struct integer_attr source, op;
    struct attribute_header value;
    struct integer_attr bytes;
};

struct verdict_expr {
    struct attribute_header list, name;
    char text[12];
    struct attribute_header data;
    struct integer_attr dest;
    struct attribute_header value, verdict;
    struct integer_attr code;
};

struct rule_header {
    struct message header;
    struct string_attr table, name;
};

struct chain {
    struct message header;
    struct string_attr table, name, type;
    unsigned short hook_len, hook_type;
    struct integer_attr point, priority, policy;
};

static const char table_name[8] = "ct-test";
static unsigned sequence;

/** Make a header of the given length, type and flags. */
static void header(struct message *m, unsigned len, unsigned type, unsigned flags)
{
    m->len = len;
    m->type = (unsigned short)type;
    m->flags = (unsigned short)flags;
    m->seq = ++sequence;
    m->port = 0;
    m->family = m->version = 0;
    m->resource = 0;
}

/** Fill a table operation of the chosen kind. */
static void table_message(struct table *m, unsigned type, unsigned flags)
{
    unsigned i;

    header(&m->header, sizeof(*m), type, flags);
    m->header.family = 2;
    m->len = sizeof(m->name) + 4;
    m->type = 1;
    for (i = 0; i < sizeof(m->name); i++) {
        m->name[i] = table_name[i];
    }
}

/** Send one netlink datagram and receive its next result. */
static long send_request(int fd, const void *data, unsigned len)
{
    const unsigned long a[] = {fd, (unsigned long)data, len, 0};

    return sock_call(SC_SEND, a);
}

/** Receive a bounded message, returning its length or a negative error. */
static long receive(int fd, unsigned char *data, unsigned len)
{
    const unsigned long a[] = {fd, (unsigned long)data, len, 0};

    return sock_call(SC_RECV, a);
}

/** Read a little-endian netlink header value. */
static unsigned number(const unsigned char *p)
{
    return p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

/** Require an acknowledgement for the chosen sequence and errno. */
static int ack(int fd, unsigned seq, int error)
{
    unsigned char data[512];
    long n = receive(fd, data, sizeof(data));

    return n >= 36 && number(data) == n && data[4] == NLMSG_ERROR && data[5] == 0 &&
           number(data + 8) == seq && number(data + 16) == (unsigned)error;
}

/** Send a create or delete batch and require the command's success ack. */
static int change(int fd, unsigned type, unsigned flags)
{
    struct batch b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    table_message(&b.change, type, flags | 5);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.change.header.seq, 0);
}

/** Return the generation from GETGEN, or zero through ok on failure. */
static unsigned generation(int fd, int *ok)
{
    struct message req;
    unsigned char data[64];
    long n;

    header(&req, sizeof(req), NFT_GET_GEN, 1);
    if (send_request(fd, &req, sizeof(req)) != sizeof(req)) {
        *ok = 0;
        return 0;
    }
    n = receive(fd, data, sizeof(data));
    if (n < 28 || number(data) != n || data[4] != (NFT_NEW_GEN & 255) || data[5] != 10 ||
        number(data + 8) != req.seq || data[22] != 1) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return number(data + 24);
}

/** Count the requested table in an IPv4 table dump. */
static int table_count(int fd)
{
    struct table req;
    unsigned char data[640];
    int count = 0;
    long n;

    table_message(&req, NFT_GET_TABLE, 0x301);
    if (send_request(fd, &req, sizeof(req)) != sizeof(req)) {
        return -1;
    }
    for (;;) {
        n = receive(fd, data, sizeof(data));
        if (n < 20 || number(data) != n || number(data + 8) != req.header.seq) {
            return -1;
        }
        if (data[4] == NLMSG_DONE && data[5] == 0) {
            return count;
        }
        if (n < 32 || data[4] != (NFT_NEW_TABLE & 255) || data[5] != 10 || data[16] != 2) {
            return -1;
        }
        count++;
    }
}

/** Delete the table, then fail on a second deletion in the same batch.
 * The failed operation must preserve the original table and generation. */
static int rollback(int fd)
{
    struct {
        struct message begin;
        struct table first, second;
        struct message end;
    } b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    table_message(&b.first, NFT_DEL_TABLE, 1);
    table_message(&b.second, NFT_DEL_TABLE, 1);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.second.header.seq, -2);
}

/** Fill one string attribute, using only the bytes up to the first NUL. */
static void put_string(struct string_attr *attr, unsigned type, const char *text)
{
    unsigned i = 0;

    attr->type = (unsigned short)type;
    while (text[i]) {
        attr->text[i] = text[i];
        i++;
    }
    attr->len = (unsigned short)(i + 5);
    for (; i < sizeof(attr->text); i++) {
        attr->text[i] = 0;
    }
}

/** Fill one network-order integer attribute. */
static void put_integer(struct integer_attr *attr, unsigned type, unsigned value)
{
    attr->len = sizeof(*attr);
    attr->type = (unsigned short)type;
    attr->value[0] = (unsigned char)(value >> 24);
    attr->value[1] = (unsigned char)(value >> 16);
    attr->value[2] = (unsigned char)(value >> 8);
    attr->value[3] = (unsigned char)value;
}

/** Set the IPv4 local input chain's policy in one batch. */
static int set_policy(int fd, unsigned policy)
{
    struct {
        struct message begin;
        struct chain chain;
        struct message end;
    } b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    header(&b.chain.header, sizeof(b.chain), NFT_NEW_CHAIN, 0x405);
    b.chain.header.family = 2;
    put_string(&b.chain.table, 1, table_name);
    put_string(&b.chain.name, 3, "input");
    put_string(&b.chain.type, 7, "filter");
    b.chain.hook_len = 20;
    b.chain.hook_type = 0x8004;
    put_integer(&b.chain.point, 1, 1);
    put_integer(&b.chain.priority, 2, 0);
    put_integer(&b.chain.policy, 5, policy);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.chain.header.seq, 0);
}

/** Start a nested attribute. */
static void nest(struct attribute_header *attr, unsigned len, unsigned type)
{
    attr->len = (unsigned short)len;
    attr->type = (unsigned short)(0x8000u | type);
}

/** Build a rule that drops IPv4 datagrams to 127.0.0.1. */
static void drop_exprs(struct payload_expr *payload, struct cmp_expr *cmp,
                       struct verdict_expr *verdict)
{
    nest(&payload->list, sizeof(*payload), 1);
    put_string(&payload->name, 1, "payload");
    nest(&payload->data, 36, 2);
    put_integer(&payload->dest, 1, 1);
    put_integer(&payload->base, 2, 1);
    put_integer(&payload->offset, 3, 16);
    put_integer(&payload->len, 4, 4);

    nest(&cmp->list, sizeof(*cmp), 1);
    cmp->name.len = 8;
    cmp->name.type = 1;
    cmp->text[0] = 'c';
    cmp->text[1] = 'm';
    cmp->text[2] = 'p';
    cmp->text[3] = 0;
    nest(&cmp->data, 32, 2);
    put_integer(&cmp->source, 1, 1);
    put_integer(&cmp->op, 2, 0);
    nest(&cmp->value, 12, 3);
    put_integer(&cmp->bytes, 1, 0x7f000001u);

    nest(&verdict->list, sizeof(*verdict), 1);
    verdict->name.len = 14;
    verdict->name.type = 1;
    verdict->text[0] = 'i';
    verdict->text[1] = 'm';
    verdict->text[2] = 'm';
    verdict->text[3] = 'e';
    verdict->text[4] = 'd';
    verdict->text[5] = 'i';
    verdict->text[6] = 'a';
    verdict->text[7] = 't';
    verdict->text[8] = 'e';
    verdict->text[9] = verdict->text[10] = verdict->text[11] = 0;
    nest(&verdict->data, 28, 2);
    put_integer(&verdict->dest, 1, 0);
    nest(&verdict->value, 16, 2);
    nest(&verdict->verdict, 12, 2);
    put_integer(&verdict->code, 1, 0);
}

/** Verify a rule echo or dump reply has the assigned nonzero handle. */
static int rule_reply(int fd, unsigned seq)
{
    unsigned char data[512];
    long n = receive(fd, data, sizeof(data));
    unsigned at = 20;

    if (n < 20 || number(data) != n || data[4] != (NFT_NEW_RULE & 255) || data[5] != 10 ||
        number(data + 8) != seq) {
        return 0;
    }
    while (at + 4 <= (unsigned)n) {
        unsigned size = data[at] | ((unsigned)data[at + 1] << 8);

        if (size < 4 || size > (unsigned)n - at) {
            return 0;
        }
        if (size == 12 && data[at + 2] == 3) {
            return number(data + at + 4) || number(data + at + 8);
        }
        at += (size + 3u) & ~3u;
    }
    return 0;
}

/** Fill the header common to rule creation, deletion and dumps. */
static void rule_header(struct rule_header *r, unsigned len, unsigned type, unsigned flags)
{
    header(&r->header, len, type, flags);
    r->header.family = 2;
    put_string(&r->table, 1, table_name);
    put_string(&r->name, 2, "input");
}

/** Append the drop rule and check its echo and the following dump. */
static int add_drop_rule(int fd)
{
    struct {
        struct message begin;
        struct rule_header req;
        struct attribute_header list;
        struct payload_expr payload;
        struct cmp_expr cmp;
        struct verdict_expr verdict;
        struct message end;
    } b;
    struct rule_header query;
    unsigned char done[32];
    long n;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    rule_header(&b.req, sizeof(b) - 2 * sizeof(b.begin), NFT_NEW_RULE, 0xc0d);
    nest(&b.list, sizeof(b.list) + sizeof(b.payload) + sizeof(b.cmp) + sizeof(b.verdict), 4);
    drop_exprs(&b.payload, &b.cmp, &b.verdict);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    if (send_request(fd, &b, sizeof(b)) != sizeof(b) || !rule_reply(fd, b.req.header.seq) ||
        !ack(fd, b.req.header.seq, 0)) {
        return 0;
    }
    rule_header(&query, sizeof(query), NFT_GET_RULE, 0x301);
    if (send_request(fd, &query, sizeof(query)) != sizeof(query) ||
        !rule_reply(fd, query.header.seq)) {
        return 0;
    }
    n = receive(fd, done, sizeof(done));
    return n == 20 && done[4] == NLMSG_DONE && number(done + 8) == query.header.seq;
}

/** Remove all rules in the input chain. */
static int flush_chain(int fd)
{
    struct {
        struct message begin;
        struct rule_header req;
        struct message end;
    } b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    rule_header(&b.req, sizeof(b.req), NFT_DEL_RULE, 5);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.req.header.seq, 0);
}

/** Send a loopback datagram to a bound socket of one family. */
static int send_loop(int fd, unsigned family, unsigned char value, int bind)
{
    static const unsigned char addr4[16] = {2, 0, 0x9e, 0x47, 127, 0, 0, 1};
    static const unsigned char addr6[28] = {10, 0, 0x9e, 0x47, 0, 0, 0, 0, 0, 0, 0, 0,
                                            0,  0, 0,    0,    0, 0, 0, 0, 0, 0, 0, 1};
    const unsigned char *addr = family == 2 ? addr4 : addr6;
    unsigned len = family == 2 ? sizeof(addr4) : sizeof(addr6);
    const unsigned long destination[] = {fd, (unsigned long)addr, len};
    const unsigned long packet[] = {fd, (unsigned long)&value, 1, 0, (unsigned long)addr, len};

    if (bind) {
        return sock_call(SC_BIND, destination) == 0;
    }
    return sock_call(SC_SENDTO, packet) == 1;
}

/** Bind IPv4 UDP to one fixed loopback port. */
static int bind_host(int fd, unsigned port, unsigned host)
{
    unsigned char addr[16] = {2, 0, 0x9e, 0, 127, 0, 0, 1};
    const unsigned long a[] = {fd, (unsigned long)addr, sizeof(addr)};

    addr[3] = (unsigned char)port;
    addr[7] = (unsigned char)host;
    return sock_call(SC_BIND, a) == 0;
}

/** Send one byte from an IPv4 socket to a port of a loopback host. */
static int send_host(int fd, unsigned port, unsigned host, unsigned char value)
{
    unsigned char addr[16] = {2, 0, 0x9e, 0, 127, 0, 0, 1};
    const unsigned long packet[] = {fd, (unsigned long)&value, 1,
                                    0,  (unsigned long)addr,   sizeof(addr)};

    addr[3] = (unsigned char)port;
    addr[7] = (unsigned char)host;
    return sock_call(SC_SENDTO, packet) == 1;
}

/** Read one queued datagram, or return -EAGAIN when no datagram is ready. */
static int loop_byte(int fd, int flags)
{
    volatile unsigned char byte = 0;
    const unsigned long a[] = {fd, (unsigned long)&byte, 1, flags};
    long result = sock_call(SC_RECV, a);

    return result == 1 ? byte : (int)result;
}

/** Deliver an IPv6 datagram as a barrier after a dropped IPv4 datagram.
 * Both use the same loopback backlog. The first IPv4 byte available
 * after changing the policy to accept must be the one sent afterwards. */
static int check_policy(int nl)
{
    const unsigned long inet[] = {2, 2, 0};
    const unsigned long inet6[] = {10, 2, 0};
    int v4 = (int)sock_call(SC_SOCKET, inet);
    int v6 = (int)sock_call(SC_SOCKET, inet6);
    int ok = v4 >= 0 && v6 >= 0 && send_loop(v4, 2, 0, 1) && send_loop(v6, 10, 0, 1) &&
             set_policy(nl, 0) && send_loop(v4, 2, 'D', 0) && send_loop(v6, 10, '6', 0) &&
             loop_byte(v6, 0) == '6' && loop_byte(v4, 0x40) == -11 && set_policy(nl, 1) &&
             send_loop(v4, 2, 'A', 0) && loop_byte(v4, 0) == 'A';

    syscall1(SYS_CLOSE, v4);
    syscall1(SYS_CLOSE, v6);
    return ok;
}

/** With policy accept, install a rule that drops what goes to 127.0.0.1 and
 * lets a datagram from the same socket to 127.0.0.2 pass, then remove it. */
static int check_rule(int nl)
{
    const unsigned long inet[] = {2, 2, 0};
    const unsigned long inet6[] = {10, 2, 0};
    int v4 = (int)sock_call(SC_SOCKET, inet);
    int v6 = (int)sock_call(SC_SOCKET, inet6);
    int other = (int)sock_call(SC_SOCKET, inet);
    int ok = v4 >= 0 && v6 >= 0 && other >= 0 && send_loop(v4, 2, 0, 1) &&
             bind_host(other, 0x47, 2) && send_loop(v6, 10, 0, 1) && add_drop_rule(nl) &&
             send_loop(v4, 2, 'D', 0) && send_host(v4, 0x47, 2, 'P') && send_loop(v6, 10, '6', 0) &&
             loop_byte(v6, 0) == '6' && loop_byte(v4, 0x40) == -11 &&
             loop_byte(other, 0x40) == 'P' && flush_chain(nl) && send_loop(v4, 2, 'A', 0) &&
             loop_byte(v4, 0) == 'A';

    syscall1(SYS_CLOSE, v4);
    syscall1(SYS_CLOSE, v6);
    syscall1(SYS_CLOSE, other);
    return ok;
}

struct nat_port_expr {
    struct attribute_header list, name;
    char text[12];
    struct attribute_header data;
    struct integer_attr dest;
    struct attribute_header value;
    struct integer_attr port;
};

struct nat_expr {
    struct attribute_header list, name;
    char text[4];
    struct attribute_header data;
    struct integer_attr type, family, port;
};

/** Create an IPv4 NAT base chain for one direction of translation. */
static int nat_chain(int fd, int source)
{
    struct {
        struct message begin, req;
        struct string_attr table, name;
        struct attribute_header hook;
        struct integer_attr point, priority, policy;
        struct attribute_header type;
        char text[4];
        struct message end;
    } b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    header(&b.req, sizeof(b) - 2 * sizeof(b.begin), NFT_NEW_CHAIN, 0x405);
    b.req.family = 2;
    put_string(&b.table, 1, table_name);
    put_string(&b.name, 3, source ? "post" : "output");
    nest(&b.hook, 20, 4);
    put_integer(&b.point, 1, source ? 4 : 3);
    put_integer(&b.priority, 2, source ? 100u : (unsigned)-100);
    put_integer(&b.policy, 5, 1);
    b.type.len = 8;
    b.type.type = 7;
    b.text[0] = 'n';
    b.text[1] = 'a';
    b.text[2] = 't';
    b.text[3] = 0;
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.req.seq, 0);
}

/** Redirect the selected port to the test's bound UDP receiver. */
static int nat_rule(int fd)
{
    struct {
        struct message begin;
        struct rule_header req;
        struct attribute_header list;
        struct payload_expr payload;
        struct cmp_expr cmp;
        struct nat_port_expr literal;
        struct nat_expr nat;
        struct message end;
    } b;
    struct verdict_expr unused;
    const char literal[] = "immediate";
    unsigned i;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    rule_header(&b.req, sizeof(b) - 2 * sizeof(b.begin), NFT_NEW_RULE, 0xc05);
    put_string(&b.req.name, 2, "output");
    nest(&b.list,
         sizeof(b.list) + sizeof(b.payload) + sizeof(b.cmp) + sizeof(b.literal) + sizeof(b.nat), 4);
    drop_exprs(&b.payload, &b.cmp, &unused);
    put_integer(&b.payload.base, 2, 2);
    put_integer(&b.payload.offset, 3, 2);
    put_integer(&b.payload.len, 4, 2);
    put_integer(&b.cmp.bytes, 1, 0x9e470000u);
    b.cmp.bytes.len = 6;

    nest(&b.literal.list, sizeof(b.literal), 1);
    b.literal.name.type = 1;
    b.literal.name.len = 4 + sizeof(literal);
    for (i = 0; i < sizeof(b.literal.text); i++) {
        b.literal.text[i] = i < sizeof(literal) ? literal[i] : 0;
    }
    nest(&b.literal.data, 24, 2);
    put_integer(&b.literal.dest, 1, 1);
    nest(&b.literal.value, 12, 2);
    put_integer(&b.literal.port, 1, 0x9e480000u);
    b.literal.port.len = 6;

    nest(&b.nat.list, sizeof(b.nat), 1);
    b.nat.name.len = 8;
    b.nat.name.type = 1;
    b.nat.text[0] = 'n';
    b.nat.text[1] = 'a';
    b.nat.text[2] = 't';
    b.nat.text[3] = 0;
    nest(&b.nat.data, 28, 2);
    put_integer(&b.nat.type, 1, 1);
    put_integer(&b.nat.family, 2, 2);
    put_integer(&b.nat.port, 5, 1);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.req.header.seq, 0);
}

/** Masquerade outgoing packets on the loopback interface. */
static int nat_masq(int fd)
{
    struct {
        struct message begin;
        struct rule_header req;
        struct attribute_header list, entry;
        struct string_attr name;
        struct attribute_header data;
        struct message end;
    } b;

    header(&b.begin, sizeof(b.begin), NFNL_BEGIN, 1);
    b.begin.resource = 10u << 8;
    rule_header(&b.req, sizeof(b) - 2 * sizeof(b.begin), NFT_NEW_RULE, 0xc05);
    put_string(&b.req.name, 2, "post");
    nest(&b.list, 24, 4);
    nest(&b.entry, 20, 1);
    put_string(&b.name, 1, "masq");
    nest(&b.data, 4, 2);
    header(&b.end, sizeof(b.end), NFNL_END, 1);
    return send_request(fd, &b, sizeof(b)) == sizeof(b) && ack(fd, b.req.header.seq, 0);
}

/** Set up both directions for a new UDP connection on loopback. */
static int setup_nat(int nl)
{
    return change(nl, NFT_NEW_TABLE, 0x600) && nat_chain(nl, 0) && nat_rule(nl) &&
           nat_chain(nl, 1) && nat_masq(nl);
}

/** Send one byte to the returned peer and check its translated source. */
static int nat_reply(int server, int client, int barrier)
{
    volatile unsigned char peer[16] = {0};
    volatile unsigned char received = 0;
    unsigned char answer = 'A';
    unsigned len = sizeof(peer);
    const unsigned long receive_peer[] = {server, (unsigned long)&received, 1,
                                          0x40,   (unsigned long)peer,      (unsigned long)&len};
    const unsigned long reply[] = {server, (unsigned long)&answer, 1,
                                   0,      (unsigned long)peer,    sizeof(peer)};
    const unsigned long receive_reply[] = {client, (unsigned long)&received, 1,
                                           0x40,   (unsigned long)peer,      (unsigned long)&len};

    if (sock_call(SC_RECVFROM, receive_peer) != 1 || received != 'Q' || peer[7] != 1) {
        return 0;
    }
    return sock_call(SC_SENDTO, reply) == 1 && send_loop(barrier, 10, '6', 0) &&
           loop_byte(barrier, 0) == '6' && sock_call(SC_RECVFROM, receive_reply) == 1 &&
           received == 'A' && peer[2] == 0x9e && peer[3] == 0x47;
}

/** Exercise a new UDP binding and its replay after removing the rule. A
 * datagram to a port the rule does not name keeps its destination. */
static int check_nat(int nl)
{
    const unsigned long inet[] = {2, 2, 0};
    const unsigned long inet6[] = {10, 2, 0};
    int client = (int)sock_call(SC_SOCKET, inet);
    int server = (int)sock_call(SC_SOCKET, inet);
    int barrier = (int)sock_call(SC_SOCKET, inet6);
    int other = (int)sock_call(SC_SOCKET, inet);
    int ok = client >= 0 && server >= 0 && barrier >= 0 && other >= 0 &&
             bind_host(server, 0x48, 1) && bind_host(client, 0x44, 2) &&
             bind_host(other, 0x49, 1) && send_loop(barrier, 10, 0, 1) && setup_nat(nl) &&
             send_host(client, 0x49, 1, 'P') && send_loop(client, 2, 'Q', 0) &&
             send_loop(barrier, 10, '6', 0) && loop_byte(barrier, 0) == '6' &&
             loop_byte(other, 0x40) == 'P' && nat_reply(server, client, barrier);

    if (change(nl, NFT_DEL_TABLE, 0) && ok) {
        ok = send_loop(client, 2, 'Q', 0) && send_loop(barrier, 10, '6', 0) &&
             loop_byte(barrier, 0) == '6' && nat_reply(server, client, barrier);
    } else {
        ok = 0;
    }
    syscall1(SYS_CLOSE, other);
    syscall1(SYS_CLOSE, barrier);
    syscall1(SYS_CLOSE, server);
    syscall1(SYS_CLOSE, client);
    return ok;
}

/** Check the translated destination of an error and the source address
 * and destination port in its restored UDP quote. */
static int nat_read_error(int raw)
{
    volatile unsigned char data[64] = {0};
    const unsigned long args[] = {raw, (unsigned long)data, sizeof(data), 0x40};

    long size = sock_call(SC_RECV, args);
    return size >= 56 && data[19] == 2 && data[20] == 3 && data[21] == 3 && data[43] == 2 &&
           data[50] == 0x9e && data[51] == 0x47;
}

/** An unreachable translated port quotes the datagram the client sent. */
static int check_nat_error(int nl)
{
    const unsigned long inet[] = {2, 2, 0};
    const unsigned long inet6[] = {10, 2, 0};
    const unsigned long icmp[] = {2, 3, 1};
    int client = (int)sock_call(SC_SOCKET, inet);
    int raw = (int)sock_call(SC_SOCKET, icmp);
    int barrier = (int)sock_call(SC_SOCKET, inet6);
    int ok = client >= 0 && raw >= 0 && barrier >= 0 && bind_host(client, 0x45, 2) &&
             send_loop(barrier, 10, 0, 1) && setup_nat(nl) && send_loop(client, 2, 'Q', 0) &&
             send_loop(barrier, 10, '6', 0) && loop_byte(barrier, 0) == '6' && nat_read_error(raw);

    (void)change(nl, NFT_DEL_TABLE, 0);
    syscall1(SYS_CLOSE, barrier);
    syscall1(SYS_CLOSE, raw);
    syscall1(SYS_CLOSE, client);
    return ok;
}

/** Report the NAT row independently of the other nftables cases. */
static void nat_case(int nl, unsigned long *sp)
{
    int ok;

    report_begin(report_case((char **)(sp + 2 + sp[0]), "guest.default.nftprobe-nat"));
    report_plan("udp-translation");
    report_plan("icmp-quote");
    ok = nl >= 0 && check_nat(nl);
    if (!ok) {
        report_stop("the UDP translation or its reversed reply failed");
    } else {
        report_held();
        ok = check_nat_error(nl);
        if (ok) {
            report_held();
            report_end();
        } else {
            report_stop("the ICMP error did not quote the original UDP datagram");
        }
    }
    syscall1(SYS_CLOSE, nl);
    syscall1(SYS_EXIT, ok ? 0 : 1);
}

struct request {
    unsigned words[512]; /* netlink messages, the last one open */
    unsigned len;        /* bytes used */
    struct message *message;
};

/** Open a message of the IPv4 family after those the request holds. */
static unsigned req_message(struct request *r, unsigned type, unsigned flags)
{
    r->message = (struct message *)(void *)(r->words + r->len / 4);
    header(r->message, sizeof(*r->message), type, flags);
    r->message->family = 2;
    r->len += sizeof(*r->message);
    return r->message->seq;
}

/** Append an attribute and its padding to the open message. A nest is one
 * of no data, whose length req_close sets. Returns its offset. */
static unsigned req_attr(struct request *r, unsigned type, const void *data, unsigned len)
{
    unsigned char *at = (unsigned char *)r->words + r->len;
    unsigned start = r->len, step = (len + 7u) & ~3u, i;

    for (i = 0; i < step; i++) {
        at[i] = i >= 4 && i < len + 4 ? ((const unsigned char *)data)[i - 4] : 0;
    }
    at[0] = (unsigned char)(len + 4);
    at[1] = (unsigned char)((len + 4) >> 8);
    at[2] = (unsigned char)type;
    r->len += step;
    r->message->len += step;
    return start;
}

/** End the nest at an offset after the attributes it holds. */
static void req_close(struct request *r, unsigned start)
{
    unsigned char *at = (unsigned char *)r->words + start;

    at[0] = (unsigned char)(r->len - start);
    at[1] = (unsigned char)((r->len - start) >> 8);
    at[3] = 0x80;
}

/** Append a string attribute with its NUL. */
static void req_string(struct request *r, unsigned type, const char *text)
{
    unsigned len = 0;

    while (text[len]) {
        len++;
    }
    (void)req_attr(r, type, text, len + 1);
}

/** Append a network-order integer attribute. */
static void req_integer(struct request *r, unsigned type, unsigned value)
{
    struct integer_attr attr;

    put_integer(&attr, type, value);
    (void)req_attr(r, type, attr.value, sizeof(attr.value));
}

/** Start a batch, whose sequence an error of its final checks carries. */
static unsigned batch_begin(struct request *r)
{
    unsigned seq;

    r->len = 0;
    seq = req_message(r, NFNL_BEGIN, 1);
    r->message->family = 0;
    r->message->resource = 10u << 8;
    return seq;
}

/** Send a batch and require one acknowledgement of a sequence and errno. */
static int batch_end(int fd, struct request *r, unsigned seq, int error)
{
    (void)req_message(r, NFNL_END, 1);
    r->message->family = 0;
    return send_request(fd, r->words, r->len) == (long)r->len && ack(fd, seq, error);
}

/** Open a message about a set of the test's table. */
static unsigned set_message(struct request *r, unsigned type, unsigned flags, const char *set)
{
    unsigned seq = req_message(r, type, flags);

    req_string(r, 1, table_name);
    req_string(r, 2, set);
    return seq;
}

/** Append the creation of a set of 4-byte keys, or of a verdict map. */
static unsigned set_create(struct request *r, const char *set, unsigned id, int map)
{
    unsigned seq = set_message(r, NFT_NEW_SET, 0x405, set);

    req_integer(r, 3, map ? 8 : 0);
    req_integer(r, 5, 4);
    if (map) {
        req_integer(r, 6, 0xffffff00u);
        req_integer(r, 7, 4);
    }
    req_integer(r, 10, id);
    return seq;
}

/** Append one element to the open message, with a jump for a map's. */
static void set_element(struct request *r, unsigned key, const char *jump)
{
    unsigned list = req_attr(r, 3, 0, 0), entry = req_attr(r, 1, 0, 0);
    unsigned value = req_attr(r, 1, 0, 0);

    req_integer(r, 1, key);
    req_close(r, value);
    if (jump) {
        unsigned verdict;

        value = req_attr(r, 2, 0, 0);
        verdict = req_attr(r, 2, 0, 0);
        req_integer(r, 1, (unsigned)-3);
        req_string(r, 2, jump);
        req_close(r, verdict);
        req_close(r, value);
    }
    req_close(r, entry);
    req_close(r, list);
}

/** Find an attribute among the bytes given, or NULL, and its payload's
 * length. */
static const unsigned char *find_attr(const unsigned char *p, unsigned *len, unsigned type)
{
    unsigned left = *len;

    while (p && left >= 4) {
        unsigned size = p[0] | ((unsigned)p[1] << 8), step = (size + 3u) & ~3u;

        if (size < 4 || step > left) {
            break;
        }
        if (p[2] == type) {
            *len = size - 4;
            return p + 4;
        }
        p += step;
        left -= step;
    }
    return 0;
}

/** Send a request that is not a dump and asks for an acknowledgement.
 * Returns the length of its one reply, left in data, the negative errno of a
 * refusal, 0 for success without a reply, or -1000 for anything else. */
static long ask(int fd, struct request *r, unsigned char *data, unsigned size)
{
    unsigned seq = r->message->seq;
    long n;

    if (send_request(fd, r->words, r->len) != (long)r->len) {
        return -1000;
    }
    n = receive(fd, data, size);
    if (n < 20 || number(data) != n || number(data + 8) != seq) {
        return -1000;
    }
    if (data[4] == NLMSG_ERROR && data[5] == 0) {
        return (int)number(data + 16);
    }
    return ack(fd, seq, 0) ? n : -1000;
}

/** Ask for one element: 1 when the reply holds its key alone, 0 when there
 * is no such element, or -1. */
static int has_element(int fd, const char *set, unsigned key)
{
    struct request r;
    struct integer_attr want;
    unsigned char data[640];
    const unsigned char *p;
    unsigned len, i;
    long n;

    r.len = 0;
    (void)set_message(&r, NFT_GET_SET_ELEM, 5, set);
    set_element(&r, key, 0);
    n = ask(fd, &r, data, sizeof(data));
    if (n == -2) {
        return 0;
    }
    if (n < 20 || data[4] != (NFT_NEW_SET_ELEM & 255)) {
        return -1;
    }
    len = (unsigned)n - 20;
    p = find_attr(data + 20, &len, 3);
    p = find_attr(p, &len, 1);
    p = find_attr(p, &len, 1);
    p = find_attr(p, &len, 1);
    put_integer(&want, 1, key);
    for (i = 0; p && i < 4; i++) {
        if (len != 4 || p[i] != want.value[i]) {
            return -1;
        }
    }
    return p ? 1 : -1;
}

/** Whether the input chain still holds a rule. */
static int has_rule(int fd)
{
    struct rule_header query;
    unsigned char done[32];

    rule_header(&query, sizeof(query), NFT_GET_RULE, 0x301);
    return send_request(fd, &query, sizeof(query)) == sizeof(query) &&
           rule_reply(fd, query.header.seq) && receive(fd, done, sizeof(done)) == 20 &&
           done[4] == NLMSG_DONE;
}

static int missed; /* whether a check of the sets case failed */

/** Fail the open part for the reason given. */
static void miss(const char *why)
{
    missed = 1;
    report_miss(why);
}

/** Begin a part with no reply of the one before it left to read. */
static void part(int fd, const char *id)
{
    unsigned char data[16];
    const unsigned long a[] = {fd, (unsigned long)data, sizeof(data), 0x40};

    while (sock_call(SC_RECV, a) >= 0) {
    }
    report_part(id);
}

/** A rule deletion with a chain name that lacks its NUL, and one that names
 * its rule by a batch ID alone, are refused and flush nothing. */
static void check_chain_name(int fd)
{
    struct request r;
    unsigned seq;

    part(fd, "chain-name");
    if (!set_policy(fd, 1) || !add_drop_rule(fd)) {
        miss("the chain and its rule were not made");
        return;
    }
    (void)batch_begin(&r);
    seq = req_message(&r, NFT_DEL_RULE, 5);
    req_string(&r, 1, table_name);
    (void)req_attr(&r, 2, "input", 5);
    if (!batch_end(fd, &r, seq, -22) || !has_rule(fd)) {
        miss("a malformed chain name was not EINVAL or flushed the table");
    }
    (void)batch_begin(&r);
    seq = req_message(&r, NFT_DEL_RULE, 5);
    req_string(&r, 1, table_name);
    req_string(&r, 2, "input");
    req_integer(&r, 9, 1);
    if (!batch_end(fd, &r, seq, -95) || !has_rule(fd)) {
        miss("a rule named by a batch ID was not EOPNOTSUPP or flushed its chain");
    }
    if (!flush_chain(fd)) {
        miss("the chain was not flushed");
    }
}

/** Two sets of one ID are refused together, and a set's name comes before
 * the ID of another. Leaves sets `a`, empty, and `b`, of keys 5 and 6. */
static void check_set_id(int fd)
{
    struct request r;
    unsigned char data[640];
    unsigned seq;

    part(fd, "set-id");
    (void)batch_begin(&r);
    (void)set_create(&r, "a", 7, 0);
    seq = set_create(&r, "b", 7, 0);
    if (!batch_end(fd, &r, seq, -17)) {
        miss("a second set with the same ID was not EEXIST");
    }
    r.len = 0;
    (void)set_message(&r, NFT_GET_SET, 5, "a");
    if (ask(fd, &r, data, sizeof(data)) != -2) {
        miss("the refused batch left its first set");
    }
    (void)batch_begin(&r);
    (void)set_create(&r, "a", 7, 0);
    r.message->flags = 0x401;
    (void)set_create(&r, "b", 8, 0);
    r.message->flags = 0x401;
    (void)set_message(&r, NFT_NEW_SET_ELEM, 0x401, "b");
    req_integer(&r, 4, 7);
    set_element(&r, 5, 0);
    seq = set_message(&r, NFT_NEW_SET_ELEM, 0x405, "b");
    set_element(&r, 6, 0);
    if (!batch_end(fd, &r, seq, 0)) {
        miss("two sets and their elements were not made");
    } else if (has_element(fd, "b", 5) != 1 || has_element(fd, "a", 5) != 0) {
        miss("an element of b went to the set whose ID it carried");
    }
}

/** A request for one element answers with it alone, and for an absent key
 * ENOENT. */
static void check_element_get(int fd)
{
    part(fd, "element-get");
    if (has_element(fd, "b", 5) != 1 || has_element(fd, "b", 6) != 1) {
        miss("an element was not answered alone, with its key");
    }
    if (has_element(fd, "b", 9) != 0) {
        miss("an absent key was not ENOENT");
    }
}

/** Append the creation or removal of the regular chain `side`. */
static void side_chain(struct request *r, unsigned type, unsigned flags)
{
    (void)req_message(r, type, flags);
    req_string(r, 1, table_name);
    req_string(r, 3, "side");
}

/** A map that no rule uses keeps the chain it jumps to, until a batch
 * removes the element with the chain. */
static void check_map_jump(int fd)
{
    struct request r;
    unsigned seq;

    part(fd, "map-jump");
    (void)batch_begin(&r);
    side_chain(&r, NFT_NEW_CHAIN, 0x401);
    (void)set_create(&r, "m", 1, 1);
    r.message->flags = 0x401;
    seq = set_message(&r, NFT_NEW_SET_ELEM, 0x405, "m");
    set_element(&r, 5, "side");
    if (!batch_end(fd, &r, seq, 0)) {
        miss("the chain and the map that jumps to it were not made");
        return;
    }
    seq = batch_begin(&r);
    side_chain(&r, NFT_DEL_CHAIN, 5);
    if (!batch_end(fd, &r, seq, -2)) {
        miss("the target of an unused map's jump was deleted");
    }
    (void)batch_begin(&r);
    side_chain(&r, NFT_DEL_CHAIN, 1);
    seq = set_message(&r, NFT_DEL_SET_ELEM, 5, "m");
    set_element(&r, 5, 0);
    if (!batch_end(fd, &r, seq, 0)) {
        miss("the chain was not deleted with the element that jumps to it");
    }
}

/** The largest set the kernel accepts, of 1408 bytes of attributes without
 * the flags and key type that a reply adds, is listed. */
static void check_set_size(int fd)
{
    static const unsigned char userdata[1376];
    struct request r;
    unsigned char data[2048];
    unsigned seq;

    part(fd, "set-size");
    (void)batch_begin(&r);
    seq = set_message(&r, NFT_NEW_SET, 0x405, "big");
    req_integer(&r, 5, 4);
    (void)req_attr(&r, 13, userdata, sizeof(userdata));
    if (!batch_end(fd, &r, seq, 0)) {
        miss("a set of 1408 bytes was not made");
    }
    r.len = 0;
    (void)set_message(&r, NFT_GET_SET, 5, "big");
    if (ask(fd, &r, data, sizeof(data)) < (long)(20 + 1408)) {
        miss("a set of 1408 bytes was not listed");
    }
}

/** Report the cases of sets, maps and the names in requests. */
static void sets_case(int nl, unsigned long *sp)
{
    report_begin(report_case((char **)(sp + 2 + sp[0]), "guest.default.nftprobe-sets"));
    if (nl < 0 || !change(nl, NFT_NEW_TABLE, 0x600)) {
        static const char *const parts[] = {"chain-name", "set-id", "element-get", "map-jump",
                                            "set-size"};
        unsigned i;

        for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
            report_part(parts[i]);
            miss("no table to work on");
        }
    } else {
        check_chain_name(nl);
        check_set_id(nl);
        check_element_get(nl);
        check_map_jump(nl);
        check_set_size(nl);
        (void)change(nl, NFT_DEL_TABLE, 0);
    }
    report_finish();
    syscall1(SYS_CLOSE, nl);
    syscall1(SYS_EXIT, missed);
}

/** Delete the table, and find it gone and the generation read just before
 * the deletion changed. */
static int check_delete(int fd)
{
    int ok;
    unsigned before = generation(fd, &ok);

    return ok && change(fd, NFT_DEL_TABLE, 0) && generation(fd, &ok) != before && ok &&
           table_count(fd) == 0;
}

/** Run the case an argument chooses, `nat` or `sets`, which ends the probe. */
static void chosen_case(int fd, unsigned long *sp)
{
    if (((const char *)sp[2])[0] == 'n') {
        nat_case(fd, sp);
    }
    sets_case(fd, sp);
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Check the batches from a root process on a fresh boot. */
void probe_main(unsigned long *sp)
{
    static const char passed[] = "NFTPROBE OK\n";
    static const char failed[] = "NFTPROBE FAIL\n";
    const unsigned long socket[] = {16, 2, 12};
    unsigned initial, added;
    int fd = (int)sock_call(SC_SOCKET, socket);
    int ok, pass = 0;

    if (sp[0] == 2) {
        chosen_case(fd, sp);
        return;
    }
    report_begin(report_case((char **)(sp + 2 + sp[0]), "guest.default.nftprobe"));
    report_plan("create");
    report_plan("rollback");
    report_plan("policy");
    report_plan("rule");
    report_plan("delete");
    initial = fd < 0 ? 0 : generation(fd, &ok);
    if (fd < 0 || !ok || !change(fd, NFT_NEW_TABLE, 0x600) || table_count(fd) != 1) {
        report_stop("could not create and dump an IPv4 table");
    } else {
        report_held();
        added = generation(fd, &ok);
        if (!ok || initial == added || !rollback(fd) || table_count(fd) != 1 ||
            generation(fd, &ok) != added || !ok) {
            report_stop("a failed batch changed the table or generation");
        } else if (!check_policy(fd)) {
            report_held();
            report_stop("the IPv4 input policy did not govern datagrams");
        } else if (!check_rule(fd)) {
            report_held();
            report_held();
            report_stop("a rule's echo, dump or packet verdict was wrong");
        } else {
            report_held();
            report_held();
            report_held();
            pass = check_delete(fd);
            if (pass) {
                report_held();
                report_end();
            } else {
                report_stop("a committed deletion did not remove the table");
            }
        }
    }
    if (fd >= 0) {
        if (!pass) {
            (void)change(fd, NFT_DEL_TABLE, 0);
        }
        syscall1(SYS_CLOSE, fd);
    }
    if (pass) {
        syscall3(SYS_WRITE, 1, (long)passed, sizeof(passed) - 1);
    } else {
        syscall3(SYS_WRITE, 2, (long)failed, sizeof(failed) - 1);
    }
    syscall1(SYS_EXIT, pass ? 0 : 1);
}
