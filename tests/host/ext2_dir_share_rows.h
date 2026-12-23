/*
 * ext2_dir_share_rows.h: what goes on in a directory while others share its
 * lock, and a listing in batches against one by single entries.
 */

#ifndef EXT2_DIR_SHARE_ROWS_H_
#define EXT2_DIR_SHARE_ROWS_H_

#define SHARE_NAMES 600
#define SHARE_LIST  1024

/* A summary as ext2_dir.c lays it out, and the mark of one being stored. */
struct share_summary {
    uint32_t names[32];
    uint16_t room;
    volatile uint32_t mark;
};
#define SHARE_TAKEN 4u

/* A listing: each entry's inode and the cursor after it, and, for one in
 * batches, how many entries `share_put` takes before it refuses one. */
struct share_listing {
    uint64_t ino[SHARE_LIST];
    uint32_t next[SHARE_LIST];
    int count, take;
};

static struct ext2_node *share_dir; /* the rows' directory */

/** The `vfs_dirent_put` of a listing in batches. */
static int share_put(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct share_listing *l = arg;

    if (l->take-- == 0 || l->count == SHARE_LIST) {
        return 1;
    }
    l->ino[l->count] = ent->ino;
    l->next[l->count++] = next;
    return 0;
}

/** List `d` into `l`, entry by entry for a `batch` of 0, else so many entries
 * a call: 1, or 0 when a call failed. */
static int share_list(void *d, struct share_listing *l, int batch)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    void *h;
    int rc, before;

    l->count = 0;
    if (OPS->open(&mnt, d, 0, &h) != 0) {
        return 0;
    }
    do {
        before = l->count;
        if (batch) {
            l->take = batch;
            rc = OPS->iterate(&mnt, h, &cursor, share_put, l);
        } else {
            rc = OPS->readdir(&mnt, h, &cursor, &ent);
            l->take = 1;
            rc = rc == 1 ? share_put(l, &ent, cursor) : rc;
        }
    } while (rc == 0 && l->count > before);
    OPS->release(&mnt, h);
    return rc == 0;
}

/** Whether every name that `d` has is found, and an absent one is not. */
static int share_finds(void *d)
{
    char name[64];
    int i, ok = names_gone(d, "absent");

    for (i = 0; ok && i < SHARE_NAMES; i++) {
        ok = i % 7 == 3 ? names_gone(d, hint_name(name, i)) : names_ino(d, hint_name(name, i)) != 0;
    }
    return ok;
}

/** At a read, once the first block has its summary: a whole check goes by. */
static void share_check_passes(void)
{
    if (((struct share_summary *)share_dir->dir_hints)->mark) {
        read_pause = 0;
        ext2_em_of(&mnt)->dir_check_epoch += 2;
    }
}

/** The rows on the summaries of `d`, which has none and is not in the cache. */
static void share_summaries(struct ext2_node *d)
{
    struct ext2_mount *em = ext2_em_of(&mnt);
    uint32_t epoch = em->dir_check_epoch, blocks = (uint32_t)(d->size >> em->block_shift), i;
    struct share_summary *h;
    char name[64];
    int ok;

    share_dir = d;
    ok = names_gone(d, "absent");
    h = (struct share_summary *)d->dir_hints;
    check(ok && h && h[0].mark && h[1].mark == h[0].mark, "a lookup makes the summaries");
    if (!h) {
        return;
    }
    memset(h, 0, blocks * sizeof(*h));
    ok = bcache_invalidate(&dev) == 0;
    read_pause = share_check_passes;
    ok = ok && names_gone(d, "absent") && em->dir_check_epoch == epoch + 2 &&
         h[0].mark == (epoch << 2 | 2);
    read_pause = 0;
    for (i = 1; ok && i < blocks; i++) {
        ok = h[i].mark == 0;
    }
    check(ok, "one that a check overtakes stores no more of them");
    h[1].mark = SHARE_TAKEN;
    ok = share_finds(d) && h[1].mark == SHARE_TAKEN;
    h[1].mark = 0;
    check(ok && share_finds(d), "one leaves alone the summary another is storing");
    for (i = 0; ok && i < blocks; i++) {
        ok = h[i].mark == ((epoch + 2) << 2 | 2);
    }
    check(ok, "after the check each summary is made anew");
    hint_name(name, 1);
    for (i = 0; i < blocks; i++) {
        memset(h[i].names, 0, sizeof(h[i].names));
    }
    check(names_gone(d, name), "a lookup trusts them, here with their names taken out");
    em->dir_check_epoch += 2;
    check(share_finds(d) && (void *)d->dir_hints == h, "but none from before a check");
}

/** The rows on the directory `d`, with one name in seven removed. */
static void share_judge(struct ext2_node *d)
{
    static struct share_listing single, batch;
    int sizes[] = {1, 7, 100, SHARE_LIST}, i, same = 1;

    ext2_dir_share(d);
    current_proc = &proc_b;
    check(share_finds(d), "a process finds each name while another shares the directory's lock");
    check(share_list(d, &single, 0) && single.count == SHARE_NAMES - SHARE_NAMES / 7 + 1,
          "and lists each entry");
    for (i = 0; i < 4; i++) {
        same = same && share_list(d, &batch, sizes[i]) && batch.count == single.count &&
               memcmp(batch.ino, single.ino, single.count * sizeof(single.ino[0])) == 0 &&
               memcmp(batch.next, single.next, single.count * sizeof(single.next[0])) == 0;
    }
    check(same, "a listing in batches of any size gives the same entries and cursors");
    check(!sleep_lock_try(&d->lock), "nobody takes the lock alone meanwhile");
    current_proc = &proc_a;
    ext2_dir_unshare(d);
    check(d->lock.state == SLEEP_LOCK_FREE && proc_a.file_locks == 0 && proc_b.file_locks == 0,
          "every share of the lock is given back");
}

/** A directory of some blocks, whose lock two processes share for lookups and
 * listings, after a new mount, so that lookups make its summaries. */
static void dir_share_rows(void)
{
    uint64_t bytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    char name[64];
    void *d = 0;
    int i, ok;

    use_image(wimg, bytes);
    ok = mount_flags(0) == 0 && OPS->mkdir(&mnt, mnt.root, "shared", 0755) == 0 &&
         (d = names_find(mnt.root, "shared")) != 0;
    for (i = 0; ok && i < SHARE_NAMES; i++) {
        ok = OPS->symlink(&mnt, d, hint_name(name, i), "target") == 0;
    }
    for (i = 3; ok && i < SHARE_NAMES; i += 7) {
        ok = OPS->unlink(&mnt, d, hint_name(name, i)) == 0;
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    ok = ok && unmount_rw() == 0 && mount_flags(0) == 0 && (d = names_find(mnt.root, "shared"));
    check(ok, "a directory for processes that share its lock is made and mounted again");
    if (ok) {
        share_summaries(d);
        share_judge(d);
        names_end_volume(d, 0, "the volume of the shared directory is clean");
    }
}

#endif
