/* Namespace-scoped nftables configuration and atomic netlink changes. */

#include "nftables.h"
#include "nfnetlink.h"
#include "../net.h"
#include "../core/byteorder.h"
#include "../socket/genetlink.h"
#include "../socket/netlink.h"
#include "../socket/socket.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

#define NFT_NEW_TABLE 0u
#define NFT_GET_TABLE 1u
#define NFT_DEL_TABLE 2u
#define NFT_GET_SET   10u
#define NFT_NEW_GEN   15u
#define NFT_GET_GEN   16u
#define NFT_GET_OBJ   19u
#define NFT_GET_FLOW  22u

#define NFT_INET 1u
#define NFT_IPV4 2u
#define NFT_IPV6 10u

#define NFT_TABLE_NAME     1u
#define NFT_TABLE_FLAGS    2u
#define NFT_TABLE_USE      3u
#define NFT_TABLE_HANDLE   4u
#define NFT_TABLE_USERDATA 6u
#define NFT_TABLE_OWNER    7u

#define NFT_NAME_MAX  256u
#define NFT_DATA_MAX  256u
#define NFT_TABLE_MAX 64u
#define NFT_NS_MAX    128u
#define NLMSG_DONE    3u

struct nft_table {
    struct nft_table *next;
    uint64_t handle;
    uint8_t family;
    char name[NFT_NAME_MAX];
    unsigned userdata_len;
    uint8_t userdata[NFT_DATA_MAX];
};

struct nft_config {
    struct nft_config *next;
    const struct netns *ns; /* NULL for the first network namespace */
    struct nft_table *tables;
    uint64_t serial; /* last handle allocated */
    uint32_t generation;
    unsigned count; /* tables of all families in this namespace */
};

static struct nft_config *configs;
static unsigned config_count;

/** Find the ruleset of one namespace. The caller holds the big lock. */
static struct nft_config **nft_config_slot(const struct netns *ns)
{
    struct nft_config **link;

    for (link = &configs; *link && (*link)->ns != ns; link = &(*link)->next) {
    }
    return link;
}

/** Release a ruleset and all the objects it owns. */
static void nft_free(struct nft_config *config)
{
    if (config) {
        struct nft_table *table = config->tables;

        while (table) {
            struct nft_table *next = table->next;

            kfree(table);
            table = next;
        }
        kfree(config);
    }
}

void nft_ns_gone(const struct netns *ns)
{
    struct nft_config **link = nft_config_slot(ns);
    struct nft_config *old = *link;

    if (old) {
        *link = old->next;
        config_count--;
        nft_free(old);
    }
}

/** Make a detached copy to which a batch can make its changes. */
static struct nft_config *nft_copy(const struct nft_config *old, const struct netns *ns)
{
    struct nft_config *config = kzalloc(sizeof(*config));
    struct nft_table **link;
    const struct nft_table *table;

    if (!config) {
        return NULL;
    }
    config->ns = ns;
    if (!old) {
        return config;
    }
    config->serial = old->serial;
    config->generation = old->generation;
    config->count = old->count;
    link = &config->tables;
    for (table = old->tables; table; table = table->next) {
        *link = kmalloc(sizeof(**link));
        if (!*link) {
            nft_free(config);
            return NULL;
        }
        **link = *table;
        (*link)->next = NULL;
        link = &(*link)->next;
    }
    return config;
}

/** Recognize an IP family accepted by nf_tables. Zero is for queries. */
static int nft_family(unsigned family)
{
    return family == NFT_IPV4 || family == NFT_IPV6 || family == NFT_INET;
}

/** Names are nonempty and NUL-terminated, with no embedded NUL. */
static const char *nft_name(const struct nlattr *attr)
{
    const char *name;
    unsigned len;

    if (!attr) {
        return NULL;
    }
    len = nla_len(attr);
    name = (const char *)nla_data(attr);
    if (len < 2 || len > NFT_NAME_MAX || name[len - 1] || k_strlen(name) != len - 1) {
        return NULL;
    }
    return name;
}

/** Whether two terminated names are equal. */
static int nft_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Find a table and return its list link, or the end of the list. */
static struct nft_table **nft_table_slot(struct nft_config *c, unsigned family, const char *name)
{
    struct nft_table **link;

    for (link = &c->tables; *link; link = &(*link)->next) {
        if ((*link)->family == family && nft_equal((*link)->name, name)) {
            break;
        }
    }
    return link;
}

/** Append a network-order 64-bit handle to a netlink reply. */
static void nft_put64(struct genl_msg *msg, unsigned attr, uint64_t n)
{
    uint8_t data[8];

    write32be(data, (uint32_t)(n >> 32));
    write32be(data + 4, (uint32_t)n);
    (void)nla_put(msg, attr, data, sizeof(data));
}

