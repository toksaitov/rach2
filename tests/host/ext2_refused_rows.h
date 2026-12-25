/*
 * ext2_refused_rows.h: rows of ext2_hosttest.c, which includes this file
 * after ext2_keptname_rows.h, for an operation on names that the heap refuses
 * an allocation: it is done whole or not at all, and loses no block.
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
static void refused_rows(void)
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

#endif /* EXT2_REFUSED_ROWS_H_ */
