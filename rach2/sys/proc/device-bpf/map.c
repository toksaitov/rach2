/*
 * map.c: the maps of BPF programs, as map.h gives their contracts.
 */

#include "map.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"

/* `devbpf_lock`'s lock. Nothing is taken inside it. */
static struct spinlock contents = SPINLOCK_INIT_NAMED("devbpf");

uint32_t devbpf_lock(void)
{
    return spin_lock_irqsave(&contents);
}

void devbpf_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&contents, flags);
}

/*
 * A node of a trie, after Linux's lpm_trie_node: the first `bits` bits of
 * the key's data, which every node below shares, and the nodes whose next
 * bit is 0 and 1. A node that only joins two others has no value. The value
 * follows the node, aligned to 8 bytes, and the key's data follows it.
 */
struct devbpf_prefix {
    struct devbpf_prefix *child[2];
    uint32_t bits;
    uint32_t joins; /* 1 for a node with no value */
    uint64_t value[1];
};

/** The bytes a value of `map` takes in a node or an array, a multiple of 8. */
static uint32_t value_room(const struct devbpf_map *map)
{
    return (map->value_size + 7u) & ~7u;
}

/** The key's data in `node`. */
static uint8_t *prefix_data(const struct devbpf_map *map, struct devbpf_prefix *node)
{
    return (uint8_t *)node->value + value_room(map);
}

/** A new node of the first `bits` bits of `data`, with `value` or, for
 * NULL, none; or NULL with no memory. */
static struct devbpf_prefix *prefix_make(const struct devbpf_map *map, uint32_t bits,
                                         const uint8_t *data, const void *value)
{
    uint32_t len = map->key_size - 4u;
    struct devbpf_prefix *node =
        kzalloc(sizeof(*node) - sizeof(node->value) + value_room(map) + len);

    if (!node) {
        return NULL;
    }
    node->bits = bits;
    node->joins = value == NULL;
    if (value) {
        k_memcpy(node->value, value, map->value_size);
    }
    k_memcpy(prefix_data(map, node), data, len);
    return node;
}

/** Bit `n` of `data`, counted from the first byte's highest. */
static unsigned int bit_at(const uint8_t *data, uint32_t n)
{
    return (data[n / 8u] >> (7u - n % 8u)) & 1u;
}

/** How many of the first `limit` bits of `a` and `b` agree before one
 * differs. */
static uint32_t bits_shared(const uint8_t *a, const uint8_t *b, uint32_t limit)
{
    uint32_t n = 0;

    while (n + 8u <= limit && a[n / 8u] == b[n / 8u]) {
        n += 8u;
    }
    while (n < limit && bit_at(a, n) == bit_at(b, n)) {
        n++;
    }
    return n;
}

