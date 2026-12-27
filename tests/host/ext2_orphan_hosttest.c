/*
 * ext2_orphan_hosttest.c: the orphans of rach2/sys/fs/ext2_orphan.c, on the
 * list and in the orphan file, at work and at a mount, under the ext2 driver on
 * volumes of ext3 that the host's mke2fs makes.
 *
 * host-tools: mke2fs debugfs e2fsck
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
 * host-deps: tests/host/compat/filemap_none.c
 * host-deps: tests/host/compat/jbd2_abort_host.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * The test has a model of the journal in place of ext2_tx.c: a handle counts
 * the blocks it changes against the room it asked for, and its end is a moment
 * at which the machine may stop, since a commit holds whole handles. At each
 * such moment the volume is copied. A reader of the test's own, which shares no
 * code with the driver, says which orphans the copy names, and they must be
 * those the test expects. A copy is then mounted, its orphans are ended, with a
 * stop after each handle there too, and `e2fsck -fn` must find nothing to say.
 * e2fsck also ends the orphans of some copies itself, as the judge of the
 * format.
 *
 * The groups run alone with --NAME-only: work, cuts, full, sums, list, file and
 * faults.
 * The test includes no hosted header, as ext2_hosttest.c does not.
 */
#include "ext2_volume_host.h"
#include "command_host.h"
#include "fixdir_host.h"

/* The files of the tree: small ones, one with an indirect block, a hole. And
 * the pieces of the wide one, 4 MiB apart, each with a pointer block to itself
 * for blocks of 1 KiB and of 4 KiB. */
#define FILES  24
#define PIECES 60

/** Make the wide file of the tree. */
static void tree_wide(void)
{
    void *f = fopen(fix_path("tree/wide"), "wb");
    int i, ok = f != 0;

    for (i = 0; ok && i < PIECES; i++) {
        ok = fseek(f, i * 4194304L, 0) == 0 && fwrite("piece", 1, 5, f) == 5;
    }
    if (!ok || fclose(f) != 0) {
        printf("ext2_orphan_hosttest: the wide file was not made\n");
        exit(1);
    }
}

/** Make the tree the volumes hold: FILES files and the wide one, `many` empty
 * ones, a link that fits its inode and a long one, a directory. */
static void tree_make(int many)
{
    static char bytes[200000];
    char path[256], target[200];
    int i;

    mkdir(fix_path("tree"), 0755);
    for (i = 0; i < (int)sizeof(bytes); i++) {
        bytes[i] = (char)('a' + i % 23);
    }
    for (i = 0; i < FILES + many; i++) {
        void *f;
        unsigned long size = i >= FILES ? 0 : i % 4 == 0 ? 5000 + i * 7 : i % 4 == 1 ? 100000 : i;

        snprintf(path, sizeof(path), "%s/%s%d", fix_path("tree"), i < FILES ? "f" : "m",
                 i < FILES ? i : i - FILES);
        f = fopen(path, "wb");
        if (!f || (i % 8 == 3 && i < FILES && fseek(f, 150000, 0) != 0) ||
            fwrite(bytes, 1, size, f) != size || fclose(f) != 0) {
            printf("ext2_orphan_hosttest: the tree was not made\n");
            exit(1);
        }
    }
    tree_wide();
    memset(target, 'x', sizeof(target));
    target[sizeof(target) - 1] = 0;
    snprintf(path, sizeof(path), "%s/slow", fix_path("tree"));
    i = symlink(target, path);
    snprintf(path, sizeof(path), "%s/fast", fix_path("tree"));
    i |= symlink("f0", path);
    snprintf(path, sizeof(path), "%s/dir", fix_path("tree"));
    if (i != 0 || mkdir(path, 0755) != 0) {
        printf("ext2_orphan_hosttest: the tree was not made\n");
        exit(1);
    }
}

/* ---- the files of a mounted volume ---- */

/* What a file is: as made, cut in half, or without a name and open. */
#define F_WHOLE 0
#define F_HALF  1
#define F_GONE  2
#define F_FREED 3

struct file {
    char name[16];
    struct ext2_node *n;
    int is;
};

/** Hold the file `name` of the root. */
static void file_hold(struct file *f, const char *name)
{
    void *node = 0;
    int rc = OPS->lookup(&mnt, mnt.root, name, &node);

    snprintf(f->name, sizeof(f->name), "%s", name);
    f->n = node;
    f->is = F_WHOLE;
    if (rc != 0) {
        printf("ext2_orphan_hosttest: %s was not found: %d\n", name, rc);
        exit(1);
    }
}

/** `ext2_orphan_add` of the file, whose table block the handle has or not: the
 * blocks it takes beside that one are at most EXT2_ORPHAN_ROOM. */
static int file_note(struct file *f)
{
    uint32_t used = tx.used;
    int rc = ext2_orphan_add(em, f->n);

    check(tx.used <= used + 1 + EXT2_ORPHAN_ROOM, "a note takes %u blocks", tx.used - used);
    return rc;
}

/** Take the last name of the open file, in one handle with its note, as
 * unlink(2) does. 0 or -errno. */
static int file_unlink(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 40, 0);
    ext2_node_lock(mnt.root);
    rc = OPS->unlink(&mnt, mnt.root, f->name);
    ext2_node_unlock(mnt.root);
    ext2_node_lock(f->n);
    if (rc == 0) {
        rc = file_note(f);
        if (ext2_inode_store(em, f->n) != 0) {
            rc = -EIO;
        }
    }
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    f->is = F_GONE;
    return rc;
}

