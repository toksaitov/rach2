/*
 * ext2_names_hosttest.c: the changes of names of rach2/sys/fs/ext2_names.c on a
 * volume with a journal, each in one handle, under the ext2 driver on volumes
 * of ext3 that the host's mke2fs makes.
 *
 * host-tools: mke2fs e2fsck
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/ext2_volume_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_seek.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/work_one.c
 * host-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext2_refused.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/jbd2_abort_host.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * The test keeps a tree of its own beside the volume: what each name names, and
 * of each inode its number, its type, its count of names, a link's target and a
 * device's number. A row makes one change through the driver's `vfs_ops` and
 * the same one in its tree, and a reader that shares no code with the driver
 * compares the two. The journal is the model of ext2_volume_host.h, which
 * refuses a handle one block too many. At the end of the change's first handle
 * the volume must have the whole of it, with an inode that lost its last name
 * noted as an orphan, and no block may have changed outside a handle. Each copy
 * made at such an end is mounted, its orphans are ended, and it is compared
 * again and given to e2fsck.
 *
 * The groups run alone with --NAME-only: small, large, acls, file, strict,
 * load, apart, apart2, full, heap, reads, reads2, table, undo, counts, pages,
 * cut and parent. The test includes no hosted header, as ext2_hosttest.c does
 * not.
 */
#include "ext2_volume_host.h"
#include "command_host.h"
#include "fixdir_host.h"

extern int link(const char *path, const char *name);

/* ---- the test's own tree ---- */

#define NAMES  6  /* the names a directory of the tree may have */
#define THINGS 80 /* the inodes it may have */

/* The inodes the volume begins with, and the first that a row makes. */
#define ROOT 0
#define BIG  1 /* a directory whose blocks are full of names */
#define NEW  2

struct thing {
    uint32_t kind;          /* S_IFREG_ or another type, or 0 for a free place */
    uint32_t ino;           /* its number on the volume */
    uint32_t links;         /* its count */
    uint32_t rdev;          /* a device's number */
    int length;             /* of a link's target */
    int linkable;           /* made by O_TMPFILE and not named yet */
    int parent;             /* a directory's, and the places of what its names */
    int names[NAMES];       /* name, -1 for a name it has not */
    struct ext2_node *held; /* the node, for an open file */
};

struct tree {
    struct thing t[THINGS];
};

/* Whether the volume has `dir_nlink`, and so a count of 1 for a directory with
 * more than LINKS_MOST links. */
static int uncounted;
#define LINKS_MOST 65000

/** Name `i` of a directory, of 1 to 255 bytes, each of them its letter. */
static const char *name_of(int i)
{
    static const int lengths[NAMES] = {1, 5, 12, 60, 140, 255};
    static char names[NAMES][256];

    memset(names[i], 'a' + i, (unsigned long)lengths[i]);
    names[i][lengths[i]] = 0;
    return names[i];
}

/** The target of a link of `length` bytes. */
static const char *target_of(int length)
{
    static char text[4096];
    int i;

    for (i = 0; i < length; i++) {
        text[i] = (char)('A' + (i + length) % 26);
    }
    text[length] = 0;
    return text;
}

/** A free place in `t` for a thing of `kind`, with no names. */
static int thing_new(struct tree *t, uint32_t kind)
{
    int x, i;

    for (x = 0; t->t[x].kind != 0; x++) {
        if (x == THINGS - 1) {
            printf("ext2_names_hosttest: the tree is full\n");
            exit(1);
        }
    }
    memset(&t->t[x], 0, sizeof(t->t[x]));
    t->t[x].kind = kind;
    t->t[x].links = kind == S_IFDIR_ ? 2 : 1;
    for (i = 0; i < NAMES; i++) {
        t->t[x].names[i] = -1;
    }
    return x;
}

/** Whether directory `x` of `t` is `above` or below it. */
static int thing_below(const struct tree *t, int x, int above)
{
    while (x != above && x != ROOT) {
        x = t->t[x].parent;
    }
    return x == above;
}

/** Whether directory `x` of `t` has no names. */
static int thing_empty(const struct tree *t, int x)
{
    int i, any = x == ROOT || x == BIG;

    for (i = 0; i < NAMES; i++) {
        any |= t->t[x].names[i] >= 0;
    }
    return !any;
}

/** Give back the places of the things that no name and no open file has. */
static void tree_settle(struct tree *t)
{
    int x;

    for (x = 0; x < THINGS; x++) {
        if (t->t[x].kind != 0 && t->t[x].links == 0 && !t->t[x].held) {
            t->t[x].kind = 0;
        }
    }
}

/** What a stop of the machine leaves of `t`: no open file. */
static struct tree tree_stopped(const struct tree *t)
{
    struct tree left = *t;
    int x;

    for (x = 0; x < THINGS; x++) {
        left.t[x].held = 0;
    }
    tree_settle(&left);
    return left;
}

/* ---- the changes ---- */

/* The kinds of a change. Those with one name have it in directory `d`, name
 * `i`; those with two have the new one in directory `e`, name `j`. O_LINK gives
 * the thing `e` the name `i` of `d`. O_OPEN holds the node of a name, and
 * O_CLOSE lets the thing `d` go. */
enum {
    O_NONE,
    O_CREATE,
    O_MKDIR,
    O_FAST, /* a link with its target in the inode */
    O_SLOW, /* and one with a block for it */
    O_FIFO,
    O_NODE,   /* a device of two small numbers */
    O_DEVICE, /* and one of two large ones */
    O_TMPFILE,
    O_LINK,
    O_UNLINK,
    O_RMDIR,
    O_RENAME,
    O_SWAP,
    O_WHITEOUT,
    O_OPEN,
    O_CLOSE,
    O_KINDS
};

struct op {
    int what, d, i, e, j;
};

/** The type of what a change of kind `what` makes, or 0 for nothing. */
static uint32_t made_kind(int what)
{
    static const uint32_t kinds[O_KINDS] = {
        [O_CREATE] = S_IFREG_, [O_MKDIR] = S_IFDIR_,   [O_FAST] = S_IFLNK_,
        [O_SLOW] = S_IFLNK_,   [O_FIFO] = S_IFIFO_,    [O_NODE] = S_IFCHR_,
        [O_DEVICE] = S_IFBLK_, [O_TMPFILE] = S_IFREG_, [O_WHITEOUT] = S_IFCHR_};

    return kinds[what];
}

/** Whether directory `d` can have no other subdirectory. */
static int dir_full(const struct thing *d)
{
    return d->links >= LINKS_MOST && !uncounted;
}

/** One subdirectory more, or with `gone` one less, in the count of `d`. */
static void dir_count(struct thing *d, int gone)
{
    if (gone) {
        d->links -= d->links > 2;
    } else {
        d->links = d->links == 1 || d->links >= LINKS_MOST ? 1 : d->links + 1;
    }
}

/** Take one name from thing `x`, which is then nameless in the tree until
 * `tree_settle`. */
static void thing_lose(struct tree *t, int x)
{
    t->t[x].links = t->t[x].kind == S_IFDIR_ ? 0 : t->t[x].links - 1;
}

/** Whether thing `x` of `t` is a directory that a move to the directory `to`
 * would put below itself. */
static int thing_loops(const struct tree *t, int x, int to)
{
    return t->t[x].kind == S_IFDIR_ && thing_below(t, to, x);
}

/** The answer an exchange should give for the things `x` and `y`, -1 for a name
 * that is free: 0, or -errno. */
static int swap_answer(const struct tree *t, const struct op *o, int x, int y)
{
    int dir;

    if (y < 0) {
        return -ENOENT;
    }
    if (thing_loops(t, x, o->e) || thing_loops(t, y, o->d)) {
        return -EINVAL;
    }
    dir = t->t[x].kind == S_IFDIR_;
    if (o->d == o->e || dir == (t->t[y].kind == S_IFDIR_)) {
        return 0;
    }
    return dir_full(&t->t[dir ? o->e : o->d]) ? -EMLINK : 0;
}

/** The answer a rename, or with `swap` an exchange, should give for the things
 * `x` and `y`, -1 for a name that is free: 0, or -errno. */
static int rename_answer(const struct tree *t, const struct op *o, int x, int y, int swap)
{
    int dir = x >= 0 && t->t[x].kind == S_IFDIR_, over = y >= 0 && t->t[y].kind == S_IFDIR_;

    if (t->t[o->e].links == 0 || x < 0) {
        return -ENOENT;
    }
    if (x == y) {
        return 0;
    }
    if (swap) {
        return swap_answer(t, o, x, y);
    }
    if (y >= 0 && dir != over) {
        return dir ? -ENOTDIR : -EISDIR;
    }
    if (thing_loops(t, x, o->e)) {
        return -EINVAL;
    }
    if (over && !thing_empty(t, y)) {
        return -ENOTEMPTY;
    }
    return dir && y < 0 && o->d != o->e && dir_full(&t->t[o->e]) ? -EMLINK : 0;
}

/** Make the rename, the exchange or the rename with a whiteout `o` of the
 * things `x` and `y` in `t`: the place of a whiteout made, or -1. */
