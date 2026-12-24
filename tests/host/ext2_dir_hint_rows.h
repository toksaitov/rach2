/*
 * ext2_dir_hint_rows.h: large directory lookups before and after changes
 * through the driver and repairs at a writable remount.
 */

#ifndef EXT2_DIR_HINT_ROWS_H_
#define EXT2_DIR_HINT_ROWS_H_

#define HINT_NAMES 800
#define HINT_SCALE 8740

/** The name of link `i`, in the caller's 64-byte buffer. */
static const char *hint_name(char *name, int i)
{
    snprintf(name, 64, "a_manual_page_of_some_length_%d.3.gz", i);
    return name;
}

/** Make a quarter of the directory. Return its cache visits, or zero if
 * a link could not be made. */
static uint64_t hint_quarter(void *d, int first, int count)
{
    uint64_t before = bcache_stat_visits();
    char name[64];
    int i;

    for (i = first; i < first + count; i++) {
        if (OPS->symlink(&mnt, d, hint_name(name, i), "/nix/store/x/share/man/man3/page") != 0) {
            return 0;
        }
    }
    return bcache_stat_visits() - before;
}

/** Make `count` links in four quarters. Print the cache's work in each. */
static int hint_populate(void *d, int count)
{
    uint64_t visits[4];
    int q;

    for (q = 0; q < 4; q++) {
        visits[q] = hint_quarter(d, q * (count / 4), count / 4);
        if (!visits[q]) {
            check(0, "all links in the large directory are made");
            return 0;
        }
    }
    printf("ext2_hosttest: %d links: cache visits by quarter: %llu %llu %llu %llu\n", count,
           (unsigned long long)visits[0], (unsigned long long)visits[1],
           (unsigned long long)visits[2], (unsigned long long)visits[3]);
    check(visits[3] <= 3 * visits[0], "the last quarter visits at most three times the first");
    return 1;
}

/** Check that a rename over a name keeps the source inode and that a
 * removal and reuse of an entry do not hide the name put back there. */
static void hint_changes(void *d)
{
    const char *old = "a_manual_page_of_some_length_0.3.gz";
    const char *dest = "a_manual_page_of_some_length_400.3.gz";
    uint64_t ino = names_ino(d, old), replaced = names_ino(d, dest);

    check(ino && replaced && ino != replaced && OPS->rename(&mnt, d, old, d, dest) == 0 &&
              names_gone(d, old) && names_ino(d, dest) == ino,
          "a rename over a name leaves the source inode at the destination");
    check(OPS->unlink(&mnt, d, dest) == 0 && names_gone(d, dest) &&
              OPS->symlink(&mnt, d, dest, "new") == 0 && names_ino(d, dest) != 0,
          "an unlinked name can be found again after reuse");
}

/** The inode named by `name` in a listing of `d`, or zero when absent.
 * Listings read the records directly. A read error fails the row. */
static uint64_t hint_listed(void *d, const char *name)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    uint64_t ino = 0;
    void *h;
    int rc = OPS->open(&mnt, d, 0, &h);

    if (rc != 0) {
        check(0, "the large directory opens for listing");
        return 0;
    }
    while ((rc = OPS->readdir(&mnt, h, &cursor, &ent)) > 0) {
        if (streq(ent.name, name)) {
            ino = ent.ino;
            break;
        }
    }
    check(rc >= 0, "the large directory's listing can be read");
    OPS->release(&mnt, h);
    return ino;
}

/** Fail the write of the destination's block during a rename. A lookup
 * must see the entry the failed write left in the buffer cache. */
static void hint_failed_write(struct ext2_node *d)
{
    const char *dest = "failed-rename";
    struct ext2_mount *em = ext2_em_of(&mnt);
    ext2_blk_t block;
    uint64_t ino, listed;
    int rc;

    if (OPS->symlink(&mnt, mnt.root, "outside", "source") != 0 ||
        !(ino = names_ino(mnt.root, "outside")) || !names_gone(d, dest)) {
        check(0, "the failed rename has a source and an absent destination");
        return;
    }
    ext2_node_lock(d);
    rc = ext2_block_at(em, d, d->add_from >> em->block_shift, &block);
    ext2_node_unlock(d);
    if (rc != 0 || !block) {
        check(0, "the block for the failed write is known");
        return;
    }
    fail_block = block;
    rc = OPS->rename(&mnt, mnt.root, "outside", d, dest);
    fail_block = -1;
    check(rc == -EIO, "the destination block's write fails during rename");
    listed = hint_listed(d, dest);
    check(listed == ino && names_ino(d, dest) == ino,
          "lookup and listing find the new name left in the cache after a failed write");
}

/** Mount read-only with an unused entry and a duplicate directory name.
 * Warm the summaries and the name cache before the writable remount. */
