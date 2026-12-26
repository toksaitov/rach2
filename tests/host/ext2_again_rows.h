/*
 * ext2_again_rows.h: rows of ext2_hosttest.c, which includes this file after
 * its other rows: a mount made writable once somebody else, `e2fsck` on the
 * file of the mounted image, has changed the volume.
 */

#ifndef EXT2_AGAIN_ROWS_H_
#define EXT2_AGAIN_ROWS_H_

/** Have `e2fsck -fy` repair the mounted image `img`, or with `script` debugfs
 * change it, and open the image anew, since the C library keeps bytes of it as
 * they were. The mount and the cache know nothing of it. 1, or 0 when the tool
 * failed. */
static int again_changed(const char *img, const char *script)
{
    int ok = script ? debugfs_script(img, script)
                    : ext2_fixture_fsck(img, "-fy", fix_path("again.out")) == 1;

    fclose(image);
    image = fopen(img, "r+b");
    return ok && image != 0;
}

/** Make the volume of these rows at `img` with the damage `script`, valid by
 * its superblock and last checked long ago, and mount it with `flags` and
 * `options`. 1, or 0 with nothing mounted. */
static int again_mounted(const char *img, const char *script, uint32_t flags, const char *options)
{
    char cmd[512];
    int rc;

    snprintf(cmd, sizeof(cmd), "ssv lastcheck 20200101\nssv state 1\n%s", script);
    wbytes = build_image(img, 4096, 128, PROFILE, 16, "tree");
    if (!debugfs_script(img, cmd)) {
        check(0, "the volume to be repaired is made");
        return 0;
    }
    use_image(img, wbytes);
    rc = mount_options(flags, options);
    check(rc == 0, "the volume to be repaired mounts");
    return rc == 0;
}

/** Forget the names of the volume at `img`, unmount it and have `e2fsck` find
 * it clean. */
static void again_judged(const char *img, const char *what)
{
    dcache_forget_mount(&mnt);
    check(unmount_rw() == 0 && e2fsck_clean(img), what);
}

/**
 * A volume mounted to read, of which the inode of /hello.txt has a wrong count
 * of links and the first group a wrong count of free blocks: both are in memory
 * once the names are read. `e2fsck` repairs the image, and a remount to write
 * must go by the repaired volume: a file made then changes the same blocks.
 */
static void again_counts_row(void)
{
    const char *img = fix_path("again.ext2");
    int err, rc;
    void *n;

    if (!again_mounted(img, "sif /hello.txt links_count 3\nset_bg 0 free_blocks_count 77\n",
                       rw_flags | VFS_MS_RDONLY, "")) {
        return;
    }
    n = walk("/hello.txt", &err);
    check(n && ((struct ext2_node *)n)->nlink == 3, "the wrong count of links is read");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(again_changed(img, 0), "e2fsck repairs the image under the mount");
    rc = OPS->remount(&mnt, rw_flags, NULL);
    check(rc == 0, "a remount to write of the repaired volume");
    mnt.flags = rw_flags;
    n = make_file(mnt.root, "after", &rc);
    check(n && write_at(n, pattern, 9000, 0) == 0, "writes a file");
    if (n) {
        OPS->put(&mnt, n);
    }
    again_judged(img, "and writes nothing back that e2fsck repaired");
    check(debugfs_number(img, "stat /hello.txt", "Links: ") == 2,
          "the repaired inode in the same block among it");
}

/**
 * The same volume with /hello.txt open across the repair of its inode. The
 * remount must be refused, since a store of the node in memory would undo the
 * repair, with the mount as it was and nothing written; and be made once the
 * file is closed.
 */