static int tree_rename(struct tree *t, const struct op *o, int x, int y)
{
    struct thing *d = &t->t[o->d], *e = &t->t[o->e];
    int dir = t->t[x].kind == S_IFDIR_, over = y >= 0 && t->t[y].kind == S_IFDIR_;
    int made = -1;

    if (x == y) {
        return -1;
    }
    d->names[o->i] = o->what == O_SWAP ? y : -1;
    e->names[o->j] = x;
    t->t[x].parent = o->e;
    if (o->what == O_SWAP) {
        t->t[y].parent = o->d;
        if (o->d != o->e && dir != over) {
            dir_count(dir ? e : d, 0);
            dir_count(dir ? d : e, 1);
        }
        return -1;
    }
    if (dir && o->d != o->e && y < 0) {
        dir_count(e, 0);
    }
    if (dir && (o->d != o->e || y >= 0)) {
        dir_count(d, 1);
    }
    if (y >= 0) {
        thing_lose(t, y);
    }
    if (o->what == O_WHITEOUT) {
        made = thing_new(t, S_IFCHR_);
        d->names[o->i] = made;
    }
    return made;
}

/** Make the thing of the change `o` in `t`, whose name is free: its place. */
static int tree_make(struct tree *t, const struct op *o)
{
    int x = thing_new(t, made_kind(o->what));

    t->t[x].parent = o->d;
    t->t[x].length = o->what == O_FAST ? 59 : o->what == O_SLOW ? 60 + o->i * 150 : 0;
    t->t[x].rdev = o->what == O_NODE ? 0x0103 : o->what == O_DEVICE ? 0x12345678 : 0;
    if (o->what == O_TMPFILE) {
        t->t[x].links = 0;
        t->t[x].linkable = 1;
        return x;
    }
    t->t[o->d].names[o->i] = x;
    if (o->what == O_MKDIR) {
        dir_count(&t->t[o->d], 0);
    }
    return x;
}

/** Make the change `o` in `t`: the answer the driver should give, with `*made`
 * the place of a new thing, whose number is not known yet, or -1. A thing that
 * lost its last name keeps its place until `tree_settle`. */
static int tree_change(struct tree *t, const struct op *o, int *made)
{
    struct thing *d = &t->t[o->d];
    int x = o->what == O_TMPFILE ? -1 : d->names[o->i], y, rc;

    *made = -1;
    if (d->links == 0 && o->what < O_LINK) {
        return -ENOENT;
    }
    switch (o->what) {
    case O_CREATE:
    case O_MKDIR:
    case O_FAST:
    case O_SLOW:
    case O_FIFO:
    case O_NODE:
    case O_DEVICE:
    case O_TMPFILE:
        if (x >= 0) {
            return -EEXIST;
        }
        if (o->what == O_MKDIR && dir_full(d)) {
            return -EMLINK;
        }
        *made = tree_make(t, o);
        return 0;
    case O_LINK:
        y = o->e;
        if (t->t[y].kind == S_IFDIR_) {
            return -EPERM;
        }
        if (d->links == 0 || (t->t[y].links == 0 && !t->t[y].linkable)) {
            return -ENOENT;
        }
        if (t->t[y].links >= LINKS_MOST) {
            return -EMLINK;
        }
        if (x >= 0) {
            return -EEXIST;
        }
        t->t[y].links++;
        t->t[y].linkable = 0;
        d->names[o->i] = y;
        return 0;
    case O_UNLINK:
    case O_RMDIR:
        if (x < 0) {
            return -ENOENT;
        }
        if ((t->t[x].kind == S_IFDIR_) != (o->what == O_RMDIR)) {
            return o->what == O_RMDIR ? -ENOTDIR : -EISDIR;
        }
        if (o->what == O_RMDIR && !thing_empty(t, x)) {
            return -ENOTEMPTY;
        }
        if (o->what == O_RMDIR) {
            dir_count(d, 1);
        }
        thing_lose(t, x);
        d->names[o->i] = -1;
        return 0;
    default:
        y = t->t[o->e].names[o->j];
        rc = rename_answer(t, o, x, y, o->what == O_SWAP);
        *made = rc == 0 ? tree_rename(t, o, x, y) : -1;
        return rc;
    }
}

/* ---- the reader ---- */

/** Block `i` of the directory in `slot`, below up to two levels of pointer
 * blocks. */
static const uint8_t *v_dir_block(uint8_t *v, uint8_t *slot, uint32_t i)
{
    uint32_t bs = v_block(v), per = bs / 4;
    const uint8_t *at;

    if (i < 12 + per) {
        return v + (uint64_t)rd32(v_pointer(v, slot, i)) * bs;
    }
    i -= 12 + per;
    at = v + (uint64_t)rd32(slot + 40 + 52) * bs;
    at = v + (uint64_t)rd32(at + i / per * 4) * bs;
    return v + (uint64_t)rd32(at + i % per * 4) * bs;
}

/** The type byte of an entry that names a thing of `kind`. */
static int type_of(uint32_t kind)
{
    static const uint8_t types[16] = {0, 5, 3, 0, 2, 0, 4, 0, 1, 0, 7, 0, 6, 0, 0, 0};

    return types[kind >> 12];
}

/** What is wrong with the entry `e` of directory `x` of `t`, or 0; its name
 * goes into `*seen`. The names the volume was made with are passed over. */
static const char *entry_wrong(const struct tree *t, int x, const uint8_t *e, uint32_t *seen)
{
    const struct thing *d = &t->t[x], *y;
    int i = e[8] - 'a';

    if (e[8] == '.') {
        return rd32(e) != (e[6] == 1 ? d->ino : t->t[d->parent].ino) ? "a wrong . or .." : 0;
    }
    if (e[8] == 'z' || e[8] == 'l') {
        return 0;
    }
    if (i < 0 || i >= NAMES || strlen(name_of(i)) != e[6] || memcmp(e + 8, name_of(i), e[6]) ||
        (*seen >> i & 1)) {
        return "a strange name, or one twice";
    }
    *seen |= 1u << i;
    if (d->names[i] < 0) {
        return "a name too many";
    }
    y = &t->t[d->names[i]];
    return rd32(e) != y->ino || e[7] != type_of(y->kind) ? "a name of another inode" : 0;
}

/** What is wrong with the blocks of directory `x` of `t` on the volume `v`, or
 * 0. */
static const char *dir_wrong(uint8_t *v, const struct tree *t, int x)
{
    uint8_t *slot = v_inode(v, t->t[x].ino);
    uint32_t bs = v_block(v), blocks = rd32(slot + 4) / bs, i, at, len, seen = 0;
    const char *why = 0;

    for (i = 0; i < blocks && !why; i++) {
        const uint8_t *b = v_dir_block(v, slot, i);

        for (at = 0; at < bs && !why; at += len) {
            len = rd16(b + at + 4);
            if (len < 8 || len % 4 != 0 || at + len > bs || b[at + 6] + 8u > len) {
                return "a broken entry";
            }
            why = rd32(b + at) != 0 && b[at + 6] != 0 ? entry_wrong(t, x, b + at, &seen) : 0;
        }
    }
    for (i = 0; i < NAMES && !why; i++) {
        why = t->t[x].names[i] >= 0 && !(seen >> i & 1) ? "a name too few" : 0;
    }
    return why;
}

/** What is wrong with the inode of `y`, or 0. */
static const char *inode_wrong(uint8_t *v, const struct thing *y)
{
    const uint8_t *slot = v_inode(v, y->ino), *text;
    uint32_t major = y->rdev >> 8 & 0xfff, minor = (y->rdev & 0xff) | (y->rdev >> 12 & 0xfff00);
    int small = major < 256 && minor < 256;

    if (!v_taken(v, y->ino, 0)) {
        return "an inode that is free";
    }
    if ((rd16(slot) & S_IFMT_) != y->kind) {
        return "another type";
    }
    if (rd16(slot + 26) != y->links) {
        return "a wrong count";
    }
    if (y->kind == S_IFLNK_) {
        text = y->length < 60 ? slot + 40 : v + (uint64_t)rd32(slot + 40) * v_block(v);
        return rd32(slot + 4) != (uint32_t)y->length ||
                       memcmp(text, target_of(y->length), (unsigned long)y->length)
                   ? "another target"
                   : 0;
    }
    if (y->kind == S_IFCHR_ || y->kind == S_IFBLK_) {
        return rd32(slot + 40) != (small ? major << 8 | minor : 0) ||
                       rd32(slot + 44) !=
                           (small ? 0 : (minor & 0xff) | major << 8 | (minor & 0xfff00) << 12)
                   ? "another device"
                   : 0;
    }
    return 0;
}

/** What is wrong with the volume `v` beside the tree `t`, or 0. The orphans it
 * names must be the things with no name, but with `lax`, after a fault. */
