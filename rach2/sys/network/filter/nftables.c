/* Namespace-scoped nftables configuration and atomic netlink changes. */

#include "nftables.h"
#include "nfnetlink.h"
#include "nfexpr.h"
#include "nfset.h"
#include "../conntrack/conntrack.h"
#include "../net.h"
#include "../net_hook.h"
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
#define NFT_NEW_CHAIN 3u
#define NFT_GET_CHAIN 4u
#define NFT_DEL_CHAIN 5u
#define NFT_NEW_RULE  6u
#define NFT_GET_RULE  7u
#define NFT_DEL_RULE  8u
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

#define NFT_CHAIN_TABLE    1u
#define NFT_CHAIN_HANDLE   2u
#define NFT_CHAIN_NAME     3u
#define NFT_CHAIN_HOOK     4u
#define NFT_CHAIN_POLICY   5u
#define NFT_CHAIN_USE      6u
#define NFT_CHAIN_TYPE     7u
#define NFT_CHAIN_FLAGS    10u
#define NFT_CHAIN_USERDATA 12u
#define NFT_CHAIN_BASE     1u

#define NFT_RULE_TABLE       1u
#define NFT_RULE_CHAIN       2u
#define NFT_RULE_HANDLE      3u
#define NFT_RULE_EXPRESSIONS 4u
#define NFT_RULE_COMPAT      5u
#define NFT_RULE_POSITION    6u
#define NFT_RULE_USERDATA    7u
#define NFT_RULE_ID          9u
#define NFT_RULE_POSITION_ID 10u
#define NFT_RULE_CHAIN_ID    11u

#define NFT_HOOK_NUM      1u
#define NFT_HOOK_PRIORITY 2u
#define NFT_HOOK_DEV      3u
#define NFT_HOOK_DEVS     4u

#define NFT_DATA_MAX      256u
#define NFT_TABLE_MAX     64u
#define NFT_NS_MAX        128u
#define NFT_CHAIN_MAX     256u
#define NFT_RULE_MAX      1024u
#define NFT_JUMP_MAX      16u
#define NFT_RULE_WIRE_MAX 2048u
#define NLMSG_DONE        3u

struct nft_table;

struct nft_rule {
    struct nft_rule *next;
    struct nft_program *program;
    uint64_t handle;
    unsigned expr_len;
    unsigned userdata_len;
    unsigned echo_at; /* offset of a new rule's request in its batch */
    uint8_t wire[1];  /* expressions, then userdata */
};

struct nft_chain {
    struct nft_chain *next;
    struct nft_chain *hook_next;
    struct nft_table *table;
    struct nft_rule *rules;
    uint64_t handle;
    int point; /* -1 for a chain with no hook */
    int32_t priority;
    int depth;        /* longest path through jumps, including this chain */
    unsigned nat_ops; /* translations reached through this chain */
    unsigned nat;     /* translation permitted at this base chain */
    uint8_t policy;
    char name[NFT_NAME_MAX];
};

struct nft_table {
    struct nft_table *next;
    struct nft_chain *chains;
    struct nft_set *sets;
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
    struct nft_chain *hooks[NET_HOOK_POINTS];
    uint64_t serial; /* last handle allocated */
    /* The families whose tracking this ruleset holds a count of
     * (`nft_track`), a bit for NET_HOOK_IPV4 and one for NET_HOOK_IPV6. */
    unsigned tracks;
    uint32_t generation;
    unsigned count;  /* tables of all families in this namespace */
    unsigned chains; /* base and regular chains in this namespace */
    unsigned rules;
    struct nft_set_count set_count;
};

static struct nft_config *configs;
static unsigned config_count;

/** Find the ruleset of one namespace. The caller has the lock of the requests,
 * under which the list changes, or is in a bracket. */
static struct nft_config **nft_config_slot(const struct netns *ns)
{
    struct nft_config **link;

    for (link = &configs; *link && (*link)->ns != ns; link = &(*link)->next) {
    }
    return link;
}

/** Free a rule list and return its length for the namespace's count. */
static unsigned nft_free_rules(struct nft_rule *rule)
{
    unsigned count = 0;

    while (rule) {
        struct nft_rule *next = rule->next;

        nft_program_put(rule->program);
        kfree(rule);
        rule = next;
        count++;
    }
    return count;
}

/** Free a table and every chain it owns. */
static void nft_free_table(struct nft_table *table)
{
    struct nft_chain *chain = table->chains;

    while (chain) {
        struct nft_chain *next = chain->next;

        (void)nft_free_rules(chain->rules);
        kfree(chain);
        chain = next;
    }
    nft_sets_free(table->sets, NULL);
    kfree(table);
}

/** Clone a rule list in order, leaving any partial copy owned by the
 * destination chain if allocation fails. */
static int nft_copy_rules(struct nft_rule **link, const struct nft_rule *old)
{
    for (; old; old = old->next) {
        unsigned size = sizeof(*old) + old->expr_len + old->userdata_len;
        struct nft_rule *rule = kmalloc(size);

        if (!rule) {
            return -ENOMEM;
        }
        k_memcpy(rule, old, size);
        rule->next = NULL;
        rule->echo_at = 0;
        nft_program_hold(rule->program);
        *link = rule;
        link = &rule->next;
    }
    return 0;
}

/** Release a ruleset and all the objects it owns. */
static void nft_free(struct nft_config *config)
{
    if (config) {
        struct nft_table *table = config->tables;

        while (table) {
            struct nft_table *next = table->next;

            nft_free_table(table);
            table = next;
        }
        kfree(config);
    }
}

/** The families whose connections the rules of `config` ask about, as bits:
 * those of each table that has a rule on a packet's connection state, mark or
 * translation, or a translating base chain, an `inet` table's being both.
 * Linux counts a user of the tracking for each such expression and chain
 * (nf_ct_netns_get in nft_ct.c and nf_nat_core.c). */
