/*
 * ext2_parent_rows.h: the `..` of a removed directory of ext2, included by
 * ext2_hosttest.c for a volume without a journal and by ext2_names_hosttest.c
 * for one with it. A removed directory names the one it was in by number alone,
 * so its `..` must find that directory while it lives, and nothing after.
 */

#ifndef EXT2_PARENT_ROWS_H_
#define EXT2_PARENT_ROWS_H_

#define PARENT_OPS (vfs_ext2_type.ops)

/** The number of the `..` of the directory `d`, or an error below 0. */
static long parent_number(struct ext2_node *d)
{
    void *up = 0;
    long rc = PARENT_OPS->lookup(&mnt, d, "..", &up);

    if (rc == 0) {
        rc = ((struct ext2_node *)up)->ino;
        PARENT_OPS->put(&mnt, up);
    }
    return rc;
}

/** Make the directory `name` in `dir`: its node, held, or NULL. */
static struct ext2_node *parent_mkdir(struct ext2_node *dir, const char *name)
{
    void *node = 0;
    int rc;

    PARENT_OPS->lock_node(&mnt, dir);
    rc = PARENT_OPS->mkdir(&mnt, dir, name, 0755);
    PARENT_OPS->unlock_node(&mnt, dir);
    return rc == 0 && PARENT_OPS->lookup(&mnt, dir, name, &node) == 0 ? node : 0;
}

/** Remove the empty directory `name` of `dir`: 0 or -errno. */
static int parent_rmdir(struct ext2_node *dir, const char *name)
{
    int rc;

    PARENT_OPS->lock_node(&mnt, dir);
    rc = PARENT_OPS->rmdir(&mnt, dir, name);
    PARENT_OPS->unlock_node(&mnt, dir);
    return rc;
}

/** Take the held directory "in" of `up` away: by rmdir, or with `over` by the
 * rename of another over it, which rmdir then removes. 0 or -errno. */
static int parent_loses(struct ext2_node *up, int over)
{
    struct ext2_node *from = over ? parent_mkdir(up, "from") : 0;
    int rc = 0;

    if (from) {
        PARENT_OPS->put(&mnt, from);
        PARENT_OPS->lock_node(&mnt, up);
        rc = PARENT_OPS->rename(&mnt, up, "from", up, "in");
        PARENT_OPS->unlock_node(&mnt, up);
    }
    return rc == 0 ? parent_rmdir(up, "in") : rc;
}

/** Make directories in `top`, whose names begin with `letter`, until one has
 * the number `ino`: whether one got it. */
static int parent_reused(struct ext2_node *top, char letter, uint32_t ino)
{
    char name[4] = "n00";
    int i, got = 0;

    for (i = 0; i < 100 && !got; i++) {
        struct ext2_node *n;

        name[0] = letter;
        name[1] = (char)('0' + i / 10);
        name[2] = (char)('0' + i % 10);
        n = parent_mkdir(top, name);
        if (!n) {
            break;
        }
        got = n->ino == ino;
        PARENT_OPS->put(&mnt, n);
    }
    return got;
}

/** The `..` of a held directory from its removal, by rmdir or with `over` by a
 * rename, until the number of the one it was in is another's, on the volume
 * mounted at `mnt`, which counts no damage. */
static void parent_rows(int over)
{
    struct ext2_node *top = mnt.root;
    struct ext2_node *up = parent_mkdir(top, over ? "over" : "up");
    struct ext2_node *in = up ? parent_mkdir(up, "in") : 0;
    uint32_t ino;

    check(in != 0, "two directories, one in the other, are made and held");
    if (!in) {
        return;
    }
    ino = up->ino;
    check(parent_loses(up, over) == 0 && in->nlink == 0, "the inner one is removed");
    check(parent_number(in) == (long)ino, "and its .. is the one it was in");
    check(parent_rmdir(top, over ? "over" : "up") == 0 && parent_number(in) == (long)ino,
          "and is so when that one is removed too, and held");
    PARENT_OPS->put(&mnt, up);
    check(parent_number(in) == -ENOENT, "a .. that is freed is ENOENT");
    check(parent_reused(top, over ? 'o' : 'n', ino), "a new directory gets its number");
    check(parent_number(in) == -ENOENT, "and the .. does not find that one");
    check(!(ext2_em_of(&mnt)->state & EXT2_ERROR_FS), "and none of it is taken for damage");
    PARENT_OPS->put(&mnt, in);
}

#endif
