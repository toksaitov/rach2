/*
 * ext2_attrs_hosttest.c: the extended attributes and the ACLs of
 * rach2/sys/fs/ext2_xattr_ops.c, inside an inode of 256 bytes and in its block,
 * under the ext2 driver on volumes that the host's mke2fs makes.
 *
 * host-tools: mke2fs e2fsck debugfs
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
 * host-deps: rach2/sys/fs/ext2_sync.c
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
 * host-deps: tests/host/compat/filemap_none.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * debugfs gives files attributes and ACLs in both places, two of them one
 * block together. The test keeps for each file what it has and in which place
 * it must be. A row makes one change through the driver's `vfs_ops` and the
 * same one there; the driver's answers, a reader that shares no code with it
 * and debugfs are then held against the test's own. The journal is the model of
 * ext2_volume_host.h: at the end of the change's one handle the volume must
 * have the whole of it, and e2fsck find nothing wrong. On a volume without a
 * journal the machine may stop after any write, and each write to the cache may
 * be on the disk before the next one is made: the test has the source of the
 * attributes itself, so that it can put it there.
 *
 * The groups run alone with --NAME-only: rows, load, load4, strict, plain,
 * cuts, small, full, feature, heap, reads, leaves, rights, damage and made. The
 * test includes no hosted header, as ext2_hosttest.c does not.
 */
#include "ext2_volume_host.h"
#include "command_host.h"
#include "fixdir_host.h"

extern int sscanf(const char *s, const char *fmt, ...);

/* Whether each write to the cache goes to the disk before the next one, as when
 * another file's store writes the same block out. */
static int flushed;

/** `ext2_write_bytes`, and the disk has it when `flushed`. */
static int write_flushed(struct ext2_mount *to, uint64_t at, const void *b, uint32_t n, int how)
{
    int rc = ext2_write_bytes(to, at, b, n, how);

    if (flushed) {
        bcache_sync(&dev);
    }
    return rc;
}

/** `ext2_inode_write`, and the disk has it when `flushed`. */
static int inode_flushed(struct ext2_mount *to, struct ext2_node *n, int fresh, int how)
{
    int rc = ext2_inode_write(to, n, fresh, how);

    if (flushed) {
        bcache_sync(&dev);
    }
    return rc;
}

#define ext2_write_bytes write_flushed
#define ext2_inode_write inode_flushed
#include "../../rach2/sys/fs/ext2_xattr_ops.c"
#undef ext2_write_bytes
#undef ext2_inode_write

/* ---- what the files should have ---- */

/* The names a file may have, with their index on the disk. The last two are the
 * ACLs, whose names are empty there. */
enum { K_A, K_B, K_DOS, K_LONG, K_LONGER, K_SECURITY, K_TRUSTED, K_ACCESS, K_DEFAULT, KEYS };

static char long_name[8 + 60], longer_name[8 + 200];

static const struct {
    int index;
    const char *full, *name;
} keys[KEYS] = {{1, "user.a", "a"},
                {1, "user.bb", "bb"},
                {1, "user.DOSATTRIB", "DOSATTRIB"},
                {1, long_name, long_name + 5},
                {1, longer_name, longer_name + 5},
                {6, "security.s", "s"},
                {4, "trusted.t", "t"},
                {2, "system.posix_acl_access", ""},
                {3, "system.posix_acl_default", ""}};

/* The places. */
enum { NOWHERE, INSIDE, OUTSIDE };

/* One attribute: its place, its bytes on the disk and what they are made from.
 * An ACL's `seed` has the rights of its five entries, three bits each: the
 * owner, a user, the group, the mask and the others. */
struct attr {
    int place;
    uint32_t size, seed;
};

/* The files: four with places of their own, the second a directory and the
 * fourth with an ACL alone, and two that begin with one block together. */
enum { PLAIN, DIRECTORY, GIVEN, CLOSED, SHARER, OTHER, FILES };

struct file {
    uint32_t ino, mode;
    struct attr a[KEYS];
};

struct model {
    struct file f[FILES];
};

static const char *const paths[FILES] = {"plain",  "directory", "given",
                                         "closed", "sharer",    "other"};

#define ACL_DISK   28 /* the bytes of an ACL of five entries on the disk */
#define ACL_XATTR  44 /* and in the form of getxattr */
#define ACL_USER_N 0  /* the user it names, who is the caller of every row */

/** The rights `seed` gives the owner, a user, the group, the mask, the
 * others. */
static uint32_t acl_bits(uint32_t seed, int i)
{
    return seed >> (3 * i) & 7;
}

/** The mode of a file with the access ACL `seed`, which had `mode`. */
static uint32_t acl_mode(uint32_t mode, uint32_t seed)
{
    return (mode & ~0777u) | acl_bits(seed, 0) << 6 | acl_bits(seed, 3) << 3 | acl_bits(seed, 4);
}

/** The ACL `seed` in the form of getxattr into `out`, or with `disk` in that of
 * the disk; its bytes. */
static uint32_t acl_fill(uint32_t seed, int disk, uint8_t *out)
{
    static const uint32_t tags[5] = {1, 2, 4, 16, 32};
    uint32_t at = 4;
    int i;

    wr32(out, disk ? 1 : 2);
    for (i = 0; i < 5; i++) {
        wr32(out + at, tags[i] | acl_bits(seed, i) << 16);
        at += 4;
        if (!disk || tags[i] == 2) {
            wr32(out + at, tags[i] == 2 ? ACL_USER_N : 0xFFFFFFFFu);
            at += 4;
        }
    }
    return at;
}

/** The bytes of the attribute `a` of name `key` into `out`, as setxattr takes
 * them or with `disk` as the disk has them; how many. */
static uint32_t value_fill(int key, const struct attr *a, int disk, uint8_t *out)
{
    uint32_t i;

    if (key >= K_ACCESS) {
        return acl_fill(a->seed, disk, out);
    }
    for (i = 0; i < a->size; i++) {
        out[i] = (uint8_t)(a->seed * 31 + i * 7);
    }
    return a->size;
}

/** `n` with what fills it up to four bytes. */
static uint32_t padded(uint32_t n)
{
    return (n + 3) & ~3u;
}

/** The room an attribute of name `key` with `size` bytes takes. */
static uint32_t cost(int key, uint32_t size)
{
    return 16 + padded((uint32_t)strlen(keys[key].name)) + padded(size);
}

/** What the attributes of `f` in `place` take, all but `key`. */
static uint32_t taken(const struct file *f, int place, int key)
{
    uint32_t sum = 0;
    int k;

    for (k = 0; k < KEYS; k++) {
        if (k != key && f->a[k].place == place) {
            sum += cost(k, f->a[k].size);
        }
    }
    return sum;
}

/* The bytes for entries and values behind the fields of an inode, and in a
 * block of the volume. */
static uint32_t room_inside, room_outside;

/** Where a value of `size` bytes under the name `key` goes in `f`, on a volume
 * with a journal when `logged`: NOWHERE when no place has room. */
static int place_for(const struct file *f, int key, uint32_t size, int logged)
{
    uint32_t need = cost(key, size);

    if ((logged || f->a[key].place == INSIDE) && taken(f, INSIDE, key) + need <= room_inside) {
        return INSIDE;
    }
    return taken(f, OUTSIDE, key) + need <= room_outside ? OUTSIDE : NOWHERE;
}

/* ---- the changes ---- */

enum { O_NONE, O_SET, O_REMOVE, O_CHMOD };

