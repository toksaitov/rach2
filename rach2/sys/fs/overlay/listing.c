/* The listing of a merged directory: each name once, from the first layer that
 * has it. */

#include "overlay.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"

/* The chains of `struct ovl_met`, a prime, and the bytes of a block of names.
 * Neither record then takes more than 2048 bytes, the heap's largest block
 * within a page. */
#define MET_CHAINS 251u
#define MET_BLOCK  2048u

/* A name in a block, followed by its other bytes. */
struct met_name {
    struct met_name *next; /* of its chain */
    uint32_t hash;
    char name[1];
};

/* A block of names, which follow it. */
struct met_block {
    struct met_block *next; /* the one filled before it */
    size_t used;            /* bytes, these among them */
};

/*
 * The names a listing has come through in the layers above the last, those it
 * gave and those a whiteout hides there. Each hides its namesakes in the layers
 * below, whatever a copy-up or a removal has made of it since, so that no name
 * is given twice or left out. Linux finds namesakes in a tree of the names
 * (`ovl_cache_entry_find`, fs/overlayfs/readdir.c).
 */
struct ovl_met {
    struct met_block *block; /* the one that has room */
    struct met_name *chain[MET_CHAINS];
};

/* Why a listing stops before the end of a layer's directory, where it does so
 * for no error. */
#define STOP_REFUSED 1 /* the caller's function refused an entry */
#define STOP_LOOK    2 /* an entry may be a whiteout, which its inode tells */

/* A call for the entries of a listing (`ovl_iterate`). */
struct listing {
    struct ovl_file *f;
    vfs_dirent_put put; /* the caller's function and its argument */
    void *arg;
    int stop; /* a reason to stop, a negative errno among them, or 0 */
};