static void hint_repair(uint64_t bytes)
{
    const char *gone = "a_manual_page_of_some_length_700.3.gz";
    const char *kept = "a_manual_page_of_some_length_701.3.gz";
    char name[32];
    void *d, *shadow, *node = 0;
    uint64_t ino;
    int rc;

    if (!debugfs_script(wimg, "ssv state 0\nmkdir /shadow\nln /large/durable /shadow/stale\n"
                              "clri /large/a_manual_page_of_some_length_700.3.gz\n"
                              "freei /large/a_manual_page_of_some_length_700.3.gz\n")) {
        check(0, "the damaged entry for the remount is made");
        return;
    }
    use_image(wimg, bytes);
    if (mount_ro() != 0 || !(d = names_find(mnt.root, "large"))) {
        check(0, "the directory to be checked is held on a read-only mount");
        return;
    }
    ino = names_ino(d, kept);
    check(ino && names_gone(d, "absent"), "a negative lookup warms the read-only directory");
    shadow = names_find(mnt.root, "shadow");
    rc = shadow ? dcache_lookup(&mnt, shadow, "stale", &node) : -ENOENT;
    check(rc == 0 && dcache_name_of(&mnt, shadow, node, name, sizeof(name)) == 5 &&
              streq(name, "stale"),
          "the duplicate name is cached while the volume is read-only");
    check_log[0] = 0;
    check(OPS->remount(&mnt, 0, NULL) == 0 &&
              strstr(check_log, ": unused, its entry in directory ") && names_gone(d, gone) &&
              names_ino(d, kept) == ino,
          "the remount's check clears one name and the next lookup finds its neighbour");
    if (node) {
        void *found = 0;

        check(dcache_lookup(&mnt, shadow, "stale", &found) == -ENOENT &&
                  dcache_name_of(&mnt, shadow, node, name, sizeof(name)) == -ENOENT,
              "the remount forgets the duplicate name in both cache directions");
        check(OPS->path(&mnt, node, name, sizeof(name)) == 0 && streq(name, "/large/durable"),
              "the reverse lookup finds the surviving directory name");
        if (found) {
            OPS->put(&mnt, found);
        }
        OPS->put(&mnt, node);
    }
    dcache_forget_mount(&mnt);
    if (shadow) {
        OPS->put(&mnt, shadow);
    }
    OPS->put(&mnt, d);
    check(unmount_rw() == 0 && e2fsck_clean(wimg), "the remount's repairs leave a clean volume");
}

/** The counts of changes of names in directory `d`, which has `name`: a walk
 * stands beside a change of another name, and neither during nor after one
 * of its own; and a lookup made during a change keeps no answer. */
static void hint_counts(void *d, const char *name)
{
    struct walk_seen seen;
    void *node = 0, *found = 0;
    int during, rc;

    check(walk_seen_begin(&seen, NULL) && dcache_lookup(&mnt, d, name, &node) == 0 &&
              dcache_lookup_rcu(&mnt, d, name, &found, &seen) == 0 && found == node &&
              seen.n == 1 && dcache_seen_still(&seen),
          "a walk finds a cached name and stands with nothing changed");
    dcache_change_begin(&mnt, d, "another");
    check(dcache_seen_still(&seen) && dcache_lookup_rcu(&mnt, d, name, &found, &seen) == 0,
          "a change of another name does not concern the walk");
    dcache_change_end(&mnt, d, "another");
    check(dcache_seen_still(&seen), "nor once it has ended");
    dcache_change_begin(&mnt, d, name);
    during = dcache_seen_still(&seen) || dcache_seen(&seen, &mnt, d, name);
    rc = dcache_lookup_rcu(&mnt, d, name, &found, &seen);
    during |= rc != -EBUSY && rc != -EAGAIN;
    dcache_forget(&mnt, d, name);
    if (node) {
        OPS->put(&mnt, node);
        node = 0;
    }
    check(!during && dcache_lookup(&mnt, d, name, &node) == 0,
          "a change of the name sends the walk away, and the type still answers");
    dcache_change_end(&mnt, d, name);
    seen.n = 0;
    check(dcache_lookup_rcu(&mnt, d, name, &found, &seen) == -EAGAIN,
          "the answer of a lookup made during the change is not kept");
    if (node) {
        OPS->put(&mnt, node);
        node = 0;
    }
    check(dcache_lookup(&mnt, d, name, &node) == 0 &&
              dcache_lookup_rcu(&mnt, d, name, &found, &seen) == 0 && found == node &&
              dcache_seen_still(&seen),
          "the next lookup's is");
    if (node) {
        OPS->put(&mnt, node);
    }
}

/** Make the directory under a writable mount and exercise its lookups
 * before and after a new mount, then with a check and a write failure. */
static void dir_hint_rows(void)
{
    uint64_t bytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    void *d;
    uint64_t ino;

    use_image(wimg, bytes);
    if (mount_flags(0) != 0 || OPS->mkdir(&mnt, mnt.root, "large", 0755) != 0 ||
        !(d = names_find(mnt.root, "large"))) {
        check(0, "the large directory is made");
        return;
    }
    if (!hint_populate(d, HINT_NAMES)) {
        names_end_volume(d, 0, "the partial directory unmounts");
        return;
    }
    hint_changes(d);
    check(OPS->mkdir(&mnt, d, "durable", 0755) == 0, "make the directory the duplicate names");
    ino = names_ino(d, "a_manual_page_of_some_length_799.3.gz");
    names_end_volume(d, 0, "the directory unmounts cleanly after renames and unlinks");
    hint_repair(bytes);
    if (mount_rw() != 0 || !(d = names_find(mnt.root, "large"))) {
        check(0, "the large directory opens again after the unmount");
        return;
    }
    check(ino && names_ino(d, "a_manual_page_of_some_length_799.3.gz") == ino,
          "a fresh mount finds the same inode at a name near the end");
    hint_counts(d, "a_manual_page_of_some_length_799.3.gz");
    hint_failed_write(d);
    OPS->put(&mnt, d);
    (void)unmount_rw();
}

/** The system-path workload's link count on an otherwise quiet volume. */
static void dir_hint_scale_row(void)
{
    uint64_t bytes = build_image(wimg, 4096, 128, PROFILE, 192, "tree");
    void *d;

    use_image(wimg, bytes);
    if (mount_flags(0) != 0 || OPS->mkdir(&mnt, mnt.root, "large", 0755) != 0 ||
        !(d = names_find(mnt.root, "large"))) {
        check(0, "the directory for 8740 links is made");
        return;
    }
    (void)hint_populate(d, HINT_SCALE);
    names_end_volume(d, 0, "the volume with 8740 links unmounts cleanly");
}

#endif