static const char *tree_wrong(uint8_t *v, const struct tree *t, int lax)
{
    static char text[160];
    uint32_t out[32];
    const char *why = 0;
    int listed, n = v_orphans(v, out, 32, &listed), x, k;

    for (x = 0; x < THINGS && !why; x++) {
        const struct thing *y = &t->t[x];

        if (y->kind == 0) {
            continue;
        }
        why = inode_wrong(v, y);
        if (!why && y->kind == S_IFDIR_ && y->links != 0) {
            why = dir_wrong(v, t, x);
        }
        if (!why && y->links == 0 && !lax) {
            for (k = 0; k < n && out[k] != y->ino; k++) {
            }
            why = k == n ? "a nameless inode that is no orphan" : 0;
            n -= k < n;
            if (k <= n) {
                out[k] = out[n];
            }
        }
        if (why) {
            snprintf(text, sizeof(text), "thing %d, inode %u: %s", x, (unsigned)y->ino, why);
            why = text;
        }
    }
    return why ? why : !lax && n != 0 ? "an orphan too many" : 0;
}

/** Whether the volume `v` has the tree `t`: `tree_wrong` as a row. */
static int tree_is(uint8_t *v, const struct tree *t, int lax, const char *what, const char *when)
{
    const char *why = tree_wrong(v, t, lax);

    check(!why, "%s: %s: %s", what, when, why ? why : "");
    return !why;
}

/* ---- a change through the driver ---- */

/* What one of the next change's may be refused: an allocation, a read of the
 * disk, or a leave to change a block; how many are granted before it; and how
 * many the change asked for. With F_TABLE no read of the block where inode
 * `fault_ino` is is granted. */
enum { F_NONE, F_HEAP, F_READ, F_LEAVE, F_TABLE };
static int fault;
static long fault_at, fault_asked;
static uint32_t fault_ino;

/** Refuse what `fault` says from here on, or with 0 nothing more, and count
 * what was asked. A read is refused to an empty cache. */
static void fault_arm(int on)
{
    if (on && (fault == F_READ || fault == F_TABLE)) {
        bcache_sync(&dev);
        check(bcache_invalidate(&dev) == 0, "the cache did not empty");
    }
    if (on) {
        heap_asked = reads_made = leaves_asked = 0;
    } else {
        fault_asked = fault == F_HEAP ? heap_asked : fault == F_READ ? reads_made : leaves_asked;
    }
    heap_left = on && fault == F_HEAP ? fault_at : -1;
    reads_left = on && fault == F_READ ? fault_at : -1;
    leaves_left = on && fault == F_LEAVE ? fault_at : -1;
    bad_block = on && fault == F_TABLE
                    ? (uint64_t)(v_inode(disk, fault_ino) - disk) / BCACHE_BLOCK_BYTES
                    : 0;
}

/** The node of thing `x`, held: the open file's, or the one its number has. */
static struct ext2_node *node_of(const struct tree *t, int x)
{
    int rc = 0;
    struct ext2_node *n = ext2_node_for(em, t->t[x].ino, &rc);

    if (!n) {
        printf("ext2_names_hosttest: inode %u has no node: %d\n", (unsigned)t->t[x].ino, rc);
        exit(1);
    }
    return n;
}

/** Call the driver for the change `o`, whose directories are `d` and `e`, or
 * for a link the file `e`: its answer, and in `*node` what it gave back. */
static int driver_call(const struct op *o, struct ext2_node *d, struct ext2_node *e, void **node)
{
    const char *name = name_of(o->i);

    switch (o->what) {
    case O_CREATE:
        return OPS->create(&mnt, d, name, 0644, node);
    case O_MKDIR:
        return OPS->mkdir(&mnt, d, name, 0755);
    case O_FAST:
        return OPS->symlink(&mnt, d, name, target_of(59));
    case O_SLOW:
        return OPS->symlink(&mnt, d, name, target_of(60 + o->i * 150));
    case O_FIFO:
        return OPS->mknod(&mnt, d, name, S_IFIFO_ | 0600, 0, node);
    case O_NODE:
        return OPS->mknod(&mnt, d, name, S_IFCHR_ | 0600, 0x0103, node);
    case O_DEVICE:
        return OPS->mknod(&mnt, d, name, S_IFBLK_ | 0600, 0x12345678, node);
    case O_TMPFILE:
        return OPS->tmpfile(&mnt, d, 0600, 1, node);
    case O_LINK:
        return OPS->link(&mnt, d, name, e);
    case O_UNLINK:
        return OPS->unlink(&mnt, d, name);
    case O_RMDIR:
        return OPS->rmdir(&mnt, d, name);
    case O_RENAME:
        return OPS->rename(&mnt, d, name, e, name_of(o->j));
    default:
        return OPS->rename_flags(&mnt, d, name, e, name_of(o->j),
                                 o->what == O_SWAP ? VFS_RENAME_EXCHANGE : VFS_RENAME_WHITEOUT);
    }
}

/** Learn the number of the thing `made` that the change `o` made in `t`: from
 * its node, which an O_TMPFILE keeps open, or from its name. */
static void made_learn(struct tree *t, const struct op *o, int made, struct ext2_node *d,
                       void *node)
{
    if (!node && OPS->lookup(&mnt, d, name_of(o->i), &node) != 0) {
        check(0, "what a change made is not found");
        t->t[made].kind = 0;
        return;
    }
    t->t[made].ino = ((struct ext2_node *)node)->ino;
    if (o->what == O_TMPFILE) {
        t->t[made].held = node;
    } else {
        OPS->put(&mnt, node);
    }
}

/** Make the change `o`, which no open file is, in the volume and in `*t`, with
 * the locks the VFS would hold: the driver's answer, and in `*want` the one it
 * should have given, and in `*after` the tree before what lost its last name is
 * gone. */
static int change_make(struct tree *t, const struct op *o, int *want, struct tree *after)
{
    int two = o->what >= O_RENAME, apart = two && o->d != o->e, made, rc;
    struct ext2_node *d = node_of(t, o->d), *e = two || o->what == O_LINK ? node_of(t, o->e) : 0;
    void *node = 0;

    *after = *t;
    *want = tree_change(after, o, &made);
    if (apart) {
        sleep_lock_take(&mnt.rename);
    }
    OPS->lock_node(&mnt, d);
    if (apart) {
        OPS->lock_node(&mnt, e);
    }
    fault_arm(1);
    rc = driver_call(o, d, e, &node);
    fault_arm(0);
    if (rc == 0 && made >= 0) {
        made_learn(after, o, made, d, node);
    }
    if (rc != 0) {
        *after = *t;
    }
    if (apart) {
        OPS->unlock_node(&mnt, e);
    }
    OPS->unlock_node(&mnt, d);
    if (apart) {
        sleep_lock_give(&mnt.rename);
    }
    if (e) {
        ext2_put(&mnt, e);
    }
    ext2_put(&mnt, d);
    *t = *after;
    tree_settle(t);
    return rc;
}

/** Hold what name `o->i` of directory `o->d` names, as an open file does, or
 * for O_CLOSE let go of the thing `o->d`, which frees one with no name. */
static void change_open(struct tree *t, const struct op *o)
{
    int x = o->what == O_OPEN ? t->t[o->d].names[o->i] : o->d;

    if (o->what == O_OPEN) {
        t->t[x].held = node_of(t, x);
    } else {
        ext2_put(&mnt, t->t[x].held);
        t->t[x].held = 0;
        tree_settle(t);
    }
}

/** Let go of every open file. */
static void tree_close(struct tree *t)
{
    int x;

    for (x = 0; x < THINGS; x++) {
        if (t->t[x].kind != 0 && t->t[x].held) {
            struct op o = {O_CLOSE, x, 0, 0, 0};

            change_open(t, &o);
        }
    }
}

/** Whether the volume in the cache has the tree `t`. */
static int cache_is(const struct tree *t, int lax, const char *what, const char *when)
{
    bcache_sync(&dev);
    return tree_is(disk, t, lax, what, when);
}

/* ---- the volumes ---- */

/* The MiB of a volume with blocks of 1 KiB and of 4 KiB, whose journals are the
 * smallest that mke2fs makes. */
#define SMALL 4
#define LARGE 10

/** The number of what the root of the volume `v` names `name`. */
static uint32_t v_root_name(uint8_t *v, const char *name)
{
    const uint8_t *b = v_dir_block(v, v_inode(v, EXT2_ROOT_INO), 0);
    uint32_t at;

    for (at = 0; at < v_block(v); at += rd16(b + at + 4)) {
        if (rd32(b + at) != 0 && b[at + 6] == strlen(name) &&
            memcmp(b + at + 8, name, strlen(name)) == 0) {
            return rd32(b + at);
        }
    }
    printf("ext2_names_hosttest: the volume has no %s\n", name);
    exit(1);
}

/** Make the files the volumes begin with: for blocks of 1 KiB and of 4 KiB a
 * directory each whose blocks are full of names of 255 bytes, 268 of them and
 * 12, so that one name more takes a pointer block, or two. */