static unsigned nft_tracks(const struct nft_config *config)
{
    const struct nft_table *table;
    unsigned tracks = 0;

    for (table = config->tables; table; table = table->next) {
        const struct nft_chain *chain;
        unsigned bits = table->family == NFT_IPV4   ? 1u << NET_HOOK_IPV4
                        : table->family == NFT_IPV6 ? 1u << NET_HOOK_IPV6
                                                    : 1u << NET_HOOK_IPV4 | 1u << NET_HOOK_IPV6;

        for (chain = table->chains; chain && (tracks & bits) != bits; chain = chain->next) {
            const struct nft_rule *rule;

            if (chain->nat) {
                tracks |= bits;
            }
            for (rule = chain->rules; rule && (tracks & bits) != bits; rule = rule->next) {
                if (nft_program_tracks(rule->program)) {
                    tracks |= bits;
                }
            }
        }
    }
    return tracks;
}

/** Give back the counts of the tracking that `config` holds. */
static void nft_untrack(struct nft_config *config)
{
    int family;

    for (family = 0; family < NET_HOOK_FAMILIES; family++) {
        if (config->tracks & (1u << family)) {
            ct_netns_put(config->ns, family);
        }
    }
    config->tracks = 0;
}

/** Take a count of the tracking of its namespace for each family the rules
 * of `config` ask about, before it is published, so that its first packet
 * finds the tracking on. Returns 0, or -ENOMEM with none taken. */
static int nft_track(struct nft_config *config)
{
    unsigned tracks = nft_tracks(config);
    int family;

    for (family = 0; family < NET_HOOK_FAMILIES; family++) {
        if (tracks & (1u << family)) {
            if (ct_netns_get(config->ns, family)) {
                nft_untrack(config);
                return -ENOMEM;
            }
            config->tracks |= 1u << family;
        }
    }
    return 0;
}

void nft_ns_gone(const struct netns *ns)
{
    struct nft_config **link;
    struct nft_config *old;
    uint32_t lock;

    nfnl_lock();
    link = nft_config_slot(ns);
    old = *link;
    if (old) {
        lock = net_lock();
        *link = old->next;
        config_count--;
        net_unlock(lock);
        nft_untrack(old);
        nft_free(old);
    }
    nfnl_unlock();
}

/** Clone one table and its chains. The hook lists are made at commit. */
static struct nft_table *nft_copy_table(const struct nft_table *old)
{
    struct nft_table *table = kmalloc(sizeof(*table));
    const struct nft_chain *chain;
    struct nft_chain **link;

