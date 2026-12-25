/*
 * ext2_refused_rows.h: rows of ext2_hosttest.c, which includes this file after
 * ext2_keptname_rows.h, for an operation on names that the heap refuses an
 * allocation, or a directory's rename that finds a block unreadable half way:
 * it is done whole or not at all, and loses no block; and for a file's, which
 * then keeps both names.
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

static void *unread_dir;      /* the new parent of `unread_move` */
static uint64_t unread_moved; /* and the inode it moves */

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

/** Rename "from" in `a` to "to" in `d` while the reads of the volume's block
 * `block` fail once the new name is written (`unread_evict`). The rename's
 * answer, or -EINVAL when no read failed. */
static int unread_move(void *a, void *d, int64_t block)
{
    int rc;

    unread_dir = d;
    unread_moved = refused_ino(a, "from");
    fail_read_block = block;
    fail_read_hits = 0;
    host_spin_hook = unread_evict;
    rc = OPS->rename(&mnt, a, "from", d, "to");
    host_spin_hook = 0;
    read_pause = 0;
    read_fails = 0;
    fail_read_block = -1;
    return fail_read_hits > 0 ? rc : -EINVAL;
}

/** Give the file at `path`, whose names go only here, long names in `a` until
 * `a` has `blocks` blocks. 0, or an error. */
static int unread_grow(void *a, const char *path, uint32_t blocks)
{
    char name[204];
    int i, rc = 0;

    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    for (i = 0; rc == 0 && ((struct ext2_node *)a)->size < blocks * 4096ull && i < 1000; i++) {
        snprintf(name, 8, "%07d", i);
        name[7] = 'n';
        rc = newname_link(path, a, name);
    }
    return rc;
}

/* What `unread_move_row` cannot read: the block of the old name, the first of
 * the moved directory, or the pointer block of the old parent's map. */
enum { UNREAD_NAME, UNREAD_OWN, UNREAD_POINTERS };

/**
 * A directory's move to another parent, to a free name or `over` an empty
 * directory, that cannot read what `what` says once the new name is written.
 * The move fails with the read's error and takes the new name back, so the
 * directory has its old name alone, its `..` names the old parent and e2fsck
 * finds each count right.
 */
