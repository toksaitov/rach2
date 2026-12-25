/*
 * ext2_refused_rows.h: rows of ext2_hosttest.c, which includes this file after
 * ext2_keptname_rows.h, for an operation on names that the heap refuses an
 * allocation, or a directory's rename that finds a block unreadable half way:
 * it is done whole or not at all, and loses no block.
 */
#ifndef EXT2_REFUSED_ROWS_H_
#define EXT2_REFUSED_ROWS_H_

/* The operations: a removal from "a", or a rename from there to a free name
 * or over another, in "a" or in "b", of a file or of a directory. */
static const struct refused_op {
    const char *what;
    int is_dir, moves, over, across;
} refused_ops[] = {
    {"rmdir", 1, 0, 0, 0},
    {"a directory's rename", 1, 1, 0, 0},
    {"a directory's rename over another", 1, 1, 1, 0},
    {"a directory's move", 1, 1, 0, 1},
    {"a directory's move over another", 1, 1, 1, 1},
    {"unlink", 0, 0, 0, 0},
    {"a file's rename", 0, 1, 0, 0},
    {"a file's rename over another", 0, 1, 1, 0},
    {"a file's move", 0, 1, 0, 1},
    {"a file's move over another", 0, 1, 1, 1},
};

/** Make `name` in `d`, a directory or a file of one block. 0, or an error. */
static int refused_make(void *d, const char *name, int is_dir)
{
    return is_dir ? OPS->mkdir(&mnt, d, name, 0755) : newname_file(d, name, 0);
}

/** The inode `name` in `d` leads to, or 0 for none. */
static uint64_t refused_ino(void *d, const char *name)
{
    void *n = 0;
    uint64_t ino = 0;

    if (OPS->lookup(&mnt, d, name, &n) == 0 && n) {
        ino = held_ino(&mnt, n);
        OPS->put(&mnt, n);
    }
    return ino;
}

/**
 * Do `op` once with names of its own, numbered `k`, in `a` and `b`, all on the
 * medium, while the heap refuses its allocation `k` and no buffer has room for
 * waits. The operation is done, or has failed for memory with each name as it
 * was. Whether it came to that allocation.
 */
static int refused_once(const struct refused_op *op, void *a, void *b, int k)
{
    char from[16], to[16];
    uint64_t was, other;
    uint32_t freed = 0;
    void *d = op->across ? b : a;
    int rc, hit, ok;

    snprintf(from, sizeof(from), "from%d", k);
    snprintf(to, sizeof(to), "to%d", k);
    rc = refused_make(a, from, op->is_dir);
    rc = rc == 0 && op->over ? refused_make(d, to, op->is_dir) : rc;
    rc = rc == 0 ? OPS->sync(&mnt) : rc;
    was = refused_ino(a, from);
    other = refused_ino(d, to);
    if (rc != 0 || was == 0 || !other != !op->over) {
        check(0, "the names of a refused operation are made");
        return 0;
    }
    (void)bcache_shrink(bcache_resident(), 0, &freed);
    kheap_host_fail_in = k;
    rc = op->moves    ? OPS->rename(&mnt, a, from, d, to)
         : op->is_dir ? OPS->rmdir(&mnt, a, from)
                      : OPS->unlink(&mnt, a, from);
    hit = kheap_host_fail_in == 0;
    kheap_host_fail_in = 0;
    ok = rc == 0
             ? refused_ino(a, from) == 0 && refused_ino(d, to) == (op->moves ? was : 0)
             : hit && rc == -ENOMEM && refused_ino(a, from) == was && refused_ino(d, to) == other;
    if (!ok) {
        printf("  allocation %d: rc %d, inode %d under the old name, %d under the new\n", k, rc,
               (int)refused_ino(a, from), (int)refused_ino(d, to));
    }
    check(ok, op->what);
    return hit;
}

/** Each operation of `refused_ops`, once for each allocation it makes, which
 * the heap refuses: the names are all as before it or all as after it, and
 * e2fsck finds no fault on the volume, with no error bit set. */
static void refused_heap_rows(void)
{
    const struct refused_op *op;
    void *a, *b;
    unsigned i;
    int k;

    for (i = 0; i < sizeof(refused_ops) / sizeof(refused_ops[0]); i++) {
        op = &refused_ops[i];
        if (!flush_row_mount()) {
            continue;
        }
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        check(a && b && kept_apart() == 0, "two directories apart in the inode table");
        for (k = 1; a && b && k < 40 && refused_once(op, a, b, k); k++) {
        }
        printf("ext2-refused: result: %s: %d allocations refused\n", op->what, k - 1);
        check(k > 1 && k < 40 && !(ext2_em_of(&mnt)->state & EXT2_ERROR_FS),
              "each allocation is refused once, and none is an error of the volume");
        newname_put_dir(b);
        newname_put_dir(a);
        flush_row_end();
    }
}

