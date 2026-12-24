/* The checked layouts of an inode's extended attributes: in a block of their
 * own and behind the fields of the inode, as Linux's fs/ext4/xattr.c has
 * them. */
#include "ext2xattr.h"
#include "fatcommon.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"

/** The little-endian 16-bit field at `p`. */
static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** The little-endian 32-bit field at `p`. */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#define LE16_PUT(p, v)                           \
    do {                                         \
        uint32_t put_ = (v);                     \
        (p)[0] = (uint8_t)(put_ & 0xFFu);        \
        (p)[1] = (uint8_t)((put_ >> 8) & 0xFFu); \
    } while (0)
#define LE32_PUT(p, v)                            \
    do {                                          \
        uint32_t put_ = (v);                      \
        (p)[0] = (uint8_t)(put_ & 0xFFu);         \
        (p)[1] = (uint8_t)((put_ >> 8) & 0xFFu);  \
        (p)[2] = (uint8_t)((put_ >> 16) & 0xFFu); \
        (p)[3] = (uint8_t)((put_ >> 24) & 0xFFu); \
    } while (0)

#define XA_MAGIC 0xEA020000u
#define XA_HEAD  32u
#define XA_ENTRY 16u

/* The entries of one place. An entry is named by its byte from `b`, from which
 * its value's place counts too: the start of a block, whose entries follow a
 * header, or inside an inode the first entry, behind the magic number. */
struct xa_view {
    const uint8_t *b;
    uint32_t first; /* the byte of the first entry */
    uint32_t bytes; /* the end of the place */
};

/* A place without attributes reads as one whose first entry is the end. */
static const uint8_t xa_empty[4];

/** Round a checked byte count up to the format's four-byte alignment. */
static uint32_t xa_pad(uint32_t n)
{
    return (n + 3u) & ~3u;
}

/** The entries of `x`. */
static struct xa_view xa_view_of(const struct ext2_xattrs *x)
{
    struct xa_view v;

    v.first = x->b && !x->inside ? XA_HEAD : 0;
    v.bytes = !x->b ? sizeof(xa_empty) : x->inside ? x->bytes - 4 : x->bytes;
    v.b = !x->b ? xa_empty : x->inside ? x->b + 4 : x->b;
    return v;
}

/** The bytes of the entry at `p`, whose name follows it. */
static uint32_t xa_len(const uint8_t *p)
{
    return xa_pad(XA_ENTRY + p[0]);
}

/** Compare unsigned bytes without relying on a hosted library. */
static int xa_bytes(const void *a, const void *b, uint32_t n)
{
    const uint8_t *x = a, *y = b;
    uint32_t i;
    for (i = 0; i < n; i++)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}

/** Compare entry keys in Linux's index, name-length, name order. */
static int xa_cmp(const uint8_t *a, const uint8_t *b)
{
    int d = (int)a[1] - (int)b[1];
    if (!d)
        d = (int)a[0] - (int)b[0];
    return d ? d : xa_bytes(a + XA_ENTRY, b + XA_ENTRY, a[0]);
}

/** Check the values after the complete entry table has been checked.
 * `end` is the first byte after its terminator. Values may not overlap. */
static int xa_values(const struct xa_view *v, uint32_t end)
{
    const uint8_t *b = v->b;
    uint32_t p, q, off, size;

    for (p = v->first; le32(b + p); p += xa_len(b + p)) {
        off = le16(b + p + 2);
        size = le32(b + p + 8);
        if (le32(b + p + 4) || size > v->bytes || off > v->bytes - size ||
            (size && ((off & 3u) || off < end || xa_pad(size) > v->bytes - off)))
            return -EIO;
        for (q = v->first; q < p; q += xa_len(b + q)) {
            uint32_t other = le16(b + q + 2), len = le32(b + q + 8);
            if (size && len && off < other + xa_pad(len) && other < off + xa_pad(size))
                return -EIO;
        }
    }
    return 0;
}

int ext2_xattr_inside(const uint8_t *b, uint32_t bytes)
{
    return bytes >= EXT2_XATTR_INSIDE_MIN && le32(b) == XA_MAGIC;
}

/** Whether the header of a block is sound. */
static int xa_head_ok(const uint8_t *b, uint32_t bytes)
{
    return bytes >= 1024 && bytes <= 4096 && le32(b) == XA_MAGIC && le32(b + 4) != 0 &&
           le32(b + 4) <= 1024 && le32(b + 8) == 1;
}

/** Validate a complete place before entry or value access. Only a block's
 * entries are in order. */