/** Begin the truncation of a file to a third: its size and its note, in one
 * handle, its blocks as they are. 0 or -errno. */
static int file_halve(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 4, 0);
    ext2_node_lock(f->n);
    rc = file_note(f);
    if (rc == 0) {
        ext2_node_size_set(f->n, f->n->size / 3);
        f->is = F_HALF;
    }
    if (ext2_inode_store(em, f->n) != 0) {
        rc = -EIO;
    }
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    return rc;
}

/** Finish that truncation. 0 or -errno. */
static int file_cut(struct file *f)
{
    int rc;

    ext2_node_lock(f->n);
    rc = ext2_orphan_cut(em, f->n);
    ext2_node_unlock(f->n);
    f->is = rc == 0 && f->is == F_HALF ? F_WHOLE : f->is;
    return rc;
}

/** Store the inode, as a change of its times does. */
static int file_touch(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 2, 0);
    ext2_node_lock(f->n);
    ext2_stamp(f->n, T_ATIME);
    rc = ext2_inode_store(em, f->n);
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    return rc;
}

/** Close the file, which frees one without a name. */
static void file_close(struct file *f)
{
    ext2_put(&mnt, f->n);
    f->n = 0;
    f->is = f->is == F_GONE ? F_FREED : f->is;
}

/** Whether the volume in the cache names as orphans the `count` files' halved
 * and nameless ones, and no other; how many of them are listed goes to
 * `*listed`. */
static int named_right(struct file *files, int count, int *listed)
{
    static uint32_t out[600];
    int n, i, k, want = 0;

    bcache_sync(&dev);
    n = v_orphans(disk, out, 600, listed);
    for (i = 0; i < count; i++) {
        if (files[i].is != F_HALF && files[i].is != F_GONE) {
            continue;
        }
        want++;
        for (k = 0; k < n && out[k] != files[i].n->ino; k++) {
        }
        if (k == n) {
            return 0;
        }
    }
    return n == want && em->orphans.noted == (uint32_t)want;
}

/* ---- the groups ---- */

static uint32_t dice = 1;

/** The next number below `n` of a fixed series. */
static uint32_t roll(uint32_t n)
{
    dice = dice * 1103515245u + 12345u;
    return (dice >> 16) % n;
}

/** One random life of the files of `made`: notes made and taken back in any
 * order, the volume read after each step, and `judged` of the copies ended and
 * judged. */
static void work_run(const uint8_t *made, uint32_t seed, int judged, const char *what)
{
    struct file files[FILES];
    char name[16];
    int i, step, listed = 0, most = 0, rc;

    dice = seed;
    rc = volume_mount(made, 1);
    check(rc == 0 && em->orphans.noted == 0, "%s: a new volume has orphans", what);
    for (i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        file_hold(&files[i], name);
    }
    shots_of = 29;
    for (step = 0; step < 150; step++) {
        struct file *f = &files[roll(FILES)];
        uint32_t act = roll(8);

        rc = 0;
        if (f->is == F_FREED) {
            continue;
        }
        if (act < 2 && f->is != F_GONE) {
            rc = file_unlink(f);
        } else if (act < 4 && f->is == F_WHOLE) {
            rc = file_halve(f);
        } else if (act == 4 && f->is == F_HALF) {
            rc = file_cut(f);
        } else if (act == 5 && f->is == F_GONE) {
            file_close(f);
        } else {
            rc = file_touch(f);
        }
        check(rc == 0, "%s: step %d, act %d: %d", what, step, (int)act, rc);
        check(named_right(files, FILES, &listed), "%s: step %d, act %d: the volume names others",
              what, step, (int)act);
        most = listed > most ? listed : most;
    }
    shots_of = 0;
    check(rd32(disk + SB + 92) & 0x1000 ? most == 0 : most > 3, "%s: %d were listed at most", what,
          most);
    for (i = 0; i < FILES; i++) {
        if (files[i].is != F_FREED) {
            file_close(&files[i]);
        }
    }
    check(named_right(files, 0, &listed) == (em->orphans.noted == 0), "%s: at the end", what);
    volume_unmount();
    for (i = 0; i < judged && shot_count > 0; i++) {
        uint8_t *v = shots[roll((uint32_t)shot_count)].bytes;

        snprintf(records, sizeof(records), "%s", what);
        recovered(v, what);
    }
    shots_clear();
}

/** Notes made and taken back at work, on the list and in the file. */
static void work_rows(void)
{
    uint8_t *list = volume_make(4096, "^orphan_file", 0, 12), *file;
    uint32_t seed;

    for (seed = 1; seed <= 12; seed++) {
        work_run(list, seed, 5, "the list, 4 KiB");
    }
    free(list);
    file = volume_make(4096, "orphan_file", 2, 12);
    for (seed = 1; seed <= 12; seed++) {
        work_run(file, seed, 5, "the file, 4 KiB");
    }
    free(file);
    list = volume_make(1024, "^orphan_file", 0, 8);
    for (seed = 21; seed <= 24; seed++) {
        work_run(list, seed, 5, "the list, 1 KiB");
    }
    free(list);
    file = volume_make(1024, "orphan_file", 3, 8);
    for (seed = 21; seed <= 24; seed++) {
        work_run(file, seed, 5, "the file, 1 KiB");
    }
    free(file);
    check(data_told > 0, "no zeroed tail was given to a commit");
}