static void *unread_dir;      /* the new parent of `unread_move_row` */
static uint64_t unread_moved; /* and the inode of the directory it moves */

/** Give back every clean buffer once a move has written its new name, "to", at
 * the next take of the lock the name is noted under, and have the reads of
 * `fail_read_block` fail from there on. */
static void unread_evict(struct spinlock *lock)
{
    uint32_t freed = 0;

    if (lock != &ext2_em_of(&mnt)->newdir_lock) {
        return;
    }
    host_spin_hook = 0;
    if (refused_ino(unread_dir, "to") != unread_moved) {
        host_spin_hook = unread_evict;
        return;
    }
    (void)bcache_shrink(bcache_resident(), 0, &freed);
    read_pause = fail_block_reads;
}

/**
 * A directory's move to another parent, to a free name or `over` an empty
 * directory, that cannot read a block once the new name is written: that of
 * the old name, or with `own` the directory's own. The move fails with the
 * read's error and takes the new name back, so the directory has its old name
 * alone, its `..` names the old parent and e2fsck finds each count right.
 */
static void unread_move_row(int over, int own)
{
    static const char what[] = "a move that cannot read a block takes the new name back";
    void *a, *b;
    int rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    b = newname_dir(mnt.root, "b", "/b");
    rc = a && b ? refused_make(a, "from", 1) : -EINVAL;
    rc = rc == 0 && over ? refused_make(b, "to", 1) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a directory to move, on the medium");
    if (rc == 0) {
        unread_dir = b;
        unread_moved = refused_ino(a, "from");
        fail_read_block = order_inode_word(own ? unread_moved : lock_ino(a), 0);
        fail_read_hits = 0;
        host_spin_hook = unread_evict;
        rc = OPS->rename(&mnt, a, "from", b, "to");
        host_spin_hook = 0;
        read_pause = 0;
        read_fails = 0;
        fail_read_block = -1;
        check(rc == -EIO && fail_read_hits > 0 && refused_ino(a, "from") == unread_moved &&
                  refused_ino(b, "to") == 0,
              what);
    }
    newname_put_dir(b);
    newname_put_dir(a);
    flush_row_end();
}

/**
 * A directory's rename in a directory of two blocks, whose first, with the old
 * name, cannot be read once the new name is in the second. The search for the
 * new name begins in its own block, so the rename takes it back all the same.
 */
static void unread_rename_row(void)
{
    char name[204];
    void *a;
    int i, rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    rc = a ? refused_make(a, "from", 1) : -EINVAL;
    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    for (i = 0; rc == 0 && ((struct ext2_node *)a)->size <= 4096 && i < 40; i++) {
        name[0] = (char)('A' + i);
        rc = refused_make(a, name, 1);
    }
    check(rc == 0 && ((struct ext2_node *)a)->size == 8192 && OPS->sync(&mnt) == 0,
          "a directory of two blocks, on the medium");
    if (rc == 0) {
        unread_dir = a;
        unread_moved = refused_ino(a, "from");
        fail_read_block = order_inode_word(lock_ino(a), 0);
        fail_read_hits = 0;
        host_spin_hook = unread_evict;
        rc = OPS->rename(&mnt, a, "from", a, "to");
        host_spin_hook = 0;
        read_pause = 0;
        read_fails = 0;
        fail_read_block = -1;
        check(rc == -EIO && fail_read_hits > 0 && refused_ino(a, "from") == unread_moved &&
                  refused_ino(a, "to") == 0,
              "a rename that cannot read the old name's block takes the new name back");
    }
    newname_put_dir(a);
    flush_row_end();
}

/** The rows of this file: `refused_heap_rows`, then `unread_move_row` for each
 * block, to a free name and over a directory, and `unread_rename_row`. */
static void refused_rows(void)
{
    refused_heap_rows();
    unread_move_row(0, 0);
    unread_move_row(0, 1);
    unread_move_row(1, 0);
    unread_move_row(1, 1);
    unread_rename_row();
}

#endif /* EXT2_REFUSED_ROWS_H_ */
