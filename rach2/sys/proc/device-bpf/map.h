/* The maps of a cgroup's BPF programs: an array of values, and a trie of
 * address prefixes. */
#ifndef RACH2_DEVBPF_MAP_H
#define RACH2_DEVBPF_MAP_H

#include "../../io/anon.h"
#include "../../lib/kint.h"

/* Linux's BPF_MAP_TYPE_ARRAY and BPF_MAP_TYPE_LPM_TRIE. */
#define DEVBPF_MAP_ARRAY 2u
#define DEVBPF_MAP_LPM   11u

/* The flag an LPM trie is made with, as on Linux, and those of an update. */
#define BPF_F_NO_PREALLOC 1u
#define BPF_ANY           0u
#define BPF_NOEXIST       1u
#define BPF_EXIST         2u

/* The most bytes of a value and of all an array's values. */
#define DEVBPF_VALUE_MAX 65536u
#define DEVBPF_ARRAY_MAX 4194304u

/* The most bytes of a key, an LPM trie's: the prefix's length in bits and
 * 256 bytes of data. */
#define DEVBPF_KEY_MAX 260u

struct devbpf_prefix;

/* A map, the object of each of its descriptors and of each program that
 * loads it. The big lock covers the references; the contents, which a
 * packet's program may reach in an interrupt, change with interrupts off. */
struct devbpf_map {
    struct anon_obj anon; /* "bpf-map"; first, as fd.h's objects have it */
    uint32_t refs;        /* open descriptions plus programs */
    uint32_t type;        /* DEVBPF_MAP_ARRAY or DEVBPF_MAP_LPM */
    uint32_t key_size;
    uint32_t value_size;
    uint32_t max_entries;
    uint32_t count;             /* prefixes in the trie */
    uint32_t stride;            /* bytes from one of `values` to the next */
    uint8_t *values;            /* an array's values */
    struct devbpf_prefix *root; /* a trie's first node */
};

/**
 * Make a map with one reference, into `*out`. An array has a key of 4 bytes
 * and no flags, and its values start as 0; an LPM trie has a key of 5 to
 * DEVBPF_KEY_MAX bytes and the flag BPF_F_NO_PREALLOC. Returns 0, -EINVAL
 * for a type or size that is not supported, -E2BIG past the limits above,
 * or -ENOMEM.
 */
int devbpf_map_make(uint32_t type, uint32_t key_size, uint32_t value_size, uint32_t max_entries,
                    uint32_t flags, struct devbpf_map **out);

/** Drop a reference, freeing the map and its contents with the last. */
void devbpf_map_put(struct devbpf_map *map);

/** The value of `key`, an array's index or the longest prefix in a trie
 * that the key's first bits match, or NULL. Called with interrupts off,
 * which keep the value until they are on again. */
void *devbpf_map_find(const struct devbpf_map *map, const void *key);

/**
 * Give `key` the value at `value`, under an update's `flags`. Returns 0,
 * -EINVAL for other flags or a prefix longer than the key, -EEXIST for a key
 * present under BPF_NOEXIST, -ENOENT for one absent under BPF_EXIST, -E2BIG
 * for an index past an array's end, -ENOSPC for a trie that is full, or
 * -ENOMEM.
 */
int devbpf_map_set(struct devbpf_map *map, const void *key, const void *value, uint32_t flags);

#endif