/** A copy of the volume `made` as a stop leaves it with a third of its files
 * without a name, a third cut in half, and the long link without a name. */
static uint8_t *volume_stopped(const uint8_t *made)
{
    struct file files[FILES + 1];
    char name[16];
    uint8_t *v;
    int i, listed, rc = volume_mount(made, 1);

    for (i = 0; i <= FILES; i++) {
        snprintf(name, sizeof(name), i < FILES ? "f%d" : "slow", i);
        file_hold(&files[i], name);
        if (i % 3 == 0) {
            rc |= file_unlink(&files[i]);
        } else if (i % 3 == 1) {
            rc |= file_halve(&files[i]);
        }
    }
    check(rc == 0 && named_right(files, FILES + 1, &listed), "a stopped volume was not made");
    v = disk_copy();
    for (i = 0; i <= FILES; i++) {
        file_close(&files[i]);
    }
    volume_unmount();
    return v;
}

/** The times `needle` is in `text`. */
static int count_of(const char *text, const char *needle)
{
    int n = 0;

    while ((text = strstr(text, needle)) != 0) {
        text += strlen(needle);
        n++;
    }
    return n;
}

/** The handles that end the orphans of the volume `v` as in `after`: one for
 * each, and another for a file with blocks to free. */
static int handles_of(uint8_t *v, uint8_t *after)
{
    uint32_t last = rd32(v + SB), ino;
    int n = 9 + 8;

    for (ino = 11; ino <= last; ino++) {
        n += v_taken(v, ino, 0) && rd32(v_inode(v, ino) + 28) != rd32(v_inode(after, ino) + 28);
    }
    return n;
}

/** The end of a truncation in a handle that its caller shares and that has no
 * room for it: refused, with nothing committed before the caller's own end, and
 * done by the next call. */
static void shared_row(const uint8_t *made)
{
    struct ext2_tx t;
    struct file f;
    int rc = volume_mount(made, 1), listed;

    file_hold(&f, "f7");
    (void)ext2_tx_begin(em, &t, 8, 2);
    rc |= file_halve(&f);
    tx_ended = tx_refused = 0;
    check(rc == 0 && file_cut(&f) == -EIO && tx_refused == 1 && tx_ended == 0,
          "a truncation in too small a handle: %d refused, %d ended", tx_refused, tx_ended);
    ext2_tx_end(&t);
    check(tx_ended == 1 && named_right(&f, 1, &listed), "its file lost its note");
    check(file_cut(&f) == 0 && named_right(&f, 1, &listed) && em->orphans.noted == 0,
          "the truncation again");
    file_close(&f);
    volume_unmount();
    (void)sound(disk, "a truncation in a shared handle");
}

/** Take a free block of the volume `v`, in its bitmap alone, for e2fsck to
 * count: its number. It is in the group `g` places before the last one. */
static uint32_t block_take(uint8_t *v, uint32_t g)
{
    uint32_t bs = v_block(v), first = rd32(v + SB + 20), per = rd32(v + SB + 32), i;
    uint8_t *map;

    g = (rd32(v + SB + 4) - first) / per - 1 - g;
    map = v + (uint64_t)rd32(v + (uint64_t)(first + 1) * bs + g * 32) * bs;
    for (i = 0; i < per && (map[i / 8] >> (i % 8) & 1); i++) {
    }
    if (i == per) {
        printf("ext2_orphan_hosttest: group %u is full\n", (unsigned)g);
        exit(1);
    }
    map[i / 8] |= (uint8_t)(1u << (i % 8));
    return first + g * per + i;
}

/** Spread the blocks of the file in `slot` over the last 30 groups of `v`, one
 * after the other, and give it the attribute block `b`, or none for 0. */
static void scatter(uint8_t *v, uint8_t *slot, uint32_t b)
{
    uint32_t bs = v_block(v), i, n = (rd32(slot + 4) + bs - 1) / bs;

    for (i = 0; i < n; i++) {
        uint32_t to = block_take(v, i % 30);

        memcpy(v + (uint64_t)to * bs, v + (uint64_t)rd32(v_pointer(v, slot, i)) * bs, bs);
        wr32(v_pointer(v, slot, i), to);
    }
    wr32(slot + 104, b);
}

/** An empty block of attributes that `refs` files share: its number. */
static uint32_t attributes(uint8_t *v, uint32_t refs)
{
    uint32_t b = block_take(v, 30);
    uint8_t *at = v + (uint64_t)b * v_block(v);

    memset(at, 0, v_block(v));
    wr32(at, 0xEA020000u);
    wr32(at + 4, refs);
    wr32(at + 8, 1);
    return b;
}

/** Files whose release takes more than one handle: the wide one, for its
 * pointer blocks, and with `spread`, on a volume of many groups, two whose
 * blocks lie in all of them, with a block of attributes each, one of these
 * shared with a third. Cut in half and freed, by a mount and at work, with a
 * stop after each handle. `metadata` is the number of pointer, attribute and
 * link blocks the two passes release. With `spread`, `features` names ext_attr,
 * without which e2fsck takes the blocks of attributes from the files. */