/* A change of file `f`: of the name `key` to `size` bytes made from `seed`,
 * with setxattr's flags, or of the mode to `seed`. */
struct op {
    int what, f, key;
    uint32_t size, seed;
    int flags;
};

/** Make the change `o` in `m`: the answer the driver should give, with `m` as
 * it was for another than 0. */
static int model_change(struct model *m, const struct op *o, int logged)
{
    struct file *f = &m->f[o->f];
    struct attr *a = &f->a[o->key], want;

    want.size = o->key >= K_ACCESS ? ACL_DISK : o->size;
    want.seed = o->seed;
    if (o->what == O_CHMOD) {
        f->mode = (f->mode & ~0777u) | o->seed;
        a = &f->a[K_ACCESS];
        if (a->place == NOWHERE) {
            return 0;
        }
        want.size = ACL_DISK;
        want.seed =
            (a->seed & 0770u) | o->seed >> 6 | (o->seed >> 3 & 7) << 9 | (o->seed & 7) << 12;
        if (!logged || want.seed != a->seed) {
            want.place = place_for(f, K_ACCESS, ACL_DISK, logged);
            *a = want;
        }
        return 0;
    }
    if (o->what == O_REMOVE) {
        if (a->place == NOWHERE) {
            return o->key >= K_ACCESS ? 0 : -ENODATA;
        }
        a->place = NOWHERE;
        return 0;
    }
    if (o->flags == (a->place != NOWHERE ? 1 : 2)) {
        return a->place != NOWHERE ? -EEXIST : -ENODATA;
    }
    if (logged && a->place != NOWHERE && a->size == want.size &&
        (a->seed == want.seed || want.size == 0)) {
        want.place = a->place;
    } else {
        want.place = place_for(f, o->key, want.size, logged);
    }
    if (want.place == NOWHERE) {
        return -ENOSPC;
    }
    *a = want;
    if (o->key == K_ACCESS) {
        f->mode = acl_mode(f->mode, o->seed);
    }
    return 0;
}

/** The node of file `f` of `m`, held. */
static struct ext2_node *node_of(const struct model *m, int f)
{
    int rc = 0;
    struct ext2_node *n = ext2_node_for(em, m->f[f].ino, &rc);

    if (!n) {
        printf("ext2_attrs_hosttest: %s has no node: %d\n%s", paths[f], rc, records);
        exit(1);
    }
    return n;
}

/** Call the driver for the change `o` of the node `n`: its answer. */
static int driver_change(struct ext2_node *n, const struct op *o)
{
    static uint8_t value[8192];
    struct vfs_xattr arg = {VFS_XATTR_SET, keys[o->key].full, value, 0, o->flags};
    struct vfs_stat st;
    struct attr a;
    int rc;

    if (o->what == O_CHMOD) {
        memset(&st, 0, sizeof(st));
        st.mode = o->seed;
        return OPS->setattr(&mnt, n, VFS_SET_MODE, &st);
    }
    a.size = o->size;
    a.seed = o->seed;
    if (o->what == O_REMOVE) {
        arg.op = VFS_XATTR_REMOVE;
        arg.value = 0;
    } else {
        arg.size = value_fill(o->key, &a, 0, value);
    }
    OPS->lock_node(&mnt, n);
    rc = OPS->xattr(&mnt, n, &arg);
    OPS->unlock_node(&mnt, n);
    return rc;
}

/* ---- what a row's change is refused ---- */

/* An allocation, a read of the disk, or a leave to change a block; how many are
 * granted before the one refused; and how many the change asked for. */
enum { F_NONE, F_HEAP, F_READ, F_LEAVE };
static int fault;
static long fault_at, fault_asked;

/** Refuse what `fault` says from here on, or with 0 nothing more, and count
 * what was asked. A read is refused to an empty cache. */