int ext2_xattr_check(const struct ext2_xattrs *x)
{
    struct xa_view v;
    const uint8_t *b;
    uint32_t p, q, prev;

    if (!x->b)
        return 0;
    if (x->inside ? !ext2_xattr_inside(x->b, x->bytes) : !xa_head_ok(x->b, x->bytes))
        return -EIO;
    v = xa_view_of(x);
    b = v.b;
    prev = v.bytes;
    for (p = v.first; p <= v.bytes - 4 && le32(b + p); p += xa_len(b + p)) {
        if (b[p + 1] == 0 || xa_len(b + p) > v.bytes - p - 4)
            return -EIO;
        for (q = 0; q < b[p]; q++)
            if (!b[p + XA_ENTRY + q])
                return -EIO;
        if (!x->inside && prev != v.bytes && xa_cmp(b + prev, b + p) >= 0)
            return -EIO;
        prev = p;
    }
    if (p > v.bytes - 4)
        return -EIO;
    return xa_values(&v, p + 4);
}

/** The entry `name` of index `index` in the checked place `v`, or NULL. */
static const uint8_t *xa_find(const struct xa_view *v, int index, const char *name)
{
    uint32_t p, len = (uint32_t)k_strlen(name);

    for (p = v->first; le32(v->b + p); p += xa_len(v->b + p)) {
        const uint8_t *e = v->b + p;

        if (e[1] == (uint32_t)index && len == e[0] && !xa_bytes(name, e + XA_ENTRY, len))
            return e;
    }
    return NULL;
}

/** Read one value from a checked place. */
int ext2_xattr_read(const struct ext2_xattrs *x, int index, const char *name, void *value,
                    uint32_t size)
{
    struct xa_view v = xa_view_of(x);
    const uint8_t *e;
    uint32_t n;
    int rc = ext2_xattr_check(x);

    if (rc)
        return rc;
    e = xa_find(&v, index, name);
    if (!e)
        return -ENODATA;
    n = le32(e + 8);
    if (size && size < n)
        return -ERANGE;
    if (size && n)
        k_memcpy(value, v.b + le16(e + 2), n);
    return (int)n;
}

int ext2_xattr_same(const struct ext2_xattrs *x, int index, const char *name, const void *value,
                    uint32_t size)
{
    struct xa_view v = xa_view_of(x);
    const uint8_t *e = ext2_xattr_check(x) ? NULL : xa_find(&v, index, name);

    return e && le32(e + 8) == size && (size == 0 || !xa_bytes(v.b + le16(e + 2), value, size));
}

/** The full name's prefix of the entries of index `index`, or NULL for an
 * index that is not listed. An ACL's name is its prefix alone. */
static const char *xa_prefix(uint32_t index, int flags)
{
    if (index == EXT2_XATTR_USER)
        return "user.";
    if (index == EXT2_XATTR_SECURITY)
        return "security.";
    if ((flags & EXT2_XATTR_LIST_TRUSTED) && index == EXT2_XATTR_TRUSTED)
        return "trusted.";
    if ((flags & EXT2_XATTR_LIST_ACL) && index == EXT2_XATTR_ACL_ACCESS)
        return "system.posix_acl_access";
    if ((flags & EXT2_XATTR_LIST_ACL) && index == EXT2_XATTR_ACL_DEFAULT)
        return "system.posix_acl_default";
    return NULL;
}

/** List the names of a checked place. */
int ext2_xattr_list(const struct ext2_xattrs *x, int flags, void *value, uint32_t size)
{
    struct xa_view v = xa_view_of(x);
    const uint8_t *b = v.b;
    uint8_t *out = value;
    uint32_t p, used = 0;
    int rc = ext2_xattr_check(x);

    if (rc)
        return rc;
    for (p = v.first; le32(b + p); p += xa_len(b + p)) {
        const char *prefix = xa_prefix(b[p + 1], flags);
        uint32_t pre, n = b[p];

        if (!prefix)
            continue;
        pre = (uint32_t)k_strlen(prefix);
        if (size && used + pre + n + 1 > size)
            return -ERANGE;
        if (size) {
            k_memcpy(out + used, prefix, pre);
            k_memcpy(out + used + pre, b + p + XA_ENTRY, n);
            out[used + pre + n] = 0;
        }
        used += pre + n + 1;
    }
    return (int)used;
}

/* A place being packed: entries grow up from its start and values down from its
 * end. `head` is a block's header, whose hash each entry's goes into, and NULL
 * inside an inode, where Linux gives an entry no hash. */
struct xa_out {
    uint8_t *b, *head;
    uint32_t pos, tail;
};

/** The hash of the entry `e` with its name and its value's padded bytes, as
 * Linux's `ext4_xattr_hash_entry` makes it. */
static uint32_t xa_hash(const uint8_t *e, const uint8_t *value, uint32_t bytes)
{
    uint32_t hash = 0, i;

    for (i = 0; i < e[0]; i++)
        hash = (hash << 5) ^ (hash >> 27) ^ e[XA_ENTRY + i];
    for (i = 0; i < bytes; i += 4)
        hash = (hash << 16) ^ (hash >> 16) ^ le32(value + i);
    return hash;
}

/** Append one entry and value, leaving space for the zero terminator.
 * Updates the entry cursor and descending value cursor, or returns -ENOSPC. */