    if (!table) {
        return NULL;
    }
    *table = *old;
    table->next = NULL;
    table->chains = NULL;
    table->sets = NULL;
    if (nft_sets_copy(&table->sets, old->sets)) {
        nft_free_table(table);
        return NULL;
    }
    link = &table->chains;
    for (chain = old->chains; chain; chain = chain->next) {
        *link = kmalloc(sizeof(**link));
        if (!*link) {
            nft_free_table(table);
            return NULL;
        }
        **link = *chain;
        (*link)->next = NULL;
        (*link)->hook_next = NULL;
        (*link)->table = table;
        (*link)->rules = NULL;
        if (nft_copy_rules(&(*link)->rules, chain->rules)) {
            nft_free_table(table);
            return NULL;
        }
        link = &(*link)->next;
    }
    return table;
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
    config->chains = old->chains;
    config->rules = old->rules;
    config->set_count = old->set_count;
    link = &config->tables;
    for (table = old->tables; table; table = table->next) {
        *link = nft_copy_table(table);
        if (!*link) {
            nft_free(config);
            return NULL;
        }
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
const char *nft_name(const struct nlattr *attr)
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
int nft_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Find a named chain's list slot, or return the tail where it can be added. */
static struct nft_chain **nft_chain_slot(struct nft_table *table, const char *name)
{
    struct nft_chain **slot;

    for (slot = &table->chains; *slot && !nft_equal((*slot)->name, name); slot = &(*slot)->next) {
    }
    return slot;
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
void nft_put64(struct genl_msg *msg, unsigned attr, uint64_t n)
{
    uint8_t data[8];

    write32be(data, (uint32_t)(n >> 32));
    write32be(data + 4, (uint32_t)n);
    (void)nla_put(msg, attr, data, sizeof(data));
}

/** Append a network-order 32-bit value to a netlink reply. */
void nft_put32(struct genl_msg *msg, unsigned attr, uint32_t n)
{
    uint8_t data[4];

    write32be(data, n);
    (void)nla_put(msg, attr, data, sizeof(data));
}

/** Start a reply with the nfgenmsg layout. The generic netlink header has
 * the same four-byte layout when its version and reserved bytes are zero. */
void nft_reply_begin(struct genl_msg *msg, unsigned type, uint8_t family, uint32_t seq,
                     uint16_t flags)
{
    struct genl_family header;

    k_memset(&header, 0, sizeof(header));
    header.id = (uint16_t)type;
    (void)genl_msg_begin(msg, &header, family, seq, flags, NULL);
}

/** Send a generation, table or multipart terminator. */
static int nft_reply(struct socket *sock, uint32_t port, unsigned type, uint16_t flags,
                     uint32_t seq, const struct nft_table *table)
{
    struct genl_msg msg;
    uint8_t buffer[640];
    uint8_t family = table ? table->family : 0;
    int rc;

    genl_msg_init(&msg, buffer, sizeof(buffer));
    nft_reply_begin(&msg, type, family, seq, flags);
    if (table) {
        const struct nft_chain *chain;
        unsigned use = 0;

        for (chain = table->chains; chain; chain = chain->next) {
            use++;
        }
        (void)nla_put_string(&msg, NFT_TABLE_NAME, table->name);
        nft_put32(&msg, NFT_TABLE_FLAGS, 0);
        nft_put32(&msg, NFT_TABLE_USE, use);
        nft_put64(&msg, NFT_TABLE_HANDLE, table->handle);
        if (table->userdata_len) {
            (void)nla_put(&msg, NFT_TABLE_USERDATA, table->userdata, table->userdata_len);
        }
    } else if ((type & 0xffu) == NFT_NEW_GEN) {
        const struct nft_config *config = *nft_config_slot(sock->ns);
        nft_put32(&msg, 1, config ? config->generation : 0);
    }
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(sock, port, msg.data, msg.len);
}

/** Send the attributes of one chain in query or dump format. */
static int nft_reply_chain(struct socket *sock, uint32_t port, const struct nft_chain *chain,
                           uint32_t seq, uint16_t flags)
{
    uint8_t buffer[640];
    struct genl_msg msg;
    int rc;

    genl_msg_init(&msg, buffer, sizeof(buffer));
    nft_reply_begin(&msg, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_CHAIN, chain->table->family, seq,
                    flags);
    (void)nla_put_string(&msg, NFT_CHAIN_TABLE, chain->table->name);
    (void)nla_put_string(&msg, NFT_CHAIN_NAME, chain->name);
    nft_put64(&msg, NFT_CHAIN_HANDLE, chain->handle);
    nft_put32(&msg, NFT_CHAIN_USE, 0);
    if (chain->point >= 0) {
        unsigned nest = nla_nest_start(&msg, NFT_CHAIN_HOOK);

        nft_put32(&msg, NFT_HOOK_NUM, (uint32_t)chain->point);
        nft_put32(&msg, NFT_HOOK_PRIORITY, (uint32_t)chain->priority);
        (void)nla_nest_end(&msg, nest);
        nft_put32(&msg, NFT_CHAIN_POLICY, chain->policy);
        nft_put32(&msg, NFT_CHAIN_FLAGS, NFT_CHAIN_BASE);
        (void)nla_put_string(&msg, NFT_CHAIN_TYPE, chain->nat ? "nat" : "filter");
    }
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(sock, port, msg.data, msg.len);
}

/** Send one rule with its expression list and assigned handle. */
static int nft_reply_rule(struct socket *sock, uint32_t port, const struct nft_chain *chain,
                          const struct nft_rule *rule, uint32_t seq, uint16_t flags)
{
    uint8_t buffer[NFT_RULE_WIRE_MAX + NFT_DATA_MAX + 1344];
    struct genl_msg msg;
    int rc;

    genl_msg_init(&msg, buffer, sizeof(buffer));
    nft_reply_begin(&msg, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_RULE, chain->table->family, seq,
                    flags);
    (void)nla_put_string(&msg, NFT_RULE_TABLE, chain->table->name);
    (void)nla_put_string(&msg, NFT_RULE_CHAIN, chain->name);
    nft_put64(&msg, NFT_RULE_HANDLE, rule->handle);
    nft_program_dump(rule->program, &msg, NFT_RULE_EXPRESSIONS, rule->wire);
    if (rule->userdata_len) {
        (void)nla_put(&msg, NFT_RULE_USERDATA, rule->wire + rule->expr_len, rule->userdata_len);
    }
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(sock, port, msg.data, msg.len);
}

/** Dump rules of every matching table and chain in evaluation order. */
static int nft_get_rules(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len,
                         const struct nft_config *c)
{
    const struct nlattr *attr[NFT_RULE_CHAIN_ID + 1];
    const struct nft_table *table = c ? c->tables : NULL;
    const char *table_name, *chain_name;
    uint32_t seq = nfnl_dword(req + 8);

    if ((nfnl_word(req + 6) & NFNL_F_DUMP) != NFNL_F_DUMP) {
        return -EOPNOTSUPP;
    }
    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_RULE_CHAIN_ID, attr,
                  NULL)) {
        return -EINVAL;
    }
    table_name = nft_name(attr[NFT_RULE_TABLE]);
    chain_name = nft_name(attr[NFT_RULE_CHAIN]);
    if ((attr[NFT_RULE_TABLE] && !table_name) || (attr[NFT_RULE_CHAIN] && !chain_name)) {
        return -EINVAL;
    }
    for (; table; table = table->next) {
        const struct nft_chain *chain;

        if ((req[16] && req[16] != table->family) ||
            (table_name && !nft_equal(table->name, table_name))) {
            continue;
        }
        for (chain = table->chains; chain; chain = chain->next) {
            const struct nft_rule *rule;

            if (chain_name && !nft_equal(chain->name, chain_name)) {
                continue;
            }
            for (rule = chain->rules; rule; rule = rule->next) {
                int rc = nft_reply_rule(sock, port, chain, rule, seq, NFNL_F_MULTI);

                if (rc) {
                    return rc;
                }
            }
        }
    }
    return nft_reply(sock, port, NLMSG_DONE, NFNL_F_MULTI, seq, NULL);
}

/** Dump chains or report one chain by name. */
static int nft_get_chains(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len,
                          const struct nft_config *c)
{
    const struct nlattr *attr[NFT_CHAIN_USERDATA + 1];
    const struct nft_table *table = c ? c->tables : NULL;
    const char *name, *table_name;
    unsigned dump = (nfnl_word(req + 6) & NFNL_F_DUMP) == NFNL_F_DUMP;
    uint32_t seq = nfnl_dword(req + 8);

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_CHAIN_USERDATA, attr,
                  NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[NFT_CHAIN_NAME]);
    table_name = nft_name(attr[NFT_CHAIN_TABLE]);
    if ((!dump && (!name || !table_name)) || (attr[NFT_CHAIN_NAME] && !name) ||
        (attr[NFT_CHAIN_TABLE] && !table_name)) {
        return -EINVAL;
    }
    for (; table; table = table->next) {
        const struct nft_chain *chain;

        if ((req[16] && req[16] != table->family) ||
            (table_name && !nft_equal(table->name, table_name))) {
            continue;
        }
        for (chain = table->chains; chain; chain = chain->next) {
            int rc;

            if (name && !nft_equal(chain->name, name)) {
                continue;
            }
            rc = nft_reply_chain(sock, port, chain, seq, dump ? NFNL_F_MULTI : 0);
            if (rc || !dump) {
                return rc;
            }
        }
    }
    return dump ? nft_reply(sock, port, NLMSG_DONE, NFNL_F_MULTI, seq, NULL) : -ENOENT;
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

/** List set definitions and elements, or answer for one named set. */
static int nft_get_sets(struct socket *sock, uint32_t port, const uint8_t *req, unsigned len,
                        const struct nft_config *c)
{
    const struct nft_table *table;
    unsigned dump = (nfnl_word(req + 6) & NFNL_F_DUMP) == NFNL_F_DUMP;

    for (table = c ? c->tables : NULL; table; table = table->next) {
        int rc;

        if (req[16] && req[16] != table->family) {
            continue;
        }
        {
            struct nft_set_query query;

            query.req = req;
            query.len = len;
            query.table = table->name;
            query.family = table->family;
            rc = nft_set_dump(sock, port, table->sets, &query);
        }
        if (rc < 0) {
            return rc;
        }
        if (rc && !dump) {
            return 0;
        }
    }
    if (dump) {
        return nft_reply(sock, port, NLMSG_DONE, NFNL_F_MULTI, nfnl_dword(req + 8), NULL);
    }
    return -ENOENT;
}

int nft_request(const struct netlink_request *r)
{
    struct socket *sock = r->sock;
    const struct nft_config *c;
    const uint8_t *req = r->req;
    unsigned op = req[4], flags = nfnl_word(req + 6), len = r->len;
    uint32_t port = r->portid, seq = nfnl_dword(req + 8);
    int rc;

    if (len < NFNL_HEADER_SIZE || req[17] || (req[16] && !nft_family(req[16]))) {
        return -EINVAL;
    }
    c = *nft_config_slot(sock->ns);
    switch (op) {
    case NFT_GET_GEN:
        rc = nft_reply(sock, port, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_GEN, 0, seq, NULL);
        break;
    case NFT_GET_TABLE:
        rc = nft_get_tables(sock, port, req, len, c);
        break;
    case NFT_GET_CHAIN:
        rc = nft_get_chains(sock, port, req, len, c);
        break;
    case NFT_GET_RULE:
        rc = nft_get_rules(sock, port, req, len, c);
        break;
    case NFT_GET_SET:
    case NFT_GET_SET_ELEM:
        rc = nft_get_sets(sock, port, req, len, c);
        break;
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
    return rc ? rc : (flags & NFNL_F_ACK) && (flags & NFNL_F_DUMP) != NFNL_F_DUMP;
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

/** Unlink a table and account for the chains, rules and sets it owns. */
static void nft_remove_table(struct nft_config *c, struct nft_table **slot)
{
    struct nft_table *table = *slot;
    const struct nft_chain *chain;

    *slot = table->next;
    for (chain = table->chains; chain; chain = chain->next) {
        const struct nft_rule *rule;

        for (rule = chain->rules; rule; rule = rule->next) {
            c->rules--;
        }
        c->chains--;
    }
    nft_sets_free(table->sets, &c->set_count);
    table->sets = NULL;
    nft_free_table(table);
    c->count--;
}

/** Create or remove the named table. An unnamed delete flushes a family,
 * or the entire ruleset when the request also leaves the family unspecified. */
static int nft_change_table(struct nft_config *c, const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[NFT_TABLE_OWNER + 1];
    struct nft_table **slot;
    const char *name;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_TABLE_OWNER, attr,
                  NULL)) {
        return -EINVAL;
    }
    if (attr[NFT_TABLE_HANDLE] || attr[NFT_TABLE_OWNER] ||
        (attr[NFT_TABLE_FLAGS] &&
         (nla_len(attr[NFT_TABLE_FLAGS]) != 4 || read32be(nla_data(attr[NFT_TABLE_FLAGS]))))) {
        return -EOPNOTSUPP;
    }
    if (!attr[NFT_TABLE_NAME] && req[4] == NFT_DEL_TABLE) {
        for (slot = &c->tables; *slot;) {
            if (!req[16] || (*slot)->family == req[16]) {
                nft_remove_table(c, slot);
            } else {
                slot = &(*slot)->next;
            }
        }
        return 0;
    }
    name = nft_name(attr[NFT_TABLE_NAME]);
    if (!name || !req[16]) {
        return -EINVAL;
    }
    slot = nft_table_slot(c, req[16], name);
    if (req[4] == NFT_NEW_TABLE) {
        return nft_add_table(c, slot, req[16], nfnl_word(req + 6), name, attr[NFT_TABLE_USERDATA]);
    }
    if (!*slot) {
        return -ENOENT;
    }
    nft_remove_table(c, slot);
    return 0;
}

/** Give the translation direction for one IP hook, if it has one. */
static unsigned nft_nat_point(unsigned point)
{
    switch (point) {
    case NET_HOOK_PRE_ROUTING:
    case NET_HOOK_LOCAL_OUT:
        return CT_NAT_DST;
    case NET_HOOK_LOCAL_IN:
    case NET_HOOK_POST_ROUTING:
        return CT_NAT_SRC;
    default:
        return 0;
    }
}

/** Read a base chain's type, hook and effective priority. */
static int nft_chain_hook(struct nft_chain *new, const struct nlattr *hook, const char *type)
{
    const struct nlattr *attr[NFT_HOOK_DEVS + 1];
    unsigned point;

    if (!type || (!nft_equal(type, "filter") && !nft_equal(type, "nat"))) {
        return -EOPNOTSUPP;
    }
    if (nla_parse_nested(hook, NULL, NFT_HOOK_DEVS, attr, NULL) || !attr[NFT_HOOK_NUM] ||
        nla_len(attr[NFT_HOOK_NUM]) != 4 || !attr[NFT_HOOK_PRIORITY] ||
        nla_len(attr[NFT_HOOK_PRIORITY]) != 4) {
        return -EINVAL;
    }
    point = read32be(nla_data(attr[NFT_HOOK_NUM]));
    if (attr[NFT_HOOK_DEV] || attr[NFT_HOOK_DEVS] || point >= NET_HOOK_POINTS) {
        return -EOPNOTSUPP;
    }
    new->point = (int)point;
    new->priority = (int32_t)read32be(nla_data(attr[NFT_HOOK_PRIORITY]));
    new->nat = 0;
    if (nft_equal(type, "nat")) {
        new->nat = nft_nat_point(point);
        if (!new->nat || new->priority <= -200) {
            return -EOPNOTSUPP;
        }
    }
    return 0;
}

/** Read the supported chain settings into a copy before changing a chain. */
static int nft_chain_settings(struct nft_chain *new, const struct nlattr **attr)
{
    const struct nlattr *hook = attr[NFT_CHAIN_HOOK];
    const struct nlattr *policy = attr[NFT_CHAIN_POLICY];
    uint32_t flags = 0, verdict;
    int rc;

    if (attr[NFT_CHAIN_FLAGS]) {
        if (nla_len(attr[NFT_CHAIN_FLAGS]) != 4) {
            return -EINVAL;
        }
        flags = read32be(nla_data(attr[NFT_CHAIN_FLAGS]));
    }
    if (hook) {
        rc = nft_chain_hook(new, hook, nft_name(attr[NFT_CHAIN_TYPE]));
        if (rc) {
            return rc;
        }
    }
    if ((flags & ~NFT_CHAIN_BASE) || ((flags & NFT_CHAIN_BASE) && new->point < 0)) {
        return -EOPNOTSUPP;
    }
    if (policy) {
        if (new->point < 0 || nla_len(policy) != 4) {
            return -EINVAL;
        }
        verdict = read32be(nla_data(policy));
        if (verdict != NET_ACCEPT && verdict != NET_DROP) {
            return -EINVAL;
        }
        new->policy = (uint8_t)verdict;
    }
    return 0;
}

/** Create one chain or change the policy and priority of a base chain. */
static int nft_add_chain(struct nft_config *config, struct nft_table *table,
                         struct nft_chain **slot, const char *name, const struct nlattr **attr,
                         unsigned flags)
{
    struct nft_chain *chain = *slot;
    struct nft_chain new;
    int rc;

    if (chain) {
        if (flags & NFNL_F_EXCL) {
            return -EEXIST;
        }
        new = *chain;
    } else {
        k_memset(&new, 0, sizeof(new));
        new.table = table;
        new.point = -1;
        new.policy = NET_ACCEPT;
        k_memcpy(new.name, name, k_strlen(name) + 1);
    }
    rc = nft_chain_settings(&new, attr);
    if (rc) {
        return rc;
    }
    if (!chain) {
        if (config->chains >= NFT_CHAIN_MAX) {
            return -ENOSPC;
        }
        chain = kmalloc(sizeof(*chain));
        if (!chain) {
            return -ENOMEM;
        }
        new.handle = ++config->serial;
        config->chains++;
        *slot = chain;
    }
    *chain = new;
    return 0;
}

/** Create, update or remove one named chain in the detached ruleset. */
static int nft_change_chain(struct nft_config *config, const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[NFT_CHAIN_USERDATA + 1];
    const char *name, *table_name;
    struct nft_table *table;
    struct nft_chain **slot, *chain;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_CHAIN_USERDATA, attr,
                  NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[NFT_CHAIN_NAME]);
    table_name = nft_name(attr[NFT_CHAIN_TABLE]);
    if (!name || !table_name) {
        return -EINVAL;
    }
    if (attr[NFT_CHAIN_HANDLE] || attr[NFT_CHAIN_USERDATA]) {
        return -EOPNOTSUPP;
    }
    table = *nft_table_slot(config, req[16], table_name);
    if (!table) {
        return -ENOENT;
    }
    slot = nft_chain_slot(table, name);
    if (req[4] == NFT_NEW_CHAIN) {
        return nft_add_chain(config, table, slot, name, attr, nfnl_word(req + 6));
    }
    chain = *slot;
    if (!chain) {
        return -ENOENT;
    }
    if (chain->rules && (nfnl_word(req + 6) & NFNL_F_REPLACE)) {
        return -EBUSY;
    }
    *slot = chain->next;
    config->rules -= nft_free_rules(chain->rules);
    kfree(chain);
    config->chains--;
    return 0;
}