static void fault_arm(int on)
{
    if (on && fault == F_READ) {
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
}

/** Make the change `o` through the driver and in `m`, which stays as it was
 * when the driver refuses; what the model answers goes into `*want`, and what
 * it is after the change into `*after`. The driver's answer. */
static int change_make(struct model *m, const struct op *o, int *want, struct model *after)
{
    struct ext2_node *n = node_of(m, o->f);
    int rc;

    *after = *m;
    *want = model_change(after, o, em->journal != 0);
    fault_arm(1);
    rc = driver_change(n, o);
    fault_arm(0);
    ext2_put(&mnt, n);
    if (rc == 0) {
        *m = *after;
    }
    return rc;
}

/* ---- the comparisons ---- */

/** The place of the entry at `at` of index and name `key`, whose name and value
 * must be inside [`first`, `end`) of `b`; its value into `out`. -1 for another
 * name, or -2 for one that is not whole. */
static int entry_key(const uint8_t *b, uint32_t at, uint32_t end, const uint8_t **value,
                     uint32_t *size)
{
    uint32_t len = b[at], off = rd16(b + at + 2);
    int k;

    *size = rd32(b + at + 8);
    *value = b + off;
    if (at + 16 + len > end || rd32(b + at + 4) != 0 || *size > end || off > end - *size) {
        return -2;
    }
    for (k = 0; k < KEYS; k++) {
        if (keys[k].index == b[at + 1] && strlen(keys[k].name) == len &&
            memcmp(keys[k].name, b + at + 16, len) == 0) {
            return k;
        }
    }
    return -1;
}

/** Compare the entries of the place `b`, from `first` up to `end`, with those
 * of `f` in `place`: whether they are the same. */
static int place_is(const struct file *f, int place, const uint8_t *b, uint32_t first, uint32_t end)
{
    static uint8_t want[8192];
    uint32_t at = first, size, found = 0;
    const uint8_t *value;
    int k;

    for (; b && at + 4 <= end && rd32(b + at) != 0; at += 16 + padded(b[at])) {
        k = entry_key(b, at, end, &value, &size);
        if (k < 0 || (found >> k & 1) || f->a[k].place != place ||
            value_fill(k, &f->a[k], 1, want) != size || memcmp(want, value, size) != 0) {
            return 0;
        }
        found |= 1u << k;
    }
    for (k = 0; k < KEYS; k++) {
        if (f->a[k].place == place && !(found >> k & 1)) {
            return 0;
        }
    }
    return 1;
}

/** Compare the attributes, the mode and the count of blocks of each file on the
 * volume `v` with `m`: whether they are the same. */
static int volume_is(uint8_t *v, const struct model *m, const char *what, const char *when)
{
    uint32_t bs = v_block(v), isz = rd16(v + SB + 88);
    int i, all = 1;

    for (i = 0; i < FILES; i++) {
        const struct file *f = &m->f[i];
        uint8_t *slot = v_inode(v, f->ino);
        uint32_t used = isz > 128 ? 128 + rd16(slot + 128) : isz, acl = rd32(slot + 104);
        const uint8_t *in =
            used + 8 <= isz && rd32(slot + used) == 0xEA020000u ? slot + used + 4 : 0;
        const uint8_t *out = acl ? v + (uint64_t)acl * bs : 0;
        int ok = place_is(f, INSIDE, in, 0, isz - used - 4) && place_is(f, OUTSIDE, out, 32, bs);

        /* debugfs leaves the magic number before no entries. */
        ok &= i != PLAIN || !in == (taken(f, INSIDE, -1) == 0);
        ok &= !out == (taken(f, OUTSIDE, -1) == 0) && (!out || rd32(out) == 0xEA020000u);
        ok &= rd16(slot) == f->mode;
        check(ok, "%s: %s has other attributes %s: inside %d, block %u, mode %o not %o", what,
              paths[i], when, in != 0, (unsigned)acl, (unsigned)rd16(slot), (unsigned)f->mode);
        all &= ok;
    }
    return all;
}

/** Ask the driver for every attribute of every file, and for their names. */
static void driver_is(const struct model *m, const char *what)
{
    static uint8_t want[8192], got[8192];
    int i, k;

    for (i = 0; i < FILES; i++) {
        struct ext2_node *n = node_of(m, i);
        struct vfs_xattr list = {VFS_XATTR_LIST, 0, got, sizeof(got), 0};
        uint32_t names = 0, size, at;
        int rc, ok = 1;

        for (k = 0; k < KEYS; k++) {
            const struct attr *a = &m->f[i].a[k];
            struct vfs_xattr get = {VFS_XATTR_GET, keys[k].full, got, sizeof(got), 0};

            rc = OPS->xattr(&mnt, n, &get);
            size = a->place ? value_fill(k, a, 0, want) : 0;
            names += a->place ? (uint32_t)strlen(keys[k].full) + 1 : 0;
            check(a->place ? rc == (int)size && memcmp(got, want, size) == 0 : rc == -ENODATA,
                  "%s: %s of %s reads as %d, not %d", what, keys[k].full, paths[i], rc,
                  a->place ? (int)size : -ENODATA);
        }
        rc = OPS->xattr(&mnt, n, &list);
        for (at = 0; rc > 0 && at < (uint32_t)rc; at += (uint32_t)strlen((char *)got + at) + 1) {
            for (k = 0; k < KEYS && strcmp((char *)got + at, keys[k].full) != 0; k++) {
            }
            ok &= k < KEYS && m->f[i].a[k].place != NOWHERE;
        }
        check(rc == (int)names && ok, "%s: the names of %s take %d, not %u", what, paths[i], rc,
              (unsigned)names);
        list.size = 0;
        check(OPS->xattr(&mnt, n, &list) == (int)names, "%s: the room for its names", what);
        for (size = names; size-- > 1;) {
            list.size = size;
            if (OPS->xattr(&mnt, n, &list) != -ERANGE) {
                check(0, "%s: the names of %s fit %u bytes", what, paths[i], (unsigned)size);
                break;
            }
        }
        check(n->mode == m->f[i].mode, "%s: the mode of %s", what, paths[i]);
        ext2_put(&mnt, n);
    }
}

/** Run debugfs with the commands `script` on the volume in `path`. */
static void debugfs_run(const char *path, const char *script, int write)
{
    static char out[8192];
    const char *file = fix_path("script");
    const char *argv[] = {host_tool_path("debugfs"), "-f", file, path, 0, 0};
    void *f = fopen(file, "wb");

    if (write) {
        argv[4] = path;
        argv[3] = "-w";
    }
    if (!f || fwrite(script, 1, strlen(script), f) != strlen(script) || fclose(f) != 0 ||
        host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext2_attrs_hosttest: debugfs failed: %s\n", out);
        exit(1);
    }
}

/** The file of name `key` of file `f` for debugfs to read or to write. */
static const char *value_path(int f, int key)
{
    static char path[4][200];
    static int at;

    at = (at + 1) % 4;
    snprintf(path[at], sizeof(path[at]), "%s/v%d.%d", fix_dir(), f, key);
    return path[at];
}

/** Give the entries without a name in the ACL `v` of getxattr the number that
 * Linux gives them, where debugfs has 0. */
static void acl_ids_same(uint8_t *v)
{
    uint32_t at;

    for (at = 4; at < ACL_XATTR; at += 8) {
        if (rd16(v + at) != 2) {
            wr32(v + at + 4, 0xFFFFFFFFu);
        }
    }
}

/** Read every attribute that `m` has with debugfs, which checks the hashes of a
 * block's entries, on the volume `v`. */
static void debugfs_is(uint8_t *v, const struct model *m, const char *what)
{
    static char script[FILES * KEYS * 500];
    static uint8_t want[8192];
    const char *path = fix_path("read.img");
    uint64_t bytes;
    int i, k, len = 0;

    file_write(path, v, disk_bytes);
    for (i = 0; i < FILES; i++) {
        for (k = 0; k < KEYS; k++) {
            if (m->f[i].a[k].place) {
                len += snprintf(script + len, sizeof(script) - (unsigned long)len,
                                "ea_get -f %s /%s %s\n", value_path(i, k), paths[i], keys[k].full);
            }
        }
    }
    script[len] = 0;
    debugfs_run(path, script, 0);
    for (i = 0; i < FILES; i++) {
        for (k = 0; k < KEYS; k++) {
            const struct attr *a = &m->f[i].a[k];
            uint8_t *got;
            uint32_t size;

            if (!a->place) {
                continue;
            }
            size = value_fill(k, a, 0, want);
            got = file_read(value_path(i, k), &bytes);
            if (k >= K_ACCESS && bytes == size) {
                acl_ids_same(got);
            }
            check(bytes == size && memcmp(got, want, size) == 0,
                  "%s: debugfs reads %u bytes of %s of %s", what, (unsigned)bytes, keys[k].full,
                  paths[i]);
            free(got);
            remove(value_path(i, k));
        }
    }
}

/* ---- the volumes ---- */

/* What debugfs writes into a new volume, and its length. */
static char script[4096];
static int script_len;

/** Add a line to the script. */
static void script_add(const char *fmt, ...)
{
    __builtin_va_list ap;

    __builtin_va_start(ap, fmt);
    script_len +=
        vsnprintf(script + script_len, sizeof(script) - (unsigned long)script_len, fmt, ap);
    __builtin_va_end(ap);
}

/** Give file `f` of `m` the attribute `key`, for the script to write. */
static void given(struct model *m, int f, int key, uint32_t size, uint32_t seed)
{
    static uint8_t value[8192];
    struct attr *a = &m->f[f].a[key];
    const char *path = value_path(f, key);
    void *file = fopen(path, "wb");

    a->size = key >= K_ACCESS ? ACL_DISK : size;
    a->seed = seed;
    a->place = place_for(&m->f[f], key, a->size, 1);
    size = value_fill(key, a, 0, value);
    if (!file || fwrite(value, 1, size, file) != size || fclose(file) != 0) {
        printf("ext2_attrs_hosttest: %s was not written\n", path);
        exit(1);
    }
    script_add("ea_set -f %s /%s %s\n", path, paths[f], keys[key].full);
    if (key == K_ACCESS) {
        m->f[f].mode = acl_mode(m->f[f].mode, seed);
        script_add("sif /%s mode 0%o\n", paths[f], (unsigned)m->f[f].mode);
    }
}

/** The number of `name` in the root directory of the volume `v`. */
static uint32_t root_name(uint8_t *v, const char *name)
{
    uint32_t bs = v_block(v), at, i;
    uint8_t *slot = v_inode(v, EXT2_ROOT_INO);

    for (i = 0; i < rd32(slot + 4) / bs; i++) {
        const uint8_t *b = v + (uint64_t)rd32(v_pointer(v, slot, i)) * bs;

        for (at = 0; at < bs; at += rd16(b + at + 4)) {
            if (rd32(b + at) != 0 && b[at + 6] == strlen(name) &&
                memcmp(b + at + 8, name, strlen(name)) == 0) {
                return rd32(b + at);
            }
        }
    }
    printf("ext2_attrs_hosttest: the volume has no %s\n", name);
    exit(1);
}

/* Whether the block that two files have together holds their ACL too, which has
 * no room inside beside another attribute. */
static int acl_shared;

/** A volume of `mib` MiB with blocks of `block` bytes whose attributes debugfs
 * wrote, and what its files have into `*m`. The feature `ext_attr` is named,
 * since not every mke2fs.conf gives it, and without it debugfs writes no
 * attribute and reports nothing. A volume that is not as `*m` says ends the
 * test, whose rows would all fail on it. */
static uint8_t *base_make(int block, int mib, struct model *m)
{
    static const struct model none;
    uint8_t *v = volume_make(block, "ext_attr,^orphan_file", 0, mib);
    const char *path = fix_path("base.img");
    uint8_t *slot, *twin;
    uint64_t bytes;
    int i;

    *m = none;
    script_len = 0;
    room_inside = rd16(v + SB + 88) > 128 ? 88 : 0;
    room_outside = (uint32_t)block - 36;
    for (i = 0; i < FILES; i++) {
        m->f[i].ino = root_name(v, paths[i]);
        m->f[i].mode = rd16(v_inode(v, m->f[i].ino));
    }
    given(m, GIVEN, K_A, 5, 1);
    given(m, GIVEN, K_ACCESS, 0, 045647);
    given(m, GIVEN, K_DOS, 300, 2);
    given(m, GIVEN, K_LONGER, 7, 3);
    given(m, CLOSED, K_ACCESS, 0, 045647);
    given(m, DIRECTORY, K_DEFAULT, 0, 057537);
    given(m, DIRECTORY, K_B, 3, 4);
    given(m, SHARER, K_B, 300, 5);
    given(m, SHARER, K_SECURITY, 90, 6);
    if (acl_shared) {
        given(m, SHARER, K_A, 60, 7);
        given(m, SHARER, K_ACCESS, 0, 045647);
    }
    file_write(path, v, disk_bytes);
    debugfs_run(path, script, 1);
    free(v);
    v = file_read(path, &bytes);
    /* A second file with the block of the first, as Linux shares them. */
    slot = v_inode(v, m->f[SHARER].ino);
    twin = v_inode(v, m->f[OTHER].ino);
    memcpy(twin + 104, slot + 104, 4);
    if (acl_shared) {
        memcpy(twin, slot, 2);
        memcpy(twin + 128, slot + 128, 128);
        m->f[OTHER].mode = m->f[SHARER].mode;
    }
    wr32(twin + 28, rd32(twin + 28) + (uint32_t)block / 512);
    wr32(v + (uint64_t)rd32(slot + 104) * (uint32_t)block + 4, 2);
    memcpy(m->f[OTHER].a, m->f[SHARER].a, sizeof(m->f[OTHER].a));
    if (!volume_is(v, m, "the volume", "as debugfs wrote it") || !sound(v, "the volume")) {
        printf("ext2_attrs_hosttest: the volume of blocks of %d is not what the rows begin with\n",
               block);
        exit(1);
    }
    return v;
}

/** Make the tree the volumes begin with. */
static void tree_files(void)
{
    char path[300];
    int i, rc = mkdir(fix_path("tree"), 0755);

    memset(long_name, 'l', sizeof(long_name) - 1);
    memset(longer_name, 'm', sizeof(longer_name) - 1);
    memcpy(long_name, "user.", 5);
    memcpy(longer_name, "user.", 5);
    for (i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "%s/%s", fix_path("tree"), paths[i]);
        if (i == DIRECTORY) {
            rc |= mkdir(path, 0755);
        } else {
            void *f = fopen(path, "wb");

            rc |= !f || fwrite("text", 1, 4, f) != 4 || fclose(f) != 0;
        }
    }
    if (rc != 0) {
        printf("ext2_attrs_hosttest: the tree was not made\n");
        exit(1);
    }
}