/** The bytes that a name of `len` takes in a block. */
static size_t met_size(size_t len)
{
    size_t bytes = offsetof(struct met_name, name) + len + 1;

    return (bytes + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
}

/** Whether the listing has met `name`, whose hash is `hash`, in a layer above
 * the one it stands in. */
static int met(const struct ovl_file *f, const char *name, uint32_t hash)
{
    const struct met_name *m = f->met ? f->met->chain[hash % MET_CHAINS] : NULL;

    while (m && (m->hash != hash || !ovl_equal(m->name, name))) {
        m = m->next;
    }
    return m != NULL;
}

/** Make room for a name of `len`, which `met_add` then takes: 0 or -ENOMEM. */
static int met_room(struct ovl_file *f, size_t len)
{
    struct met_block *b;

    if (!f->met) {
        f->met = kzalloc(sizeof(*f->met));
        if (!f->met) {
            return -ENOMEM;
        }
    }
    b = f->met->block;
    if (!b || b->used + met_size(len) > MET_BLOCK) {
        b = kmalloc(MET_BLOCK);
        if (!b) {
            return -ENOMEM;
        }
        b->next = f->met->block;
        b->used = sizeof(*b);
        f->met->block = b;
    }
    return 0;
}

/** Add `name`, of `len` bytes and with the hash `hash`, to the names met. */
static void met_add(struct ovl_file *f, const char *name, size_t len, uint32_t hash)
{
    struct met_block *b = f->met->block;
    struct met_name *m = (void *)((char *)b + b->used);
    struct met_name **chain = &f->met->chain[hash % MET_CHAINS];

    b->used += met_size(len);
    k_memcpy(m->name, name, len + 1);
    m->hash = hash;
    m->next = *chain;
    *chain = m;
}

/** Forget the names met. */
static void met_free(struct ovl_file *f)
{
    struct met_block *b = f->met ? f->met->block : NULL, *next;

    for (; b; b = next) {
        next = b->next;
        kfree(b);
    }
    kfree(f->met);
    f->met = NULL;
}

/** Close the handle on the layer the listing stands in. */
static void layer_close(const struct ovl_fs *fs, struct ovl_file *f)
{
    if (f->dir_handle) {
        vfs_release(fs->layer[f->dir_level].mnt, f->dir_handle);
        f->dir_handle = NULL;
    }
}

void ovl_dir_reset(const struct ovl_fs *fs, struct ovl_file *f)
{
    layer_close(fs, f);
    met_free(f);
    f->dir_level = f->node->first;
    f->dir_cursor = 0;
    f->dir_pos = 0;
}

/** Give the caller's function the entry `ent` of the layer the listing stands
 * in, or none for a name that a layer above has or that is `hidden` here, and
 * note the name for the layers below. 0 to go on, or a reason to stop. */
static int put_entry(struct listing *l, const struct vfs_dirent *ent, int hidden)
{
    struct ovl_file *f = l->f;
    struct vfs_dirent out;
    size_t len = 0;
    uint32_t hash = 0;

    if (f->met || f->dir_merges) {
        len = k_strlen(ent->name);
        hash = k_bytes_hash(0, ent->name, len);
        if (met(f, ent->name, hash)) {
            return 0;
        }
    }
    if (f->dir_merges && met_room(f, len)) {
        return -ENOMEM;
    }
    if (!hidden) {
        out = *ent;
        out.ino |= (uint64_t)f->dir_level << 56;
        if (l->put(l->arg, &out, f->dir_pos + 1)) {
            return STOP_REFUSED;
        }
        f->dir_pos++;
    }
    if (f->dir_merges) {
        met_add(f, ent->name, len, hash);
    }
    return 0;
}

/** The `vfs_dirent_put` of a layer's listing. It may run under the lock of the
 * layer's directory, so it leaves an entry that may be a whiteout to
 * `look_entry`. */
static int pass_entry(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct listing *l = arg;

    (void)next;
    if (ovl_dots(ent->name)) {
        return 0;
    }
    l->stop = STOP_LOOK;
    if (ent->type != VFS_DT_OF(OVL_CHR) && ent->type != VFS_DT_UNKNOWN) {
        l->stop = put_entry(l, ent, 0);
    }
    return l->stop;
}

/** Give the entry at the listing's place in its layer, of which only the inode
 * tells whether it is a whiteout. 0 to go on, or a reason to stop. */
static int look_entry(const struct ovl_fs *fs, struct listing *l)
{
    struct ovl_file *f = l->f;
    struct vfs_mount *real = fs->layer[f->dir_level].mnt;
    uint32_t next = f->dir_cursor;
    struct vfs_dirent ent;
    struct vfs_stat st;
    void *node;
    int rc, entered = ovl_layer_enter(real);

    rc = vfs_readdir(real, f->dir_handle, &next, &ent);
    ovl_layer_leave(real, entered);
    if (rc > 0) {
        rc = ovl_child(real, f->node->real[f->dir_level], ent.name, &node, &st);
        if (rc == 0) {
            ovl_put_real(real, node);
            rc = put_entry(l, &ent, ovl_whiteout(&st));
        } else if (rc == -ENOENT) {
            rc = 0;
        }
    }
    if (rc == 0) {
        f->dir_cursor = next;
    }
    return rc;
}

/** Open the directory of the layer the listing has come to. When a layer below
 * has the directory too, note the name that a pending whiteout hides there,
 * which has no entry here. 0 or a negative errno. */
static int layer_open(const struct ovl_fs *fs, struct ovl_file *f)
{
    struct vfs_mount *real = fs->layer[f->dir_level].mnt;
    void *node = f->node->real[f->dir_level];
    char hidden[VFS_NAME_MAX + 1];
    size_t len;
    unsigned i;
    int rc, entered;

    f->dir_merges = 0;
    for (i = f->dir_level + 1; i < f->node->end; i++) {
        f->dir_merges |= f->node->real[i] != NULL;
    }
    if (f->dir_merges) {
        rc = ovl_pending_name(fs, f->dir_level, node, hidden);
        len = rc ? 0 : k_strlen(hidden);
        if (len > 0) {
            rc = met_room(f, len);
        }
        if (rc) {
            return rc;
        }
        if (len > 0) {
            met_add(f, hidden, len, k_bytes_hash(0, hidden, len));
        }
    }
    entered = ovl_layer_enter(real);
    rc = vfs_open_node(real, node, 0, &f->dir_handle);
    ovl_layer_leave(real, entered);
    return rc;
}

/** Give the entries of the layer the listing stands in, from its place on, in
 * one call of the layer, and go on to the next layer at their end. 0 to go on,
 * or a reason to stop. */
static int give_layer(const struct ovl_fs *fs, struct listing *l)
{
    struct ovl_file *f = l->f;
    struct vfs_mount *real = fs->layer[f->dir_level].mnt;
    int rc = 0, entered;

    l->stop = 0;
    if (f->node->real[f->dir_level] && !f->dir_handle) {
        rc = layer_open(fs, f);
    }
    if (rc == 0 && f->dir_handle) {
        entered = ovl_layer_enter(real);
        rc = vfs_iterate(real, f->dir_handle, &f->dir_cursor, pass_entry, l);
        ovl_layer_leave(real, entered);
    }
    if (rc) {
        return rc;
    }
    if (l->stop) {
        return l->stop == STOP_LOOK ? look_entry(fs, l) : l->stop;
    }
    layer_close(fs, f);
    f->dir_level++;
    f->dir_cursor = 0;
    return 0;
}

/** Give "." or "..", the entries of the places 0 and 1. 0 to go on, or a reason
 * to stop. */
static int give_dots(const struct ovl_fs *fs, struct listing *l)
{
    struct ovl_file *f = l->f;
    const struct ovl_node *n = f->dir_pos && f->node->parent ? f->node->parent : f->node;
    unsigned first = n->first;
    struct vfs_dirent ent;
    struct vfs_stat st;
    int rc = vfs_getattr(fs->layer[first].mnt, n->real[first], &st);

    if (rc) {
        return rc;
    }
    k_memset(&ent, 0, sizeof(ent));
    k_memcpy(ent.name, f->dir_pos ? ".." : ".", f->dir_pos ? 3 : 2);
    ent.ino = st.ino | (uint64_t)first << 56;
    ent.type = VFS_DT_DIR;
    ent.is_dir = 1;
    if (l->put(l->arg, &ent, f->dir_pos + 1)) {
        return STOP_REFUSED;
    }
    f->dir_pos++;
    return 0;
}

/** Give `put` the entries from the listing's place on until it refuses one: 0
 * then and at the end, or a negative errno. The caller holds `fs->tree`. */
static int give(const struct ovl_fs *fs, struct ovl_file *f, vfs_dirent_put put, void *arg)
{
    struct listing l;
    int rc = 0;

    l.f = f;
    l.put = put;
    l.arg = arg;
    l.stop = 0;
    while (rc == 0 && (f->dir_pos < 2 || f->dir_level < f->node->end)) {
        rc = f->dir_pos < 2 ? give_dots(fs, &l) : give_layer(fs, &l);
    }
    return rc < 0 ? rc : 0;
}

/** The `vfs_dirent_put` that passes over the entries before place `*arg`. */
static int pass_over(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    const uint32_t *place = arg;

    (void)ent;
    return next > *place;
}

/** The `iterate` of `vfs_ops`. The cursor counts the names given, after "." and
 * "..". The listing goes on from its last place, or for one before that from
 * the start. The description's lock keeps it to one reader, and `fs->tree`
 * keeps what the layers show still for the length of a call. */
static int ovl_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                       void *arg)
{
    struct ovl_fs *fs = mnt->priv;
    struct ovl_file *f = handle;
    int rc = 0;

    down_read(&fs->tree);
    if (*cursor < f->dir_pos || *cursor == 0) {
        ovl_dir_reset(fs, f);
    }
    if (*cursor != f->dir_pos) {
        rc = give(fs, f, pass_over, cursor);
    }
    if (rc == 0) {
        rc = give(fs, f, put, arg);
    }
    if (*cursor < f->dir_pos) {
        *cursor = f->dir_pos;
    }
    up_read(&fs->tree);
    return rc;
}