/** Read an optional nonzero network-order object handle. */
static int nft_read_handle(const struct nlattr *attr, uint64_t *handle)
{
    const uint8_t *data;

    *handle = 0;
    if (!attr) {
        return 0;
    }
    if (nla_len(attr) != 8) {
        return -EINVAL;
    }
    data = nla_data(attr);
    *handle = ((uint64_t)read32be(data) << 32) | read32be(data + 4);
    return *handle ? 0 : -EINVAL;
}

/** Find a rule's slot by handle, or the tail of a chain. */
static struct nft_rule **nft_rule_slot(struct nft_chain *chain, uint64_t handle)
{
    struct nft_rule **slot;

    for (slot = &chain->rules; *slot && (*slot)->handle != handle; slot = &(*slot)->next) {
    }
    return slot;
}

/** Allocate a rule after compiling its expression list. */
static int nft_make_rule(const struct nlattr **attr, struct nft_set *sets, struct nft_rule **out)
{
    const struct nlattr *expr = attr[NFT_RULE_EXPRESSIONS], *userdata = attr[NFT_RULE_USERDATA];
    struct nft_rule *rule;
    unsigned elen = expr ? nla_len(expr) : 0, ulen = userdata ? nla_len(userdata) : 0;
    int rc;

    if (!elen || elen > NFT_RULE_WIRE_MAX || ulen > NFT_DATA_MAX) {
        return -EINVAL;
    }
    rule = kmalloc(sizeof(*rule) + elen + ulen);
    if (!rule) {
        return -ENOMEM;
    }
    rc = nft_program_new(expr, sets, &rule->program);
    if (rc) {
        kfree(rule);
        return rc;
    }
    rule->expr_len = elen;
    rule->userdata_len = ulen;
    k_memcpy(rule->wire, nla_data(expr), elen);
    if (ulen) {
        k_memcpy(rule->wire + elen, nla_data(userdata), ulen);
    }
    *out = rule;
    return 0;
}