/* The nodes of the files while a row keeps them open, so that what the driver
 * has in memory is not read again from the volume. */
static struct ext2_node *held[FILES];

/** Open the files of `m`, or close them for 0. */
static void files_hold(const struct model *m)
{
    int i;

    for (i = 0; i < FILES; i++) {
        if (held[i]) {
            ext2_put(&mnt, held[i]);
        }
        held[i] = m ? node_of(m, i) : 0;
    }
}

/** Mount `v`, on a volume with a journal when `logged`, with its ACLs. */
static void base_mount(const uint8_t *v, int logged, const char *what)
{
    int rc = volume_mount(v, 1);

    check(rc == 0 && mnt.sb_posixacl, "%s: the mount: %d", what, rc);
    if (!logged) {
        ext2_journal_model(em, 0);
    }
}

/* ---- the rows ---- */

#define FIRST 4

struct row {
    const char *what;
    struct op first[FIRST];
    struct op o;
    int handles; /* 0 for a change that changes nothing */
};

static const struct row rows[] = {
    {"a first value, inside", {{0}}, {O_SET, PLAIN, K_A, 5, 9, 0}, 1},
    {"an empty value", {{0}}, {O_SET, PLAIN, K_TRUSTED, 0, 0, 1}, 1},
    {"a first value, outside", {{0}}, {O_SET, PLAIN, K_A, 200, 9, 0}, 1},
    {"the last byte inside", {{0}}, {O_SET, PLAIN, K_A, 68, 9, 0}, 1},
    {"one byte more", {{0}}, {O_SET, PLAIN, K_A, 69, 9, 0}, 1},
    {"another value inside", {{O_SET, PLAIN, K_A, 5, 9, 0}}, {O_SET, PLAIN, K_B, 20, 8, 0}, 1},
    {"another value outside", {{O_SET, PLAIN, K_A, 200, 9, 0}}, {O_SET, PLAIN, K_B, 300, 8, 0}, 1},
    {"a value outside beside one inside",
     {{O_SET, PLAIN, K_A, 60, 9, 0}},
     {O_SET, PLAIN, K_B, 30, 8, 0},
     1},
    {"a change inside", {{O_SET, PLAIN, K_A, 5, 9, 0}}, {O_SET, PLAIN, K_A, 30, 8, 2}, 1},
    {"a change outside", {{O_SET, PLAIN, K_A, 200, 9, 0}}, {O_SET, PLAIN, K_A, 200, 8, 2}, 1},
    {"a move out", {{O_SET, PLAIN, K_A, 5, 9, 0}}, {O_SET, PLAIN, K_A, 200, 8, 0}, 1},
    {"a move out of two",
     {{O_SET, PLAIN, K_A, 5, 9, 0}, {O_SET, PLAIN, K_B, 5, 7, 0}, {O_SET, PLAIN, K_DOS, 99, 7, 0}},
     {O_SET, PLAIN, K_A, 200, 8, 0},
     1},
    {"a move in", {{O_SET, PLAIN, K_A, 200, 9, 0}}, {O_SET, PLAIN, K_A, 5, 8, 0}, 1},
    {"a move in of one of two",
     {{O_SET, PLAIN, K_A, 200, 9, 0}, {O_SET, PLAIN, K_B, 300, 7, 0}},
     {O_SET, PLAIN, K_A, 5, 8, 0},
     1},
    {"the same value again", {{O_SET, PLAIN, K_A, 200, 9, 0}}, {O_SET, PLAIN, K_A, 200, 9, 0}, 0},
    {"a removal inside", {{O_SET, PLAIN, K_A, 5, 9, 0}}, {O_REMOVE, PLAIN, K_A, 0, 0, 0}, 1},
    {"a removal of one of two inside",
     {{O_SET, PLAIN, K_A, 5, 9, 0}, {O_SET, PLAIN, K_B, 5, 7, 0}},
     {O_REMOVE, PLAIN, K_A, 0, 0, 0},
     1},
    {"a removal outside", {{O_SET, PLAIN, K_A, 200, 9, 0}}, {O_REMOVE, PLAIN, K_A, 0, 0, 0}, 1},
    {"a removal of one of two outside",
     {{O_SET, PLAIN, K_A, 200, 9, 0}, {O_SET, PLAIN, K_B, 300, 7, 0}},
     {O_REMOVE, PLAIN, K_B, 0, 0, 0},
     1},
    {"a change of a block that two files have", {{0}}, {O_SET, SHARER, K_B, 299, 7, 0}, 1},
    {"a removal from it", {{0}}, {O_REMOVE, SHARER, K_SECURITY, 0, 0, 0}, 1},
    {"a move in from it", {{0}}, {O_SET, OTHER, K_SECURITY, 30, 7, 0}, 1},
    {"the end of a file's part of it",
     {{O_REMOVE, SHARER, K_SECURITY, 0, 0, 0}, {O_SET, OTHER, K_B, 5, 7, 0}},
     {O_REMOVE, OTHER, K_SECURITY, 0, 0, 0},
     1},
    {"the end of the last file's part",
     {{O_SET, OTHER, K_B, 5, 7, 0}, {O_REMOVE, OTHER, K_SECURITY, 0, 0, 0}},
     {O_REMOVE, SHARER, K_B, 0, 0, 0},
     1},
    {"an ACL inside", {{0}}, {O_SET, PLAIN, K_ACCESS, 0, 025467, 0}, 1},
    {"an ACL outside", {{O_SET, PLAIN, K_A, 60, 9, 0}}, {O_SET, PLAIN, K_ACCESS, 0, 025467, 0}, 1},
    {"a default ACL beside another", {{0}}, {O_SET, DIRECTORY, K_ACCESS, 0, 025467, 0}, 1},
    {"a change of the mode with an ACL inside", {{0}}, {O_CHMOD, GIVEN, 0, 0, 0640, 0}, 1},
    {"a change of the mode with one outside",
     {{O_SET, PLAIN, K_A, 60, 9, 0}, {O_SET, PLAIN, K_ACCESS, 0, 025467, 0}},
     {O_CHMOD, PLAIN, 0, 0, 0711, 0},
     1},
    {"a removal of an ACL", {{0}}, {O_REMOVE, GIVEN, K_ACCESS, 0, 0, 0}, 1},
    {"a change among attributes in both places", {{0}}, {O_SET, GIVEN, K_DOS, 4, 7, 0}, 1},
    {"a change of what debugfs put inside", {{0}}, {O_SET, DIRECTORY, K_B, 20, 7, 0}, 1},
    {"a removal of it", {{0}}, {O_REMOVE, DIRECTORY, K_B, 0, 0, 0}, 1},
    {"a move of it into a first block", {{0}}, {O_SET, DIRECTORY, K_B, 200, 7, 0}, 1},
    {"a move out into a block that is there", {{0}}, {O_SET, GIVEN, K_A, 200, 7, 0}, 1},
};

