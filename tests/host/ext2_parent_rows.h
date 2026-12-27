/*
 * ext2_parent_rows.h: the `..` of a removed directory of ext2, included by
 * ext2_hosttest.c for a volume without a journal and by ext2_names_hosttest.c
 * for one with it. A removed directory holds the one it was in, as Linux's
 * dentry does, so its `..` finds that directory also once it is removed, and
 * the last put of the first gives back the inodes and the blocks of both. The
 * includer has `last_puts` and `last_puts_counted`, which its `inotify_gone`
 * counts: the last puts of removed inodes, and those made while another
 * caller's free, or the same one's, was still counted in the mount's writers.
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

/** The free inodes of the volume mounted at `mnt`, above its free blocks. */
static uint64_t parent_free(void)
{
    struct vfs_statfs st;

    (void)PARENT_OPS->statfs(&mnt, &st);
    return st.ffree << 32 | st.bfree;
}

/** The `..` of a held directory from its removal, by rmdir or with `over` by a
 * rename, on the volume mounted at `mnt`, which counts no damage: the one it
 * was in, removed too and held by nobody else, whose own `..` is the one
 * above. The put of the first frees both. */
static void parent_rows(int over)
{
    struct ext2_node *top = mnt.root;
    uint64_t was = parent_free();
    struct ext2_node *up = parent_mkdir(top, over ? "over" : "up");
    struct ext2_node *in = up ? parent_mkdir(up, "in") : 0;
    void *found = 0;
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
    check(parent_number(in) == (long)ino, "and when only the inner one holds it");
    check(PARENT_OPS->lookup(&mnt, in, "x", &found) == -ENOENT, "no other name is in it");
    if (PARENT_OPS->lookup(&mnt, in, "..", &found) == 0) {
        check(((struct ext2_node *)found)->nlink == 0 && parent_number(found) == (long)top->ino,
              "the outer one has no name, and its .. is the one above");
        PARENT_OPS->put(&mnt, found);
    }
    check(ext2_node_there(ext2_em_of(&mnt), ino), "the outer one is in memory until then");
    PARENT_OPS->put(&mnt, in);
    check(!ext2_node_there(ext2_em_of(&mnt), ino), "and leaves it with the inner one");
    check(parent_free() == was, "whose put gives back the inodes and the blocks of both");
    check(parent_reused(top, over ? 'o' : 'n', ino), "a new directory gets its number");
    check(!(ext2_em_of(&mnt)->state & EXT2_ERROR_FS), "and none of it is taken for damage");
}

#define PARENT_DEEP 150 /* the directories of `parent_deep` */

/** A row of directories, each in the one before, all removed while the
 * innermost alone is held: `..` climbs from it through all of them, and its put
 * frees all, the end of each beginning before that of the one below it has left
 * the mount's writers. */
static void parent_deep(void)
{
    static uint32_t numbers[PARENT_DEEP];
    static struct ext2_node *dirs[PARENT_DEEP + 1];
    uint64_t was = parent_free();
    struct ext2_node *at;
    void *up;
    int i, made = 0, gone = 0, wrong = 0;

    dirs[0] = mnt.root;
    for (i = 0; i < PARENT_DEEP && (dirs[i + 1] = parent_mkdir(dirs[i], "d")) != 0; i++) {
        numbers[i] = dirs[i + 1]->ino;
        made++;
    }
    check(made == PARENT_DEEP, "a row of directories is made");
    for (i = made; i > 0; i--) {
        gone += parent_rmdir(dirs[i - 1], "d") == 0;
        if (i < made) {
            PARENT_OPS->put(&mnt, dirs[i]);
        }
    }
    check(gone == made, "and removed from the innermost on");
    at = dirs[made];
    PARENT_OPS->hold(&mnt, at);
    for (i = made - 1; i >= 0 && !wrong; i--) {
        wrong =
            at->ino != numbers[i] || at->nlink != 0 || PARENT_OPS->lookup(&mnt, at, "..", &up) != 0;
        if (!wrong) {
            PARENT_OPS->put(&mnt, at);
            at = up;
        }
    }
    check(!wrong && at == mnt.root, ".. climbs from the innermost through all of them");
    PARENT_OPS->put(&mnt, at);
    last_puts = last_puts_counted = 0;
    PARENT_OPS->put(&mnt, dirs[made]);
    check(last_puts == made, "the put of the innermost is the last of every one");
    check(last_puts_counted == made - 1, "each but the first while the one below is a writer");
    check(ext2_em_of(&mnt)->writers == 0, "and no writer is left");
    check(parent_free() == was, "which gives back the inodes and the blocks of all");
}

#endif