static void long_run(const char *features, int spread, const int metadata[2], const char *what)
{
    static const char *const names[] = {"wide", "f1", "f5", "f9", "slow"};
    static char said[16384];
    struct file f[5];
    uint8_t *made, *v;
    int i, listed, pass, rc, ended;

    group_blocks = spread ? 256 : 0;
    made = volume_make(spread ? 1024 : 4096, features, 2, 12);
    group_blocks = 0;
    if (spread) {
        uint32_t two = attributes(made, 2), ino[4];
        int kept = 1;

        for (i = 1; i <= 3; i++) {
            (void)volume_mount(made, 1);
            file_hold(&f[i], names[i]);
            ino[i] = f[i].n->ino;
            file_close(&f[i]);
            volume_unmount();
            scatter(made, v_inode(made, ino[i]), i == 1 ? attributes(made, 1) : two);
        }
        rc = fsck(made, "-fy", said, sizeof(said), 1);
        for (i = 1; i <= 3; i++) {
            kept &= rd32(v_inode(made, ino[i]) + 104) != 0;
        }
        check(rc <= 1 && kept && sound(made, what), "%s: the volume was not made: %d, %s", what, rc,
              kept ? "with its attributes" : "e2fsck took its attributes");
    }
    for (pass = 0; pass < 2; pass++) {
        rc = volume_mount(made, 1);
        for (i = 0; i < 5; i++) {
            file_hold(&f[i], names[i]);
        }
        rc |= pass ? file_unlink(&f[0]) : file_halve(&f[0]);
        rc |= file_unlink(&f[1]) | file_halve(&f[2]) | file_unlink(&f[3]) | file_unlink(&f[4]);
        check(rc == 0 && named_right(f, 5, &listed), "%s: the notes", what);
        v = disk_copy();
        tx_ended = tx_forgot = 0;
        shots_of = 1;
        rc = pass ? 0 : file_cut(&f[0]);
        rc |= file_cut(&f[2]);
        for (i = 0; i < 5; i++) {
            file_close(&f[i]);
        }
        check(rc == 0 && em->orphans.noted == 0, "%s: the end at work: %d", what, rc);
        check(tx_ended > 2 * 5 && tx_forgot == metadata[pass],
              "%s: %d handles and %d blocks forgotten at work", what, tx_ended, tx_forgot);
        ended = tx_ended;
        volume_unmount();
        (void)sound(disk, what);
        recovered(v, what);
        shots_of = 0;
        check(tx_ended == 2 * ended && tx_forgot == 2 * metadata[pass],
              "%s: %d handles and %d blocks forgotten with the mount's", what, tx_ended, tx_forgot);
        for (i = 0; i < shot_count; i++) {
            recovered(shots[i].bytes, what);
        }
        shots_clear();
        free(v);
    }
    free(made);
}

/** The same files freed on a volume without a journal, where a release has no
 * handles and keeps some bits for later. */
static void plain_row(void)
{
    static const char *const names[] = {"wide", "f1", "f3", "f4", "slow"};
    uint8_t *made = volume_make(4096, "^orphan_file", 0, 12);
    struct file f[5];
    int i, rc = volume_mount(made, 1);

    ext2_journal_model(em, 0);
    for (i = 0; i < 5; i++) {
        file_hold(&f[i], names[i]);
        rc |= file_unlink(&f[i]);
    }
    for (i = 0; i < 5; i++) {
        file_close(&f[i]);
    }
    volume_unmount();
    check(rc == 0 && sound(disk, "without a journal"), "a release without a journal: %d", rc);
    free(made);
}

/** Releases longer than a handle. */
static void long_rows(void)
{
    static const int one[] = {43, 64}, many[] = {46, 68};

    long_run("^orphan_file", 0, one, "long, the list");
    long_run("ext_attr,orphan_file,^resize_inode", 1, many, "long, the file");
    plain_row();
}

/** A stop after each handle that ends the orphans, and e2fsck's own end of the
 * same ones beside ours. */
static void cuts_rows(void)
{
    static const struct {
        int block, mib;
        const char *features, *what;
    } forms[] = {{4096, 12, "^orphan_file", "the list, 4 KiB"},
                 {4096, 12, "orphan_file", "the file, 4 KiB"},
                 {1024, 8, "^orphan_file", "the list, 1 KiB"},
                 {1024, 8, "orphan_file", "the file, 1 KiB"}};
    static char said[16384];
    int k, i;

    for (k = 0; k < 4; k++) {
        uint8_t *made = volume_make(forms[k].block, forms[k].features, 2, forms[k].mib);
        uint8_t *v = volume_stopped(made), *own;
        uint32_t left[4];
        int rc, listed;

        shots_of = 1;
        recovered(v, forms[k].what);
        shots_of = 0;
        check(strstr(records, "orphans: 9 removed, 8 cut to their size, 0 bad") != 0,
              "%s: the record: %.160s", forms[k].what, records);
        i = handles_of(v, disk);
        check(shot_count == i, "%s: %d handles, not %d", forms[k].what, shot_count, i);
        for (i = 0; i < shot_count; i++) {
            recovered(shots[i].bytes, "a stop at the end of the orphans");
        }
        shots_clear();
        shared_row(made);
        own = memory(disk_bytes);
        memcpy(own, v, disk_bytes);
        if (k & 1) {
            own[SB + 102] |= 1; /* orphan_present, the mount's to set */
        }
        rc = fsck(own, "-fy", said, sizeof(said), 1);
        check(rc <= 1 && count_of(said, "Clearing orphaned inode") == 9 &&
                  count_of(said, "Truncating orphaned inode") == 8 && !strstr(said, "UNEXPECTED") &&
                  !strstr(said, "llegal"),
              "%s: e2fsck ends the same orphans: %d: %.200s", forms[k].what, rc, said);
        check(v_orphans(own, left, 4, &listed) == 0, "%s: e2fsck leaves orphans", forms[k].what);
        free(own);
        free(v);
        free(made);
    }
}