/** Send a generation, table or multipart terminator. */
static int nft_reply(struct socket *sock, uint32_t port, unsigned type, uint16_t flags,
                     uint32_t seq, const struct nft_table *table)
{
    struct genl_family header;
    struct genl_msg msg;
    uint8_t buffer[640];
    uint8_t family = table ? table->family : 0;
    int rc;

    k_memset(&header, 0, sizeof(header));
    header.id = (uint16_t)type;
    genl_msg_init(&msg, buffer, sizeof(buffer));
    (void)genl_msg_begin(&msg, &header, family, seq, flags, NULL);
    if (table) {
        const uint8_t zero[4] = {0};

        (void)nla_put_string(&msg, NFT_TABLE_NAME, table->name);
        (void)nla_put(&msg, NFT_TABLE_FLAGS, zero, sizeof(zero));
        (void)nla_put(&msg, NFT_TABLE_USE, zero, sizeof(zero));
        nft_put64(&msg, NFT_TABLE_HANDLE, table->handle);
        if (table->userdata_len) {
            (void)nla_put(&msg, NFT_TABLE_USERDATA, table->userdata, table->userdata_len);
        }
    } else if ((type & 0xffu) == NFT_NEW_GEN) {
        const struct nft_config *config = *nft_config_slot(sock->ns);
        uint8_t data[4];

        write32be(data, config ? config->generation : 0);
        (void)nla_put(&msg, 1, data, sizeof(data));
    }
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(sock, port, msg.data, msg.len);
}

/** Dump tables of one family, all tables, or return one named table. */
static int nft_get_tables(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len,
                          const struct nft_config *c)
{
    const struct nlattr *attr[NFT_TABLE_OWNER + 1];
    const char *name;
    const struct nft_table *table = c ? c->tables : NULL;
    unsigned dump = (nfnl_word(req + 6) & NFNL_F_DUMP) == NFNL_F_DUMP;
    uint32_t seq = nfnl_dword(req + 8);
    int rc;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_TABLE_OWNER, attr,
                  NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[NFT_TABLE_NAME]);
    if ((!dump || attr[NFT_TABLE_NAME]) && !name) {
        return -EINVAL;
    }
    for (; table; table = table->next) {
        if ((req[16] && req[16] != table->family) || (name && !nft_equal(table->name, name))) {
            continue;
        }
        rc = nft_reply(sock, port, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_TABLE,
                       dump ? NFNL_F_MULTI : 0, seq, table);
        if (rc || !dump) {
            return rc;
        }
    }
    return dump ? nft_reply(sock, port, NLMSG_DONE, NFNL_F_MULTI, seq, NULL) : -ENOENT;
}

int nft_request(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len)
{
    const struct nft_config *c;
    unsigned op = req[4], flags = nfnl_word(req + 6);
    uint32_t seq = nfnl_dword(req + 8);
    int rc;

    if (len < NFNL_HEADER_SIZE || req[17] || (req[16] && !nft_family(req[16]))) {
        return netlink_ack(sock, req, -EINVAL, NULL, 0);
    }
    c = *nft_config_slot(sock->ns);
    switch (op) {
    case NFT_GET_GEN:
        rc = nft_reply(sock, port, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_GEN, 0, seq, NULL);
        break;
    case NFT_GET_TABLE:
        rc = nft_get_tables(sock, port, req, len, c);
        break;
    case NFT_GET_SET:
    case NFT_GET_OBJ:
    case NFT_GET_FLOW:
        rc = (flags & NFNL_F_DUMP) == NFNL_F_DUMP
                 ? nft_reply(sock, port, NLMSG_DONE, NFNL_F_MULTI, seq, NULL)
                 : -ENOENT;
        break;
    default:
        rc = -EOPNOTSUPP;
        break;
    }
    return rc || ((flags & NFNL_F_ACK) && (flags & NFNL_F_DUMP) != NFNL_F_DUMP)
               ? netlink_ack(sock, req, rc, NULL, 0)
               : 0;
}

/** Create a table in the batch copy, or update the named table's userdata. */
static int nft_add_table(struct nft_config *c, struct nft_table **slot, unsigned family,
                         unsigned flags, const char *name, const struct nlattr *userdata)
{
    struct nft_table *table = *slot;
    unsigned len = userdata ? nla_len(userdata) : 0;

    if (len > NFT_DATA_MAX) {
        return -EINVAL;
    }
    if (table && (flags & NFNL_F_EXCL)) {
        return -EEXIST;
    }
    if (!table) {
        if (c->count >= NFT_TABLE_MAX) {
            return -ENOSPC;
        }
        table = kzalloc(sizeof(*table));
        if (!table) {
            return -ENOMEM;
        }
        table->handle = ++c->serial;
        table->family = (uint8_t)family;
        k_memcpy(table->name, name, k_strlen(name) + 1);
        c->count++;
        *slot = table;
    }
    if (userdata) {
        table->userdata_len = len;
        k_memcpy(table->userdata, nla_data(userdata), len);
    }
    return 0;
}