static void tree_files(void)
{
    static const int blocks[2] = {1024, 4096}, counts[2] = {(12 + 256) * 3, 12 * 15};
    char path[600], first[600], name[256];
    int k, i, rc;

    rc = mkdir(fix_path("tree"), 0755);
    for (k = 0; k < 2; k++) {
        snprintf(path, sizeof(path), "%s/zbig%d", fix_path("tree"), blocks[k]);
        rc |= mkdir(path, 0755);
        for (i = 0; i < counts[k]; i++) {
            snprintf(name, sizeof(name), "z%0254d", i);
            snprintf(path, sizeof(path), "%s/zbig%d/%s", fix_path("tree"), blocks[k], name);
            if (i > 0) {
                rc |= link(first, path);
            } else {
                void *f = fopen(path, "wb");

                rc |= !f || fclose(f) != 0;
                memcpy(first, path, sizeof(first));
            }
        }
    }
    if (rc != 0) {
        printf("ext2_names_hosttest: the tree was not made\n");
        exit(1);
    }
}

/** The tree of a volume `v` as `volume_make` gives it. */
static struct tree tree_first(uint8_t *v)
{
    static const struct tree none;
    struct tree t = none;
    char name[16];

    (void)thing_new(&t, S_IFDIR_);
    (void)thing_new(&t, S_IFDIR_);
    snprintf(name, sizeof(name), "zbig%u", (unsigned)v_block(v));
    t.t[ROOT].ino = EXT2_ROOT_INO;
    t.t[BIG].ino = v_root_name(v, name);
    t.t[ROOT].links = rd16(v_inode(v, EXT2_ROOT_INO) + 26);
    return t;
}

/* The ACLs that the directories may have: one that fits the inode of a file
 * made there, or one with so many users that it takes a block. */
enum { ACLS_NONE, ACLS_SHORT, ACLS_LONG };

/** Give the root and the big directory a default ACL of one user or, for
 * ACLS_LONG, twelve, which every file made there takes, without a journal. */
static void acls_give(const struct tree *t, int acls)
{
    /* The rights and the tag of the owner, a user, the group, the mask and the
     * others. */
    static const uint32_t entry[] = {0x70001, 0x60002, 0x50004, 0x70010, 0x50020};
    static uint8_t acl[4 + 8 * 16];
    struct vfs_xattr set = {VFS_XATTR_SET, "system.posix_acl_default", acl, 0, 0};
    int x, users = acls == ACLS_LONG ? 12 : 1;

    wr32(acl, 2); /* the version */
    for (x = 0; x < users + 4; x++) {
        int k = x == 0 ? 0 : x <= users ? 1 : x - users + 1;

        wr32(acl + 4 + x * 8, entry[k]);
        wr32(acl + 8 + x * 8, k == 1 ? 999u + (uint32_t)x : ~0u);
    }
    set.size = 4 + 8 * ((uint32_t)users + 4);
    ext2_journal_model(em, 0);
    for (x = ROOT; x <= BIG; x++) {
        struct ext2_node *n = node_of(t, x);
        int rc;

        OPS->lock_node(&mnt, n);
        rc = OPS->xattr(&mnt, n, &set);
        OPS->unlock_node(&mnt, n);
        ext2_put(&mnt, n);
        check(rc == 0, "an ACL was not set: %d", rc);
    }
    (void)OPS->sync(&mnt);
    bcache_sync(&dev);
    ext2_journal_model(em, &journal);
}

/* ---- the rows, a change each ---- */

/* What a row does first, and then the change it is about. */
#define FIRST 5
struct row {
    const char *what;
    struct op first[FIRST], o;
};

/* The last name of a directory, whose 255 bytes fit no block of the big one. */
#define LONG (NAMES - 1)

static const struct row rows[] = {
    {"create", {{0}}, {O_CREATE, ROOT, 0, 0, 0}},
    {"create, the directory grows", {{0}}, {O_CREATE, BIG, LONG, 0, 0}},
    {"mkdir", {{0}}, {O_MKDIR, ROOT, 1, 0, 0}},
    {"mkdir, the directory grows", {{0}}, {O_MKDIR, BIG, LONG, 0, 0}},
    {"symlink", {{0}}, {O_FAST, ROOT, 2, 0, 0}},
    {"symlink, long, the directory grows", {{0}}, {O_SLOW, BIG, LONG, 0, 0}},
    {"mknod of a FIFO", {{0}}, {O_FIFO, ROOT, 3, 0, 0}},
    {"mknod of a device", {{0}}, {O_NODE, ROOT, 3, 0, 0}},
    {"mknod, the directory grows", {{0}}, {O_DEVICE, BIG, LONG, 0, 0}},
    {"O_TMPFILE", {{0}}, {O_TMPFILE, ROOT, 0, 0, 0}},
    {"link of an O_TMPFILE", {{O_TMPFILE, ROOT, 0, 0, 0}}, {O_LINK, BIG, LONG, NEW, 0}},
    {"link", {{O_CREATE, ROOT, 0, 0, 0}}, {O_LINK, ROOT, 1, NEW, 0}},
    {"link, the directory grows", {{O_CREATE, ROOT, 0, 0, 0}}, {O_LINK, BIG, LONG, NEW, 0}},
    {"unlink", {{O_CREATE, ROOT, 0, 0, 0}}, {O_UNLINK, ROOT, 0, 0, 0}},
    {"unlink of an open file",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_OPEN, ROOT, 0, 0, 0}},
     {O_UNLINK, ROOT, 0, 0, 0}},
    {"unlink of one name of two",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_LINK, ROOT, 1, NEW, 0}},
     {O_UNLINK, ROOT, 0, 0, 0}},
    {"unlink of a long link", {{O_SLOW, ROOT, 4, 0, 0}}, {O_UNLINK, ROOT, 4, 0, 0}},
    {"unlink of a device", {{O_DEVICE, ROOT, 4, 0, 0}}, {O_UNLINK, ROOT, 4, 0, 0}},
    {"rmdir", {{O_MKDIR, ROOT, 0, 0, 0}}, {O_RMDIR, ROOT, 0, 0, 0}},
    {"rmdir of an open directory",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_OPEN, ROOT, 0, 0, 0}},
     {O_RMDIR, ROOT, 0, 0, 0}},
    {"rename", {{O_CREATE, ROOT, 0, 0, 0}}, {O_RENAME, ROOT, 0, ROOT, 3}},
    {"rename, the directory grows", {{O_CREATE, ROOT, 0, 0, 0}}, {O_RENAME, ROOT, 0, BIG, LONG}},
    {"rename over a file",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_CREATE, BIG, 1, 0, 0}},
     {O_RENAME, ROOT, 0, BIG, 1}},
    {"rename over a file of the same directory",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_FAST, ROOT, 1, 0, 0}},
     {O_RENAME, ROOT, 0, ROOT, 1}},
    {"rename over an open file",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_CREATE, BIG, 1, 0, 0}, {O_OPEN, BIG, 1, 0, 0}},
     {O_RENAME, ROOT, 0, BIG, 1}},
    {"rename over one name of two",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_CREATE, BIG, 1, 0, 0}, {O_LINK, ROOT, 2, NEW + 1, 0}},
     {O_RENAME, ROOT, 0, BIG, 1}},
    {"rename to another name of the file",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_LINK, BIG, 1, NEW, 0}},
     {O_RENAME, ROOT, 0, BIG, 1}},
    {"rename of a directory", {{O_MKDIR, ROOT, 0, 0, 0}}, {O_RENAME, ROOT, 0, ROOT, 3}},
    {"rename of a directory to a directory that grows",
     {{O_MKDIR, ROOT, 0, 0, 0}},
     {O_RENAME, ROOT, 0, BIG, LONG}},
    {"rename of a directory over another",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_MKDIR, BIG, 1, 0, 0}},
     {O_RENAME, ROOT, 0, BIG, 1}},
    {"rename of a directory over one beside it",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_MKDIR, ROOT, 1, 0, 0}},
     {O_RENAME, ROOT, 0, ROOT, 1}},
    {"exchange of two files",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_FAST, ROOT, 1, 0, 0}},
     {O_SWAP, ROOT, 0, ROOT, 1}},
    {"exchange of a file and a directory",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_MKDIR, BIG, 1, 0, 0}},
     {O_SWAP, ROOT, 0, BIG, 1}},
    {"exchange of a directory and a file",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_CREATE, BIG, 1, 0, 0}},
     {O_SWAP, ROOT, 0, BIG, 1}},
    {"exchange of two directories",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_MKDIR, BIG, 1, 0, 0}, {O_CREATE, NEW, 1, 0, 0}},
     {O_SWAP, ROOT, 0, BIG, 1}},
    {"whiteout", {{O_CREATE, ROOT, 0, 0, 0}}, {O_WHITEOUT, ROOT, 0, ROOT, 3}},
    {"whiteout, the directory grows",
     {{O_CREATE, ROOT, 0, 0, 0}},
     {O_WHITEOUT, ROOT, 0, BIG, LONG}},
    {"whiteout, a directory to one that grows",
     {{O_MKDIR, ROOT, 0, 0, 0}},
     {O_WHITEOUT, ROOT, 0, BIG, LONG}},
    {"whiteout, over a file",
     {{O_CREATE, ROOT, 0, 0, 0}, {O_CREATE, BIG, 1, 0, 0}},
     {O_WHITEOUT, ROOT, 0, BIG, 1}},
    {"whiteout, a directory over another",
     {{O_MKDIR, ROOT, 0, 0, 0}, {O_MKDIR, BIG, 1, 0, 0}},
     {O_WHITEOUT, ROOT, 0, BIG, 1}}};