#define ROWS ((int)(sizeof(rows) / sizeof(rows[0])))

/** Make the changes that come before that of `r` on the mounted volume. */
static void row_begin(struct model *m, const struct row *r)
{
    struct model after;
    int i, want, rc;

    for (i = 0; i < FIRST && r->first[i].what != O_NONE; i++) {
        rc = change_make(m, &r->first[i], &want, &after);
        check(rc == 0 && want == 0, "%s: its change %d first: %d", r->what, i, rc);
    }
}

/** Judge the copies made at the ends of handles: each has all of `m`, and is
 * sound after a mount. */
static void shots_judge(const struct model *m, const char *what)
{
    int i;

    for (i = 0; i < shot_count; i++) {
        (void)volume_is(shots[i].bytes, m, what, "after a stop");
        recovered(shots[i].bytes, what);
    }
    shots_clear();
}

/** Run row `r` on the volume `made`, which has `first`: one handle, the whole
 * change at its end, and no block changed outside it. */
static void row_run(const uint8_t *made, const struct model *first, const struct row *r, int strict)
{
    struct model m = *first, after;
    int want, rc;

    base_mount(made, 1, r->what);
    files_hold(&m);
    row_begin(&m, r);
    mnt.flags |= strict ? VFS_MS_DIRSYNC : 0;
    tx_watch = disk_copy();
    tx_loose = tx_waits = tx_ended = tx_noted = 0;
    clock_now++;
    shots_of = 1;
    rc = change_make(&m, &r->o, &want, &after);
    shots_of = 0;
    check(rc == 0 && want == 0, "%s: %d, not %d", r->what, rc, want);
    check(tx_ended == r->handles, "%s: %d handles", r->what, tx_ended);
    check(tx_waits == strict, "%s: %d waits", r->what, tx_waits);
    check(!tx_noted == !r->handles && (held[r->o.f]->ctime.sec == clock_now) == r->handles,
          "%s: %d notes of the handle, or no change time", r->what, tx_noted);
    check(tx_loose == 0, "%s: %d blocks changed outside a handle", r->what, tx_loose);
    free(tx_watch);
    tx_watch = 0;
    driver_is(&m, r->what);
    check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", r->what, records);
    files_hold(0);
    volume_unmount();
    (void)volume_is(disk, &m, r->what, "after the unmount");
    (void)sound(disk, r->what);
    debugfs_is(disk, &m, r->what);
    shots_judge(&after, r->what);
}

/** The size of a volume of blocks of `block` bytes, in MiB. */
static int mib_of(int block)
{
    return block == 1024 ? 3 : 10;
}

/** Every row on blocks of 1 KiB, or with `strict` on a mount that commits at
 * once. */
static void rows_run(int block, int strict)
{
    struct model first;
    uint8_t *made = base_make(block, mib_of(block), &first);
    int i;

    for (i = 0; i < ROWS; i++) {
        row_run(made, &first, &rows[i], strict);
    }
    free(made);
}

/** The changes, one each. */
static void rows_rows(void)
{
    rows_run(1024, 0);
    rows_run(4096, 0);
}

/** The changes on a mount of `dirsync`. */
static void strict_rows(void)
{
    rows_run(1024, 1);
}

/* ---- a load ---- */

static uint32_t dice;

/** The next number of the load below `n`. */
static int roll(int n)
{
    dice = dice * 1103515245u + 12345u;
    return (int)((dice >> 16) % (uint32_t)n);
}

/** A change for the load, of any file, name and size. */
static struct op op_roll(void)
{
    static const uint32_t sizes[] = {0,  1,  3,  4,   5,   17,  28,   40,   44,   60,  68,
                                     69, 88, 99, 300, 600, 900, 1100, 3000, 3500, 4200};
    struct op o = {O_SET, 0, 0, 0, 0, 0};
    int kind = roll(10);

    o.f = roll(FILES);
    o.key = roll(o.f == DIRECTORY ? KEYS : KEYS - 1);
    o.size = sizes[roll(sizeof(sizes) / sizeof(sizes[0]))];
    o.seed = (uint32_t)roll(4);
    if (o.key >= K_ACCESS) {
        o.seed = (uint32_t)roll(32768);
    } else {
        o.flags = roll(6) < 3 ? 0 : 1 + roll(2);
    }
    if (kind == 0) {
        o.what = O_CHMOD;
        o.key = 0;
        o.seed = (uint32_t)roll(512);
    } else if (kind <= 4) {
        o.what = O_REMOVE;
        o.flags = 0;
    }
    return o;
}

