/*
 * fat_remount_rows.h: rows of fat32_hosttest.c and exfat_hosttest.c, which
 * include this file after fat_undo_rows.h, for a remount between read-only and
 * writable. A volume made read-only has everything on the medium, its dirty
 * mark cleared and nothing left in the disk's cache; one made writable has the
 * mark on the medium before its first change, after the check that a dirty
 * volume gets at a writable mount. A removed file that is held, or whose
 * clusters are not free yet, keeps the volume writable. When a write or a flush
 * of the change fails, the medium is marked dirty or has everything. The file
 * that includes this one gives `ns_hook`, `remount_marked` and the REMOUNT_
 * names: a fixture that is dirty with a clean tree, one with a surplus tail and
 * the file it hangs off, and one that the check refuses.
 */
#ifndef FAT_REMOUNT_ROWS_H_
#define FAT_REMOUNT_ROWS_H_

/** Remount as the VFS does, which stores the flags once the type agrees. */
static int remount(uint32_t flags, const char *options)
{
    int rc = OPS->remount ? OPS->remount(&mnt, flags, options) : -EINVAL;

    if (rc == 0) {
        mnt.flags = flags;
    }
    return rc;
}

/** Make `name` in the root with 700 bytes of the pattern: 0 or -errno. */
static int remount_make(const char *name)
{
    void *n = 0;
    int rc;

    vfs_ns_lock(&mnt);
    rc = OPS->create(&mnt, mnt.root, name, 0644, &n);
    vfs_ns_unlock(&mnt);
    if (rc == 0) {
        rc = write_at(n, pattern, 700, 0) == 0 ? 0 : -EIO;
        OPS->put(&mnt, n);
    }
    return rc;
}

/** Whether the file at `path` has the bytes `remount_make` wrote. */
static int remount_reads(const char *path)
{
    int err, ok;
    void *n = walk(path, &err);

    ok = n && read_all(n, back, sizeof(back)) == 700 && __builtin_memcmp(back, pattern, 700) == 0;
    if (n) {
        OPS->put(&mnt, n);
    }
    return ok;
}

/** Whether nothing waits in the disk's cache and the medium's mark is
 * `dirty`. */
static int remount_on_medium(int dirty)
{
    return model.npending == 0 && remount_marked(medium) == dirty;
}

/** Unmount as the VFS does, and have the walk find the volume clean. */
static void remount_end(const char *what)
{
    check(OPS->prepare_unmount(&mnt) == 0, "the unmount after a remount");
    unmount_image();
    settle();
    check_consistent(what, 0);
}

/** From writable to read-only and back, with a file and the root held. */
static void remount_both_ways_row(void)
{
    struct vfs_statfs before, after;
    int writes, err;
    void *held;

    load("");
    check(undo_mount(0) == 0 && remount_make("first") == 0, "a file is written");
    held = walk("/first", &err);
    check(remount(VFS_MS_RDONLY, "") == 0, "a writable volume is made read-only");
    check(remount_on_medium(0), "with all of it on the medium, marked clean");
    check_consistent("and the walk finds it clean while it is mounted", 0);
    check(remount_reads("/first") && remount_make("none") == -EROFS,
          "the file reads and a create is refused");
    check(held && write_at(held, pattern, 1, 0) != 0, "and so is a write to a file that was held");
    writes = writes_made;
    check(remount(VFS_MS_RDONLY, "") == 0 && writes_made == writes,
          "a second remount to read-only writes nothing");
    check(OPS->statfs(&mnt, &before) == 0, "the free clusters are counted");
    check(remount(0, "") == 0, "a read-only volume is made writable");
    check(remount_on_medium(1), "with the mark on the medium before the first change");
    check(OPS->statfs(&mnt, &after) == 0 && after.bfree == before.bfree,
          "and as many clusters free as before");
    check(held && write_at(held, pattern, 700, 0) == 0 && remount_make("second") == 0,
          "it takes a write to the held file and a new one");
    check(remount(0, "") == 0 && remount_marked(medium) && remount_reads("/second"),
          "a remount that changes nothing keeps the mark");
    if (held) {
        OPS->put(&mnt, held);
    }
    remount_end("a volume remounted both ways is clean");
    check(undo_mount(1) == 0 && remount_reads("/first") && remount_reads("/second"),
          "and has both files");
    check(remount(0, "") == 0 && remount_make("third") == 0, "a read-only mount is made writable");
    remount_end("and leaves the volume clean");
}

/* What the remount amid a free answered. */
static int remount_amid;

/** The remount that comes as a put is about to free a file's clusters. */
static void remount_amid_free(void)
{
    remount_amid = remount(VFS_MS_RDONLY, "");
}

/** A removed file or directory keeps the volume writable while it is held and
 * until its clusters are free. */