/** An orphan file that fills up, with the list beside it. */
static void full_rows(void)
{
    static struct file files[300];
    uint8_t *made = volume_make(1024, "orphan_file", 1, 8), *v;
    char name[16];
    int i, listed, rc = volume_mount(made, 1);

    check(rc == 0 && em->orphans.count == 1 && em->orphans.per == 254, "a file of one block");
    for (i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "m%d", i);
        file_hold(&files[i], name);
        rc |= file_unlink(&files[i]);
    }
    check(rc == 0 && named_right(files, 300, &listed) && listed == 46,
          "300 orphans, of which %d are listed", listed);
    for (i = 10; i < 20; i++) {
        file_close(&files[i]);
        file_close(&files[i + 250]);
    }
    check(named_right(files, 300, &listed) && listed == 36, "20 went: %d are listed", listed);
    file_hold(&files[10], "f1");
    file_hold(&files[11], "f2");
    rc = file_unlink(&files[10]) | file_halve(&files[11]);
    check(rc == 0 && named_right(files, 300, &listed) && listed == 36,
          "a place given back is taken again: %d are listed", listed);
    v = disk_copy();
    for (i = 0; i < 300; i++) {
        if (files[i].is != F_FREED) {
            file_close(&files[i]);
        }
    }
    volume_unmount();
    recovered(v, "a full file and a list");
    check(strstr(records, "orphans: 281 removed, 1 cut to their size, 0 bad") != 0,
          "the record of both forms: %.160s", records);
    free(v);
    free(made);
}

/** The checksums of the orphan file's blocks: mke2fs's accepted, a wrong one
 * refused, and ours accepted by e2fsck. */
static void sums_rows(void)
{
    uint8_t *made = volume_make(4096, "orphan_file,metadata_csum", 2, 12);
    uint8_t *v;
    static char said[16384];
    struct ext2_tx t;
    struct file f;
    int rc, listed;

    rc = volume_mount(made, 1);
    check(rc == 0 && em->orphans.count == 2, "mke2fs's checksums: %d: %s", rc, records);
    file_hold(&f, "f1");
    (void)ext2_tx_begin(em, &t, 2, 0);
    rc = file_note(&f);
    ext2_tx_end(&t);
    f.is = F_HALF;
    check(rc == 0 && named_right(&f, 1, &listed) && listed == 0, "a note with a checksum: %d", rc);
    v = disk_copy();
    file_close(&f);
    volume_unmount();

    rc = volume_mount(v, 0);
    check(rc == 0 && !ext2_orphan_file_empty(em), "our own checksum: %d: %s", rc, records);
    volume_unmount();

    v[SB + 102] |= 1; /* orphan_present */
    v[SB + 58] = made[SB + 58];
    wr32(v + SB + 1020, slow_crc(~0u, v + SB, 1020));
    memcpy(disk, v, disk_bytes);
    rc = fsck(disk, "-fy", said, sizeof(said), 1);
    check(rc <= 1 && count_of(said, "Truncating orphaned inode") == 1 &&
              !strstr(said, "rphan file"),
          "e2fsck reads our checksum: %d: %.300s", rc, said);

    v_file_block(v, 1)[100] ^= 1;
    rc = volume_mount(v, 0);
    check(rc == -EIO && strstr(records, "bad checksum") != 0 && (em->state & EXT2_ERROR_FS),
          "a wrong checksum: %d: %s", rc, records);
    volume_unmount();
    free(v);
    free(made);
}

/** The inode number of the file `name` in the volume `made`. */
static uint32_t inode_named(const uint8_t *made, const char *name)
{
    struct file f;
    uint32_t ino;

    (void)volume_mount(made, 1);
    file_hold(&f, name);
    ino = f.n->ino;
    file_close(&f);
    volume_unmount();
    return ino;
}

/** Whether each inode that the volume `before` has, and names as no orphan, is
 * as it was in the volume `after`. The root changes with every mount. */
static int others_whole(uint8_t *before, uint8_t *after)
{
    static uint32_t o[600];
    uint32_t ino, last = rd32(before + SB);
    int listed, n = v_orphans(before, o, 600, &listed), i;

    for (ino = 11; ino <= last; ino++) {
        for (i = 0; i < n && o[i] != ino; i++) {
        }
        if (i == n && v_taken(before, ino, 0) &&
            (!v_taken(after, ino, 0) ||
             memcmp(v_inode(before, ino), v_inode(after, ino), 128) != 0)) {
            return 0;
        }
    }
    return n >= 0;
}

/** Whether e2fsck makes the volume in `disk` whole after a mount that met a
 * fault. */
static void repaired(const char *what)
{
    static char said[16384];
    int rc = fsck(disk, "-fy", said, sizeof(said), 1);

    check(rc <= 1, "%s: e2fsck: %d: %.200s", what, rc, said);
    (void)sound(disk, what);
}

/** `repaired`, and the files that are no orphans of `before` are as they
 * were. */
static void mended(uint8_t *before, const char *what)
{
    check(others_whole(before, disk), "%s: another file changed", what);
    repaired(what);
}

/** End the orphans of the volume `v`, which is `before` with some damage: the
 * calls return 0 and report it as `says`, with the orphans ended that `ended`
 * counts, the list is empty, and `stay` places of the file are left. */
