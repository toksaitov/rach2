/* Bounded nftables key sets and verdict maps, with netlink dumps. */

#include "nfset.h"
#include "nfnetlink.h"
#include "nftables.h"
#include "../core/byteorder.h"
#include "../socket/genetlink.h"
#include "../socket/netlink.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

#define SET_ANONYMOUS 1u
#define SET_CONSTANT  2u
#define SET_INTERVAL  4u
#define SET_MAP       8u
#define SET_CONCAT    128u
#define SET_END       1u
#define SET_MAX       256u
#define ELEMENT_MAX   4096u
#define SET_WIRE_MAX  1408u
/* A definition's reply: its attributes, the header, default flags and key
 * type, the handle, and an anonymous name longer than its template. */
#define SET_REPLY_MAX (SET_WIRE_MAX + NFNL_HEADER_SIZE + 8u + 8u + 12u + 8u)
#define ELEM_WIRE_MAX 768u

struct nft_elem {
    struct nft_elem *next;
    struct nft_verdict verdict;
    uint8_t first[NFT_NREG], last[NFT_NREG];
    unsigned end_marker;
    unsigned ranged;
    unsigned wire_len;
    uint8_t wire[1]; /* attributes from the creation request */
};

/** Read an optional big-endian word, leaving zero for an absent attribute. */
static int set_word(const struct nlattr *attr, uint32_t *out)
{
    *out = 0;
    if (attr && nla_len(attr) != 4) {
        return -EINVAL;
    }
    if (attr) {
        *out = read32be(nla_data(attr));
    }
    return 0;
}

/** Return the first set with this name, or the end of the list. */
static struct nft_set **set_slot(struct nft_set **link, const char *name)
{
    while (*link && !nft_equal((*link)->name, name)) {
        link = &(*link)->next;
    }
    return link;
}

/** Return the set this batch created with a nonzero ID, or NULL. */
static struct nft_set *set_by_id(struct nft_set *set, uint32_t id)
{
    while (set && set->id != id) {
        set = set->next;
    }
    return set;
}

struct nft_set *nft_set_find(struct nft_set *sets, const char *name, uint32_t id)
{
    const struct nlattr *attr[3];
    struct nft_set *set = name ? *set_slot(&sets, name) : NULL;

    if (set || !id) {
        return set;
    }
    set = set_by_id(sets, id);
    if (!set || !name) {
        return set;
    }
    /* A request repeats the template that named an anonymous set. */
    if (nla_parse(set->wire, set->wire_len, NULL, 2, attr, NULL) || !attr[2] ||
        !nft_equal((const char *)nla_data(attr[2]), name)) {
        return NULL;
    }
    return set;
}

int nft_set_map(const struct nft_set *set)
{
    return (set->flags & SET_MAP) != 0;
}

int nft_set_jumps(const struct nft_set *set, int (*visit)(void *, const char *), void *arg)
{
    const struct nft_elem *elem;

    for (elem = set->elements; elem; elem = elem->next) {
        if (elem->verdict.code == NFT_VERDICT_JUMP) {
            int rc = visit(arg, elem->verdict.chain);

            if (rc) {
                return rc;
            }
        }
    }
    return 0;
}

/** Compare a fixed number of unsigned bytes in wire order. */
static int set_compare(const uint8_t *a, const uint8_t *b, unsigned len)
{
    unsigned i;

    for (i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            return (int)a[i] - (int)b[i];
        }
    }
    return 0;
}

/** Test each field against an inclusive concatenated range. */
static int set_in_range(const struct nft_set *set, const struct nft_elem *elem, const uint8_t *key)
{
    unsigned i, at = 0;

    for (i = 0; i < set->nfields; i++) {
        unsigned len = set->fields[i];

        if (set_compare(key + at, elem->first + at, len) < 0 ||
            set_compare(key + at, elem->last + at, len) > 0) {
            return 0;
        }
        at += (len + 3u) & ~3u;
    }
    return 1;
}