/** Insert before or after the given position, prepend or append with no
 * position, or replace the rule named by a handle. */
static int nft_add_rule(struct nft_config *config, struct nft_chain *chain,
                        const struct nlattr **attr, uint64_t handle, unsigned flags, unsigned at)
{
    struct nft_rule **slot, *rule;
    uint64_t pos, before;
    int rc = nft_read_handle(attr[NFT_RULE_POSITION], &pos);

    if (rc || (handle && pos)) {
        return rc ? rc : -EINVAL;
    }
    if (!handle && config->rules >= NFT_RULE_MAX) {
        return -ENOSPC;
    }
    before = handle ? handle : pos;
    slot = before || (flags & NFNL_F_APPEND) ? nft_rule_slot(chain, before) : &chain->rules;
    if (before && !*slot) {
        return -ENOENT;
    }
    if (handle && !(flags & NFNL_F_REPLACE)) {
        return -EEXIST;
    }
    rc = nft_make_rule(attr, chain->table->sets, &rule);
    if (rc) {
        return rc;
    }
    if (handle) {
        struct nft_rule *old = *slot;

        *slot = old->next;
        old->next = NULL;
        (void)nft_free_rules(old);
    } else {
        handle = ++config->serial;
        config->rules++;
    }
    if (pos && (flags & NFNL_F_APPEND)) {
        slot = &(*slot)->next;
    }
    rule->handle = handle;
    rule->echo_at = (flags & NFNL_F_ECHO) ? at : 0;
    rule->next = *slot;
    *slot = rule;
    return 0;
}