/* The one entry of a `readdir`. */
struct one_entry {
    struct vfs_dirent *ent;
    int got;
};

/** The `vfs_dirent_put` that takes one entry. */
static int take_one(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct one_entry *one = arg;

    (void)next;
    if (one->got) {
        return 1;
    }
    *one->ent = *ent;
    one->got = 1;
    return 0;
}

/** The `readdir` of `vfs_ops`. */
static int ovl_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    struct one_entry one;
    int rc;

    one.ent = ent;
    one.got = 0;
    rc = ovl_iterate(mnt, handle, cursor, take_one, &one);
    return one.got ? 1 : rc;
}

/** The `vfs_dirent_put` that ends a listing at its first name but the dots,
 * noted in `*arg`. */
static int find_name(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    int *found = arg;

    (void)next;
    *found = !ovl_dots(ent->name);
    return *found;
}

int ovl_dir_empty(const struct ovl_fs *fs, struct ovl_node *dir)
{
    struct ovl_file f;
    int rc, found = 0;

    k_memset(&f, 0, sizeof(f));
    f.node = dir;
    f.dir_level = dir->first;
    rc = give(fs, &f, find_name, &found);
    ovl_dir_reset(fs, &f);
    return found ? -ENOTEMPTY : rc;
}

void ovl_listing_ops(struct vfs_ops *ops)
{
    ops->readdir = ovl_readdir;
    ops->iterate = ovl_iterate;
}