static void damaged(uint8_t *before, const uint8_t *v, const char *says, const char *ended,
                    int stay, const char *what)
{
    uint32_t i, left = 0;
    int rc = volume_mount(v, 1);

    check(rc == 0, "%s: %d", what, rc);
    check(count_of(records, says) == 1, "%s: not reported once: %.200s", what, records);
    check(strstr(records, "orphans: ") && strstr(strstr(records, "orphans: "), ended),
          "%s: ended: %.200s", what, records);
    check((em->state & EXT2_ERROR_FS) && em->orphans.head == 0 && em->orphans.noted == 0,
          "%s: the state after it", what);
    for (i = 0; i < em->orphans.count; i++) {
        left += em->orphans.per - em->orphans.room[i];
    }
    check(left == (uint32_t)stay && ext2_orphan_file_empty(em) == (stay == 0),
          "%s: %u places are left", what, (unsigned)left);
    volume_unmount();
    check(rd32(disk + SB + 232) == 0, "%s: the list has a head", what);
    mended(before, what);
}

#define FRESH()   memcpy(v, stopped, disk_bytes)
#define NEXT(ino) (v_inode(v, (ino)) + 20)

/** Lists no driver writes. */
static void list_rows(void)
{
    uint8_t *made = volume_make(4096, "^orphan_file", 0, 12);
    uint8_t *stopped = volume_stopped(made), *v = memory(disk_bytes);
    uint32_t o[40], fast = inode_named(made, "fast"), whole = inode_named(made, "f2");
    uint32_t dir = inode_named(made, "dir");
    int n, listed;

    /* In the list's order the first is without a name, the second cut in half,
     * and so on by turns. */
    n = v_orphans(stopped, o, 40, &listed);
    check(n == 17 && listed == 17, "a list of 17: %d", n);
    FRESH();
    wr32(NEXT(o[5]), o[2]);
    damaged(stopped, v, "free in its bitmap", "3 removed, 3 cut", 0,
            "a list that comes back to a freed file");
    FRESH();
    wr32(NEXT(o[0]), o[0]);
    damaged(stopped, v, "free in its bitmap", "1 removed, 0 cut", 0, "a file that names itself");
    FRESH();
    wr32(NEXT(o[1]), 0xFFFFFFFFu);
    damaged(stopped, v, "past the count", "1 removed, 0 cut", 0, "a next one past the count");
    FRESH();
    wr32(NEXT(o[1]), rd32(v + SB) + 1);
    damaged(stopped, v, "past the count", "1 removed, 0 cut", 0,
            "a next one that is the count and one");
    FRESH();
    wr32(v + SB + 232, 0xFFFFFFFFu);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "a head past the count");
    FRESH();
    wr32(v + SB + 232, 2);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "the root as the head");
    FRESH();
    wr32(v + SB + 232, 8);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "the journal as the head");
    FRESH();
    (void)v_taken(v, o[1], 1);
    damaged(stopped, v, "free in its bitmap", "1 removed, 0 cut", 0, "an inode that is free");
    FRESH();
    wr32(NEXT(o[0]), fast);
    damaged(stopped, v, "nothing to cut", "1 removed, 0 cut", 0, "a link that has no block");
    FRESH();
    memset(v_inode(v, o[2]), 0, 2);
    damaged(stopped, v, "is no file", "1 removed, 1 cut", 0, "an inode without a mode");

    FRESH();
    wr32(NEXT(o[4]), o[1]);
    n = volume_mount(v, 1);
    check(n == 0 && em->orphans.head == 0 && !(em->state & EXT2_ERROR_FS) &&
              strstr(records, "orphans: 3 removed, 3 cut") != 0,
          "a list that comes back to a cut file ends there: %d: %.200s", n, records);
    volume_unmount();
    mended(stopped, "a list that comes back to a cut file");
    FRESH();
    wr32(NEXT(o[1]), dir);
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "orphans: 1 removed, 2 cut to their size, 0 bad") != 0,
          "a directory on the list is cut to its size: %.160s", records);
    volume_unmount();
    mended(stopped, "a directory on the list");
    FRESH();
    wr32(v + SB + 224, whole);
    wr32(v + SB + 232, whole);
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "not a file's number") != 0, "a journal in a file: %.160s",
          records);
    volume_unmount();
    check(others_whole(stopped, disk), "a journal in a file was changed");
    FRESH();
    v[SB + 58] |= 2;
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "left to e2fsck") != 0 && em->orphans.head == 0,
          "a volume with errors: %d: %.160s", n, records);
    volume_unmount();
    check(v_taken(disk, o[0], 0) && rd32(disk + SB + 232) == 0, "a volume with errors was changed");
    mended(stopped, "a volume with errors");
    free(v);
    free(stopped);
    free(made);
}

/** Mount the volume `v`, whose orphan file is damaged: it is refused as `says`,
 * and nothing is written but the superblock's state. */
static void refused(uint8_t *v, const char *says, const char *what)
{
    int rc = volume_mount(v, 1);

    check(rc == -EIO && strstr(records, says) != 0, "%s: %d: %.200s", what, rc, records);
    check((em->state & EXT2_ERROR_FS) && em->orphans.count == 0 && em->orphans.head == 0,
          "%s: the state after it", what);
    volume_unmount();
    check(memcmp(disk + 4096, v + 4096, disk_bytes - 4096) == 0, "%s: a block changed", what);
}