/** Change the rules of one named chain in the batch's detached copy, or with
 * a delete that names no chain, as `nft flush table` sends, remove the rules
 * of every chain of the table, as Linux's nf_tables_delrule does. */
static int nft_change_rule(struct nft_config *config, const uint8_t *req, unsigned len, unsigned at)
{
    const struct nlattr *attr[NFT_RULE_CHAIN_ID + 1];
    const char *table_name, *chain_name;
    struct nft_table *table;
    struct nft_chain *chain;
    struct nft_rule **slot, *rule;
    uint64_t handle;
    int rc;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, NFT_RULE_CHAIN_ID, attr,
                  NULL)) {
        return -EINVAL;
    }
    table_name = nft_name(attr[NFT_RULE_TABLE]);
    chain_name = nft_name(attr[NFT_RULE_CHAIN]);
    if (!table_name || (attr[NFT_RULE_CHAIN] && !chain_name)) {
        return -EINVAL;
    }
    rc = nft_read_handle(attr[NFT_RULE_HANDLE], &handle);
    if (rc) {
        return rc;
    }
    /* A rule or position named by its batch ID must not pass for a request
     * without one, which flushes a chain or adds at its start. */
    if (attr[NFT_RULE_COMPAT] || attr[NFT_RULE_CHAIN_ID] || attr[NFT_RULE_POSITION_ID] ||
        (attr[NFT_RULE_ID] && req[4] == NFT_DEL_RULE && !handle)) {
        return -EOPNOTSUPP;
    }
    table = *nft_table_slot(config, req[16], table_name);
    if (!chain_name) {
        if (req[4] == NFT_NEW_RULE) {
            return -EINVAL;
        }
        if (!table) {
            return -ENOENT;
        }
        for (chain = table->chains; chain; chain = chain->next) {
            config->rules -= nft_free_rules(chain->rules);
            chain->rules = NULL;
        }
        return 0;
    }
    chain = table ? *nft_chain_slot(table, chain_name) : NULL;
    if (!chain) {
        return -ENOENT;
    }
    if (req[4] == NFT_NEW_RULE) {
        return nft_add_rule(config, chain, attr, handle, nfnl_word(req + 6), at);
    }
    if (!handle) {
        config->rules -= nft_free_rules(chain->rules);
        chain->rules = NULL;
        return 0;
    }
    slot = nft_rule_slot(chain, handle);
    rule = *slot;
    if (!rule) {
        return -ENOENT;
    }
    *slot = rule->next;
    rule->next = NULL;
    config->rules -= nft_free_rules(rule);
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