/** Change one table of the detached configuration. */
static int nft_change_table(struct nft_config *c, const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[NFT_TABLE_OWNER + 1];
    struct nft_table **slot, *table;
    const char *name;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_TABLE_OWNER, attr,
                  NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[NFT_TABLE_NAME]);
    if (!name) {
        return -EINVAL;
    }
    if (attr[NFT_TABLE_HANDLE] || attr[NFT_TABLE_OWNER] ||
        (attr[NFT_TABLE_FLAGS] &&
         (nla_len(attr[NFT_TABLE_FLAGS]) != 4 || read32be(nla_data(attr[NFT_TABLE_FLAGS]))))) {
        return -EOPNOTSUPP;
    }
    slot = nft_table_slot(c, req[16], name);
    if (req[4] == NFT_NEW_TABLE) {
        return nft_add_table(c, slot, req[16], nfnl_word(req + 6), name, attr[NFT_TABLE_USERDATA]);
    }
    table = *slot;
    if (!table) {
        return -ENOENT;
    }
    *slot = table->next;
    kfree(table);
    c->count--;
    return 0;
}

/** Read the optional batch generation. A zero value takes the current
 * generation. Otherwise the caller retries a stale view of the rules. */
static int nft_batch_generation(const uint8_t *begin, const struct nft_config *old)
{
    const struct nlattr *attr[2];
    unsigned len = nfnl_dword(begin);
    uint32_t want, have = old ? old->generation : 0;

    if (nla_parse(begin + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, 1, attr, NULL)) {
        return -EINVAL;
    }
    if (!attr[1]) {
        return 0;
    }
    if (nla_len(attr[1]) != 4) {
        return -EINVAL;
    }
    want = read32be(nla_data(attr[1]));
    return !want || want == have ? 0 : -ERESTART;
}

/** Apply one request to the copy. Unsupported mutations roll back the
 * entire batch, even when a previous request succeeded. */
static int nft_apply(struct nft_config *config, const uint8_t *req, unsigned len)
{
    if (len < NFNL_HEADER_SIZE || !nft_family(req[16]) || req[17]) {
        return -EINVAL;
    }
    switch (req[4]) {
    case NFT_NEW_TABLE:
    case NFT_DEL_TABLE:
        return nft_change_table(config, req, len);
    default:
        return -EOPNOTSUPP;
    }
}

/** Publish the copy at once, then release the old ruleset. The caller
 * holds the big lock and owns config. */
static void nft_publish(struct nft_config **slot, struct nft_config *config)
{
    struct nft_config *old;
    uint32_t lock = net_lock();

    old = *slot;
    if (old) {
        config->next = old->next;
    } else {
        config_count++;
    }
    config->generation++;
    if (!config->generation) {
        config->generation = 1;
    }
    *slot = config;
    net_unlock(lock);
    nft_free(old);
}

/** Queue the batch's result after deciding whether to commit it. An
 * unsuccessful batch returns only its first error and no success acks. */
static int nft_batch_reply(struct socket *sock, const uint8_t *begin, const uint8_t *end,
                           const uint8_t *failed, int error)
{
    const uint8_t *req = begin;

    if (error) {
        return netlink_ack(sock, failed, error, NULL, 0);
    }
    for (;;) {
        if (nfnl_word(req + 6) & NFNL_F_ACK) {
            int rc = netlink_ack(sock, req, 0, NULL, 0);

            if (rc) {
                return rc;
            }
        }
        if (req == end) {
            return 0;
        }
        req += (nfnl_dword(req) + 3u) & ~3u;
    }
}

int nft_batch(struct socket *sock, uint32_t port, const uint8_t *begin, const uint8_t *end)
{
    struct nft_config **slot = nft_config_slot(sock->ns);
    struct nft_config *config;
    const uint8_t *req;
    int rc = nft_batch_generation(begin, *slot);

    (void)port;
    if (rc) {
        return netlink_ack(sock, begin, rc, NULL, 0);
    }
    if (!*slot && config_count == NFT_NS_MAX) {
        return netlink_ack(sock, begin, -ENOSPC, NULL, 0);
    }
    config = nft_copy(*slot, sock->ns);
    if (!config) {
        return netlink_ack(sock, begin, -ENOMEM, NULL, 0);
    }
    req = begin + ((nfnl_dword(begin) + 3u) & ~3u);
    for (; req < end; req += (nfnl_dword(req) + 3u) & ~3u) {
        rc = nft_apply(config, req, nfnl_dword(req));
        if (rc) {
            break;
        }
    }
    if (rc) {
        nft_free(config);
    } else {
        nft_publish(slot, config);
    }
    return nft_batch_reply(sock, begin, end, req, rc);
}
