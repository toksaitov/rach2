/**
 * overlay_nodes_hosttest.c: the table of the overlay's nodes,
 * rach2/sys/fs/overlay/nodes.c, while a rename moves a directory.
 *
 * host-deps: rach2/sys/fs/overlay/nodes.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/rcu_none.c tests/host/compat/kirq_none.c
 *
 * A walk that must stay below a directory climbs a `..` by the node's parent,
 * and learns from the walk sequence whether that parent is a new one. So the
 * table tells the walks of a directory with another parent under the lock by
 * which a `..` is read, once its old name is gone, and tells of no other
 * rename. The nodes have no backing inode, and a node is freed the moment its
 * last hold goes, where the address sanitizer sees any later use of it.
 */
#include "fs/overlay/overlay.h"
#include "fs/ext2.h"
#include "fs/walkseq.h"
#include "lib/kstring.h"
#include "mm/kheap.h"

extern int dprintf(int fd, const char *format, ...);
extern int host_spin_held;     /* the spinlocks held now */
extern long kheap_host_blocks; /* the blocks of the heap in use */

#define CHECK(c, detail)                                              \
    do {                                                              \
        if (!(c)) {                                                   \
            dprintf(2, "overlay-nodes-hosttest: fail: %s\n", detail); \
            failures++;                                               \
        }                                                             \
    } while (0)

static int failures;
static struct ovl_fs fs;
static struct ovl_node *root, *from, *to, *sub;

/* What the walks were told: how often, and whether each time the table's lock
 * was held and `sub` had its new parent and was out of the chain of its old
 * name. */
static unsigned int dir_moves;
static int told_right = 1;

/** Take the word of a directory that has another parent now. */
void vfs_seq_dir_moved(void)
{
    const struct ovl_node *n;
    unsigned int i;

    dir_moves++;
    told_right = told_right && host_spin_held == 1 && sub->parent == to;
    for (i = 0; i < OVL_CHAINS; i++) {
        for (n = fs.names[i]; n; n = n->next) {
            told_right = told_right && (n != sub || n->parent == to);
        }
    }
}

/* ---- What nodes.c reaches of the layers, of which there is none ---- */

/* The type of ext2, which no layer has. */
const struct vfs_type vfs_ext2_type;

/** Not reached. */
void ext2_kept(void *node, int change)
{
    (void)node;
    (void)change;
}

/** Not reached. */
int ext2_put_writes_nothing(const struct vfs_mount *mnt, const void *node)
{
    (void)mnt;
    (void)node;
    return 1;
}

/** Nothing to give back. */
void ovl_put_real(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    CHECK(!node, "a backing node");
}

/** Not reached. */
void vfs_ref_hold(const struct vfs_ref *ref)
{
    (void)ref;
}

/** Every mount is a base. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *mnt)
{
    return mnt;
}

/** Nobody copies a file up. */
void mutex_init_key(struct mutex *m, const char *name, const struct lockdep_key *key)
{
    (void)m;
    (void)name;
    (void)key;
}

/* ---- The rows ---- */

/** The directory `name` in `parent`, in the table and held. */
static struct ovl_node *directory(struct ovl_node *parent, const char *name)
{
    struct ovl_node *n = ovl_node_new(&fs, parent, name);

    CHECK(n && ovl_node_add(n) == n, "a directory in the table");
    return n;
}

/** `text` in a block of the heap, for a node's new name. */
static char *heap_name(const char *text)
{
    uint32_t len = (uint32_t)k_strlen(text) + 1u;
    char *name = kmalloc(len);

    k_memcpy(name, text, len);
    return name;
}

/** Whether the `..` of `n` is `parent`, and its name `name` finds it there. */
static int is_at(struct ovl_node *n, struct ovl_node *parent, const char *name)
{
    struct ovl_node *up = ovl_node_up(n), *found = ovl_node_find(parent, name);
    int right = up == parent && found == n;

    ovl_put(NULL, up);
    if (found) {
        ovl_put(NULL, found);
    }
    return right;
}

/** Rename a directory within its parent and then to another, and check that
 * nothing is left. */
int main(void)
{
    long blocks = kheap_host_blocks;

    fs.layers = 1;
    root = ovl_node_new(&fs, NULL, "");
    from = directory(root, "from");
    to = directory(root, "to");
    sub = directory(from, "sub");

    ovl_node_move(sub, from, heap_name("new"));
    CHECK(dir_moves == 0 && is_at(sub, from, "new"), "a directory renamed where it is");
    ovl_node_move(sub, to, heap_name("sub"));
    CHECK(dir_moves == 1, "the walks are told of a directory with another parent, once");
    CHECK(told_right, "under the table's lock, with the old name gone");
    CHECK(is_at(sub, to, "sub") && !ovl_node_find(from, "new"), "the directory where it went");

    ovl_put(NULL, sub);
    ovl_put(NULL, to);
    ovl_put(NULL, from);
    ovl_put(NULL, root);
    CHECK(kheap_host_blocks == blocks, "every block given back");
    if (!failures) {
        dprintf(1, "overlay-nodes-hosttest: ok\n");
    }
    return failures != 0;
}
