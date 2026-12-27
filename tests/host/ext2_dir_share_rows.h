/*
 * ext2_dir_share_rows.h: what goes on in a directory while others share its
 * lock, and a listing in batches against one by single entries; and a read of a
 * file into page frames while others share its lock.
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

    ext2_node_lock_shared(d);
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
    ext2_node_unlock_shared(d);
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

#define SHARE_PAGES 8

/** Fill the pages of `want`, with page 3 full of `mark`. */
static void share_fill(uint8_t (*want)[4096], uint8_t mark)
{
    uint32_t i;

    for (i = 0; i < SHARE_PAGES; i++) {
        memset(want[i], i == 3 ? mark : (int)(i + 1), 4096);
    }
}

/** Whether `read_frames` fills eight frames with the bytes of `want` from the
 * open file `h`. */
static int share_reads(void *h, uint8_t (*want)[4096])
{
    static uint8_t got[SHARE_PAGES + 1][4096];
    uintptr_t at = ((uintptr_t)got + 4095) & ~(uintptr_t)4095, frames[SHARE_PAGES];
    uint32_t i;

    for (i = 0; i < SHARE_PAGES; i++) {
        frames[i] = at + i * 4096;
    }
    memset(got, 0xEE, sizeof(got));
    return OPS->read_frames(&mnt, h, 0, SHARE_PAGES, frames, 0) == SHARE_PAGES &&
           memcmp((void *)at, want, SHARE_PAGES * 4096) == 0;
}

/** A process reads a file into page frames while another shares the file's
 * lock, and one whose blocks are in the cache, newer than the device, once
 * nobody does; on blocks of `bs` bytes. */
static void file_share_judge(uint32_t bs)
{
    static uint8_t want[SHARE_PAGES][4096];
    uint64_t bytes = build_image(wimg, bs, 128, PROFILE, 16, "tree");
    struct ext2_node *n = 0;
    void *d = 0, *h = 0;
    int ok;

    use_image(wimg, bytes);
    share_fill(want, 4);
    ok = mount_flags(0) == 0 && OPS->create(&mnt, mnt.root, "frames", 0644, &d) == 0 &&
         write_at(d, want, sizeof(want), 0) == 0;
    if (d) {
        OPS->put(&mnt, d);
    }
    ok = ok && unmount_rw() == 0 && bcache_invalidate(&dev) == 0 && mount_flags(0) == 0 &&
         (d = names_find(mnt.root, "frames")) && OPS->open(&mnt, d, 2, &h) == 0;
    check(ok, "a file of eight pages is made, and its volume mounted anew");
    if (!ok) {
        return;
    }
    n = d;
    ext2_node_lock_shared(n);
    current_proc = &proc_b;
    check(share_reads(h, want), "a process reads a file while another shares the file's lock");
    check(!sleep_lock_try(&n->lock) && proc_b.file_locks == 0, "and shares it for the time");
    current_proc = &proc_a;
    ext2_node_unlock_shared(n);
    check(n->lock.state == SLEEP_LOCK_FREE && proc_a.file_locks == 0,
          "every share of the file's lock is given back");
    share_fill(want, 0x99);
    check(OPS->write(&mnt, h, want[3], 4096, 3 * 4096) == 4096 && share_reads(h, want),
          "a page newer in the cache than on the device is read with those round it");
    check(n->lock.state == SLEEP_LOCK_FREE && proc_a.file_locks == 0,
          "and the lock, held alone from there on, is given back");
    OPS->release(&mnt, h);
    OPS->put(&mnt, d);
    check(unmount_rw() == 0, "the volume of the shared file is unmounted");
}

/** `file_share_judge` on blocks of a page and on smaller ones. */
static void file_share_rows(void)
{
    file_share_judge(4096);
    file_share_judge(1024);
}

#endif