static void remount_removed_row(int dir)
{
    int err, rc;
    void *n;

    load("");
    check(undo_mount(0) == 0 && remount_make("first") == 0, "a file is written");
    if (dir) {
        vfs_ns_lock(&mnt);
        check(OPS->mkdir(&mnt, mnt.root, "sub", 0755) == 0, "a directory is made");
        vfs_ns_unlock(&mnt);
    }
    n = walk(dir ? "/sub" : "/first", &err);
    vfs_ns_lock(&mnt);
    rc = dir ? OPS->rmdir(&mnt, mnt.root, "sub") : OPS->unlink(&mnt, mnt.root, "first");
    vfs_ns_unlock(&mnt);
    check(n && rc == 0, "a held file or directory is removed");
    check(remount(VFS_MS_RDONLY, "") == -EBUSY, "which keeps the volume from read-only");
    check(remount_make("second") == 0, "and the volume takes a new file");
    remount_amid = 0;
    ns_hook = remount_amid_free;
    if (n) {
        OPS->put(&mnt, n);
    }
    check(!ns_hook && remount_amid == -EBUSY, "and so does the free of its clusters");
    ns_hook = 0;
    check(remount(VFS_MS_RDONLY, "") == 0 && remount_on_medium(0),
          "with them free the volume is made read-only");
    check_consistent("and no cluster is lost", 0);
    unmount_image();
}

/** Whether the medium `what` that a crash left is marked dirty, or is clean and
 * has the file. */
static int remount_sound(const unsigned char *what)
{
    int sound;

    load_snapshot(what);
    if (remount_marked(image)) {
        return 1;
    }
    sound = run_check(check_out, sizeof(check_out)) == 0 && undo_mount(1) == 0 &&
            remount_reads("/first");
    unmount_image();
    return sound;
}

/** The change to `flags` with its write, or its flush, `k` failing, after which
 * the disk takes no write from the driver: whether there was a write or a flush
 * `k`. */
static int remount_fails(uint32_t flags, int flush, int k)
{
    int rc, hit;
    char what[160];

    load("");
    check(undo_mount(flags == 0) == 0, "the volume mounts");
    if (flags != 0) {
        check(remount_make("first") == 0, "a file is written");
    }
    if (flush) {
        model.fail_barrier = model.barriers + k;
    } else {
        write_fail_in = k;
    }
    rc = remount(flags, "");
    hit = flush ? model.failed : write_fail_in == 0;
    write_fail_in = model.fail_barrier = 0;
    snprintf(what, sizeof(what), "a remount to %s with its %s %d failing answers %d",
             flags ? "read-only" : "writable", flush ? "flush" : "write", k, rc);
    check(hit ? rc == -EIO : rc == 0, what);
    if (hit && flags == 0) {
        check(remount_make("second") == -EROFS, "and leaves the volume read-only");
    }
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snaps[0]);
    devmodel_snapshot(&model, DEVMODEL_PENDING_MAX, snaps[1]);
    unmount_image();
    dev.flags &= ~BLOCK_WRITE_FAILED;
    if (flags != 0) {
        check(remount_sound(snaps[0]) && remount_sound(snaps[1]),
              "and leaves the medium marked dirty, or clean and whole");
    }
    return hit;
}

/** A dirty volume is checked before it is made writable. */
static void remount_dirty_row(void)
{
    long size;
    int err;
    void *n;

    load(REMOUNT_DIRTY);
    check(undo_mount(1) == 0 && remount(0, "") == 0 && remount_make("first") == 0,
          "a dirty volume with a clean tree is made writable");
    remount_end("and is clean after it");

    load(REMOUNT_TAIL);
    check(undo_mount(1) == 0, "a volume with a surplus tail mounts read-only");
    n = walk(REMOUNT_TAIL_FILE, &err);
    size = n ? read_all(n, back, sizeof(back)) : -1;
    check(size > 0 && remount(0, "") == 0, "and is repaired as it is made writable");
    check(n && read_all(n, back, sizeof(back)) == size && write_at(n, pattern, 700, size) == 0,
          "and the file the tail hung off, held meanwhile, reads and grows");
    if (n) {
        OPS->put(&mnt, n);
    }
    remount_end("and has no surplus tail and no lost cluster");

    load(REMOUNT_BAD);
    devmodel_copy(image_before, image, IMG_BYTES);
    check(undo_mount(1) == 0 && remount(0, "") == -EROFS, "a volume the check refuses stays so");
    check(__builtin_memcmp(image_before, image, IMG_BYTES) == 0 && remount_make("none") == -EROFS,
          "read-only, with nothing written");
    unmount_image();
}

/** Every row of a remount. */
static void remount_rows(void)
{
    int k;

    remount_both_ways_row();
    remount_removed_row(0);
    remount_removed_row(1);
    for (k = 1; remount_fails(VFS_MS_RDONLY, 0, k); k++) {
    }
    check(k > 2, "a remount to read-only writes");
    for (k = 1; remount_fails(VFS_MS_RDONLY, 1, k); k++) {
    }
    check(k > 2, "and flushes before the mark is cleared and after");
    for (k = 1; remount_fails(0, 0, k); k++) {
    }
    check(k > 1, "a remount to writable writes");
    for (k = 1; remount_fails(0, 1, k); k++) {
    }
    check(k > 1, "and flushes");
    remount_dirty_row();
}

#endif