/** Resolve a set operation's table before editing the detached objects. */
static int nft_change_set(struct nft_config *config, const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[2];
    const char *name;
    struct nft_table *table;

    if (nla_parse(req + NFNL_HEADER_SIZE, len - NFNL_HEADER_SIZE, NULL, 1, attr, NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[1]);
    if (!name) {
        return -EINVAL;
    }
    table = *nft_table_slot(config, req[16], name);
    if (!table) {
        return -ENOENT;
    }
    return nft_set_change(&table->sets, &config->set_count, ++config->serial, req, len);
}

/** Apply one request to the copy. Unsupported mutations roll back the
 * entire batch, even when a previous request succeeded. */
static int nft_apply(struct nft_config *config, const uint8_t *req, unsigned len, unsigned at)
{
    if (len < NFNL_HEADER_SIZE || req[17] ||
        (!nft_family(req[16]) && (req[16] || req[4] != NFT_DEL_TABLE))) {
        return -EINVAL;
    }
    switch (req[4]) {
    case NFT_NEW_TABLE:
    case NFT_DEL_TABLE:
        return nft_change_table(config, req, len);
    case NFT_NEW_CHAIN:
    case NFT_DEL_CHAIN:
        return nft_change_chain(config, req, len);
    case NFT_NEW_RULE:
    case NFT_DEL_RULE:
        return nft_change_rule(config, req, len, at);
    case NFT_NEW_SET:
    case NFT_DEL_SET:
    case NFT_NEW_SET_ELEM:
    case NFT_DEL_SET_ELEM:
        return nft_change_set(config, req, len);
    default:
        return -EOPNOTSUPP;
    }
}

struct nft_jump_check {
    struct nft_table *table;
    unsigned left;
    int longest;
    unsigned nat_ops;
};

static int nft_chain_depth(struct nft_table *table, struct nft_chain *chain, unsigned left);

/** Check that a jump stays in the table and reaches a regular chain. */
static int nft_check_jump(void *arg, const char *name)
{
    struct nft_jump_check *check = arg;
    struct nft_chain *target = *nft_chain_slot(check->table, name);
    int depth;

    if (!target || target->point >= 0) {
        return -ENOENT;
    }
    depth = nft_chain_depth(check->table, target, check->left);
    if (depth < 0) {
        return depth;
    }
    check->nat_ops |= target->nat_ops;
    if (check->longest <= depth) {
        check->longest = depth + 1;
    }
    return 0;
}

/** Measure the longest jump path, rejecting loops and excessive nesting. */
static int nft_chain_depth(struct nft_table *table, struct nft_chain *chain, unsigned left)
{
    const struct nft_rule *rule;
    struct nft_jump_check check;

    if (!left || chain->depth < 0 || (unsigned)chain->depth > left) {
        return -ELOOP;
    }
    if (chain->depth) {
        return chain->depth;
    }
    chain->depth = -1;
    check.table = table;
    check.left = left - 1;
    check.longest = 1;
    check.nat_ops = 0;
    for (rule = chain->rules; rule; rule = rule->next) {
        int rc = nft_program_jumps(rule->program, table->sets, nft_check_jump, &check);

        if (rc) {
            return rc;
        }
        check.nat_ops |= nft_program_nat(rule->program);
    }
    chain->nat_ops = check.nat_ops;
    chain->depth = check.longest;
    return chain->depth;
}

/** Check the jumps of the maps that no rule uses, which a later batch may
 * bind. The rules that use a map have checked its jumps. */
static int nft_check_maps(struct nft_table *table)
{
    const struct nft_set *set;
    struct nft_jump_check check;

    check.table = table;
    check.left = NFT_JUMP_MAX + 1;
    check.longest = 1;
    check.nat_ops = 0;
    for (set = table->sets; set; set = set->next) {
        int rc = set->uses ? 0 : nft_set_jumps(set, nft_check_jump, &check);

        if (rc) {
            return rc;
        }
    }
    return 0;
}

/** Recheck references after all changes, before the ruleset becomes visible. */
static int nft_check(struct nft_config *config)
{
    struct nft_table *table;
    struct nft_chain *chain;

    for (table = config->tables; table; table = table->next) {
        struct nft_set *set;
        int rc;

        for (set = table->sets; set; set = set->next) {
            set->uses = 0;
        }
        for (chain = table->chains; chain; chain = chain->next) {
            chain->depth = 0;
        }
        for (chain = table->chains; chain; chain = chain->next) {
            int depth = nft_chain_depth(table, chain, NFT_JUMP_MAX + 1);

            if (depth < 0) {
                return depth;
            }
            if (chain->point >= 0 && (chain->nat_ops & ~chain->nat)) {
                return -EOPNOTSUPP;
            }
        }
        nft_sets_commit(&table->sets, &config->set_count);
        rc = nft_check_maps(table);
        if (rc) {
            return rc;
        }
    }
    return 0;
}

/** Evaluate a base chain, saving the next rule at each jump. A return or
 * the end of a regular chain resumes the caller, or applies the policy. */
static int nft_chain_verdict(const struct nft_chain *chain, struct net_pkt *pkt, unsigned family)
{
    const struct nft_rule *stack[NFT_JUMP_MAX], *rule = chain->rules;
    unsigned depth = 0;

    for (;;) {
        const char *jump = NULL;
        int verdict = rule ? nft_program_run(rule->program, chain->table->sets, pkt, family,
                                             chain->point, &jump)
                           : NFT_VERDICT_RETURN;

        switch (verdict) {
        case NFT_VERDICT_NEXT:
            rule = rule->next;
            break;
        case NFT_VERDICT_RETURN:
            if (!depth) {
                return chain->policy;
            }
            rule = stack[--depth];
            break;
        case NFT_VERDICT_JUMP:
            stack[depth++] = rule->next;
            rule = (*nft_chain_slot(chain->table, jump))->rules;
            break;
        default:
            return verdict;
        }
    }
}

/** Order base chains by hook priority, using creation order for ties. */
static void nft_build_hooks(struct nft_config *config)
{
    struct nft_table *table;

    for (table = config->tables; table; table = table->next) {
        struct nft_chain *chain;

        for (chain = table->chains; chain; chain = chain->next) {
            struct nft_chain **slot;

            if (chain->point < 0) {
                continue;
            }
            slot = &config->hooks[chain->point];
            while (*slot &&
                   ((*slot)->priority < chain->priority ||
                    ((*slot)->priority == chain->priority && (*slot)->handle < chain->handle))) {
                slot = &(*slot)->hook_next;
            }
            chain->hook_next = *slot;
            *slot = chain;
        }
    }
}

/** Publish the copy at once, then release the old ruleset with its counts
 * of the tracking. The caller has the lock of the requests and owns config. */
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
    if (old) {
        nft_untrack(old);
    }
    nft_free(old);
}