/** Find the member that holds a key, or NULL. */
static const struct nft_elem *set_holder(const struct nft_set *set, const uint8_t *key)
{
    const struct nft_elem *elem, *floor = NULL;

    for (elem = set->elements; elem; elem = elem->next) {
        int order = set_compare(elem->first, key, set->key_len);

        if (order > 0) {
            break;
        }
        if (elem->ranged ? set_in_range(set, elem, key) : !order && !elem->end_marker) {
            return elem;
        }
        floor = elem;
    }
    /* Single-field intervals use a lower endpoint and an exclusive end
     * marker. A marker and start at the same key are sorted in that order. */
    if ((set->flags & SET_INTERVAL) && !(set->flags & SET_CONCAT) && floor && !floor->end_marker) {
        return floor;
    }
    return NULL;
}

const struct nft_verdict *nft_set_lookup(const struct nft_set *set, const uint8_t *key, int *hit)
{
    const struct nft_elem *elem = set_holder(set, key);

    *hit = elem != NULL;
    return elem && nft_set_map(set) ? &elem->verdict : NULL;
}

/** Release a list of set members and adjust the namespace's count. */
static void set_free_elements(struct nft_elem *elem, struct nft_set_count *count)
{
    while (elem) {
        struct nft_elem *next = elem->next;

        kfree(elem);
        elem = next;
        if (count) {
            count->elements--;
        }
    }
}

void nft_sets_free(struct nft_set *sets, struct nft_set_count *count)
{
    while (sets) {
        struct nft_set *next = sets->next;

        set_free_elements(sets->elements, count);
        kfree(sets);
        sets = next;
        if (count) {
            count->sets--;
        }
    }
}

int nft_sets_copy(struct nft_set **out, const struct nft_set *sets)
{
    for (; sets; sets = sets->next) {
        unsigned size = sizeof(*sets) + sets->wire_len;
        struct nft_set *set = kmalloc(size);
        struct nft_elem **link;
        const struct nft_elem *elem;

        if (!set) {
            return -ENOMEM;
        }
        k_memcpy(set, sets, size);
        set->next = NULL;
        set->elements = NULL;
        *out = set;
        out = &set->next;
        link = &set->elements;
        for (elem = sets->elements; elem; elem = elem->next) {
            size = sizeof(*elem) + elem->wire_len;
            *link = kmalloc(size);
            if (!*link) {
                return -ENOMEM;
            }
            k_memcpy(*link, elem, size);
            (*link)->next = NULL;
            link = &(*link)->next;
        }
    }
    return 0;
}

void nft_sets_commit(struct nft_set **list, struct nft_set_count *count)
{
    while (*list) {
        struct nft_set *set = *list;

        set->id = 0;
        if ((set->flags & SET_ANONYMOUS) && !set->uses) {
            *list = set->next;
            set->next = NULL;
            nft_sets_free(set, count);
        } else {
            list = &set->next;
        }
    }
}

/** Walk a nested list of attributes without discarding repeated members. */
static int set_entry(const uint8_t **data, unsigned *left, const struct nlattr **entry)
{
    const uint8_t *at = *data;
    unsigned size, step;

    if (*left < 4) {
        return -EINVAL;
    }
    size = nfnl_word(at);
    step = (size + 3u) & ~3u;
    if (size < 4 || step > *left || (nfnl_word(at + 2) & 0x3fffu) == 0) {
        return -EINVAL;
    }
    *entry = (const struct nlattr *)(const void *)at;
    *data += step;
    *left -= step;
    return 0;
}

/** Parse the concatenation's component sizes and verify register padding. */
static int set_description(struct nft_set *set, const struct nlattr *desc)
{
    const struct nlattr *attr[3], *field[2], *entry;
    const uint8_t *data;
    unsigned left, total = 0;
    uint32_t len;

    if (!desc || nla_parse_nested(desc, NULL, 2, attr, NULL) || !attr[2]) {
        return -EINVAL;
    }
    data = nla_data(attr[2]);
    left = nla_len(attr[2]);
    while (left) {
        if (set->nfields == sizeof(set->fields) || set_entry(&data, &left, &entry) ||
            nla_type(entry) != 1 || nla_parse_nested(entry, NULL, 1, field, NULL) ||
            set_word(field[1], &len) || !len || len > NFT_NREG - total) {
            return -EINVAL;
        }
        set->fields[set->nfields++] = (uint8_t)len;
        total += (len + 3u) & ~3u;
    }
    return total == set->key_len ? 0 : -EINVAL;
}