static void again_open_row(void)
{
    const char *img = fix_path("again.ext2");
    int err, rc;
    void *n;

    if (!again_mounted(img, "sif /hello.txt links_count 3\n", rw_flags | VFS_MS_RDONLY, "")) {
        return;
    }
    n = walk("/hello.txt", &err);
    check(n != 0 && again_changed(img, 0), "e2fsck repairs the inode of an open file");
    snapshot(img, wbytes);
    rc = OPS->remount(&mnt, rw_flags, NULL);
    check(rc == -EUCLEAN && strstr(last_warn, "in use and changed on the disk") != 0,
          "a remount to write is refused while the file is open");
    check(make_file(mnt.root, "new", &rc) == 0 && rc == -EROFS && image_equals_snap(img, wbytes),
          "and the mount goes on reading and writes nothing");
    if (n) {
        OPS->put(&mnt, n);
    }
    rc = OPS->remount(&mnt, rw_flags, NULL);
    check(rc == 0, "and it is made once the file is closed");
    mnt.flags = rw_flags;
    check(OPS->unlink(&mnt, mnt.root, "hello.txt") == 0, "the file is removed");
    again_judged(img, "and the volume is clean");
}

/**
 * Two directories that stay open: /many, of whose names one is of a free inode,
 * and /shadow, of whose names one is of the directory /dir/sub. `e2fsck` clears
 * both entries, which changes the blocks and no inode. After the remount
 * neither the summary of a block nor the name cache may have the names.
 */
static void again_names_row(void)
{
    const char *img = fix_path("again.ext2");
    void *many, *shadow, *n = 0;
    int err, rc;

    if (!again_mounted(img, "mkdir /shadow\nln /dir/sub /shadow/stale\nclri /many/file7.txt\n",
                       rw_flags | VFS_MS_RDONLY, "")) {
        return;
    }
    many = walk("/many", &err);
    shadow = walk("/shadow", &err);
    if (!many || !shadow) {
        check(0, "the directories to be repaired are open");
        return;
    }
    rc = dcache_lookup(&mnt, shadow, "stale", &n);
    check(rc == 0, "the second name of a directory is read");
    if (rc == 0) {
        OPS->put(&mnt, n);
    }
    check(OPS->lookup(&mnt, many, "absent", &n) == -ENOENT, "and the block with the other name");
    check(again_changed(img, 0), "e2fsck clears both names");
    rc = OPS->remount(&mnt, rw_flags, NULL);
    check(rc == 0, "a remount to write with both directories open");
    mnt.flags = rw_flags;
    rc = dcache_lookup(&mnt, shadow, "stale", &n);
    check(rc == -ENOENT, "the name in the cache is gone");
    if (rc == 0) {
        OPS->put(&mnt, n);
    }
    n = make_file(many, "file7.txt", &rc);
    check(n && write_at(n, pattern, 5000, 0) == 0, "and a file takes the other");
    if (n) {
        OPS->put(&mnt, n);
    }
    OPS->put(&mnt, shadow);
    OPS->put(&mnt, many);
    again_judged(img, "and the volume is clean");
}

/**
 * A mount that a fault stopped with a removed file still open. `e2fsck` frees
 * the file's blocks, so a last put that freed them again would take them from
 * whoever has them by then: the remount to write is refused, and the unmount
 * writes nothing.
 */
static void again_stopped_row(void)
{
    const char *img = fix_path("again.ext2");
    int err, rc;
    void *n, *deep;

    if (!again_mounted(img, "", 0, "errors=remount-ro")) {
        return;
    }
    n = walk("/dir/big.bin", &err);
    deep = walk("/dir", &err);
    check(n && deep && OPS->unlink(&mnt, deep, "big.bin") == 0 && OPS->sync(&mnt) == 0,
          "an open file is removed");
    if (deep) {
        OPS->put(&mnt, deep);
    }
    ext2_mark_error(mnt.priv);
    check((mnt.flags & VFS_MS_RDONLY) != 0, "a fault stops the mount");
    check(again_changed(img, 0), "e2fsck frees the removed file");
    snapshot(img, wbytes);
    rc = OPS->remount(&mnt, 0, NULL);
    check(rc == -EUCLEAN && strstr(last_warn, "checked since") != 0,
          "a remount to write is refused, which would free it again");
    if (n) {
        OPS->put(&mnt, n);
    }
    again_judged(img, "and the unmount leaves the repaired volume clean");
    check(image_equals_snap(img, wbytes), "with nothing written to it");
}

/** The rows of a volume changed under a mount that is then made writable. */
static void again_rows(void)
{
    again_counts_row();
    again_open_row();
    again_names_row();
    again_stopped_row();
}

#endif