/** Echo one new rule of `config`, including the handle chosen by the kernel. */
static int nft_rule_echo(const struct netlink_request *r, const struct nft_config *config,
                         unsigned at, uint32_t seq)
{
    const struct nft_table *table;

    for (table = config->tables; table; table = table->next) {
        const struct nft_chain *chain;

        for (chain = table->chains; chain; chain = chain->next) {
            struct nft_rule *rule;

            for (rule = chain->rules; rule; rule = rule->next) {
                if (rule->echo_at == at) {
                    rule->echo_at = 0;
                    return nft_reply_rule(r->sock, r->portid, chain, rule, seq, 0);
                }
            }
        }
    }
    return 0;
}

/** Make the answer of the batch from `r->req` to `end`, whose changes are in
 * `config` and which only its commit is left of: the echoes and
 * acknowledgements that its messages ask for. Returns 0 or a negative errno. */
static int nft_batch_reply(const struct netlink_request *r, const uint8_t *end,
                           const struct nft_config *config)
{
    const uint8_t *begin = r->req, *req = begin;

    for (;;) {
        unsigned flags = nfnl_word(req + 6);
        int rc = 0;

        if (req != begin && req != end && req[4] == NFT_NEW_RULE && (flags & NFNL_F_ECHO)) {
            rc = nft_rule_echo(r, config, (unsigned)(req - begin), nfnl_dword(req + 8));
        }
        if (!rc && (flags & NFNL_F_ACK)) {
            rc = netlink_ack(r->sock, req, 0, NULL, 0);
        }
        if (rc || req == end) {
            return rc;
        }
        req += (nfnl_dword(req) + 3u) & ~3u;
    }
}

int nft_batch(struct netlink_request *r, const uint8_t *end)
{
    struct nft_config **slot = nft_config_slot(r->sock->ns);
    struct nft_config *config;
    const uint8_t *begin = r->req, *req;
    int rc = nft_batch_generation(begin, *slot);

    r->failed = begin;
    if (rc) {
        return rc;
    }
    if (!*slot && config_count == NFT_NS_MAX) {
        return -ENOSPC;
    }
    config = nft_copy(*slot, r->sock->ns);
    if (!config) {
        return -ENOMEM;
    }
    req = begin + ((nfnl_dword(begin) + 3u) & ~3u);
    for (; req < end; req += (nfnl_dword(req) + 3u) & ~3u) {
        r->failed = req;
        rc = nft_apply(config, req, nfnl_dword(req), (unsigned)(req - begin));
        if (rc) {
            break;
        }
    }
    if (!rc) {
        r->failed = begin;
        rc = nft_check(config);
    }
    if (!rc) {
        rc = nft_track(config);
    }
    if (!rc) {
        rc = nft_batch_reply(r, end, config);
    }
    if (rc) {
        nft_untrack(config);
        nft_free(config);
        return rc;
    }
    nft_build_hooks(config);
    nft_publish(slot, config);
    return 0;
}

/** Apply base chains in order and replay confirmed NAT at the first NAT
 * chain, or at the usual translation priority if that comes first. */
static int nft_packet(void *priv, struct net_pkt *pkt, int point)
{
    const struct nft_config *config = *nft_config_slot(pkt->ns);
    const struct nft_chain *chain;
    unsigned family = *(const unsigned *)priv, nat = nft_nat_point((unsigned)point);
    int source = nat == CT_NAT_SRC, priority = source ? 100 : -100;
    int known = 0, checked = 0, active = nat && ct_nat_active();

    for (chain = config ? config->hooks[point] : NULL; chain; chain = chain->hook_next) {
        if (chain->table->family != NFT_INET && chain->table->family != family) {
            continue;
        }
        if (!checked && (chain->nat || (active && chain->priority >= priority))) {
            known = ct_nat_replay(pkt, source);
            checked = 1;
            if (known < 0) {
                return NET_DROP;
            }
        }
        if (chain->nat && (known || (pkt->ct && (pkt->ct->nat & nat)))) {
            continue;
        }
        if (nft_chain_verdict(chain, pkt, family) == NET_DROP) {
            return NET_DROP;
        }
    }
    return active && !checked && ct_nat_replay(pkt, source) < 0 ? NET_DROP : NET_ACCEPT;
}

void nft_start(void)
{
    static unsigned ipv4 = NFT_IPV4, ipv6 = NFT_IPV6;
    static struct net_hook_ops ops[] = {
        {nft_packet, &ipv4, NET_HOOK_IPV4, NET_HOOK_PRE_ROUTING, 0, NULL},
        {nft_packet, &ipv4, NET_HOOK_IPV4, NET_HOOK_LOCAL_IN, 0, NULL},
        {nft_packet, &ipv4, NET_HOOK_IPV4, NET_HOOK_FORWARD, 0, NULL},
        {nft_packet, &ipv4, NET_HOOK_IPV4, NET_HOOK_LOCAL_OUT, 0, NULL},
        {nft_packet, &ipv4, NET_HOOK_IPV4, NET_HOOK_POST_ROUTING, 0, NULL},
        {nft_packet, &ipv6, NET_HOOK_IPV6, NET_HOOK_PRE_ROUTING, 0, NULL},
        {nft_packet, &ipv6, NET_HOOK_IPV6, NET_HOOK_LOCAL_IN, 0, NULL},
        {nft_packet, &ipv6, NET_HOOK_IPV6, NET_HOOK_FORWARD, 0, NULL},
        {nft_packet, &ipv6, NET_HOOK_IPV6, NET_HOOK_LOCAL_OUT, 0, NULL},
        {nft_packet, &ipv6, NET_HOOK_IPV6, NET_HOOK_POST_ROUTING, 0, NULL}};
    unsigned i;

    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        (void)net_hook_register(&ops[i]);
    }
}