#define ROWS (int)(sizeof(rows) / sizeof(rows[0]))

/** Mount the volume `made`, whose tree is `*t`, and do what row `r` does
 * first. */
static void row_begin(const uint8_t *made, struct tree *t, const struct row *r, int acls)
{
    struct tree after;
    int i, want, rc = volume_mount(made, 1);

    check(rc == 0, "%s: the mount: %d", r->what, rc);
    if (acls) {
        acls_give(t, acls);
    }
    for (i = 0; i < FIRST && r->first[i].what != O_NONE; i++) {
        if (r->first[i].what >= O_OPEN) {
            change_open(t, &r->first[i]);
            continue;
        }
        rc = change_make(t, &r->first[i], &want, &after);
        check(rc == 0 && want == 0, "%s: its change %d first: %d", r->what, i, rc);
    }
    (void)cache_is(t, 0, r->what, "before it");
}

/** Judge the copies made during a change: each after a stop, its orphans ended,
 * has the tree `t` without its open files. */
static void shots_judge(const struct tree *t, const char *what)
{
    struct tree left = tree_stopped(t);
    int i;

    for (i = 0; i < shot_count; i++) {
        recovered(shots[i].bytes, what);
        (void)tree_is(disk, &left, 0, what, "after a stop");
    }
    shots_clear();
}

/** Whether the change `o`, made at `clock_now` in the tree `t`, gave that time
 * to its directories and to what its names name. */
static void times_judge(const struct tree *t, const struct op *o, const char *what)
{
    int two = o->what >= O_RENAME, x[2], i;
    uint32_t now = (uint32_t)clock_now;

    x[0] = o->what == O_LINK ? o->e : o->what == O_TMPFILE ? -1 : t->t[o->d].names[o->i];
    x[1] = two ? t->t[o->e].names[o->j] : -1;
    for (i = 0; i < 2; i++) {
        if (x[i] >= 0 && t->t[x[i]].kind != 0) {
            check(rd32(v_inode(disk, t->t[x[i]].ino) + 12) == now, "%s: thing %d kept its time",
                  what, x[i]);
        }
    }
    if (o->what != O_TMPFILE) {
        check(rd32(v_inode(disk, t->t[o->d].ino) + 16) == now &&
                  (!two || rd32(v_inode(disk, t->t[o->e].ino) + 16) == now),
              "%s: a directory kept its time", what);
    }
}

/** Run row `r` on the volume `made`: its change is one handle, whose end has
 * all of it, and what frees an inode that lost its last name comes after. */
static void row_run(const uint8_t *made, const struct row *r, int acls, int strict)
{
    uint8_t *v = memory(disk_bytes);
    struct tree t, after;
    int want, rc, nothing, x, left;

    memcpy(v, made, disk_bytes);
    t = tree_first(v);
    row_begin(made, &t, r, acls);
    mnt.flags |= strict ? VFS_MS_DIRSYNC : 0;
    nothing = r->o.what == O_RENAME &&
              t.t[r->o.d].names[r->o.i] == t.t[r->o.e].names[r->o.j]; /* one file */
    tx_watch = disk_copy();
    tx_loose = tx_waits = tx_ended = 0;
    clock_now++;
    shots_of = 1;
    rc = change_make(&t, &r->o, &want, &after);
    shots_of = 0;
    check(rc == 0 && want == 0, "%s: %d, not %d", r->what, rc, want);
    for (x = left = 0; x < THINGS; x++) {
        left += after.t[x].kind != 0 && after.t[x].links == 0 && !after.t[x].held;
    }
    check(nothing ? tx_ended == 0
          : left  ? tx_ended > 1
                  : tx_ended == 1,
          "%s: %d handles", r->what, tx_ended);
    check(tx_waits == (strict && !nothing), "%s: %d waits", r->what, tx_waits);
    check(tx_loose == 0, "%s: %d blocks changed outside a handle", r->what, tx_loose);
    if (shot_count > 0) {
        (void)tree_is(shots[0].bytes, &after, 0, r->what, "at the end of its handle");
    }
    if (cache_is(&t, 0, r->what, "after it") && !nothing) {
        times_judge(&t, &r->o, r->what);
    }
    free(tx_watch);
    tx_watch = 0;
    tree_close(&t);
    volume_unmount();
    (void)tree_is(disk, &t, 0, r->what, "after the unmount");
    (void)sound(disk, r->what);
    shots_judge(&after, r->what);
    free(v);
}

/** Every row on a volume of `block` bytes a block. */
static void rows_run(int block, const char *features, int file, int acls, int strict)
{
    uint8_t *made = volume_make(block, features, file, block == 1024 ? SMALL : LARGE);
    int i;

    for (i = 0; i < ROWS; i++) {
        row_run(made, &rows[i], acls, strict);
    }
    free(made);
}

/** Every change on blocks of 1 KiB. */
static void small_rows(void)
{
    rows_run(1024, "^orphan_file", 0, 0, 0);
}

/** Every change on blocks of 4 KiB. */
static void large_rows(void)
{
    rows_run(4096, "^orphan_file", 0, 0, 0);
}

/** Every change with the ACLs that a new file takes from its directory. */
static void acls_rows(void)
{
    rows_run(1024, "^orphan_file", 0, ACLS_SHORT, 0);
    rows_run(1024, "^orphan_file", 0, ACLS_LONG, 0);
}

/** Every change with an orphan file. */
static void file_rows(void)
{
    rows_run(4096, "orphan_file", 2, 0, 0);
}

/** Every change on a mount of `dirsync`, which waits for the commit once. */
static void strict_rows(void)
{
    rows_run(4096, "^orphan_file", 0, 0, 1);
}

/* ---- a random load ---- */

static uint32_t dice;

/** The next of the numbers below `n`, the same in every run. */
static int roll(int n)
{
    dice = dice * 1103515245u + 12345u;
    return (int)(dice >> 16) % n;
}

/** A directory of `t` at random, one without a name among them while it is
 * open. */
static int roll_dir(const struct tree *t)
{
    int x;

    do {
        x = roll(THINGS);
    } while (t->t[x].kind != S_IFDIR_);
    return x;
}

/** How many things of `t` are directories, are open, or are there at all. */
static void tree_count(const struct tree *t, int *dirs, int *held, int *all)
{
    int x;

    *dirs = *held = *all = 0;
    for (x = 0; x < THINGS; x++) {
        *dirs += t->t[x].kind == S_IFDIR_;
        *held += t->t[x].kind != 0 && t->t[x].held;
        *all += t->t[x].kind != 0;
    }
}

/** A change at random for the tree `t`, of kind O_NONE when what was rolled
 * would be too much for the tree or is not there. */
static struct op roll_change(const struct tree *t)
{
    struct op o, none = {0, 0, 0, 0, 0};
    int dirs, held, all;

    tree_count(t, &dirs, &held, &all);
    o.what = 1 + roll(O_KINDS - 1);
    o.d = roll_dir(t);
    o.e = roll_dir(t);
    o.i = roll(NAMES);
    o.j = roll(NAMES);
    if (o.what == O_LINK || o.what == O_CLOSE) {
        o.e = roll(THINGS);
        if (t->t[o.e].kind == 0 || (o.what == O_CLOSE && !t->t[o.e].held)) {
            return none;
        }
        o.d = o.what == O_CLOSE ? o.e : o.d;
    }
    if ((o.what == O_MKDIR && dirs > 8) || (o.what == O_TMPFILE && held > 5) || all > 60) {
        return none;
    }
    if (o.what == O_OPEN &&
        (held > 5 || t->t[o.d].names[o.i] < 0 || t->t[t->t[o.d].names[o.i]].held)) {
        return none;
    }
    return o;
}

/** A load of 400 changes from the seed `seed`, each compared with the tree,
 * right or refused as it should be; the ends of the handles of every tenth are
 * kept for a judge. */
static void load_run(uint8_t *made, uint32_t seed, int acls)
{
    static struct tree at[SHOTS];
    struct tree t = tree_first(made), after;
    char what[40];
    int i, k, want, rc, ok = 1;

    dice = seed;
    snprintf(what, sizeof(what), "load %u", (unsigned)seed);
    rc = volume_mount(made, 1);
    check(rc == 0, "%s: the mount: %d", what, rc);
    if (acls) {
        acls_give(&t, acls);
    }
    tx_watch = disk_copy();
    tx_loose = 0;
    for (i = 0; i < 400 && ok; i++) {
        struct op o = roll_change(&t);
        int shot = shot_count;

        if (o.what == O_NONE || o.what >= O_OPEN) {
            if (o.what != O_NONE) {
                change_open(&t, &o);
            }
            continue;
        }
        shots_of = i % 10 == 0;
        rc = change_make(&t, &o, &want, &after);
        shots_of = 0;
        check(rc == want, "%s: change %d, %d of %d %d %d %d: %d, not %d", what, i, o.what, o.d, o.i,
              o.e, o.j, rc, want);
        ok = rc == want && cache_is(&t, 0, what, "after a change");
        for (; shot < shot_count; shot++) {
            at[shot] = after;
        }
    }
    check(tx_loose == 0, "%s: %d blocks changed outside a handle", what, tx_loose);
    free(tx_watch);
    tx_watch = 0;
    tree_close(&t);
    volume_unmount();
    (void)tree_is(disk, &t, 0, what, "after the unmount");
    (void)sound(disk, what);
    for (k = 0; k < shot_count && ok; k++) {
        struct tree left = tree_stopped(&at[k]);

        recovered(shots[k].bytes, what);
        (void)tree_is(disk, &left, 0, what, "after a stop");
    }
    shots_clear();
}