/** Orphan files no driver writes. */
static void file_rows(void)
{
    uint8_t *made = volume_make(4096, "orphan_file", 2, 12), *most;
    uint8_t *stopped = volume_stopped(made), *v = memory(disk_bytes), *slot;
    uint32_t o[40], fast = inode_named(made, "fast"), dir = inode_named(made, "dir"), i, ino;
    int n, listed;

    n = v_orphans(stopped, o, 40, &listed);
    check(n == 17 && listed == 0, "a file of 17: %d", n);
    ino = rd32(stopped + SB + 640);
    FRESH();
    slot = v_inode(v, ino);
    wr32(v_file_block(v, 1) + 4088, 0);
    refused(v, "bad magic", "a block without its magic");
    FRESH();
    wr32(slot + 44, 0);
    refused(v, "is not there", "a hole");
    FRESH();
    wr32(slot + 44, rd32(slot + 40));
    refused(v, "in it twice", "a block that is there twice");
    FRESH();
    wr32(slot + 44, 1);
    refused(v, "out of range", "the descriptors as a block");
    FRESH();
    wr32(slot + 44, 0xFFFFFFFFu);
    refused(v, "out of range", "a block past the volume");
    FRESH();
    wr32(slot + 4, 8193);
    refused(v, "is not one", "a part of a block");
    FRESH();
    wr32(slot + 4, 513 * 4096);
    refused(v, "is not one", "513 blocks");
    FRESH();
    wr32(slot + 108, 1);
    refused(v, "is not one", "4 GiB and two blocks");
    FRESH();
    wr32(v + SB + 640, 0);
    refused(v, "past the count", "no inode");
    FRESH();
    wr32(v + SB + 640, 0xFFFFFFFFu);
    refused(v, "past the count", "an inode past the count");
    FRESH();
    wr32(v + SB + 640, dir);
    refused(v, "is not one", "a directory");
    FRESH();
    wr32(v + SB + 640, rd32(v + SB));
    refused(v, "is not one", "an inode nobody has");

    FRESH();
    wr32(v_file_block(v, 0) + 4 * 100, 0xFFFFFFFFu);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "a number past the count");
    FRESH();
    wr32(v_file_block(v, 1) + 4 * 1021, 2);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "the root in the last place");
    FRESH();
    wr32(v_file_block(v, 1), ino);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "the orphan file itself");
    FRESH();
    wr32(v_file_block(v, 1), fast);
    damaged(stopped, v, "nothing to cut", "9 removed, 8 cut", 1, "a link that has no block");
    FRESH();
    wr32(v_file_block(v, 1), o[0]);
    damaged(stopped, v, "free in its bitmap", "9 removed, 8 cut", 1, "a file that is there twice");
    FRESH();
    wr32(v + SB + 232, o[0]);
    damaged(stopped, v, "free in its bitmap", "9 removed, 8 cut", 1,
            "a file that is on the list too");
    FRESH();
    for (i = 0; i < 1022; i++) {
        wr32(v_file_block(v, 1) + 4 * i, 0x80000000u + i);
    }
    damaged(stopped, v, "orphan inode", "9 removed, 8 cut", 1022, "a block full of numbers");
    free(v);
    free(stopped);
    free(made);

    most = volume_make(4096, "orphan_file", 512, 16);
    n = volume_mount(most, 1);
    check(n == 0 && em->orphans.count == 512 && ext2_orphan_file_empty(em),
          "a file of 512 blocks: %d: %.160s", n, records);
    volume_unmount();
    free(most);
}

/** End the orphans of the volume `v` with the `at`th allocation or read of the
 * two calls refused: they return, nothing stays in memory, and a further mount
 * or e2fsck makes the volume whole. Whether there was such a one. */
static int fault_end(uint8_t *v, int heap, int at, const char *what)
{
    char line[96];
    int rc, met;

    snprintf(line, sizeof(line), "%s, %s %d", what, heap ? "allocation" : "read", at);
    *(heap ? &fault_heap : &fault_read) = at;
    rc = volume_mount(v, 1);
    fault_heap = fault_read = -1;
    met = (heap ? heap_asked : reads_made) > at;
    check(rc == 0 || rc == -ENOMEM || rc == -EIO, "%s: %d", line, rc);
    check(!heap || !strstr(records, "is no file"), "%s: taken for damage: %.120s", line, records);
    check(em->orphans.noted == 0, "%s: %u are noted", line, (unsigned)em->orphans.noted);
    check(rc != 0 || em->orphans.head == 0, "%s: the list has a head", line);
    if (!(em->state & EXT2_ERROR_FS)) {
        uint8_t *next = memory(disk_bytes);

        volume_unmount();
        memcpy(next, disk, disk_bytes);
        recovered(next, line);
        free(next);
    } else {
        volume_unmount();
        mended(v, line);
    }
    return met;
}

/** Whether a note taken back from the list, and one that failed after it had
 * changed the file's `i_dtime`, leave the node marked for its store. The noted
 * file `f` is noted again at the end. */
static int marks_right(const struct file *f)
{
    struct ext2_tx t;
    int gone, failed;

    (void)ext2_tx_begin(em, &t, 4, 0);
    (void)ext2_inode_store(em, f->n);
    gone = f->n->unstored == 0 && ext2_orphan_del(em, f->n) == 0 && f->n->unstored != 0;
    (void)ext2_inode_store(em, f->n);
    bcache_sync(&dev);
    (void)bcache_invalidate(&dev);
    reads_left = 1; /* the table block is read, and the superblock is not */
    failed = ext2_orphan_add(em, f->n) == -EIO && f->n->unstored != 0;
    reads_left = -1;
    (void)ext2_orphan_add(em, f->n);
    (void)ext2_inode_store(em, f->n);
    ext2_tx_end(&t);
    return gone && failed;
}

