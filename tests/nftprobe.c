/* Send nftables table batches and verify generation, dump and rollback. */

#include "probe.h"
#include "probe_report.h"

#define NFT_NEW_TABLE 0xa00u
#define NFT_GET_TABLE 0xa01u
#define NFT_DEL_TABLE 0xa02u
#define NFT_NEW_CHAIN 0xa03u
#define NFT_GET_GEN   0xa10u
#define NFT_NEW_GEN   0xa0fu
#define NFNL_BEGIN    16u
#define NFNL_END      17u
#define NLMSG_ERROR   2u
#define NLMSG_DONE    3u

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
    unsigned long a[] = {fd, (unsigned long)data, len, 0};

    return sock_call(SC_SEND, a);
}

/** Receive a bounded message, returning its length or a negative error. */
static long receive(int fd, unsigned char *data, unsigned len)
{
    unsigned long a[] = {fd, (unsigned long)data, len, 0};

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

/** Send a loopback datagram to a bound socket of one family. */
static int send_loop(int fd, unsigned family, unsigned char value, int bind)
{
    unsigned char addr[28] = {0};
    unsigned len = family == 2 ? 16 : 28;
    unsigned long destination[] = {fd, (unsigned long)addr, len};
    unsigned long packet[] = {fd, (unsigned long)&value, 1, 0, (unsigned long)addr, len};

    addr[0] = (unsigned char)family;
    addr[2] = 0x9e;
    addr[3] = 0x47;
    if (family == 2) {
        addr[4] = 127;
        addr[7] = 1;
    } else {
        addr[23] = 1;
    }
    if (bind) {
        return sock_call(SC_BIND, destination) == 0;
    }
    return sock_call(SC_SENDTO, packet) == 1;
}

/** Read one queued datagram, or return -EAGAIN when no datagram is ready. */
static int loop_byte(int fd, int flags)
{
    unsigned char byte;
    unsigned long a[] = {fd, (unsigned long)&byte, 1, flags};
    long result = sock_call(SC_RECV, a);

    return result == 1 ? byte : (int)result;
}

/** Deliver an IPv6 datagram as a barrier after a dropped IPv4 datagram.
 * Both use the same loopback backlog. The first IPv4 byte available
 * after changing the policy to accept must be the one sent afterwards. */
static int check_policy(int nl)
{
    unsigned long inet[] = {2, 2, 0};
    unsigned long inet6[] = {10, 2, 0};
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

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Check the batches from a root process on a fresh boot. */
void probe_main(unsigned long *sp)
{
    static const char passed[] = "NFTPROBE OK\n";
    static const char failed[] = "NFTPROBE FAIL\n";
    unsigned long socket[] = {16, 2, 12};
    unsigned initial, added;
    int fd = (int)sock_call(SC_SOCKET, socket);
    int ok, pass = 0;

    report_begin(report_case((char **)(sp + 2 + sp[0]), "guest.default.nftprobe"));
    report_plan("create");
    report_plan("rollback");
    report_plan("policy");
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
        } else {
            report_held();
            report_held();
            pass = change(fd, NFT_DEL_TABLE, 0) && table_count(fd) == 0 &&
                   generation(fd, &ok) != added && ok;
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