/** The lesser of two counts. */
static uint32_t least(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

/** The value of the longest prefix of the trie that `key` matches. */
static void *prefix_find(const struct devbpf_map *map, const uint8_t *key)
{
    uint32_t max = (map->key_size - 4u) * 8u, want;
    struct devbpf_prefix *node, *found = NULL;

    k_memcpy(&want, key, sizeof(want));
    want = least(want, max);
    for (node = map->root; node; node = node->child[bit_at(key + 4, node->bits)]) {
        if (node->bits > want ||
            bits_shared(prefix_data(map, node), key + 4, node->bits) < node->bits) {
            break;
        }
        if (!node->joins) {
            found = node;
        }
        if (node->bits >= want) {
            break;
        }
    }
    return found ? found->value : NULL;
}

/** The entry of a hash whose key is `key`, or NULL. The entries are
 * searched in order, which is quick for the few a socket's filter keeps. */
static uint8_t *hash_entry(const struct devbpf_map *map, const uint8_t *key)
{
    uint32_t i, k;

    for (i = 0; i < map->count; i++) {
        uint8_t *at = map->values + i * map->stride;

        k = 0;
        while (k < map->key_size && at[k] == key[k]) {
            k++;
        }
        if (k == map->key_size) {
            return at;
        }
    }
    return NULL;
}

void *devbpf_map_find(const struct devbpf_map *map, const void *key)
{
    uint32_t index;

    if (map->type == DEVBPF_MAP_LPM) {
        return prefix_find(map, key);
    }
    if (map->type == DEVBPF_MAP_HASH) {
        uint8_t *at = hash_entry(map, key);

        return at ? at + map->key_room : NULL;
    }
    k_memcpy(&index, key, sizeof(index));
    return index < map->max_entries ? map->values + index * map->stride : NULL;
}

/** The link of the trie where the prefix of `bits` bits of `data` belongs:
 * the first that is empty or whose node is not a shorter prefix of it, with
 * the bits that node shares with it in `*shared`. */
static struct devbpf_prefix **prefix_place(struct devbpf_map *map, uint32_t bits,
                                           const uint8_t *data, uint32_t *shared)
{
    struct devbpf_prefix **at = &map->root;

    *shared = 0;
    while (*at) {
        struct devbpf_prefix *node = *at;

        *shared = bits_shared(prefix_data(map, node), data, least(node->bits, bits));
        if (*shared != node->bits || node->bits == bits) {
            break;
        }
        at = &node->child[bit_at(data, node->bits)];
    }
    return at;
}

/**
 * Put `node`, a new one, in the trie, with `join`, a spare one, above it and
 * the node it meets when neither is a prefix of the other. Returns the node
 * left over for the caller to free: `node` itself when its prefix was
 * there, whose value is then replaced, else `join` when it was not needed,
 * else NULL. Under `devbpf_lock`.
 */
static struct devbpf_prefix *prefix_put(struct devbpf_map *map, struct devbpf_prefix *node,
                                        struct devbpf_prefix *join)
{
    const uint8_t *data = prefix_data(map, node);
    struct devbpf_prefix **at, *met;
    uint32_t shared;

    at = prefix_place(map, node->bits, data, &shared);
    met = *at;
    if (met && met->bits == node->bits && shared == node->bits) {
        map->count += met->joins;
        met->joins = 0;
        k_memcpy(met->value, node->value, map->value_size);
        return node;
    }
    map->count++;
    if (met && shared < node->bits) {
        join->bits = shared;
        join->child[bit_at(data, shared)] = node;
        join->child[bit_at(prefix_data(map, met), shared)] = met;
        *at = join;
        return NULL;
    }
    if (met) {
        node->child[bit_at(prefix_data(map, met), node->bits)] = met;
    }
    *at = node;
    return join;
}

/** Whether an update under `flags` may go on for a key that is `present`:
 * 0, -EEXIST or -ENOENT. */
static int update_allowed(uint32_t flags, int present)
{
    if (present && flags == BPF_NOEXIST) {
        return -EEXIST;
    }
    return !present && flags == BPF_EXIST ? -ENOENT : 0;
}

/** `devbpf_map_set` of a trie. The two nodes it may need are made first, so
 * that the look at the prefix and the change are one hold of the lock, as
 * Linux's trie_update_elem has them. */
static int prefix_set(struct devbpf_map *map, const uint8_t *key, const void *value, uint32_t flags)
{
    struct devbpf_prefix **at, *node, *join, *left;
    uint32_t bits, shared, irq;
    int present, rc;

    k_memcpy(&bits, key, sizeof(bits));
    if (bits > (map->key_size - 4u) * 8u) {
        return -EINVAL;
    }
    node = prefix_make(map, bits, key + 4, value);
    join = prefix_make(map, 0, key + 4, NULL);
    if (!node || !join) {
        kfree(node);
        kfree(join);
        return -ENOMEM;
    }
    irq = devbpf_lock();
    at = prefix_place(map, bits, key + 4, &shared);
    present = *at && (*at)->bits == bits && shared == bits && !(*at)->joins;
    rc = update_allowed(flags, present);
    if (rc == 0 && !present && map->count >= map->max_entries) {
        rc = -ENOSPC;
    }
    left = rc ? node : prefix_put(map, node, join);
    devbpf_unlock(irq);
    if (left == node) {
        kfree(join);
    }
    kfree(left);
    return rc;
}

/** `devbpf_map_set` of a hash: a key it has takes the new value, and a new
 * key the entry after the last. The search and the change are one hold of the
 * lock, as Linux's htab_map_update_elem has them under its bucket's. */
static int hash_set(struct devbpf_map *map, const uint8_t *key, const void *value, uint32_t flags)
{
    uint32_t irq = devbpf_lock();
    uint8_t *at = hash_entry(map, key);
    int rc = update_allowed(flags, at != NULL);

    if (rc == 0 && !at && map->count >= map->max_entries) {
        rc = -E2BIG;
    }
    if (rc == 0 && !at) {
        at = map->values + map->count++ * map->stride;
        k_memcpy(at, key, map->key_size);
    }
    if (rc == 0) {
        k_memcpy(at + map->key_room, value, map->value_size);
    }
    devbpf_unlock(irq);
    return rc;
}

int devbpf_map_set(struct devbpf_map *map, const void *key, const void *value, uint32_t flags)
{
    uint32_t index, irq;

    if (flags > BPF_EXIST) {
        return -EINVAL;
    }
    if (map->type == DEVBPF_MAP_LPM) {
        return prefix_set(map, key, value, flags);
    }
    if (map->type == DEVBPF_MAP_HASH) {
        return hash_set(map, key, value, flags);
    }
    k_memcpy(&index, key, sizeof(index));
    if (index >= map->max_entries) {
        return -E2BIG;
    }
    if (flags == BPF_NOEXIST) {
        return -EEXIST;
    }
    irq = devbpf_lock();
    k_memcpy(map->values + index * map->stride, value, map->value_size);
    devbpf_unlock(irq);
    return 0;
}

int devbpf_map_delete(struct devbpf_map *map, const void *key)
{
    uint8_t *at;
    uint32_t irq;

    if (map->type != DEVBPF_MAP_HASH) {
        return map->type == DEVBPF_MAP_ARRAY ? -EINVAL : -EOPNOTSUPP;
    }
    irq = devbpf_lock();
    at = hash_entry(map, key);
    if (at) {
        map->count--;
        k_memmove(at, map->values + map->count * map->stride, map->stride);
    }
    devbpf_unlock(irq);
    return at ? 0 : -ENOENT;
}

/** Whether a map of `type` may have a key of `key_size` bytes and be made
 * with `flags`, as map.h's `devbpf_map_make` says. */
static int shape_ok(uint32_t type, uint32_t key_size, uint32_t flags)
{
    if (type == DEVBPF_MAP_ARRAY) {
        return key_size == 4u && flags == 0;
    }
    if (type == DEVBPF_MAP_HASH) {
        return key_size != 0 && (flags & ~BPF_F_NO_PREALLOC) == 0;
    }
    return type == DEVBPF_MAP_LPM && key_size > 4u && key_size <= DEVBPF_KEY_MAX &&
           flags == BPF_F_NO_PREALLOC;
}

int devbpf_map_make(uint32_t type, uint32_t key_size, uint32_t value_size, uint32_t max_entries,
                    uint32_t flags, struct devbpf_map **out)
{
    struct devbpf_map *map;

    if (value_size == 0 || max_entries == 0 || !shape_ok(type, key_size, flags)) {
        return -EINVAL;
    }
    if (value_size > DEVBPF_VALUE_MAX || key_size > DEVBPF_KEY_MAX) {
        return -E2BIG;
    }
    map = kzalloc(sizeof(*map));
    if (!map) {
        return -ENOMEM;
    }
    map->anon.name = "bpf-map";
    map->refs = 1;
    map->type = type;
    map->key_size = key_size;
    map->value_size = value_size;
    map->max_entries = max_entries;
    map->stride = value_room(map);
    if (type == DEVBPF_MAP_HASH) {
        map->key_room = (key_size + 7u) & ~7u;
        map->stride += map->key_room;
    }
    if (type != DEVBPF_MAP_LPM) {
        if (max_entries > DEVBPF_ARRAY_MAX / map->stride) {
            kfree(map);
            return -E2BIG;
        }
        map->values = kzalloc(max_entries * map->stride);
        if (!map->values) {
            kfree(map);
            return -ENOMEM;
        }
    }
    *out = map;
    return 0;
}

/** Free every node of a trie no one else reaches, a leaf at a time from the
 * root down, with no recursion: a key may be 2048 bits long. */
static void prefix_free_all(struct devbpf_map *map)
{
    while (map->root) {
        struct devbpf_prefix **at = &map->root;

        while ((*at)->child[0] || (*at)->child[1]) {
            at = (*at)->child[0] ? &(*at)->child[0] : &(*at)->child[1];
        }
        kfree(*at);
        *at = NULL;
    }
}

void devbpf_map_put(struct devbpf_map *map)
{
    if (!ref_put(&map->refs)) {
        return;
    }
    prefix_free_all(map);
    kfree(map->values);
    kfree(map);
}