/** Two hundred changes from `seed` on the volume `made`, each answered as the
 * test's own files answer it, and compared after a stop at the end of each
 * handle; without a journal, with what the disk has when the change returns. */
static void load_run(const uint8_t *made, const struct model *first, uint32_t seed, int logged)
{
    static struct model at[SHOTS];
    struct model m = *first, after;
    char what[60];
    int i, want, rc, before;

    dice = seed;
    base_mount(made, logged, "a load");
    files_hold(seed % 2 ? &m : 0);
    shots_of = logged ? 1 : 0;
    for (i = 0; i < 200; i++) {
        struct op o = op_roll();

        snprintf(what, sizeof(what), "load %u, change %d of %s", (unsigned)seed, i, paths[o.f]);
        before = shot_count;
        rc = change_make(&m, &o, &want, &after);
        check(rc == want, "%s: %d, not %d", what, rc, want);
        if (rc != want) {
            break;
        }
        for (; before < shot_count; before++) {
            at[before] = m;
        }
        if (!logged && (o.what == O_CHMOD || o.key == K_ACCESS)) {
            bcache_sync(&dev); /* the mode waits for a sync, as on Linux */
        }
        if (!logged && !volume_is(disk, &m, what, "on the disk as it returns")) {
            break;
        }
        if (i % 20 == 0) {
            driver_is(&m, what);
        }
    }
    shots_of = 0;
    driver_is(&m, what);
    check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", what, records);
    files_hold(0);
    volume_unmount();
    (void)volume_is(disk, &m, what, "after the unmount");
    (void)sound(disk, what);
    debugfs_is(disk, &m, what);
    for (i = 0; i < shot_count; i++) {
        (void)volume_is(shots[i].bytes, &at[i], what, "after a stop");
        if (i % 4 == 0) {
            recovered(shots[i].bytes, what);
        }
    }
    shots_clear();
}

/** Loads from the seeds `from` up to `to`. */
static void loads_run(int block, uint32_t from, uint32_t to, int logged)
{
    struct model first;
    uint8_t *made = base_make(block, mib_of(block), &first);

    for (; from < to; from++) {
        load_run(made, &first, from, logged);
    }
    free(made);
}

/** Eight loads on blocks of 1 KiB. */
static void load_rows(void)
{
    loads_run(1024, 1, 9, 1);
}

/** Four on blocks of 4 KiB. */
static void load4_rows(void)
{
    loads_run(4096, 9, 13, 1);
}

/** The same without a journal, where a value goes to the block unless its name
 * is inside already. */
static void plain_rows(void)
{
    loads_run(1024, 20, 28, 0);
    loads_run(4096, 28, 34, 0);
}

/** Whether each attribute of the mounted volume, and each mode, is as in `a` or
 * as in `b`. */
static int either_is(const struct model *a, const struct model *b, const char *what)
{
    static uint8_t want[8192], got[8192];
    int i, k, all = 1;

    for (i = 0; i < FILES; i++) {
        struct ext2_node *n = node_of(a, i);

        all &= n->mode == a->f[i].mode || n->mode == b->f[i].mode;
        for (k = 0; k < KEYS; k++) {
            struct vfs_xattr get = {VFS_XATTR_GET, keys[k].full, got, sizeof(got), 0};
            const struct attr *was = &a->f[i].a[k], *is = &b->f[i].a[k];
            int rc = OPS->xattr(&mnt, n, &get);
            int ok = rc == -ENODATA && (!was->place || !is->place);

            ok |= was->place && rc == (int)value_fill(k, was, 0, want) &&
                  memcmp(got, want, (uint32_t)rc) == 0;
            ok |= is->place && rc == (int)value_fill(k, is, 0, want) &&
                  memcmp(got, want, (uint32_t)rc) == 0;
            check(ok, "%s: %s of %s is neither as before nor as after: %d", what, keys[k].full,
                  paths[i], rc);
            all &= ok;
        }
        ext2_put(&mnt, n);
    }
    return all;
}

/** Whether every fault in the words `said` of `e2fsck -fn` loses no more than
 * room: a wrong count of free blocks, a block taken that no file has, or an
 * attribute block with a count above that of its files. */
static int only_room(const char *said)
{
    const char *at, *line;
    unsigned block, has, should;

    for (at = said; (at = strstr(at, "? no")) != 0; at += 4) {
        const char *taken_by = "Block bitmap differences:  -";

        for (line = at; line > said && !(line[-1] == '\n' && at - line > 5); line--) {
        }
        if (strncmp(line, "Free blocks count wrong", 23) != 0 &&
            strncmp(line, taken_by, strlen(taken_by)) != 0 &&
            (sscanf(line, "Extended attribute block %u has reference count %u, should be %u",
                    &block, &has, &should) != 3 ||
             has < should)) {
            return 0;
        }
    }
    return 1;
}

/** Stop the change of row `r`, on a volume without a journal, after each write
 * of the disk, and with `each` have every write to the cache there at once: all
 * attributes are the old or the new ones, and no fault loses more than room. */
static void cut_run(const uint8_t *made, const struct model *first, const struct row *r, int each)
{
    struct model was = *first, m, after;
    char what[120], said[4096];
    int i, want, rc;

    base_mount(made, 0, r->what);
    row_begin(&was, r);
    bcache_sync(&dev);
    m = was;
    shots_written = 1;
    flushed = each;
    rc = change_make(&m, &r->o, &want, &after);
    shots_written = flushed = 0;
    check(rc == 0 && want == 0 && shot_count > 0 && shot_count < SHOTS, "%s: %d, %d writes",
          r->what, rc, shot_count);
    volume_unmount();
    for (i = 0; i < shot_count; i++) {
        snprintf(what, sizeof(what), "%s, a stop after write %d", r->what, i + 1);
        base_mount(shots[i].bytes, 0, what);
        (void)either_is(&was, &m, what);
        check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", what, records);
        volume_unmount();
        shots[i].bytes[SB + 92] |= HAS_JOURNAL; /* the volume has one, unused here */
        (void)fsck(shots[i].bytes, "-fn", said, sizeof(said), 0);
        check(only_room(said), "%s: e2fsck: %.300s", what, said);
        rc = fsck(shots[i].bytes, "-fy", said, sizeof(said), 1);
        check(rc <= 1, "%s: e2fsck -fy: %d: %.120s", what, rc, said);
        base_mount(shots[i].bytes, 0, what);
        (void)either_is(&was, &m, what);
        volume_unmount();
    }
    shots_clear();
}

/** Every row without a journal, cut at every write. */
static void cuts_rows(void)
{
    struct model first;
    uint8_t *made = base_make(1024, mib_of(1024), &first);
    int i;

    for (i = 0; i < ROWS; i++) {
        cut_run(made, &first, &rows[i], 0);
        cut_run(made, &first, &rows[i], 1);
    }
    free(made);
}

/** The same on inodes of 128 bytes, which have no room inside. */
static void small_rows(void)
{
    inode_bytes = 128;
    loads_run(1024, 40, 44, 1);
    loads_run(1024, 44, 46, 0);
    inode_bytes = 256;
}

/* ---- faults ---- */