/** Remove a file that is open on the volume `made` with each of the removal's
 * allocations refused, one in a run, until reclaim is asked: either the call
 * fails and the file has its name, or the volume names it as an orphan. */
static void removal_rows(const uint8_t *made, const char *what)
{
    long at, asked, met = 0;

    for (at = 0, asked = 1; asked > at; at++) {
        struct file f;
        int rc, listed;

        (void)volume_mount(made, 1);
        file_hold(&f, "f5");
        ext2_node_lock(mnt.root);
        heap_asked = 0;
        heap_left = at;
        rc = OPS->unlink(&mnt, mnt.root, f.name);
        heap_left = -1;
        asked = heap_asked;
        met += asked > at;
        ext2_node_unlock(mnt.root);
        f.is = rc == 0 ? F_GONE : F_WHOLE;
        check(named_right(&f, 1, &listed), "%s: a removal with allocation %ld refused: %d", what,
              at, rc);
        file_close(&f);
        volume_unmount();
        (void)sound(disk, what);
    }
    check(met > 0, "%s: a removal asks for no memory", what);
}

/** Memory and reads that fail while the orphans are ended, and at work. */
static void faults_rows(void)
{
    int form, i;

    for (form = 0; form < 2; form++) {
        const char *what = form ? "the file" : "the list";
        uint8_t *made = volume_make(4096, form ? "orphan_file" : "^orphan_file", 2, 12);
        uint8_t *v = volume_stopped(made);
        struct file files[3];
        int rc, listed;

        for (i = 0; fault_end(v, 1, i, what); i++) {
        }
        check(i > 17, "%s: %d allocations", what, i);
        for (i = 0; fault_end(v, 0, i, what); i++) {
        }
        check(i > 3, "%s: %d reads", what, i);

        removal_rows(made, what);
        (void)volume_mount(made, 1);
        file_hold(&files[0], "f1");
        file_hold(&files[1], "f5");
        file_hold(&files[2], "f9");
        heap_left = 0;
        dev.flags |= BLOCK_WRITE_FAILED;
        check(ext2_orphan_add(em, files[0].n) == -ENOMEM && named_right(files, 3, &listed),
              "%s: a note without memory on a failed device", what);
        dev.flags &= ~BLOCK_WRITE_FAILED;
        heap_left = -1;
        rc = file_halve(&files[0]);
        check(form || marks_right(&files[0]), "%s: a note that leaves its node unmarked", what);
        rc |= file_halve(&files[1]);
        check(rc == 0 && named_right(files, 3, &listed), "%s: two notes: %d", what, rc);
        for (i = 0; i < 6; i++) {
            bcache_sync(&dev);
            (void)bcache_invalidate(&dev);
            reads_left = i;
            rc = file_halve(&files[2]);
            reads_left = -1;
            check(named_right(files, 3, &listed), "%s: a note with read %d lost: %d", what, i, rc);
            check(i != 0 || rc == -EIO, "%s: a note without its block: %d", what, rc);
            rc = rc == 0 ? 0 : file_halve(&files[2]);
            bcache_sync(&dev);
            (void)bcache_invalidate(&dev);
            reads_left = i;
            rc |= file_cut(&files[1]);
            reads_left = -1;
            check(named_right(files, 3, &listed), "%s: a cut with read %d lost: %d", what, i, rc);
            rc = files[1].is == F_WHOLE ? 0 : file_cut(&files[1]);
            check(rc == 0 && named_right(files, 3, &listed), "%s: the cut again: %d", what, rc);
            rc = file_cut(&files[2]) | file_halve(&files[1]);
            check(rc == 0 && named_right(files, 3, &listed), "%s: and back: %d", what, rc);
        }
        rc = file_cut(&files[0]) | file_cut(&files[1]);
        check(rc == 0 && em->orphans.noted == 0, "%s: none is left: %d", what, rc);

        ext2_journal_model(em, 0);
        ext2_node_lock(files[0].n);
        rc = ext2_orphan_add(em, files[0].n) | ext2_orphan_del(em, files[0].n);
        ext2_node_unlock(files[0].n);
        check(rc == 0 && em->orphans.noted == 0 && ext2_orphan_end(em) == 0 &&
                  !ext2_orphan_ending(em, files[0].n->ino),
              "%s: without a journal nothing is noted", what);
        ext2_journal_model(em, &journal);
        for (i = 0; i < 3; i++) {
            file_close(&files[i]);
        }
        /* A cut that could not read a bitmap reports it and leaves the blocks
         * taken, for e2fsck. */
        rc = em->state & EXT2_ERROR_FS;
        volume_unmount();
        if (rc) {
            repaired(what);
        } else {
            (void)sound(disk, what);
        }
        free(v);
        free(made);
    }
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"work", work_rows}, {"cuts", cuts_rows},    {"long", long_rows},
                  {"full", full_rows}, {"sums", sums_rows},    {"list", list_rows},
                  {"file", file_rows}, {"faults", faults_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    tree_make(300);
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
        printf("ext2_orphan_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext2_orphan_hosttest: pass\n");
    return 0;
}