/** Allocate a concrete anonymous name from the frontend's suffix template. */
static int set_name(char *out, const char *name, unsigned flags, uint64_t handle)
{
    static const char hex[] = "0123456789abcdef";
    unsigned len = (unsigned)k_strlen(name), i;

    if (!(flags & SET_ANONYMOUS) || len < 2 || name[len - 2] != '%' || name[len - 1] != 'd') {
        k_memcpy(out, name, len + 1);
        return 0;
    }
    len -= 2;
    if (len + 8 >= NFT_NAME_MAX) {
        return -EINVAL;
    }
    k_memcpy(out, name, len);
    for (i = 0; i < 8; i++) {
        out[len + i] = hex[((uint32_t)handle >> (28 - i * 4)) & 15u];
    }
    out[len + 8] = 0;
    return 0;
}

/** Validate the kind of values and reject stateful set options. */
static int set_check_flags(uint32_t flags, uint32_t value_type, const struct nlattr **attr)
{
    unsigned i;

    if (flags & ~(SET_ANONYMOUS | SET_CONSTANT | SET_INTERVAL | SET_MAP | SET_CONCAT)) {
        return -EOPNOTSUPP;
    }
    if (flags & SET_MAP) {
        uint32_t bytes;

        if (value_type != 0xffffff00u || (flags & SET_INTERVAL) || set_word(attr[7], &bytes) ||
            bytes > 4) {
            return -EOPNOTSUPP;
        }
    } else if (attr[6] || attr[7]) {
        return -EOPNOTSUPP;
    }
    for (i = 11; i <= 20; i++) {
        if (i != 13 && attr[i]) {
            return -EOPNOTSUPP;
        }
    }
    return 0;
}

/** Create a set with a fixed key width and optional verdict values. */
static int set_new(struct nft_set **list, struct nft_set_count *count, uint64_t handle,
                   const uint8_t *req, const struct nlattr **attr)
{
    struct nft_set **slot, *set;
    uint32_t flags, key_len, value_type, id;
    unsigned len = nfnl_dword(req) - NFNL_HEADER_SIZE;
    const char *name = nft_name(attr[2]);
    int rc;

    if (set_word(attr[3], &flags) || set_word(attr[5], &key_len) ||
        set_word(attr[6], &value_type) || set_word(attr[10], &id) || !key_len ||
        key_len > NFT_NREG || len > SET_WIRE_MAX) {
        return -EINVAL;
    }
    rc = set_check_flags(flags, value_type, attr);
    if (rc) {
        return rc;
    }
    if (!(flags & SET_ANONYMOUS) && *set_slot(list, name)) {
        return (nfnl_word(req + 6) & NFNL_F_EXCL) ? -EEXIST : 0;
    }
    if (id && set_by_id(*list, id)) {
        return -EEXIST;
    }
    if (count->sets >= SET_MAX) {
        return -ENOSPC;
    }
    set = kzalloc(sizeof(*set) + len);
    if (!set) {
        return -ENOMEM;
    }
    set->handle = handle;
    set->flags = flags;
    set->key_len = key_len;
    set->id = id;
    rc = set_name(set->name, name, flags, handle);
    if (!rc && (flags & SET_CONCAT)) {
        rc = set_description(set, attr[9]);
    }
    slot = set_slot(list, set->name);
    if (rc || *slot) {
        kfree(set);
        return rc ? rc : -EEXIST;
    }
    set->wire_len = len;
    k_memcpy(set->wire, req + NFNL_HEADER_SIZE, len);
    *slot = set;
    count->sets++;
    return 0;
}

/** Decode an element with an exact key, an end marker or a field range. */
static int set_element_read(const struct nft_set *set, const struct nlattr *entry,
                            struct nft_elem *elem, int add)
{
    const struct nlattr *attr[12];
    uint32_t flags;
    unsigned i, at = 0;
    int rc;