/** Loads on both sizes of blocks, without ACLs, with short and with long
 * ones. */
static void load_rows(void)
{
    uint8_t *made;
    uint32_t seed;

    made = volume_make(1024, "^orphan_file", 0, SMALL);
    for (seed = 1; seed <= 8; seed++) {
        load_run(made, seed, (int)(seed % 3));
    }
    free(made);
    made = volume_make(4096, "orphan_file", 2, LARGE);
    for (; seed <= 14; seed++) {
        load_run(made, seed, (int)(seed % 3));
    }
    free(made);
}

/* ---- full volumes, and blocks far apart ---- */

/* The free blocks that `ballast_take` marked as taken. */
static uint32_t ballast[65536];
static int ballasts;

/** The descriptor of group `g` of the volume `v`. */
static uint8_t *v_group(uint8_t *v, uint32_t g)
{
    return v + (uint64_t)(rd32(v + SB + 20) + 1) * v_block(v) + g * 32;
}

/** Add `by` to the count of free blocks of group `g` of `v` and to that of the
 * volume. */
static void free_count(uint8_t *v, uint32_t g, int by)
{
    uint8_t *at = v_group(v, g) + 12;
    uint32_t n = rd16(at) + (uint32_t)by;

    at[0] = (uint8_t)n;
    at[1] = (uint8_t)(n >> 8);
    wr32(v + SB + 12, rd32(v + SB + 12) + (uint32_t)by);
}

/** Mark every free block of `v` as taken but `keep` of them: the first ones, or
 * with `apart` one in each `apart`th group, the first free one there. */
static void ballast_take(uint8_t *v, int keep, uint32_t apart)
{
    uint32_t first = rd32(v + SB + 20), per = rd32(v + SB + 32), all = rd32(v + SB + 4), blk;
    int in_group = 0;

    ballasts = 0;
    for (blk = first; blk < all; blk++) {
        uint32_t g = (blk - first) / per, i = (blk - first) % per;
        uint8_t *map = v + (uint64_t)rd32(v_group(v, g)) * v_block(v);

        in_group = i == 0 ? 0 : in_group;
        if (map[i / 8] >> (i % 8) & 1) {
            continue;
        }
        if (keep > 0 && (apart == 0 || (g % apart == apart - 1 && !in_group))) {
            in_group = 1;
            keep--;
            continue;
        }
        map[i / 8] |= (uint8_t)(1u << (i % 8));
        ballast[ballasts++] = blk;
        free_count(v, g, -1);
    }
}

/** Free in `v` what `ballast_take` marked. */
static void ballast_give(uint8_t *v)
{
    uint32_t first = rd32(v + SB + 20), per = rd32(v + SB + 32);
    int k;

    for (k = 0; k < ballasts; k++) {
        uint32_t g = (ballast[k] - first) / per, i = (ballast[k] - first) % per;

        v[(uint64_t)rd32(v_group(v, g)) * v_block(v) + i / 8] &= (uint8_t)~(1u << (i % 8));
        free_count(v, g, 1);
    }
}

/** Release the last `count` blocks of the ballast in a handle of the mounted
 * volume, for the commit that will give them back. */
static void ballast_release(int count)
{
    struct ext2_tx tx_of;
    int rc = 0;

    tx_holds = 1;
    check(ext2_tx_begin(em, &tx_of, 4, 0) == 0, "no handle for the ballast");
    while (rc == 0 && count-- > 0) {
        rc = ext2_block_free(em, 0, ballast[--ballasts], 1, 0);
    }
    ext2_tx_end(&tx_of);
    check(rc == 0, "the ballast stays: %d", rc);
}

/** Judge the copies made before the wait for a commit, which have the tree `t`
 * still, and forget them. */
static void shots_early(const struct tree *t, const char *what)
{
    struct tree left = tree_stopped(t);
    int i, n = shots_waited;

    for (i = 0; i < n; i++) {
        recovered(shots[i].bytes, what);
        (void)tree_is(disk, &left, 0, what, "before the wait");
        free(shots[i].bytes);
    }
    for (; i < shot_count; i++) {
        shots[i - n] = shots[i];
    }
    shot_count -= n;
    shots_waited = 0;
}

/* The blocks that `full_run` gives back with `held`: more than a change
 * takes. */
#define HELD 12

/** Run row `r` with `keep` free blocks, `apart` groups from each other or side
 * by side for 0: it is done whole, or it is refused with ENOSPC and the tree is
 * as it was. With `held` HELD more blocks are free once a commit has been
 * waited for: it is done, after one wait, or none if it needs no block. The
 * blocks its handle changed, or 0 when it was refused or had to wait. */
static uint32_t full_run(const uint8_t *made, const struct row *r, int keep, uint32_t apart,
                         int acls, int held)
{
    uint8_t *v = memory(disk_bytes);
    struct tree t, after, before;
    char what[100];
    uint32_t used;
    int want, rc, i, waits;

    snprintf(what, sizeof(what), "%s, %d blocks free, %d held back", r->what, keep,
             held ? HELD : 0);
    memcpy(v, made, disk_bytes);
    t = tree_first(v);
    row_begin(made, &t, r, acls);
    before = t;
    tree_close(&t);
    volume_unmount();
    /* The mount after this one meets the full volume, with nothing open. */
    t = tree_stopped(&before);
    memcpy(v, disk, disk_bytes);
    ballast_take(v, keep, apart);
    rc = volume_mount(v, 1);
    check(rc == 0, "%s: the mount: %d", what, rc);
    mnt.sb_posixacl = acls != ACLS_NONE;
    if (held) {
        ballast_release(HELD);
    }
    before = t;
    tx_watch = disk_copy();
    tx_loose = tx_waits = 0;
    shots_of = 1;
    rc = change_make(&t, &r->o, &want, &after);
    shots_of = tx_holds = 0;
    waits = tx_waits;
    used = shot_count > 0 ? shots[0].used : 1;
    check(rc == want || (rc == -ENOSPC && !held), "%s: %d", what, rc);
    check(waits == 0 || (held && waits == 1), "%s: %d waits", what, waits);
    check(tx_loose == 0, "%s: %d blocks changed outside a handle", what, tx_loose);
    free(tx_watch);
    tx_watch = 0;
    (void)cache_is(&t, 0, what, "after it");
    tree_close(&t);
    volume_unmount();
    ballast_give(disk);
    (void)tree_is(disk, &t, 0, what, "after the unmount");
    (void)sound(disk, what);
    for (i = 0; i < shot_count; i++) {
        ballast_give(shots[i].bytes);
    }
    shots_early(&before, what);
    shots_judge(&after, what);
    free(v);
    return rc == 0 && waits == 0 ? used : 0;
}

/** Whether row `r` needs no open file, which a new mount has not. */
static int row_closed(const struct row *r)
{
    int i, closed = 1;

    for (i = 0; i < FIRST; i++) {
        closed &= r->first[i].what != O_OPEN && r->first[i].what != O_TMPFILE;
    }
    return closed;
}

/** Each change on a volume with no free block, with one, and so on, until it is
 * done. */
static void full_rows(void)
{
    int block, i, keep, most = 0;

    for (block = 1024; block <= 4096; block *= 4) {
        uint8_t *made = volume_make(block, "^orphan_file", 0, block == 1024 ? SMALL : LARGE);
        int acls = block == 1024 ? ACLS_LONG : 0;

        for (i = 0; i < ROWS; i++) {
            if (!row_closed(&rows[i])) {
                continue;
            }
            for (keep = 0; !full_run(made, &rows[i], keep, 0, acls, 0) && keep < 12; keep++) {
            }
            check(keep < 12, "%s: never done", rows[i].what);
            check((full_run(made, &rows[i], 0, 0, acls, 1) == 0) == (keep > 0),
                  "%s: a wait with nothing to wait for, or none", rows[i].what);
            most = keep > most ? keep : most;
        }
        free(made);
    }
    check(most == 5, "the change that takes most takes %d blocks", most);
}

static int loud; /* `-v` after a group */

/** Each change where every block it takes is in a group of its own, for the
 * most blocks a handle changes, which `-v` prints. */