static int xa_add(struct xa_out *o, const uint8_t *key, const void *value, uint32_t size)
{
    uint32_t len = xa_len(key), hash, vh;
    uint8_t *e = o->b + o->pos;

    if (size > o->tail || xa_pad(size) > o->tail || len + 4 > o->tail - xa_pad(size) ||
        o->pos > o->tail - xa_pad(size) - len - 4)
        return -ENOSPC;
    o->tail -= xa_pad(size);
    k_memcpy(e, key, XA_ENTRY + key[0]);
    LE16_PUT(e + 2, size ? o->tail : 0);
    LE32_PUT(e + 4, 0);
    LE32_PUT(e + 8, size);
    LE32_PUT(e + 12, 0);
    if (size)
        k_memcpy(o->b + o->tail, value, size);
    if (o->head) {
        hash = xa_hash(e, o->b + o->tail, xa_pad(size));
        LE32_PUT(e + 12, hash);
        vh = le32(o->head + 12);
        LE32_PUT(o->head + 12, (vh << 16) ^ (vh >> 16) ^ hash);
    }
    o->pos += len;
    return 0;
}

/** Begin to pack the place of `x` into `out`, zeroed. */
static struct xa_out xa_begin(const struct ext2_xattrs *x, uint8_t *out)
{
    struct xa_out o;

    k_memset(out, 0, x->bytes);
    o.head = x->inside ? NULL : out;
    o.b = x->inside ? out + 4 : out;
    o.pos = x->inside ? 0 : XA_HEAD;
    o.tail = x->inside ? x->bytes - 4 : x->bytes;
    if (o.head) {
        LE32_PUT(out, XA_MAGIC);
        LE32_PUT(out + 4, 1);
        LE32_PUT(out + 8, 1);
    }
    return o;
}

/** Pack checked entries around a changed key, in a block in their order and
 * with Linux's hashes. `key` is the new entry header and name. */
static int xa_pack(const struct ext2_xattrs *x, uint8_t *out, const uint8_t *key,
                   const struct vfs_xattr *arg)
{
    const void *value = arg->op == VFS_XATTR_REMOVE ? NULL : arg->value;
    struct xa_view v = xa_view_of(x);
    struct xa_out o = xa_begin(x, out);
    uint32_t p, first = o.pos;
    int inserted = 0, rc = 0;

    for (p = v.first; le32(v.b + p) && rc == 0; p += xa_len(v.b + p)) {
        const uint8_t *e = v.b + p;
        int cmp = xa_cmp(key, e);

        if (!inserted && (o.head ? cmp <= 0 : cmp == 0)) {
            rc = value ? xa_add(&o, key, value, arg->size) : 0;
            inserted = 1;
        }
        if (cmp && rc == 0)
            rc = xa_add(&o, e, v.b + (le32(e + 8) ? le16(e + 2) : 0), le32(e + 8));
    }
    if (rc == 0 && !inserted && value)
        rc = xa_add(&o, key, value, arg->size);
    if (rc)
        return rc;
    if (!o.head) {
        LE32_PUT(out, o.pos != first ? XA_MAGIC : 0);
        return o.pos != first;
    }
    /* Linux leaves a block unshareable if any entry's hash is zero. */
    for (p = first; p < o.pos; p += xa_len(out + p))
        if (!le32(out + p + 12)) {
            LE32_PUT(out + 12, 0);
            break;
        }
    return o.pos != first;
}

/** Build a private replacement, preserving the other entries. */
int ext2_xattr_edit(const struct ext2_xattrs *x, uint8_t *out, int index,
                    const struct vfs_xattr *arg)
{
    struct xa_view v = xa_view_of(x);
    const char *name = arg->name;
    int flags = arg->flags;
    uint8_t key[XA_ENTRY + 255];
    uint32_t len = (uint32_t)k_strlen(name);
    int rc, found;

    if ((!len && (index == EXT2_XATTR_USER || index == EXT2_XATTR_SECURITY ||
                  index == EXT2_XATTR_TRUSTED)) ||
        len > 255 || index < 1 || index > 255 || flags < 0 || (flags & ~3))
        return -EINVAL;
    if (x->inside ? x->bytes < EXT2_XATTR_INSIDE_MIN : x->bytes < 1024 || x->bytes > 4096)
        return x->inside ? -ENOSPC : -EIO;
    rc = ext2_xattr_check(x);
    if (rc)
        return rc;
    k_memset(key, 0, sizeof(key));
    key[0] = (uint8_t)len;
    key[1] = (uint8_t)index;
    k_memcpy(key + XA_ENTRY, name, len);
    found = xa_find(&v, index, name) != NULL;
    if (found && (flags & 1))
        return -EEXIST;
    if (!found && (arg->op == VFS_XATTR_REMOVE || !arg->value || (flags & 2)))
        return -ENODATA;
    return xa_pack(x, out, key, arg);
}