    if (nla_parse_nested(entry, NULL, 11, attr, NULL) || set_word(attr[3], &flags) ||
        nft_value_read(attr[1], elem->first) != (int)set->key_len) {
        return -EINVAL;
    }
    if ((flags & ~SET_END) || (flags && !(set->flags & SET_INTERVAL)) || attr[4] || attr[5] ||
        attr[7] || attr[9] || attr[11]) {
        return -EOPNOTSUPP;
    }
    elem->end_marker = flags;
    elem->ranged = attr[10] != NULL;
    if (elem->ranged) {
        if (!(set->flags & SET_CONCAT) || !(set->flags & SET_INTERVAL) || flags ||
            nft_value_read(attr[10], elem->last) != (int)set->key_len) {
            return -EINVAL;
        }
        for (i = 0; i < set->nfields; i++) {
            unsigned field = set->fields[i];

            if (set_compare(elem->first + at, elem->last + at, field) > 0) {
                return -EINVAL;
            }
            at += (field + 3u) & ~3u;
        }
    }
    if (!add) {
        return 0;
    }
    if (nft_set_map(set)) {
        rc = nft_verdict_read(attr[2], &elem->verdict);
        if (rc) {
            return rc;
        }
    } else if (attr[2]) {
        return -EOPNOTSUPP;
    }
    return 0;
}

/** Insert or remove one element, keeping the keys ordered. */
static int set_element_change(struct nft_set *set, struct nft_set_count *count,
                              const struct nlattr *entry, int add, unsigned flags)
{
    struct nft_elem item, **slot = &set->elements, *elem;
    unsigned len = nla_len(entry);
    int order = 1, rc;

    k_memset(&item, 0, sizeof(item));
    rc = set_element_read(set, entry, &item, add);
    if (rc) {
        return rc;
    }
    while (*slot) {
        order = set_compare((*slot)->first, item.first, set->key_len);
        if (!order) {
            order = (int)item.end_marker - (int)(*slot)->end_marker;
        }
        if (!order && (*slot)->ranged && item.ranged) {
            order = set_compare((*slot)->last, item.last, set->key_len);
        }
        if (order >= 0) {
            break;
        }
        slot = &(*slot)->next;
    }
    if (!add) {
        if (!*slot || order) {
            return -ENOENT;
        }
        elem = *slot;
        *slot = elem->next;
        kfree(elem);
        count->elements--;
        return 0;
    }
    if (*slot && !order) {
        if ((flags & NFNL_F_EXCL) ||
            (nft_set_map(set) && ((*slot)->verdict.code != item.verdict.code ||
                                  !nft_equal((*slot)->verdict.chain, item.verdict.chain)))) {
            return -EEXIST;
        }
        return 0;
    }
    if (len > ELEM_WIRE_MAX || count->elements >= ELEMENT_MAX) {
        return -ENOSPC;
    }
    elem = kmalloc(sizeof(*elem) + len);
    if (!elem) {
        return -ENOMEM;
    }
    *elem = item;
    elem->wire_len = len;
    k_memcpy(elem->wire, nla_data(entry), len);
    elem->next = *slot;
    *slot = elem;
    count->elements++;
    return 0;
}

/** Apply a whole list of element changes to the batch copy. */
static int set_change_elements(struct nft_set *list, struct nft_set_count *count,
                               const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[5], *entry;
    const char *name;
    struct nft_set *set;
    const uint8_t *data;
    unsigned left;
    uint32_t id;
    int add = req[4] == NFT_NEW_SET_ELEM;

    if (nla_parse(req + NFNL_HEADER_SIZE, len, NULL, 4, attr, NULL) || set_word(attr[4], &id)) {
        return -EINVAL;
    }
    name = nft_name(attr[2]);
    if (attr[2] && !name) {
        return -EINVAL;
    }
    set = nft_set_find(list, name, id);
    if (!set) {
        return -ENOENT;
    }
    if ((set->flags & SET_CONSTANT) && !set->id && set->uses) {
        return -EBUSY;
    }
    if (!attr[3]) {
        if (add) {
            return -EINVAL;
        }
        set_free_elements(set->elements, count);
        set->elements = NULL;
        return 0;
    }
    data = nla_data(attr[3]);
    left = nla_len(attr[3]);
    while (left) {
        int rc = set_entry(&data, &left, &entry);

        if (!rc) {
            rc = set_element_change(set, count, entry, add, nfnl_word(req + 6));
        }
        if (rc) {
            return rc;
        }
    }
    return 0;
}