/** Run row `r` with number `at` of what `kind` says refused to its change: the
 * attributes are as they were or as they should be, and e2fsck finds nothing
 * wrong. How many of them the change asked for. */
static long fault_run(const uint8_t *made, const struct model *first, const struct row *r, int kind,
                      long at)
{
    static const char *const kinds[] = {"", "allocation", "read", "leave"};
    struct model m = *first, after;
    char what[120], said[4096];
    long asked;
    int want, rc, damage, i;

    snprintf(what, sizeof(what), "%s, %s %ld refused", r->what, kinds[kind], at);
    base_mount(made, 1, what);
    row_begin(&m, r);
    fault = kind;
    fault_at = at;
    shots_of = 1;
    rc = change_make(&m, &r->o, &want, &after);
    shots_of = 0;
    fault = F_NONE;
    asked = fault_asked;
    check(asked > at ? rc == 0 || rc == -ENOMEM || rc == -EIO : rc == 0, "%s: %d", what, rc);
    if (r->o.what == O_CHMOD && rc != 0) {
        m.f[r->o.f].mode = after.f[r->o.f].mode; /* the mode stays changed, as Linux leaves it */
    }
    driver_is(&m, what);
    damage = em->state & EXT2_ERROR_FS;
    check(!damage || kind == F_READ, "%s: damage was reported: %.160s", what, records);
    volume_unmount();
    for (i = 0; i < shot_count; i++) {
        (void)volume_is(shots[i].bytes, &m, what, "at the end of a handle");
        if (!damage) {
            recovered(shots[i].bytes, what);
        }
    }
    shots_clear();
    if (damage) {
        rc = fsck(disk, "-fy", said, sizeof(said), 1);
        check(rc <= 1, "%s: e2fsck: %d: %.120s", what, rc, said);
    } else {
        (void)sound(disk, what);
    }
    (void)volume_is(disk, &m, what, "after the unmount");
    return asked;
}

/** Each change with each of what `kind` says refused, one in a run. */
static void faults_run(int block, int kind)
{
    struct model first;
    uint8_t *made = base_make(block, mib_of(block), &first);
    long at;
    int i;

    for (i = 0; i < ROWS; i++) {
        for (at = 0; fault_run(made, &first, &rows[i], kind, at) > at; at++) {
        }
    }
    free(made);
}

/** Every allocation refused, one in a run. */
static void heap_rows(void)
{
    faults_run(1024, F_HEAP);
}

/** Every read, where each block has a buffer of its own. */
static void reads_rows(void)
{
    faults_run(4096, F_READ);
}

/** Every leave to change a block, which a journal without memory refuses. */
static void leaves_rows(void)
{
    leaves_new = 1;
    faults_run(1024, F_LEAVE);
    leaves_new = 0;
}

/** Fill the mounted volume with a file, and with `held` take its last block
 * from it, which nobody gets before a commit. */
static void volume_fill(int held, const char *what)
{
    static uint8_t fill[1024];
    struct ext2_node *n;
    void *node = 0;
    uint64_t end = 0;
    int rc, got = 0;

    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->create(&mnt, mnt.root, "fill", 0600, &node);
    OPS->unlock_node(&mnt, mnt.root);
    n = node;
    if (n) {
        OPS->lock_node(&mnt, n);
        while ((got = OPS->write(&mnt, &n->file_handle, fill, sizeof(fill), end)) > 0) {
            end += (uint32_t)got;
        }
        tx_holds = held;
        rc = held ? OPS->truncate(&mnt, &n->file_handle, end - sizeof(fill), 1) : 0;
        OPS->unlock_node(&mnt, n);
        ext2_put(&mnt, n);
    }
    check(rc == 0 && got == -ENOSPC, "%s: the volume did not fill: %d", what, rc);
}

/** Make the change of row `r` on a full volume, or with `held` on one whose
 * only block waits for a commit. A change that needs a block, for which the
 * answer is 1, is refused, with everything as it was, or made after one wait;
 * any other is made at once. A mode changes without its ACL, as on Linux. */
static int full_run(const uint8_t *made, const struct model *first, const struct row *r, int held,
                    int needs)
{
    struct model m = *first, was, after;
    int want, rc, i;

    base_mount(made, 1, r->what);
    row_begin(&m, r);
    volume_fill(held, r->what);
    was = m;
    tx_waits = 0;
    shots_of = 1;
    rc = change_make(&m, &r->o, &want, &after);
    shots_of = tx_holds = 0;
    if (r->o.what == O_CHMOD) {
        was.f[r->o.f].mode = m.f[r->o.f].mode = after.f[r->o.f].mode;
    }
    check(held ? rc == 0 && tx_waits == needs : (rc == 0 || rc == -ENOSPC) && tx_waits == 0,
          "%s, %d blocks held back: %d after %d waits", r->what, held, rc, tx_waits);
    check(!(em->state & EXT2_ERROR_FS), "%s: damage: %.160s", r->what, records);
    driver_is(&m, r->what);
    volume_unmount();
    (void)volume_is(disk, &m, r->what, "on a full volume");
    (void)sound(disk, r->what);
    for (i = 0; i < shots_waited; i++) {
        (void)volume_is(shots[i].bytes, &was, r->what, "before the wait");
    }
    for (; i < shot_count; i++) {
        (void)volume_is(shots[i].bytes, &m, r->what, "after a stop");
        recovered(shots[i].bytes, r->what);
    }
    shots_clear();
    return rc != 0;
}

/** Changes on a volume without a free block, and with one that a commit gives
 * back. A block of its own changes in place; else the change takes one, and so
 * does a change of the mode whose ACL is in a block that two files have. */
static void full_rows(void)
{
    static const struct row mode = {"a change of the mode with an ACL that two files have",
                                    {{0}},
                                    {O_CHMOD, SHARER, 0, 0, 0711, 0},
                                    1};
    struct model first;
    uint8_t *made = base_make(1024, mib_of(1024), &first);
    int i, refused = 0;

    for (i = 0; i < ROWS; i++) {
        int needs = full_run(made, &first, &rows[i], 0, 0);

        (void)full_run(made, &first, &rows[i], 1, needs);
        refused += needs;
    }
    check(refused > 8 && refused < ROWS - 8, "%d changes needed a block", refused);
    free(made);
    acl_shared = 1;
    made = base_make(1024, mib_of(1024), &first);
    acl_shared = 0;
    check(full_run(made, &first, &mode, 0, 0) == 1, "the mode's change needed no block");
    (void)full_run(made, &first, &mode, 1, 1);
    free(made);
}

/** The first value on a volume without the feature `ext_attr`, whose handle
 * sets it: inside, and in a new block for one that two files have, the change
 * that touches most blocks. */
static void feature_rows(void)
{
    static const struct op ops[2] = {{O_SET, PLAIN, K_A, 5, 9, 0}, {O_SET, SHARER, K_B, 299, 7, 0}};
    struct model first;
    uint8_t *made = base_make(1024, mib_of(1024), &first);
    int i;

    made[SB + 92] &= (uint8_t)~8;
    for (i = 0; i < 2; i++) {
        struct model m = first, after;
        int want, rc;

        base_mount(made, 1, "the feature");
        shots_of = 1;
        rc = change_make(&m, &ops[i], &want, &after);
        shots_of = 0;
        check(rc == 0 && shot_count == 1 && (shots[0].bytes[SB + 92] & 8),
              "a change without the feature: %d", rc);
        check(shot_count == 1 && shots[0].used == (i ? 6 : 2), "it changed %u blocks",
              shot_count ? (unsigned)shots[0].used : 0);
        volume_unmount();
        shots_judge(&m, "a change without the feature");
    }
    free(made);
}