static void apart_run(int acls)
{
    static uint32_t most[O_KINDS];
    uint8_t *made;
    int i;

    group_blocks = 256;
    made = volume_make(1024, "^orphan_file,^resize_inode", 0, 32);
    group_blocks = 0;
    for (i = 0; i < ROWS; i++) {
        uint32_t used = row_closed(&rows[i]) ? full_run(made, &rows[i], 14, 9, acls, 0) : 1;

        check(used > 0, "%s: not done", rows[i].what);
        if (loud && row_closed(&rows[i])) {
            printf("%s: %u blocks\n", rows[i].what, (unsigned)used);
        }
        most[rows[i].o.what] = used > most[rows[i].o.what] ? used : most[rows[i].o.what];
    }
    free(made);
    check(most[O_MKDIR] > most[O_CREATE] && most[O_CREATE] > most[O_LINK] &&
              most[O_LINK] > most[O_UNLINK],
          "the blocks of mkdir, create, link and unlink: %u, %u, %u, %u", (unsigned)most[O_MKDIR],
          (unsigned)most[O_CREATE], (unsigned)most[O_LINK], (unsigned)most[O_UNLINK]);
}

/** The most blocks of each change, without ACLs. */
static void apart_rows(void)
{
    apart_run(0);
}

/** And with them. */
static void apart2_rows(void)
{
    apart_run(ACLS_LONG);
}

/* ---- faults ---- */

/** Run row `r` on the volume `made` with number `at` of what `kind` says
 * refused to its change: the tree is as it was or as it should be, and e2fsck
 * finds nothing worse than what a report of damage says. How many of them the
 * change asked for. */
static long fault_run(const uint8_t *made, const struct row *r, int kind, long at)
{
    static const char *const kinds[] = {"", "allocation", "read", "leave", "table"};
    uint8_t *v = memory(disk_bytes);
    struct tree t, after, left;
    char what[100], said[4096];
    long asked;
    int want, rc, damage, i;

    snprintf(what, sizeof(what), "%s, %s %ld refused", r->what, kinds[kind], at);
    memcpy(v, made, disk_bytes);
    t = tree_first(v);
    row_begin(made, &t, r, kind != F_HEAP);
    fault = kind;
    fault_at = at;
    fault_ino = t.t[r->o.d].ino;
    shots_of = 1;
    rc = change_make(&t, &r->o, &want, &after);
    shots_of = 0;
    fault = F_NONE;
    asked = fault_asked;
    check(kind == F_TABLE ? rc == -EIO : asked > at || rc == 0, "%s: %d", what, rc);
    (void)cache_is(&t, 1, what, "after it");
    tree_close(&t);
    damage = em->state & EXT2_ERROR_FS;
    volume_unmount();
    for (i = 0; i < shot_count; i++) {
        (void)tree_is(shots[i].bytes, i == 0 ? &after : &t, 1, what, "at the end of a handle");
    }
    shots_clear();
    left = tree_stopped(&t);
    memcpy(v, disk, disk_bytes);
    if (damage) {
        rc = fsck(v, "-fy", said, sizeof(said), 1);
        check(rc <= 1, "%s: e2fsck: %d: %.120s", what, rc, said);
        (void)tree_is(v, &left, 0, what, "after e2fsck");
    } else {
        recovered(v, what);
        (void)tree_is(disk, &left, 0, what, "after the next mount");
    }
    free(v);
    return asked;
}

/** Each change with each of what `kind` says refused, one in a run. The number
 * of allocations falls from a run to the next while the cache grows, so each
 * run says whether it met its own. */
static void faults_run(int block, int kind)
{
    uint8_t *made = volume_make(block, "^orphan_file", 0, block == 1024 ? SMALL : LARGE);
    long at;
    int i;

    for (i = 0; i < ROWS; i++) {
        for (at = 0; fault_run(made, &rows[i], kind, at) > at; at++) {
        }
    }
    free(made);
}

/** Every allocation. */
static void heap_rows(void)
{
    faults_run(1024, F_HEAP);
}

/** Every read, where each block has a buffer of its own. */
static void reads_rows(void)
{
    faults_run(4096, F_READ);
}

/** The last reads of each change where the big directory has 268 blocks and
 * most changes read again what they had. */
static void reads2_rows(void)
{
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL);
    int i;

    for (i = 0; i < ROWS; i++) {
        long all = fault_run(made, &rows[i], F_READ, 1 << 20), at;

        for (at = all > 4 ? all - 4 : 0; at < all; at++) {
            (void)fault_run(made, &rows[i], F_READ, at);
        }
    }
    free(made);
}

/** Every change with the table block of its first directory gone from the disk:
 * it is refused and changes nothing, but for a rename to another name of the
 * same file, which has nothing to change. */
static void table_rows(void)
{
    uint8_t *made = volume_make(4096, "^orphan_file", 0, LARGE);
    int i;

    for (i = 0; i < ROWS; i++) {
        if (strcmp(rows[i].what, "rename to another name of the file") != 0) {
            (void)fault_run(made, &rows[i], F_TABLE, 0);
        }
    }
    free(made);
}

/** Each rename and exchange that takes no block with a leave refused to one of
 * its entries, those of `..` among them, which are changed first: what is done
 * by then is taken back. The journal itself refuses none but after an abort,
 * so no other change is asked to go back. */
static void undo_rows(void)
{
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL);
    int i, k;

    for (i = 0; i < ROWS; i++) {
        const struct op *o = &rows[i].o;
        int entries = 2;

        if ((o->what != O_RENAME && o->what != O_SWAP) || o->j == LONG) {
            continue;
        }
        for (k = 0; k < FIRST && o->d != o->e; k++) {
            entries += rows[i].first[k].what == O_MKDIR &&
                       (o->what == O_SWAP || rows[i].first[k].d == o->d);
        }
        for (k = 0; k < entries; k++) {
            (void)fault_run(made, &rows[i], F_LEAVE, k);
        }
    }
    free(made);
}

/* ---- the largest counts ---- */

/** Give thing `x` of `t` the count `links`, and a directory the flag of an
 * index, which a count of 1 needs. */
static void links_set(struct tree *t, int x, uint32_t links)
{
    struct ext2_node *n = node_of(t, x);
    struct ext2_tx one;

    (void)ext2_tx_begin(em, &one, 1, 0);
    ext2_node_lock(n);
    ext2_node_nlink_set(n, links);
    if (t->t[x].kind == S_IFDIR_) {
        EXT2_NODE_SET(n, flags, n->flags | EXT2_INDEX_FL);
    }
    check(ext2_inode_store(em, n) == 0, "a count was not stored");
    ext2_node_unlock(n);
    ext2_tx_end(&one);
    ext2_put(&mnt, n);
    t->t[x].links = links;
}

/** A directory with 64,999 links that gets three subdirectories more, by mkdir,
 * a rename and an exchange, and loses them; and a file at the most links. */
static void counts_run(uint8_t *made)
{
    static const struct op ops[] = {
        {O_MKDIR, ROOT, 0, 0, 0}, /* NEW, the directory */
        {O_MKDIR, NEW, 0, 0, 0},  /* its count is 65,000 */
        {O_MKDIR, NEW, 1, 0, 0},  /* and more than it can say */
        {O_MKDIR, ROOT, 1, 0, 0}, /* one to move there */
        {O_RENAME, ROOT, 1, NEW, 2}, {O_CREATE, NEW, 3, 0, 0},
        {O_MKDIR, ROOT, 2, 0, 0},    {O_SWAP, ROOT, 2, NEW, 3}, /* a file for it */
        {O_RMDIR, NEW, 0, 0, 0},     {O_RMDIR, NEW, 3, 0, 0},
        {O_LINK, ROOT, 4, 3, 0},     {O_NONE, 0, 0, 0, 0}};
    struct tree t = tree_first(made), after;
    int i, x, k, want, rc = volume_mount(made, 1);

    check(rc == 0, "counts: the mount: %d", rc);
    for (i = 0; ops[i].what != O_NONE; i++) {
        struct op o = ops[i];

        if (i > 0 && t.t[NEW].kind == S_IFDIR_) {
            links_set(&t, NEW, i == 1 ? LINKS_MOST - 1 : t.t[NEW].links);
        }
        if (o.what == O_LINK) {
            o.e = t.t[ROOT].names[2] >= 0 ? t.t[ROOT].names[2] : BIG;
            o.e = t.t[o.e].kind == S_IFREG_ ? o.e : t.t[NEW].names[3];
            if (o.e < 0) {
                break;
            }
            links_set(&t, o.e, LINKS_MOST);
        }
        rc = change_make(&t, &o, &want, &after);
        check(rc == want, "counts%s: change %d: %d, not %d", uncounted ? ", uncounted" : "", i, rc,
              want);
        (void)cache_is(&t, 0, "counts", "after a change");
        if (o.what == O_LINK) {
            check(rc == -EMLINK, "counts: a link too many: %d", rc);
            links_set(&t, o.e, 1);
        }
    }
    check(t.t[NEW].links == (uncounted ? 1u : LINKS_MOST - 1u), "counts: %u in the end",
          (unsigned)t.t[NEW].links);
    for (i = 0, k = 2; i < NAMES; i++) {
        x = t.t[NEW].names[i];
        k += x >= 0 && t.t[x].kind == S_IFDIR_;
    }
    links_set(&t, NEW, (uint32_t)k);
    volume_unmount();
    disk[(uint64_t)(v_inode(disk, t.t[NEW].ino) - disk) + 33] &= (uint8_t)~(EXT2_INDEX_FL >> 8);
    (void)tree_is(disk, &t, 0, "counts", "after the unmount");
    (void)sound(disk, "counts");
}