/** Whether a deletion's handle, if it has one, is the named set's. */
static int set_check_handle(const struct nft_set *set, const struct nlattr *attr)
{
    const uint8_t *data;

    if (!attr) {
        return 0;
    }
    if (nla_len(attr) != 8) {
        return -EINVAL;
    }
    data = nla_data(attr);
    return set->handle == ((uint64_t)read32be(data) << 32 | read32be(data + 4)) ? 0 : -ENOENT;
}

int nft_set_change(struct nft_set **list, struct nft_set_count *count, uint64_t handle,
                   const uint8_t *req, unsigned len)
{
    const struct nlattr *attr[21];
    const char *name;
    struct nft_set **slot, *set;
    int rc;

    len -= NFNL_HEADER_SIZE;
    if (req[4] == NFT_NEW_SET_ELEM || req[4] == NFT_DEL_SET_ELEM) {
        return set_change_elements(*list, count, req, len);
    }
    if (nla_parse(req + NFNL_HEADER_SIZE, len, NULL, 20, attr, NULL)) {
        return -EINVAL;
    }
    name = nft_name(attr[2]);
    if (!name) {
        return -EINVAL;
    }
    if (req[4] == NFT_NEW_SET) {
        return set_new(list, count, handle, req, attr);
    }
    slot = set_slot(list, name);
    set = *slot;
    rc = set ? set_check_handle(set, attr[16]) : -ENOENT;
    if (rc) {
        return rc;
    }
    *slot = set->next;
    set->next = NULL;
    nft_sets_free(set, count);
    return 0;
}

struct set_reply {
    struct socket *sock;
    uint32_t port, seq;
    const char *table;
    uint8_t family;
    uint16_t flags;
};

/** Queue one set definition with its concrete name and stable handle. */
static int set_reply(const struct set_reply *reply, const struct nft_set *set)
{
    uint8_t buffer[SET_REPLY_MAX];
    const struct nlattr *attr[14];
    struct genl_msg msg;
    unsigned i;
    int rc;

    if (nla_parse(set->wire, set->wire_len, NULL, 13, attr, NULL)) {
        return -EINVAL;
    }
    genl_msg_init(&msg, buffer, sizeof(buffer));
    nft_reply_begin(&msg, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_SET, reply->family, reply->seq,
                    reply->flags);
    (void)nla_put_string(&msg, 1, reply->table);
    (void)nla_put_string(&msg, 2, set->name);
    for (i = 3; i <= 13; i++) {
        if (attr[i] && i != 10) {
            (void)nla_put(&msg, nfnl_word((const uint8_t *)(const void *)attr[i] + 2),
                          nla_data(attr[i]), nla_len(attr[i]));
        }
    }
    if (!attr[3]) {
        nft_put32(&msg, 3, set->flags);
    }
    if (!attr[4]) {
        nft_put32(&msg, 4, 0);
    }
    nft_put64(&msg, 16, set->handle);
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(reply->sock, reply->port, msg.data, msg.len);
}

/** Queue a set member using the original key and value representation. */
static int set_reply_element(const struct set_reply *reply, const struct nft_set *set,
                             const struct nft_elem *elem)
{
    uint8_t buffer[ELEM_WIRE_MAX + 560];
    struct genl_msg msg;
    unsigned nest;
    int rc;

    genl_msg_init(&msg, buffer, sizeof(buffer));
    nft_reply_begin(&msg, NFNL_SUBSYS_NFTABLES << 8 | NFT_NEW_SET_ELEM, reply->family, reply->seq,
                    reply->flags);
    (void)nla_put_string(&msg, 1, reply->table);
    (void)nla_put_string(&msg, 2, set->name);
    nest = nla_nest_start(&msg, 3);
    (void)nla_put(&msg, 1 | NLA_F_NESTED, elem->wire, elem->wire_len);
    (void)nla_nest_end(&msg, nest);
    rc = genl_msg_end(&msg);
    return rc ? rc : netlink_proto_reply(reply->sock, reply->port, msg.data, msg.len);
}