static void unread_move_row(int over, int what)
{
    void *a, *b;
    int rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    b = newname_dir(mnt.root, "b", "/b");
    rc = a && b ? newname_file(mnt.root, "f", 0) : -EINVAL;
    rc = rc == 0 && what == UNREAD_POINTERS ? unread_grow(a, "/f", 13) : rc;
    rc = rc == 0 ? refused_make(a, "from", 1) : rc;
    rc = rc == 0 && over ? refused_make(b, "to", 1) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a directory to move, on the medium");
    if (rc == 0) {
        rc = unread_move(a, b,
                         order_inode_word(what == UNREAD_OWN ? refused_ino(a, "from") : lock_ino(a),
                                          what == UNREAD_POINTERS ? 12 : 0));
        check(rc == -EIO && refused_ino(a, "from") == unread_moved && refused_ino(b, "to") == 0,
              "a move that cannot read a block takes the new name back");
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
    void *a;
    int rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    rc = a ? refused_make(a, "from", 1) : -EINVAL;
    rc = rc == 0 ? newname_file(mnt.root, "f", 0) : rc;
    rc = rc == 0 ? unread_grow(a, "/f", 2) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a directory of two blocks, on the medium");
    if (rc == 0) {
        rc = unread_move(a, a, order_inode_word(lock_ino(a), 0));
        check(rc == -EIO && refused_ino(a, "from") == unread_moved && refused_ino(a, "to") == 0,
              "a rename that cannot read the old name's block takes the new name back");
    }
    newname_put_dir(a);
    flush_row_end();
}

/**
 * A directory's rename in a directory whose pointer block, which maps the
 * blocks of both names, cannot be read once the new one is written. Neither
 * name can be taken, so both stay, with a count for each, and the volume is
 * marked for a check. A removal of one, by an rmdir or by a rename over it,
 * would free the directory under the other, and is refused. The check of the
 * next mount takes one name away, and the directory can then be removed.
 */
static void unread_twice_row(void)
{
    void *a, *n = 0;
    int rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    rc = a ? newname_file(mnt.root, "f", 0) : -EINVAL;
    rc = rc == 0 ? unread_grow(a, "/f", 13) : rc;
    rc = rc == 0 ? refused_make(a, "from", 1) : rc;
    rc = rc == 0 ? refused_make(a, "other", 1) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a directory to rename, on the medium");
    if (rc == 0) {
        rc = unread_move(a, a, order_inode_word(lock_ino(a), 12));
        check(rc == -EIO && refused_ino(a, "from") == unread_moved &&
                  refused_ino(a, "to") == unread_moved &&
                  (ext2_em_of(&mnt)->state & EXT2_ERROR_FS) != 0,
              "a rename that can take neither name leaves both and an error");
        check(OPS->lookup(&mnt, a, "to", &n) == 0 && ((struct ext2_node *)n)->nlink == 3,
              "and a count for each");
        check(OPS->rmdir(&mnt, a, "from") == -EIO && OPS->rmdir(&mnt, a, "to") == -EIO &&
                  OPS->rename(&mnt, a, "other", a, "to") == -EIO &&
                  refused_ino(a, "from") == unread_moved && refused_ino(a, "to") == unread_moved,
              "neither of a directory's two names is removed");
        if (n) {
            OPS->put(&mnt, n);
        }
        newname_put_dir(a);
        a = 0;
        check(unmount_rw() == 0 && mount_flags(0) == 0 && OPS->lookup(&mnt, mnt.root, "a", &a) == 0,
              "the volume mounts again");
        check(!refused_ino(a, "from") != !refused_ino(a, "to") &&
                  OPS->rmdir(&mnt, a, refused_ino(a, "from") ? "from" : "to") == 0,
              "with one name, which is removed");
    }
    newname_put_dir(a);
    flush_row_end();
}

/** Whether the file of `unread_cut_row` has one of its names. */
static int unread_named(void)
{
    return newname_is("/a/from", 0) || newname_is("/b/to", 0);
}

/**
 * A file's move that cannot read the block of the old name once the new one is
 * written leaves both. The old one is then removed, and an fsync of another
 * file writes that removal: the new name is on the medium before it, so no cut
 * of the power leaves the file without a name.
 */
static void unread_cut_row(void)
{
    static const char what[] = "a file keeps a name after a move that failed and a removal";
    void *a, *b;
    int rc;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    b = newname_dir(mnt.root, "b", "/b");
    rc = a && b ? newname_file(a, "from", 0) : -EINVAL;
    check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(), "a file to move, on the medium");
    rc = rc == 0 ? unread_move(a, b, order_inode_word(lock_ino(a), 0)) : rc;
    check(rc == -EIO && refused_ino(a, "from") == unread_moved &&
              refused_ino(b, "to") == unread_moved,
          "a move that cannot read a block leaves the file both names");
    rc = OPS->unlink(&mnt, a, "from");
    rc = rc == 0 ? newname_fsync(a) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "the old name removed and synced");
    newname_put_dir(b);
    newname_put_dir(a);
    newname_judge(unread_named, what);
}

/** The rows of this file: `refused_heap_rows`, then `unread_move_row` for each
 * block, to a free name and over a directory, `unread_rename_row`,
 * `unread_twice_row` and `unread_cut_row`. */
static void refused_rows(void)
{
    int i;

    refused_heap_rows();
    for (i = UNREAD_NAME; i <= UNREAD_POINTERS; i++) {
        unread_move_row(0, i);
        unread_move_row(1, i);
    }
    unread_rename_row();
    unread_twice_row();
    unread_cut_row();
}

#endif /* EXT2_REFUSED_ROWS_H_ */