/* ---- what an ACL inside an inode does ---- */

/** The rights an ACL that another system wrote inside an inode gives, or takes:
 * the first look at the file must find it, and one under RCU must say that it
 * has to wait. */
static void rights_rows(void)
{
    struct model m, after;
    uint8_t *made = base_make(1024, mib_of(1024), &m);
    static const struct op first = {O_SET, PLAIN, K_ACCESS, 0, 077707, 0};
    struct op closed = {O_SET, 0, K_ACCESS, 0, 077707, 0}, gone = {O_REMOVE, 0, K_ACCESS, 0, 0, 0};
    struct ext2_node *n;
    int want, i;

    for (i = 0; i < 4; i++) {
        closed.f = gone.f = i < 2 ? GIVEN : CLOSED;
        check(m.f[gone.f].a[K_ACCESS].place == INSIDE, "the ACL of the row is not inside");
        base_mount(made, i % 2 == 0, "the rights");
        n = node_of(&m, gone.f);
        n->uid = 5; /* the file is another user's than the caller's */
        n->gid = 5;
        /* 045647: the user has 4, under the mask 5. */
        check(OPS->check_acl(&mnt, n, 4 | VFS_MAY_NOT_BLOCK, 0) == -ECHILD,
              "a look that may not wait passed by an ACL inside an inode");
        check(OPS->check_acl(&mnt, n, 4, 0) == 0 && OPS->check_acl(&mnt, n, 2, 0) == -EACCES &&
                  OPS->check_acl(&mnt, n, 1, 0) == -EACCES,
              "an ACL inside an inode does not hold");
        after = m;
        check(change_make(&after, &closed, &want, &after) == 0 &&
                  OPS->check_acl(&mnt, n, 4, 0) == -EACCES,
              "a new ACL inside an inode does not hold");
        after = m;
        check(change_make(&after, &gone, &want, &after) == 0 &&
                  OPS->check_acl(&mnt, n, 4, 0) == -EAGAIN &&
                  OPS->check_acl(&mnt, n, 4 | VFS_MAY_NOT_BLOCK, 0) == -EAGAIN,
              "an ACL holds after its removal");
        ext2_put(&mnt, n);
        n = node_of(&m, PLAIN);
        check(OPS->check_acl(&mnt, n, 4 | VFS_MAY_NOT_BLOCK, 0) == -EAGAIN,
              "a file without attributes is looked at twice");
        n->uid = 5;
        n->gid = 5;
        after = m;
        check(change_make(&after, &first, &want, &after) == 0 &&
                  OPS->check_acl(&mnt, n, 4, 0) == -EACCES,
              "the first ACL of a file that had none does not hold");
        ext2_put(&mnt, n);
        volume_unmount();
    }
    free(made);
}

/** A file and a directory made below a directory with a default ACL, which goes
 * inside their inodes. */
static void made_rows(void)
{
    struct model m;
    uint8_t *made = base_make(1024, mib_of(1024), &m);
    static uint8_t want[64], got[64];
    struct vfs_xattr get = {VFS_XATTR_GET, "system.posix_acl_access", got, sizeof(got), 0};
    struct ext2_node *d;
    void *node = 0;
    int rc, i;

    base_mount(made, 1, "a file made");
    d = node_of(&m, DIRECTORY);
    check(d->acl_absent == 0, "the directory has no ACL to give");
    shots_of = 1;
    OPS->lock_node(&mnt, d);
    rc = OPS->create(&mnt, d, "made", 0666, &node);
    check(rc == 0, "a file is not made: %d", rc);
    rc = OPS->mkdir(&mnt, d, "below", 0777);
    OPS->unlock_node(&mnt, d);
    shots_of = 0;
    check(rc == 0, "a directory is not made: %d", rc);
    if (node) {
        struct ext2_node *n = node;

        /* 057537 for a mode of 0666: the owner 6, the mask 6, the others 4. */
        (void)acl_fill((057537u & 00770u) | 6 | 6 << 9 | 4 << 12, 0, want);
        rc = OPS->xattr(&mnt, n, &get);
        check(rc == ACL_XATTR && memcmp(want, got, ACL_XATTR) == 0, "its ACL: %d", rc);
        check(n->attrs_inside && !n->file_acl && (n->mode & 0777) == 0664, "its place, mode %o",
              (unsigned)n->mode);
        ext2_put(&mnt, n);
    }
    ext2_put(&mnt, d);
    volume_unmount();
    (void)sound(disk, "files made");
    for (i = 0; i < shot_count; i++) {
        recovered(shots[i].bytes, "files made");
    }
    shots_clear();
    free(made);
}

/** Bytes behind the fields that no driver writes: every call is refused, the
 * ACL among them, the damage is reported, and nothing is written. */
static void damage_rows(void)
{
    static const struct {
        uint32_t at; /* from the magic number */
        uint8_t v;
        const char *what;
    } bad[] = {{4, 255, "a name past the end"},   {6, 90, "a value past the end"},
               {8, 1, "a value in an inode"},     {12, 89, "a value too long"},
               {15, 255, "a value longer still"}, {6, 4, "a value over the names"},
               {6, 60, "a value over another"},   {5, 0, "an entry of no name space"},
               {20, 0, "a zero in a name"}};
    struct model m;
    uint8_t *made = base_make(1024, mib_of(1024), &m);
    unsigned i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        static uint8_t got[64];
        static const struct op set = {O_SET, GIVEN, K_B, 1, 1, 0};
        struct vfs_xattr get = {VFS_XATTR_GET, "user.zz", got, sizeof(got), 0};
        uint8_t *v = memory(disk_bytes), *slot;
        struct ext2_node *n;

        memcpy(v, made, disk_bytes);
        slot = v_inode(v, m.f[GIVEN].ino) + 160;
        slot[bad[i].at] = bad[i].v;
        base_mount(v, 1, bad[i].what);
        n = node_of(&m, GIVEN);
        n->uid = 5;
        check(OPS->check_acl(&mnt, n, 4, 0) == -EIO, "%s: the ACL passed", bad[i].what);
        check(em->state & EXT2_ERROR_FS, "%s: it was not reported", bad[i].what);
        check(OPS->xattr(&mnt, n, &get) == -EIO, "%s: a read passed", bad[i].what);
        get.op = VFS_XATTR_LIST;
        check(OPS->xattr(&mnt, n, &get) == -EIO, "%s: a list passed", bad[i].what);
        check(driver_change(n, &set) == -EIO, "%s: a change passed", bad[i].what);
        ext2_put(&mnt, n);
        volume_unmount();
        check(memcmp(v_inode(disk, m.f[GIVEN].ino) + 160, slot, 96) == 0, "%s: it was written over",
              bad[i].what);
        free(v);
    }
    free(made);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"rows", rows_rows},     {"load", load_rows},     {"load4", load4_rows},
                  {"strict", strict_rows}, {"plain", plain_rows},   {"small", small_rows},
                  {"cuts", cuts_rows},     {"full", full_rows},     {"heap", heap_rows},
                  {"reads", reads_rows},   {"leaves", leaves_rows}, {"rights", rights_rows},
                  {"damage", damage_rows}, {"made", made_rows},     {"feature", feature_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    tree_files();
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
        printf("ext2_attrs_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext2_attrs_hosttest: pass\n");
    return 0;
}