/** Queue every member of a set. */
static int set_dump_elements(const struct set_reply *reply, const struct nft_set *set)
{
    const struct nft_elem *elem;
    int rc = 0;

    for (elem = set->elements; elem && !rc; elem = elem->next) {
        rc = set_reply_element(reply, set, elem);
    }
    return rc;
}

/** Find the member that a decoded key, range or end marker selects. As on
 * Linux, a key inside an interval selects the interval's start, and the
 * same key with the end flag selects the marker that closes it. */
static const struct nft_elem *set_select(const struct nft_set *set, const struct nft_elem *want)
{
    const struct nft_elem *elem;

    if (want->end_marker) {
        for (elem = set->elements; elem; elem = elem->next) {
            int order = set_compare(elem->first, want->first, set->key_len);

            if (order > 0 || (!order && elem->end_marker)) {
                break;
            }
        }
        return elem && elem->end_marker ? elem : NULL;
    }
    elem = set_holder(set, want->first);
    if (elem && want->ranged && !(elem->ranged && set_in_range(set, elem, want->last))) {
        return NULL;
    }
    return elem;
}

/** Queue one reply for each requested key, or -ENOENT at a missing one. */
static int set_get_elements(const struct set_reply *reply, const struct nft_set *set,
                            const struct nlattr *list)
{
    const uint8_t *data = nla_data(list);
    unsigned left = nla_len(list);

    while (left) {
        const struct nlattr *entry;
        const struct nft_elem *elem;
        struct nft_elem want;
        int rc = set_entry(&data, &left, &entry);

        if (rc) {
            return rc;
        }
        k_memset(&want, 0, sizeof(want));
        rc = set_element_read(set, entry, &want, 0);
        if (rc) {
            return rc;
        }
        elem = set_select(set, &want);
        rc = elem ? set_reply_element(reply, set, elem) : -ENOENT;
        if (rc) {
            return rc;
        }
    }
    return 0;
}

int nft_set_dump(struct socket *sock, uint32_t port, struct nft_set *list,
                 const struct nft_set_query *query)
{
    const struct nlattr *attr[4];
    const char *name, *owner;
    const uint8_t *req = query->req;
    unsigned flags = nfnl_word(req + 6), count = 0;
    struct set_reply reply;

    reply.sock = sock;
    reply.port = port;
    reply.seq = nfnl_dword(req + 8);
    reply.table = query->table;
    reply.family = query->family;
    reply.flags = (flags & NFNL_F_DUMP) == NFNL_F_DUMP ? NFNL_F_MULTI : 0;
    if (nla_parse(req + NFNL_HEADER_SIZE, query->len - NFNL_HEADER_SIZE, NULL, 3, attr, NULL)) {
        return -EINVAL;
    }
    owner = nft_name(attr[1]);
    name = nft_name(attr[2]);
    if ((attr[1] && !owner) || (attr[2] && !name)) {
        return -EINVAL;
    }
    if (!reply.flags && (!owner || !name || (req[4] == NFT_GET_SET_ELEM && !attr[3]))) {
        return -EINVAL;
    }
    if (owner && !nft_equal(owner, query->table)) {
        return 0;
    }
    for (; list; list = list->next) {
        int rc;

        if (name && !nft_equal(list->name, name)) {
            continue;
        }
        if (req[4] == NFT_GET_SET) {
            rc = set_reply(&reply, list);
        } else if (reply.flags) {
            rc = set_dump_elements(&reply, list);
        } else {
            rc = set_get_elements(&reply, list, attr[3]);
        }
        if (rc) {
            return rc;
        }
        count++;
    }
    return (int)count;
}