/** The largest counts without `dir_nlink` and with it. */
static void counts_rows(void)
{
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL);

    counts_run(made);
    free(made);
    made = volume_make(1024, "^orphan_file,dir_nlink", 0, SMALL);
    uncounted = 1;
    counts_run(made);
    uncounted = 0;
    free(made);
}

/* ---- the file that comes ---- */

/* The file whose pages hold stores that it lacks, or 0, and the times its pages
 * were written. */
static uint32_t stores_in;
static int pages_written;

/** Whether the pages of file `ino` hold stores that it lacks. */
int filemap_disk_stores(const struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    return ino != 0 && ino == stores_in;
}

/** Write them, as the kernel does through `write`, which is admitted by itself
 * and opens handles of its own. */
int filemap_write_file(const struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    check(ino == stores_in, "pages of file %u were written", (unsigned)ino);
    check(em->writers == 0, "pages were written by an operation already admitted");
    check(tx.depth == 0, "pages were written inside a handle");
    pages_written++;
    return -ENOSPC;
}

/** A rename that replaces another file writes the pages of the one that comes
 * first, and goes on when they cannot be written. No other change of names
 * writes any. */
static void pages_rows(void)
{
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL), *v = memory(disk_bytes);
    struct tree t, after;
    int i, k, x, y, want, rc;

    for (i = 0; i < ROWS; i++) {
        const struct op *o = &rows[i].o;

        memcpy(v, made, disk_bytes);
        t = tree_first(v);
        row_begin(made, &t, &rows[i], 0);
        x = o->what == O_LINK ? o->e : o->what == O_TMPFILE ? -1 : t.t[o->d].names[o->i];
        y = o->what == O_RENAME || o->what == O_WHITEOUT ? t.t[o->e].names[o->j] : -1;
        stores_in = x >= 0 ? t.t[x].ino : 0;
        k = y >= 0 && y != x && t.t[x].kind == S_IFREG_;
        pages_written = 0;
        rc = change_make(&t, o, &want, &after);
        check(rc == 0 && want == 0, "%s, with pages: %d", rows[i].what, rc);
        check(pages_written == k, "%s: pages written %d times, not %d", rows[i].what, pages_written,
              k);
        stores_in = 0;
        (void)cache_is(&t, 0, rows[i].what, "after it");
        tree_close(&t);
        volume_unmount();
    }
    free(v);
    free(made);
}

/** The first name of a file whose truncation failed on the way: the blocks past
 * its end are gone before the name takes its note as an orphan away. */
static void cut_rows(void)
{
    static const struct row r = {
        "link after half a cut", {{O_TMPFILE, ROOT, 0, 0, 0}}, {O_LINK, ROOT, 1, NEW, 0}};
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL);
    static uint8_t bytes[40 * 1024];
    struct tree t = tree_first(made), after, left;
    struct ext2_node *n;
    struct ext2_tx one;
    void *h;
    int want, rc, i;

    memset(bytes, 0x5A, sizeof(bytes));
    row_begin(made, &t, &r, 0);
    n = node_of(&t, NEW);
    check(OPS->open(&mnt, n, 0, &h) == 0 &&
              OPS->write(&mnt, h, bytes, sizeof(bytes), 0) == (int32_t)sizeof(bytes),
          "%s: the file was not written", r.what);
    OPS->release(&mnt, h);
    ext2_node_lock(n);
    (void)ext2_tx_begin(em, &one, 1, 0);
    ext2_node_size_set(n, 1000);
    check(ext2_inode_store(em, n) == 0, "%s: the size was not stored", r.what);
    ext2_tx_end(&one);
    ext2_node_unlock(n);
    ext2_put(&mnt, n);
    shots_of = 1;
    rc = change_make(&t, &r.o, &want, &after);
    shots_of = 0;
    check(rc == 0 && want == 0, "%s: %d", r.what, rc);
    check(shot_count > 1, "%s: %d handles", r.what, shot_count);
    tree_close(&t);
    volume_unmount();
    (void)sound(disk, r.what);
    left = tree_stopped(&after);
    for (i = 0; i < shot_count; i++) {
        recovered(shots[i].bytes, r.what);
    }
    (void)tree_is(disk, &left, 0, r.what, "after a stop");
    shots_clear();
    free(made);
}

#include "ext2_parent_rows.h"

/** The hold that a removed directory gives back may be the last on a live one
 * but its name's in memory, which is then stored: as a writer of its own, once
 * the free of the first is none any more, since a remount may have closed the
 * gate at which it is admitted and wait for that one. */
static void parent_stored(void)
{
    struct ext2_node *up = parent_mkdir(mnt.root, "live");
    struct ext2_node *in = up ? parent_mkdir(up, "in") : 0;

    check(in != 0 && parent_rmdir(up, "in") == 0, "parent: a removed directory in a live one");
    if (!in) {
        return;
    }
    ext2_name_held(up, 1, 1); /* the hold of `up` is its name's from here on */
    ext2_node_lock(up);
    ext2_node_dirty(up);
    ext2_node_unlock(up);
    ext2_put(&mnt, in);
    check(up->unstored == 0, "parent: the live one is stored at the put of the removed one");
    check(tx_writers == 1, "parent: with %u writers", (unsigned)tx_writers);
    check(em->writers == 0, "parent: %u writers are left", (unsigned)em->writers);
    ext2_name_held(up, -1, 0);
    ext2_put(&mnt, up);
}

/** A stop at the end of each handle, from the removal of a held directory and
 * of the one it was in to the end of the put that frees both, on a copy of
 * `made`: the next mount frees what had no name, inodes and blocks. */
static void parent_stops(const uint8_t *made)
{
    struct ext2_node *up, *in;
    uint8_t *held;
    uint32_t was[2], ino[2];
    int i, rc = volume_mount(made, 1);

    check(rc == 0, "parent stop: the mount: %d", rc);
    volume_unmount();
    was[0] = rd32(disk + SB + 12); /* the free blocks and inodes */
    was[1] = rd32(disk + SB + 16);
    (void)volume_mount(made, 1);
    up = parent_mkdir(mnt.root, "up");
    in = up ? parent_mkdir(up, "in") : 0;
    check(in != 0, "parent stop: two directories");
    ino[0] = up->ino;
    ino[1] = in->ino;
    check(parent_rmdir(up, "in") == 0, "parent stop: the inner one is not removed");
    shots_of = 1;
    check(parent_rmdir(mnt.root, "up") == 0, "parent stop: the outer one is not removed");
    ext2_put(&mnt, up);
    check(shot_count == 1, "parent stop: %d handles before the last put", shot_count);
    held = disk_copy();
    ext2_put(&mnt, in);
    shots_of = 0;
    check(shot_count > 3, "parent stop: %d handles", shot_count);
    volume_unmount();
    (void)sound(disk, "parent stop: the unmount");
    for (i = -1; i < shot_count; i++) {
        recovered(i < 0 ? held : shots[i].bytes, "parent stop");
        check(rd32(disk + SB + 12) == was[0] && rd32(disk + SB + 16) == was[1],
              "parent stop %d: %u blocks and %u inodes are free, not %u and %u", i,
              (unsigned)rd32(disk + SB + 12), (unsigned)rd32(disk + SB + 16), (unsigned)was[0],
              (unsigned)was[1]);
        check(!v_taken(disk, ino[0], 0) && !v_taken(disk, ino[1], 0),
              "parent stop %d: a removed directory is taken", i);
    }
    free(held);
    shots_clear();
}

/** The `..` of a removed directory on a volume with a journal
 * (`parent_rows`). */
static void removed_parent_rows(void)
{
    uint8_t *made = volume_make(1024, "^orphan_file", 0, SMALL);
    int rc = volume_mount(made, 1);

    check(rc == 0, "parent: the mount: %d", rc);
    parent_rows(0);
    parent_rows(1);
    parent_deep();
    parent_stored();
    volume_unmount();
    (void)sound(disk, "parent");
    parent_stops(made);
    free(made);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"small", small_rows}, {"large", large_rows},   {"acls", acls_rows},
                  {"file", file_rows},   {"strict", strict_rows}, {"load", load_rows},
                  {"apart", apart_rows}, {"apart2", apart2_rows}, {"full", full_rows},
                  {"heap", heap_rows},   {"reads", reads_rows},   {"reads2", reads2_rows},
                  {"table", table_rows}, {"undo", undo_rows},     {"counts", counts_rows},
                  {"pages", pages_rows}, {"cut", cut_rows},       {"parent", removed_parent_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    tree_files();
    loud = argc > 2 && strcmp(argv[2], "-v") == 0;
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        snprintf(flag, sizeof(flag), "--%s-only", groups[i].name);
        if (argc < 2 || strcmp(argv[1], flag) == 0) {
            groups[i].rows();
        }
    }
    free(disk);
    check(tx_short == 0, "%d handles had too little room", tx_short);
    check(tx_none == 0, "%d changes in no handle", tx_none);
    if (fails) {
        printf("ext2_names_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext2_names_hosttest: pass\n");
    return 0;
}
