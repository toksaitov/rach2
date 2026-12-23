/* The maps of BPF programs: an array of values, a hash of keys and values,
 * and a trie of address prefixes. */
#ifndef RACH2_DEVBPF_MAP_H
#define RACH2_DEVBPF_MAP_H

#include "../../io/anon.h"
#include "../../lib/kint.h"

/* Linux's BPF_MAP_TYPE_HASH, BPF_MAP_TYPE_ARRAY and BPF_MAP_TYPE_LPM_TRIE. */
#define DEVBPF_MAP_HASH  1u
#define DEVBPF_MAP_ARRAY 2u
#define DEVBPF_MAP_LPM   11u

/* The flag an LPM trie is made with, and a hash may be, as on Linux, and
 * those of an update. */
#define BPF_F_NO_PREALLOC 1u
#define BPF_ANY           0u
#define BPF_NOEXIST       1u
#define BPF_EXIST         2u

/* The most bytes of a value, and of all an array's values or a hash's keys
 * and values. */
#define DEVBPF_VALUE_MAX 65536u
#define DEVBPF_ARRAY_MAX 4194304u

/* The most bytes of a key, a hash's or an LPM trie's: for a trie the
 * prefix's length in bits and 256 bytes of data. */
#define DEVBPF_KEY_MAX 260u

struct devbpf_prefix;

/** Take the lock of what the programs run on, with interrupts off, and return
 * the flags for `devbpf_unlock`: the maps' contents, the groups' links, the
 * shares of the sockets' filters and the references dropped late. A program
 * runs under it, a packet's perhaps without the big lock. */
uint32_t devbpf_lock(void);
void devbpf_unlock(uint32_t flags);

/* A map, the object of each of its descriptors and of each program that
 * loads it. The big lock covers the references and the changes to the keys;
 * the contents, which a packet's program reaches without that lock, change
 * under `devbpf_lock`. */
struct devbpf_map {
    struct anon_obj anon; /* "bpf-map"; first, as fd.h's objects have it */
    uint32_t refs;        /* open descriptions plus programs */
    uint32_t type;        /* DEVBPF_MAP_HASH, _ARRAY or _LPM */
    uint32_t key_size;
    uint32_t value_size;
    uint32_t max_entries;
    uint32_t count;             /* prefixes in the trie or entries in the hash */
    uint32_t stride;            /* bytes from one of `values` to the next */
    uint8_t *values;            /* an array's values; a hash's entries, the
                                   first `count` in use, each a key and then
                                   its value at `key_room` */
    uint32_t key_room;          /* a hash key's bytes, a multiple of 8 */
    struct devbpf_prefix *root; /* a trie's first node */
};

/**
 * Make a map with one reference, into `*out`. An array has a key of 4 bytes
 * and no flags, and its values start as 0; a hash has a key of 1 to
 * DEVBPF_KEY_MAX bytes, room for all its entries from the start and the
 * flag BPF_F_NO_PREALLOC or none, and starts empty; an LPM trie has a key
 * of 5 to DEVBPF_KEY_MAX bytes and the flag BPF_F_NO_PREALLOC. Returns 0,
 * -EINVAL for a type or size that is not supported, -E2BIG past the limits
 * above, or -ENOMEM.
 */
int devbpf_map_make(uint32_t type, uint32_t key_size, uint32_t value_size, uint32_t max_entries,
                    uint32_t flags, struct devbpf_map **out);

/** Drop a reference, freeing the map and its contents with the last. */
void devbpf_map_put(struct devbpf_map *map);

/** The value of `key`, an array's index, a hash's key or the longest
 * prefix in a trie that the key's first bits match, or NULL. Called under
 * `devbpf_lock`, which keeps the value until it is given back. */
void *devbpf_map_find(const struct devbpf_map *map, const void *key);

/**
 * Give `key` the value at `value`, under an update's `flags`. Returns 0,
 * -EINVAL for other flags or a prefix longer than the key, -EEXIST for a key
 * present under BPF_NOEXIST, -ENOENT for one absent under BPF_EXIST, -E2BIG
 * for an index past an array's end or a hash that is full, -ENOSPC for a
 * trie that is full, or -ENOMEM.
 */
int devbpf_map_set(struct devbpf_map *map, const void *key, const void *value, uint32_t flags);

/**
 * Take `key` and its value out of a hash, as Linux's htab_map_delete_elem
 * does. Returns 0, -ENOENT for a key it has not, -EINVAL for an array,
 * whose entries cannot go, or -EOPNOTSUPP for a trie, whose deletion is not
 * written.
 */
int devbpf_map_delete(struct devbpf_map *map, const void *key);

#endif
