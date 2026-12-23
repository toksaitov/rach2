/*
 * ext2_async_rows.h: rows of ext2_hosttest.c, which includes this file after
 * the interruption matrix, for the operations on names of a mount that
 * writes back, which keep their order in the cache (`bcache_order_after`):
 * a create waits for no write, a rename in one directory block writes the
 * block once, a new file's fsync takes its name with it, and every sequence
 * of the matrix, synced, is stopped after each of its writes.
 */
#ifndef EXT2_ASYNC_ROWS_H_
#define EXT2_ASYNC_ROWS_H_

/**
 * The interruption matrix on a mount that writes back: each sequence runs
 * and then syncs the device, once to count the writes and then once for
 * each count k on the junk volume, stopped after write k, and the stop is
 * judged by the matrix's judges (`matrix_judge`). Nothing reaches the
 * device before the sync but what an eviction or a removal writes, so the
 * stops fall among the sync's writes, in the order the cache keeps; no
 * stop must keep a name, since a name is owed only once a sync or an
 * fsync ends.
 */
static void async_matrix_rows(void)
{
    int i, k, total = 0;

    for (i = 0; i < (int)(sizeof(sequences) / sizeof(sequences[0])); i++) {
        int n;

        wbytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
        use_image(wimg, wbytes);
        stop_after = -1;
        if (mount_flags(0) != 0) {
            check(0, "the write-back matrix's volume mounts");
            return;
        }
        writes_made = 0;
        op_mark = -1;
        check(sequences[i].run() == 0 && OPS->sync(&mnt) == 0,
              "a sequence of the write-back matrix runs and syncs");
        n = writes_made;
        check(unmount_rw() == 0 && e2fsck_clean(wimg),
              "and its volume unmounts clean on a mount that writes back");
        for (k = 1; k <= n; k++) {
            wbytes = build_junk_image();
            use_image(wimg, wbytes);
            stop_after = -1;
            if (mount_flags(0) != 0) {
                printf("  stop %d of '%s': %s\n", k, sequences[i].name, last_warn);
                check(0, "the write-back matrix's volume mounts again");
                return;
            }
            writes_made = 0;
            stop_after = k;
            (void)sequences[i].run();
            (void)OPS->sync(&mnt);
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            mnt.root = 0;
            bcache_device_gone(&dev);
            dev.flags = BLOCK_FAULT_SAFE;
            stop_after = -1;
            use_image(wimg, wbytes);
            matrix_judge(i, k, n, -1, " written back");
            total++;
        }
    }
    printf("ext2_hosttest: %d stops of the write-back matrix walked\n", total);
}

/** Make `name` in the root by the operation `op` of `async_create_row`:
 * 0 a create, 1 a mkdir, 2 a fast symlink, 3 a slow one, 4 a FIFO, 5 a
 * link of /hello.txt. 0, or -errno. */
static int async_make(int op, const char *name)
{
    static char target[200];
    void *n = 0;
    int rc;

    switch (op) {
    case 0:
        n = make_file(mnt.root, name, &rc);
        break;
    case 1:
        return OPS->mkdir(&mnt, mnt.root, name, 0755);
    case 2:
        return OPS->symlink(&mnt, mnt.root, name, "hello.txt");
    case 3:
        memset(target, 't', 199);
        target[199] = 0;
        return OPS->symlink(&mnt, mnt.root, name, target);
    case 4:
        rc = OPS->mknod(&mnt, mnt.root, name, 0010644, 0, &n);
        break;
    case 5:
        n = walk("/hello.txt", &rc);
        if (n) {
            rc = OPS->link(&mnt, mnt.root, name, n);
        }
        break;
    default:
        return -EINVAL;
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    return rc;
}

/**
 * On a mount that writes back, under a cache of 8192 buffers, 64 files
 * made by each of a create, a mkdir, a fast and a slow symlink, a FIFO and
 * a link, in a directory that grows past its first block: none writes the
 * device. The disk requests each waited for, reads of blocks the cache
 * lacks, and the writes are printed, as `ext2-create: result:`, and
 * `--creates-only` runs the row alone, so that its counts can be read over
 * other sources of the driver. A sync then writes them all, and the volume
 * is clean.
 */
static void async_create_row(void)
{
    static const char *const ops[] = {"create",       "mkdir", "fast symlink",
                                      "slow symlink", "mknod", "link"};
    char name[40], what[120];
    int op, i, rc = 0;

    wbytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    use_image(wimg, wbytes);
    stop_after = -1;
    bcache_set_limit(8192);
    if (mount_flags(0) != 0) {
        check(0, "the create row's volume mounts so that it writes back");
        bcache_set_limit(0);
        return;
    }
    for (op = 0; op < (int)(sizeof(ops) / sizeof(ops[0])); op++) {
        uint32_t waits = current_proc->disk_waits;
        int made = writes_made;

        for (i = 0; rc == 0 && i < 64; i++) {
            snprintf(name, sizeof name, "%c%d", 'a' + op, i);
            rc = async_make(op, name);
        }
        printf("ext2-create: result: 64 of %s: %u disk requests waited for, %d writes\n", ops[op],
               (unsigned)(current_proc->disk_waits - waits), writes_made - made);
        snprintf(what, sizeof what, "64 of %s on a mount that writes back write nothing", ops[op]);
        check(rc == 0 && writes_made == made, what);
    }
    check(OPS->sync(&mnt) == 0 && unmount_rw() == 0 && e2fsck_clean(wimg),
          "and a sync writes them, the volume clean");
    bcache_set_limit(0);
}

/**
 * Mount a fresh volume for a flush row so that it writes back, on a
 * write-through disk that answers writes from its volatile cache (a virtio
 * disk under QEMU's cache=writeback), with room in the cache below the dirty
 * limit for all the row dirties, and sync it. 1, or 0 with the row failed
 * and nothing mounted; `flush_row_end` follows either.
 */
static int flush_row_mount(void)
{
    wbytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    use_image(wimg, wbytes);
    stop_after = -1;
    bcache_set_limit(16384);
    dev.flags |= BLOCK_WRITE_THROUGH;
    dev.unflushed = 0;
    track_unflushed = 1;
    if (mount_flags(0) != 0) {
        check(0, "a flush row's volume mounts so that it writes back");
        return 0;
    }
    check(OPS->sync(&mnt) == 0, "a flush row's volume syncs after its mount");
    return 1;
}

/** End a flush row: unmount its volume, which must be clean, and give the
 * device and the cache back as the other rows have them. */
static void flush_row_end(void)
{
    if (mnt.root) {
        check(unmount_rw() == 0 && e2fsck_clean(wimg), "and the volume unmounts clean");
    }
    track_unflushed = 0;
    dev.flags &= ~BLOCK_WRITE_THROUGH;
    dev.unflushed = 0;
    bcache_set_limit(0);
}

/**
 * The flushes of a sync of 64 directories and 64 files made in the root: one
 * between each two levels of the orders the operations made, the new
 * directories' blocks, the root's inode, the new inodes and the root's
 * entries, and one at its end, 4 in all, where a flush for each block that
 * waits makes 197. Linux's ext4 driver, mounting the volume without a
 * journal, sends one flush for the sync and keeps no order across a crash.
 * The flushes are printed, as `ext2-flush: result:`.
 */
static void async_flush_row(void)
{
    char name[40];
    int i, rc = 0, sent;

    if (flush_row_mount()) {
        for (i = 0; rc == 0 && i < 64; i++) {
            snprintf(name, sizeof name, "d%d", i);
            rc = async_make(1, name);
            snprintf(name, sizeof name, "f%d", i);
            rc = rc ? rc : async_make(0, name);
        }
        sent = flushes_sent;
        check(rc == 0 && OPS->sync(&mnt) == 0, "64 mkdirs and 64 creates sync");
        sent = flushes_sent - sent;
        printf("ext2-flush: result: the sync of 64 mkdirs and 64 creates sent %d flushes\n", sent);
        check(sent <= 4,
              "and the sync sends one flush for each level of its orders and one at its end");
    }
    flush_row_end();
}

/* The directories `async_names_flush_row` makes in one, more than a look
 * along a block's way gathers and than the cache lists unflushed writes. */
#define ASYNC_NAMES 500

/**
 * The flushes of one directory block's write behind ASYNC_NAMES new names:
 * as many directories made in one, with no write of the device, then the
 * last of them removed, which writes the block that named it before it
 * returns. The block waits for the new inodes, those for the images of the
 * parent's inode, one for each name, and each image for its own directory's
 * block, which is 3 flushes. The names fill more than one block, and the
 * parent's growth into the second is 3 levels more: the second block's
 * first bytes wait for the inode of the name that needed it, and the
 * parent's new pointer waits for those bytes and the later inodes for the
 * pointer. So the removal sends 6 however many blocks a level has. A look
 * along the way that stops at an image which needs a flush, and does not
 * read the newer ones behind it, sends a flush for most names of the
 * first block, since the device takes one block a request. The flushes are
 * printed, as `ext2-flush: result:`.
 */
static void async_names_flush_row(void)
{
    char name[40];
    void *d = 0;
    int i, rc = 0, made, sent;

    if (flush_row_mount()) {
        if (OPS->mkdir(&mnt, mnt.root, "wide", 0755) == 0) {
            d = walk("/wide", &rc);
        }
        check(d && OPS->sync(&mnt) == 0, "an empty directory is on the medium");
    }
    if (d) {
        made = writes_made;
        for (i = 0; rc == 0 && i < ASYNC_NAMES; i++) {
            snprintf(name, sizeof name, "n%d", i);
            rc = OPS->mkdir(&mnt, d, name, 0755);
        }
        check(rc == 0 && writes_made == made, "500 directories made in it write nothing");
        sent = flushes_sent;
        check(OPS->rmdir(&mnt, d, name) == 0 && writes_made > made,
              "and the removal of the last writes its block and what the block waits for");
        sent = flushes_sent - sent;
        printf("ext2-flush: result: the rmdir behind %d new names sent %d flushes\n", ASYNC_NAMES,
               sent);
        check(sent >= 1 && sent <= 6, "with a flush for each level of the way, not for each name");
        OPS->put(&mnt, d);
    }
    flush_row_end();
}

/**
 * The flushes of temporary files: 64 made with no name and dropped, then 64
 * made in the root, closed and unlinked in turn under one name, send none.
 * Each takes back the inode the last one freed, whose free the device never
 * had, and the removal of a name the device never had waits in the cache.
 * The flushes are printed, as `ext2-flush: result:`.
 */
static void async_temp_flush_row(void)
{
    void *n;
    int i, rc = 0, sent;

    if (flush_row_mount()) {
        sent = flushes_sent;
        for (i = 0; rc == 0 && i < 64; i++) {
            n = 0;
            rc = OPS->tmpfile(&mnt, mnt.root, 0600, 0, &n);
            if (n) {
                OPS->put(&mnt, n);
            }
        }
        check(rc == 0, "64 files with no name are made and dropped");
        for (i = 0; rc == 0 && i < 64; i++) {
            n = make_file(mnt.root, "temp", &rc);
            if (n) {
                OPS->put(&mnt, n);
                rc = OPS->unlink(&mnt, mnt.root, "temp");
            }
        }
        check(rc == 0, "and 64 files are made and removed under one name");
        sent = flushes_sent - sent;
        printf("ext2-flush: result: 64 files with no name and 64 removed sent %d flushes\n", sent);
        check(sent == 0, "with no flush of the disk");
    }
    flush_row_end();
}

/* The files `async_lock_flush_row` writes, each behind a lock file. */
#define ASYNC_LOCKS 64

/**
 * The writes and flushes of files written as Nix writes a store path: a
 * lock file made, the file made beside it and written, and the lock removed,
 * given a byte to tell a waiter it is stale, and dropped, ASYNC_LOCKS times.
 * The lock's name is not the last added, since the file's comes after it,
 * and its removal still waits in the cache, since the device never had it;
 * its free leaves its inode's bit cleared in the bitmap, the next lock takes
 * the inode back, and the bitmap then holds what the device holds and needs
 * no write before the file's new inode. The free of the lock's block is
 * kept, so the block bitmap takes the next file's block with no write
 * first. So the rounds send no flush, and at most one write each, the inode
 * bitmap's, when the lock's free finds the file's set there. The flushes
 * and writes are printed, as `ext2-flush: result:`. The unmount makes the
 * kept frees, and e2fsck finds no block left taken.
 */
static void async_lock_flush_row(void)
{
    char name[40];
    void *lock, *f;
    int i, rc = 0, sent, made;

    if (flush_row_mount()) {
        sent = flushes_sent;
        made = writes_made;
        for (i = 0; rc == 0 && i < ASYNC_LOCKS; i++) {
            snprintf(name, sizeof name, "path%d", i);
            lock = make_file(mnt.root, "path.lock", &rc);
            f = lock ? make_file(mnt.root, name, &rc) : 0;
            if (f) {
                rc = write_at(f, name, (uint32_t)strlen(name), 0);
                OPS->put(&mnt, f);
            }
            if (lock) {
                rc = rc == 0 ? OPS->unlink(&mnt, mnt.root, "path.lock") : rc;
                rc = rc == 0 ? write_at(lock, "d", 1, 0) : rc;
                OPS->put(&mnt, lock);
            }
        }
        check(rc == 0, "64 files are each written behind a lock file");
        sent = flushes_sent - sent;
        made = writes_made - made;
        printf("ext2-flush: result: 64 files behind lock files sent %d flushes and %d writes\n",
               sent, made);
        check(sent == 0 && made <= ASYNC_LOCKS,
              "with no flush of the disk and at most one write a file");
    }
    flush_row_end();
}

/* The files of one block each that `async_late_space_row` makes and
 * removes, fewer than a mount keeps frees of. */
#define ASYNC_LATES 32

/**
 * Frees a mount keeps for later count as free, and an ENOSPC waits for
 * them: ASYNC_LATES files of a block each made in a directory, synced and
 * removed leave statfs's free count where it was before them, though their
 * bits stay set until a sync; then a file written a block at a time until
 * ENOSPC takes every block, the kept ones too, and statfs counts none free.
 */
static void async_late_space_row(void)
{
    struct vfs_statfs st;
    uint64_t before = 0, off = 0;
    char name[40];
    void *d = 0, *f;
    int i, rc, ready;

    if (flush_row_mount()) {
        rc = OPS->mkdir(&mnt, mnt.root, "late", 0755);
        d = rc == 0 ? walk("/late", &rc) : 0;
        ready = d && OPS->sync(&mnt) == 0 && OPS->statfs(&mnt, &st) == 0;
        check(ready, "a directory is made");
        if (!ready) {
            goto out;
        }
        before = st.bfree;
        for (i = 0; rc == 0 && i < ASYNC_LATES; i++) {
            snprintf(name, sizeof name, "k%d", i);
            f = make_file(d, name, &rc);
            if (f) {
                rc = write_at(f, pattern, 4096, 0);
                OPS->put(&mnt, f);
            }
        }
        check(rc == 0 && OPS->sync(&mnt) == 0, "32 files of a block each are made and synced");
        for (i = 0; rc == 0 && i < ASYNC_LATES; i++) {
            snprintf(name, sizeof name, "k%d", i);
            rc = OPS->unlink(&mnt, d, name);
        }
        check(rc == 0 && OPS->statfs(&mnt, &st) == 0 && st.bfree == before,
              "and removed, and statfs counts their blocks free again");
        f = make_file(mnt.root, "fill", &rc);
        while (f && (rc = write_at(f, pattern, 4096, off)) == 0) {
            off += 4096;
        }
        if (f) {
            OPS->put(&mnt, f);
        }
        check(rc == -ENOSPC && OPS->statfs(&mnt, &st) == 0 && st.bfree == 0,
              "a file written to ENOSPC takes every block, the kept ones too");
    }
out:
    if (d) {
        OPS->put(&mnt, d);
    }
    flush_row_end();
}

/* The directory of the files that the kept-free rows make and remove. */
static void *late_dir;

/** Make in `late_dir` ASYNC_LATES files of a block each, and sync them; 0,
 * or the first error. */
static int late_make(void)
{
    char name[40];
    void *f;
    int i, rc = 0;

    for (i = 0; rc == 0 && i < ASYNC_LATES; i++) {
        snprintf(name, sizeof name, "k%d", i);
        f = make_file(late_dir, name, &rc);
        if (f) {
            rc = write_at(f, pattern, 4096, 0);
            OPS->put(&mnt, f);
        }
    }
    return rc == 0 ? OPS->sync(&mnt) : rc;
}

/** Remove the files of `late_make`, whose frees the mount keeps; 0, or the
 * first error. */
static int late_remove(void)
{
    char name[40];
    int i, rc = 0;

    for (i = 0; rc == 0 && i < ASYNC_LATES; i++) {
        snprintf(name, sizeof name, "k%d", i);
        rc = OPS->unlink(&mnt, late_dir, name);
    }
    return rc;
}

/**
 * A remount read-only makes the frees a mount keeps: ASYNC_LATES files of a
 * block each made, synced and removed leave their bits set, and a remount
 * read-only must leave a volume that e2fsck finds clean while it is mounted
 * so, with statfs's free count unchanged; a remount writable then mounts it
 * so again.
 */
static void async_late_remount_row(void)
{
    struct vfs_statfs st;
    uint64_t before = 0;
    int rc, ready;

    if (flush_row_mount()) {
        rc = OPS->mkdir(&mnt, mnt.root, "late", 0755);
        late_dir = rc == 0 ? walk("/late", &rc) : 0;
        ready = late_dir && late_make() == 0 && late_remove() == 0 && OPS->statfs(&mnt, &st) == 0;
        check(ready, "32 files of a block each are made, synced and removed");
        if (!ready) {
            goto out;
        }
        before = st.bfree;
        rc = OPS->remount(&mnt, VFS_MS_RDONLY, NULL);
        if (rc == 0) {
            mnt.flags = VFS_MS_RDONLY;
        }
        check(rc == 0 && e2fsck_clean(wimg) && OPS->statfs(&mnt, &st) == 0 && st.bfree == before,
              "a remount read-only makes their kept frees, and e2fsck finds the volume clean");
        rc = OPS->remount(&mnt, 0, NULL);
        if (rc == 0) {
            mnt.flags = 0;
        }
        check(rc == 0, "and a remount writable mounts it so again");
    }
out:
    if (late_dir) {
        OPS->put(&mnt, late_dir);
        late_dir = 0;
    }
    flush_row_end();
}

/* The result of process B's remount in `async_late_gate_row`. */
static int late_gate_rc;

/** Process B of `async_late_gate_row`: a remount read-only. */
static void late_second_remount(void)
{
    late_gate_rc = OPS->remount(&mnt, VFS_MS_RDONLY, NULL);
    if (late_gate_rc == 0) {
        mnt.flags = VFS_MS_RDONLY;
    }
}

/**
 * A remount read-only waits for kept frees under way: ASYNC_LATES files of a
 * block each are made, synced and removed, and with the cache emptied
 * process A, a sync when `syncing` is set and otherwise the mount's
 * writeback, takes the kept frees and loads the block bitmap to make them;
 * process B, run there, remounts read-only and must sleep until they are
 * made. Otherwise it finds none kept and marks the volume valid, the mount
 * then refuses A's clears, and the blocks stay taken on a volume marked
 * clean. e2fsck must find the volume clean while it is mounted read-only,
 * and statfs the free count unchanged.
 */
static void async_late_gate_row(int syncing)
{
    struct vfs_statfs st;
    struct ext2_mount *em;
    uint64_t before = 0;
    int rc, ready;

    if (flush_row_mount()) {
        em = ext2_em_of(&mnt);
        rc = OPS->mkdir(&mnt, mnt.root, "late", 0755);
        late_dir = rc == 0 ? walk("/late", &rc) : 0;
        ready = late_dir && late_make() == 0 && late_remove() == 0 && em->lates == ASYNC_LATES &&
                OPS->statfs(&mnt, &st) == 0 && bcache_sync(&dev) == 0 &&
                bcache_invalidate(&dev) == 0;
        check(ready, "32 files of a block each are made, synced and removed, their frees kept");
        if (!ready) {
            goto out;
        }
        before = st.bfree;
        group_pause_block = ext2_le32(em->gd + (em->late[0] - em->first_data) / em->bpg * 32);
        group_paused = 0;
        late_gate_rc = -1;
        read_pause = group_turn;
        start_turns(late_second_remount);
        rc = syncing ? OPS->sync(&mnt) : OPS->writeback(&mnt, ~(uint64_t)0);
        finish_turns();
        read_pause = 0;
        check(rc == 0 && late_gate_rc == 0 && group_paused,
              syncing ? "a sync makes them beside a remount read-only, run at its bitmap load"
                      : "the writeback makes them beside a remount read-only, run at its bitmap "
                        "load");
        check(second_wait && streq(second_wait, "ext2 node state"),
              "where the remount sleeps until they are made");
        check(e2fsck_clean(wimg) && OPS->statfs(&mnt, &st) == 0 && st.bfree == before,
              "and leaves a volume e2fsck finds clean, with no block lost");
        rc = OPS->remount(&mnt, 0, NULL);
        if (rc == 0) {
            mnt.flags = 0;
        }
        check(rc == 0, "and a remount writable mounts it so again");
    }
out:
    if (late_dir) {
        OPS->put(&mnt, late_dir);
        late_dir = 0;
    }
    flush_row_end();
}

/** Remove the files of `late_make` and look up /hello.txt, whose table block
 * `policy_unread` fails; the first error. */
static int late_stop_step(void)
{
    int rc = late_remove();

    return rc == 0 ? damage_lookup("/hello.txt") : rc;
}

/**
 * A mount that a fault stops keeps the frees it kept, with their blocks
 * taken, and a remount writable drops them before its check, which counts
 * them lost and leaves them to e2fsck: under `errors=remount-ro`, on a mount
 * that writes back, ASYNC_LATES files of a block each are made in a
 * directory and synced; with the cache emptied, they are removed, which
 * keeps their frees, and a lookup whose table block cannot be read stops
 * the mount. The remount writable must succeed, its check count the blocks
 * lost, statfs count them taken, and e2fsck find them marked used with
 * nothing using them, the counts that follow and the volume's error bit,
 * and nothing else.
 */
static void async_late_stop_row(void)
{
    static const char *const lost[] = {"Block bitmap differences", "Free blocks count wrong"};
    const char *img = fix_path("late.ext2");
    struct vfs_statfs st;
    uint64_t before = 0;
    int rc, hits, ready;

    use_image(img, build_image(img, 4096, 128, PROFILE, 16, "tree"));
    if (mount_options(0, "errors=remount-ro") != 0 || (mnt.flags & VFS_MS_RDONLY)) {
        check(0, "the stop row's volume mounts so that it writes back");
        return;
    }
    rc = OPS->mkdir(&mnt, mnt.root, "late", 0755);
    late_dir = rc == 0 ? walk("/late", &rc) : 0;
    ready = late_dir && late_make() == 0 && OPS->statfs(&mnt, &st) == 0;
    check(ready, "32 files of a block each are made in a directory and synced");
    if (!ready) {
        goto out;
    }
    before = st.bfree;
    hits = policy_unread(inode_block_of(img, "/hello.txt"), late_stop_step, &rc);
    check(hits > 0 && rc == -EIO && (mnt.flags & VFS_MS_RDONLY) != 0,
          "and removed, and a lookup whose table block cannot be read stops the mount");
    last_check[0] = 0;
    rc = OPS->remount(&mnt, 0, NULL);
    if (rc == 0) {
        mnt.flags = 0;
    }
    check(rc == 0 && strstr(last_check, "check: 32 lost blocks") != 0 &&
              OPS->statfs(&mnt, &st) == 0 && st.bfree == before,
          "a remount writable drops the kept frees, its check counts their blocks lost, and "
          "statfs counts them taken");
out:
    if (late_dir) {
        OPS->put(&mnt, late_dir);
        late_dir = 0;
    }
    rc = unmount_rw();
    if (ready) {
        check(rc == 0 && disk_state(img) == 2 && fsck_judged(img) == 4 && findings_among(lost, 2),
              "and e2fsck finds those blocks marked used with nothing using them, and the error");
    }
}

/** The bytes of block `blk` in the captured write `i`, or NULL when the
 * write does not cover it. */
static const unsigned char *async_write_block(int i, uint64_t blk)
{
    uint64_t from = wlog_lba[i] / 8, to = (wlog_lba[i] + wlog_count[i] - 1) / 8;

    if (blk < from || blk > to || !wlog_data[i] || wlog_lba[i] % 8 != 0) {
        return 0;
    }
    return wlog_data[i] + (blk - from) * 4096;
}

/** Whether the directory block `d` has an entry named `name`. */
static int async_block_names(const unsigned char *d, const char *name)
{
    uint32_t at = 0, len = (uint32_t)strlen(name);

    while (at + 8 <= 4096) {
        uint32_t rec = d[at + 4] | d[at + 5] << 8;

        if (rec < 8) {
            return 0;
        }
        if ((d[at] | d[at + 1] | d[at + 2] | d[at + 3]) && d[at + 6] == len &&
            memcmp(d + at + 8, name, len) == 0) {
            return 1;
        }
        at += rec;
    }
    return 0;
}

/**
 * On a mount that writes back, a synced file renamed into a directory made
 * a moment before beside it, whose name and the file's old one share the
 * root's block: the rename orders the removal after the new path, that
 * block first (`path_commit`), and then writes the block at once for the
 * removal (`dir_commit`), which takes an image of it. The table block that
 * lowers the file's count must reach the device after the root's block
 * without the old name with a flush between, though the removal went dirty
 * after the first order on that block, or a loss of power leaves the old
 * name over a count of one. The raised count goes before the new name in
 * the same way. A write of the table block in part for the new directory
 * may go before both, with the file's count as the device had it.
 */
static void async_rename_newdir_row(void)
{
    static unsigned char data[4096];
    uint64_t root = 0, table = 0;
    uint32_t slot = 0;
    void *f, *d = 0;
    int i, rc, err, raised = -1, added = -1, gone = -1, lowered = -1, before = 0, flushed = 0;

    if (!flush_row_mount()) {
        flush_row_end();
        return;
    }
    (void)debugfs_numbers("stat /", "(0):", &root, 1);
    memset(data, 0x4e, sizeof(data));
    f = make_file(mnt.root, "moved", &rc);
    if (f) {
        table = node_table_lba(f, &slot) / 8;
    }
    check(f && root != 0 && write_at(f, data, sizeof(data), 0) == 0 && OPS->sync(&mnt) == 0,
          "a file made, written and synced in the root");
    if (f && OPS->mkdir(&mnt, mnt.root, "fresh", 0755) == 0) {
        d = walk("/fresh", &err);
    }
    wlog_reset();
    wlog_capture = 1;
    check(d && OPS->rename(&mnt, mnt.root, "moved", d, "moved") == 0 && OPS->sync(&mnt) == 0,
          "a directory made beside it, the file renamed into it and the volume synced");
    for (i = 0; i < wlog_n; i++) {
        const unsigned char *r = async_write_block(i, root);
        const unsigned char *t = async_write_block(i, table);
        const unsigned char *n = async_write_block(i, wlog_lba[i] / 8);
        int count = t ? t[slot + 26] | t[slot + 27] << 8 : 0;

        if (raised < 0 && count == 2) {
            raised = i;
        }
        if (added < 0 && n && !r && async_block_names(n, "moved")) {
            added = i;
        }
        if (gone < 0 && r && async_block_names(r, "fresh") && !async_block_names(r, "moved")) {
            gone = i;
        }
        if (lowered < 0 && raised >= 0 && count == 1) {
            lowered = i;
        }
    }
    for (i = 0; i < flush_n; i++) {
        before = before || (raised < flush_log[i] && flush_log[i] <= added);
        flushed = flushed || (gone < flush_log[i] && flush_log[i] <= lowered);
    }
    if (raised < 0 || added < 0 || gone < 0 || lowered < 0 || !before || !flushed) {
        printf("  the raised count at write %d, the new name at %d, the root's block without the "
               "old name at %d, the lowered count at %d, %d flushes\n",
               raised, added, gone, lowered, flush_n);
    }
    check(raised >= 0 && added > raised && before && gone > added,
          "the raised count reaches the device before the new name, with a flush between, and the "
          "removal after it");
    check(gone >= 0 && lowered > gone && flushed && !wlog_overflow,
          "the lowered count reaches the device after the removal, with a flush between");
    wlog_capture = 0;
    wlog_reset();
    if (d) {
        OPS->put(&mnt, d);
    }
    if (f) {
        OPS->put(&mnt, f);
    }
    flush_row_end();
}

/**
 * On a mount that writes back, the one file of a directory, synced, moved to
 * another directory, and the first then removed (`over` 0) or replaced by the
 * rename of an empty one. The move leaves the old name's removal in the cache
 * after the new name (`dir_remove_kept`), so the root's block without the
 * emptied directory must reach the device after the new name with a flush
 * between (`emptied_order`), or a loss of power leaves the file no path.
 */
static void async_emptied_row(int over)
{
    static unsigned char data[4096];
    uint64_t root = 0, to = 0;
    void *f = 0, *from = 0, *d = 0;
    int i, rc, err, added = -1, gone = -1, flushed = 0;

    if (!flush_row_mount()) {
        flush_row_end();
        return;
    }
    memset(data, 0x4f, sizeof(data));
    if (OPS->mkdir(&mnt, mnt.root, "from", 0755) == 0 &&
        OPS->mkdir(&mnt, mnt.root, "to", 0755) == 0 &&
        OPS->mkdir(&mnt, mnt.root, "next", 0755) == 0) {
        from = walk("/from", &err);
        d = walk("/to", &err);
    }
    f = from && d ? make_file(from, "moved", &rc) : 0;
    check(f && write_at(f, data, sizeof(data), 0) == 0 && OPS->sync(&mnt) == 0,
          "three directories made, a file written in the first and the volume synced");
    (void)debugfs_numbers("stat /", "(0):", &root, 1);
    (void)debugfs_numbers("stat /to", "(0):", &to, 1);
    wlog_reset();
    wlog_capture = 1;
    rc = f && root != 0 && to != 0 ? OPS->rename(&mnt, from, "moved", d, "moved") : -1;
    if (rc == 0) {
        rc = over ? OPS->rename(&mnt, mnt.root, "next", mnt.root, "from")
                  : OPS->rmdir(&mnt, mnt.root, "from");
    }
    check(rc == 0 && OPS->sync(&mnt) == 0,
          over ? "the file moved to the second, the third renamed over the first and a sync"
               : "the file moved to the second, the first removed and a sync");
    for (i = 0; i < wlog_n; i++) {
        const unsigned char *r = async_write_block(i, root);
        const unsigned char *n = async_write_block(i, to);

        added = added < 0 && n && async_block_names(n, "moved") ? i : added;
        gone = gone < 0 && r && !async_block_names(r, "from") ? i : gone;
    }
    for (i = 0; i < flush_n; i++) {
        flushed = flushed || (added < flush_log[i] && flush_log[i] <= gone);
    }
    if (added < 0 || gone < 0 || !flushed) {
        printf("  the new name at write %d, the root's block without the emptied directory at %d, "
               "%d flushes\n",
               added, gone, flush_n);
    }
    check(added >= 0 && gone > added && flushed && !wlog_overflow,
          "the emptied directory's name leaves the device after the file's new name is there, with "
          "a flush between");
    wlog_capture = 0;
    wlog_reset();
    if (f) {
        OPS->put(&mnt, f);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    if (from) {
        OPS->put(&mnt, from);
    }
    flush_row_end();
}

/**
 * On a mount that writes back, a synced file of a directory of two blocks
 * renamed to a free name there, which goes into the second block, as the
 * search for room starts there, and leaves the old name's removal from the
 * first in the cache (`dir_remove_kept`); then the old name given to a new
 * file, which an fsync of that file alone keeps (`moved` 0), or to another
 * file moved in from the root, which a sync keeps. The name goes into the
 * second block too, so that block must reach the device with it only after
 * the first without it, with a flush between (`reused_order`), or a loss of
 * power leaves the directory two entries of the name, of which a lookup
 * finds the old.
 */
static void async_reused_row(int moved)
{
    static unsigned char data[4096];
    long first = 0, second = 0;
    void *d = 0, *f = 0, *g = 0, *h = 0;
    char name[128];
    int i, rc = -1, err, added = -1, gone = -1, flushed = 0;

    if (!flush_row_mount()) {
        flush_row_end();
        return;
    }
    memset(data, 0x57, sizeof(data));
    if (OPS->mkdir(&mnt, mnt.root, "logs", 0755) == 0) {
        d = walk("/logs", &err);
    }
    f = d ? make_file(d, "log", &rc) : 0;
    g = f && moved ? make_file(mnt.root, "next", &rc) : 0;
    memset(name, 'n', sizeof(name));
    for (i = 0; f && rc == 0 && i < 40; i++) {
        void *n;

        snprintf(name + 100, sizeof(name) - 100, "%02d", i);
        n = make_file(d, name, &rc);
        if (n) {
            OPS->put(&mnt, n);
        }
    }
    check(rc == 0 && write_at(f, data, sizeof(data), 0) == 0 && OPS->sync(&mnt) == 0,
          "a file written in a directory that grows to two blocks, and the volume synced");
    if (rc == 0) {
        first = debugfs_number(wimg, "bmap /logs 0", "");
        second = debugfs_number(wimg, "bmap /logs 1", "");
    }
    wlog_reset();
    wlog_capture = 1;
    rc = first > 0 && second > 0 ? OPS->rename(&mnt, d, "log", d, "log.1") : -1;
    if (rc == 0 && moved) {
        rc = OPS->rename(&mnt, mnt.root, "next", d, "log");
        rc = rc == 0 ? OPS->sync(&mnt) : rc;
    } else if (rc == 0) {
        g = make_file(d, "log", &rc);
        rc = g ? OPS->open(&mnt, g, 2, &h) : rc;
        rc = rc == 0 && OPS->write(&mnt, h, data, sizeof(data), 0) != (int32_t)sizeof(data) ? -1
                                                                                            : rc;
        rc = rc == 0 ? OPS->fsync(&mnt, h) : rc;
    }
    check(rc == 0, moved ? "the file renamed there, another moved to its old name and a sync"
                         : "the file renamed there, a new one made by its old name and an fsync");
    for (i = 0; i < wlog_n; i++) {
        const unsigned char *a = async_write_block(i, (uint64_t)first);
        const unsigned char *b = async_write_block(i, (uint64_t)second);

        gone = gone < 0 && a && !async_block_names(a, "log") ? i : gone;
        added = added < 0 && b && async_block_names(b, "log") ? i : added;
    }
    for (i = 0; i < flush_n; i++) {
        flushed = flushed || (gone < flush_log[i] && flush_log[i] <= added);
    }
    if (gone < 0 || added < gone || !flushed) {
        printf("  the block without the old entry at write %d, the one with the new at %d, %d "
               "flushes\n",
               gone, added, flush_n);
    }
    check(gone >= 0 && added > gone && flushed && !wlog_overflow,
          "the name reaches the device for its second file after its first has lost it, with a "
          "flush between");
    wlog_capture = 0;
    wlog_reset();
    if (h) {
        OPS->release(&mnt, h);
    }
    if (g) {
        OPS->put(&mnt, g);
    }
    if (f) {
        OPS->put(&mnt, f);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    flush_row_end();
}

/**
 * On a mount that writes back, two synced files of one directory block and
 * one table block removed one after the other, with a flush of the disk
 * between, as another process's fsync makes: each removal writes the
 * root's block at once (`dir_commit`), and the table block, dirty since the
 * first, waits for that block from the first removal on. The table block
 * that frees the second file must still reach the device after the root's
 * block without its name with a flush between, though the first removal's
 * write of that block is on the medium already, or a loss of power leaves
 * the name on a freed inode.
 */
static void async_unlink_pair_row(void)
{
    static unsigned char data[4096];
    uint64_t root = 0, table = 0, other = 0;
    uint32_t slot = 0, slot2 = 0;
    void *a, *b;
    int i, rc, gone = -1, freed = -1, flushed = 0;

    if (!flush_row_mount()) {
        flush_row_end();
        return;
    }
    (void)debugfs_numbers("stat /", "(0):", &root, 1);
    memset(data, 0x51, sizeof(data));
    a = make_file(mnt.root, "first", &rc);
    b = a ? make_file(mnt.root, "second", &rc) : 0;
    if (b) {
        other = node_table_lba(a, &slot2) / 8;
        table = node_table_lba(b, &slot) / 8;
    }
    check(b && root != 0 && table == other && write_at(a, data, sizeof(data), 0) == 0 &&
              write_at(b, data, sizeof(data), 0) == 0 && OPS->sync(&mnt) == 0,
          "two files of one table block made, written and synced in the root");
    if (a) {
        OPS->put(&mnt, a);
    }
    if (b) {
        OPS->put(&mnt, b);
    }
    wlog_reset();
    wlog_capture = 1;
    check(b && OPS->unlink(&mnt, mnt.root, "first") == 0 && bcache_flush(&dev) == 0 &&
              OPS->unlink(&mnt, mnt.root, "second") == 0 && OPS->sync(&mnt) == 0,
          "the first removed, the disk flushed, the second removed and the volume synced");
    for (i = 0; i < wlog_n; i++) {
        const unsigned char *r = async_write_block(i, root);
        const unsigned char *t = async_write_block(i, table);

        if (gone < 0 && r && !async_block_names(r, "second")) {
            gone = i;
        }
        if (freed < 0 && t && (t[slot + 26] | t[slot + 27] << 8) == 0) {
            freed = i;
        }
    }
    for (i = 0; i < flush_n; i++) {
        flushed = flushed || (gone < flush_log[i] && flush_log[i] <= freed);
    }
    if (gone < 0 || freed < 0 || !flushed) {
        printf("  the root's block without the second name at write %d, its inode freed at %d, "
               "%d flushes\n",
               gone, freed, flush_n);
    }
    check(gone >= 0 && freed > gone && flushed && !wlog_overflow,
          "the second inode is freed on the device after its name, with a flush between");
    wlog_capture = 0;
    wlog_reset();
    flush_row_end();
}

/* The files `async_settle_flush_row` gives new names, and the pairs of
 * directories they are in and get them in. */
#define ASYNC_SETTLE       600
#define ASYNC_SETTLE_PAIRS 30

/** Give file `i` of `from` a name in `to` as well with `links`, or else in
 * its place. 0, or -errno. */
static int async_settle_name(void *from, void *to, int i, int links)
{
    char name[40];
    void *n = 0;
    int rc;

    snprintf(name, sizeof name, "f%d", i);
    if (!links) {
        return OPS->rename(&mnt, from, name, to, name);
    }
    rc = OPS->lookup(&mnt, from, name, &n);
    rc = rc ? rc : OPS->link(&mnt, to, name, n);
    if (n) {
        OPS->put(&mnt, n);
    }
    return rc;
}

/** Make directory `name` in the root and store a hold on it in `*d`. 0, or
 * -errno with NULL there. */
static int async_settle_dir(const char *name, void **d)
{
    int rc = OPS->mkdir(&mnt, mnt.root, name, 0755);

    *d = 0;
    return rc ? rc : OPS->lookup(&mnt, mnt.root, name, d);
}

/**
 * The flushes of a removal behind ASYNC_SETTLE new names in the cache: files
 * on the medium, in turn of ASYNC_SETTLE_PAIRS directories, are each moved to
 * the directory's pair, or with `links` given a second name there, with no
 * flush. Then the new name of the last of the moved, or the old name of the
 * last of the linked, is removed, which puts the names of them all on the
 * medium first (`ext2_moved_settle`, `links_commit`): a flush after the table
 * blocks with the raised counts, one after the new names and, for the moved,
 * one after the removals of the old. The blocks go together
 * (`bcache_sync_entries`), where one after another each pair costs those
 * flushes for itself. The flushes are printed, as `ext2-flush: result:`.
 */
static void async_settle_flush_row(int links)
{
    void *from[ASYNC_SETTLE_PAIRS], *to[ASYNC_SETTLE_PAIRS], *n;
    char name[40];
    int i, last = (ASYNC_SETTLE - 1) % ASYNC_SETTLE_PAIRS, rc = -EIO, sent = 0;

    memset(from, 0, sizeof from);
    memset(to, 0, sizeof to);
    if (flush_row_mount()) {
        for (rc = i = 0; rc == 0 && i < ASYNC_SETTLE_PAIRS; i++) {
            snprintf(name, sizeof name, "from%d", i);
            rc = async_settle_dir(name, &from[i]);
            snprintf(name, sizeof name, "to%d", i);
            rc = rc ? rc : async_settle_dir(name, &to[i]);
        }
        for (i = 0; rc == 0 && i < ASYNC_SETTLE; i++) {
            snprintf(name, sizeof name, "f%d", i);
            n = make_file(from[i % ASYNC_SETTLE_PAIRS], name, &rc);
            if (n) {
                OPS->put(&mnt, n);
            }
        }
        rc = rc ? rc : OPS->sync(&mnt);
        check(rc == 0, "600 files of 30 directories and 30 empty ones are on the medium");
    }
    if (rc == 0) {
        sent = flushes_sent;
        for (i = 0; rc == 0 && i < ASYNC_SETTLE; i++) {
            rc = async_settle_name(from[i % ASYNC_SETTLE_PAIRS], to[i % ASYNC_SETTLE_PAIRS], i,
                                   links);
        }
        check(rc == 0 && flushes_sent == sent, "the files take names in the others with no flush");
        snprintf(name, sizeof name, "f%d", ASYNC_SETTLE - 1);
        rc = OPS->unlink(&mnt, links ? from[last] : to[last], name);
        check(rc == 0, "a name of the last is removed");
        sent = flushes_sent - sent;
        printf("ext2-flush: result: the unlink behind %d %s sent %d flushes\n", ASYNC_SETTLE,
               links ? "links" : "moves", sent);
        check(sent >= 1 && sent <= (links ? 2 : 3),
              "with a flush for each level of the names' way, not for each block of them");
    }
    for (i = 0; i < ASYNC_SETTLE_PAIRS; i++) {
        if (from[i]) {
            OPS->put(&mnt, from[i]);
        }
        if (to[i]) {
            OPS->put(&mnt, to[i]);
        }
    }
    flush_row_end();
}

/* The directories `async_deep_flush_row` nests, more than the orders one
 * rename may keep, and the files it moves into them. */
#define ASYNC_DEEP       6
#define ASYNC_DEEP_FILES 100

/**
 * The flushes of moves in turn into each directory of a path ASYNC_DEEP deep,
 * made since the mount and then synced: none, since the medium has every name
 * of the path (`path_commit`). The mount keeps the directories' records, each
 * directory's block is dirty again with the names moved in, and an order for
 * each block would be more than a rename may keep, past which it writes the
 * block and flushes. The flushes are printed, as `ext2-flush: result:`.
 */
static void async_deep_flush_row(void)
{
    void *d[ASYNC_DEEP + 1], *n;
    char name[40];
    int i, rc = -EIO, sent;

    memset(d, 0, sizeof d);
    if (flush_row_mount()) {
        for (rc = i = 0; rc == 0 && i < ASYNC_DEEP; i++) {
            void *up = i ? d[i - 1] : mnt.root;

            snprintf(name, sizeof name, "d%d", i);
            rc = OPS->mkdir(&mnt, up, name, 0755);
            rc = rc ? rc : OPS->lookup(&mnt, up, name, &d[i]);
        }
        rc = rc ? rc : async_settle_dir("from", &d[ASYNC_DEEP]);
        for (i = 0; rc == 0 && i < ASYNC_DEEP_FILES; i++) {
            snprintf(name, sizeof name, "f%d", i);
            n = make_file(d[ASYNC_DEEP], name, &rc);
            if (n) {
                OPS->put(&mnt, n);
            }
        }
        rc = rc ? rc : OPS->sync(&mnt);
        check(rc == 0, "100 files and a path of six new directories are on the medium");
    }
    if (rc == 0) {
        sent = flushes_sent;
        for (i = 0; rc == 0 && i < ASYNC_DEEP_FILES; i++) {
            snprintf(name, sizeof name, "f%d", i);
            rc = OPS->rename(&mnt, d[ASYNC_DEEP], name, d[i % ASYNC_DEEP], name);
        }
        sent = flushes_sent - sent;
        printf("ext2-flush: result: %d moves into directories 1 to %d deep sent %d flushes\n",
               ASYNC_DEEP_FILES, ASYNC_DEEP, sent);
        check(rc == 0 && sent == 0, "the moves into the directories of the path flush nothing");
    }
    for (i = 0; i <= ASYNC_DEEP; i++) {
        if (d[i]) {
            OPS->put(&mnt, d[i]);
        }
    }
    flush_row_end();
}

/** The inode that the entry `name` of the directory block `d` names, or 0. */
static uint32_t async_entry_ino(const unsigned char *d, const char *name)
{
    uint32_t at = 0, len = (uint32_t)strlen(name);

    while (at + 8 <= 4096) {
        uint32_t rec = d[at + 4] | d[at + 5] << 8;
        uint32_t ino = batch_word(d + at);

        if (rec < 8) {
            return 0;
        }
        if (ino && d[at + 6] == len && memcmp(d + at + 8, name, len) == 0) {
            return ino;
        }
        at += rec;
    }
    return 0;
}

/**
 * Judge a medium `img` for `async_reuse_row`: no name in both blocks `blk[0]`
 * and `blk[1]` of the directory, and each inode of `ino` but 0 found by a
 * lookup there, which takes the first entry of a name, or `new` in the root's
 * block `blk[2]`. Returns whether both hold; a failure is printed after
 * `when`.
 */
static int async_reuse_ok(const unsigned char *img, const uint64_t *blk, const uint32_t *ino,
                          const char *when)
{
    static const char *const names[3] = {"cur", "old", "new"};
    int i, k, ok = 1, found[2] = {0, 0};

    for (i = 0; i < 3; i++) {
        uint32_t a = async_entry_ino(img + blk[0] * 4096, names[i]);
        uint32_t b = async_entry_ino(img + blk[1] * 4096, names[i]);

        if (a && b) {
            printf("  %s: two entries %s, of inodes %u and %u\n", when, names[i], a, b);
            ok = 0;
        }
        for (k = 0; k < 2; k++) {
            found[k] = found[k] || (a ? a : b) == ino[k];
        }
    }
    found[1] = found[1] || async_entry_ino(img + blk[2] * 4096, "new") == ino[1];
    for (k = 0; k < 2; k++) {
        if (ino[k] && !found[k]) {
            printf("  %s: no lookup finds inode %u\n", when, ino[k]);
            ok = 0;
        }
    }
    return ok;
}

/**
 * Replay the captured writes over `durable`, the medium before them, as a
 * disk with a volatile cache may keep them: of the writes since the last
 * flush each alone, and the newest one, two and so on. Returns whether
 * `async_reuse_ok` passes each state.
 */
static int async_reuse_replay(unsigned char *durable, const uint64_t *blk, const uint32_t *ino)
{
    unsigned char *trial = malloc(wbytes);
    char when[64];
    int i, k, begin = 0, ok = trial != 0;

    for (i = 0; trial && i <= flush_n; i++) {
        int end = i < flush_n ? flush_log[i] : wlog_n;

        for (k = begin; k < end; k++) {
            __builtin_memcpy(trial, durable, wbytes);
            __builtin_memcpy(trial + wlog_lba[k] * 512, wlog_data[k], wlog_count[k] * 512);
            snprintf(when, sizeof(when), "flush %d, write %d alone", i, k);
            ok = async_reuse_ok(trial, blk, ino, when) && ok;
        }
        __builtin_memcpy(trial, durable, wbytes);
        for (k = end - 1; k >= begin; k--) {
            __builtin_memcpy(trial + wlog_lba[k] * 512, wlog_data[k], wlog_count[k] * 512);
            snprintf(when, sizeof(when), "flush %d, writes %d to %d", i, k, end - 1);
            ok = async_reuse_ok(trial, blk, ino, when) && ok;
        }
        for (k = begin; k < end; k++) {
            __builtin_memcpy(durable + wlog_lba[k] * 512, wlog_data[k], wlog_count[k] * 512);
        }
        begin = end;
    }
    free(trial);
    return ok;
}

/* What gives the freed name to another inode in `async_reuse_row`: `new` is
 * a synced entry of the directory, or with REUSE_FROM_ROOT of the root. */
enum {
    REUSE_CREATE,
    REUSE_MKDIR,
    REUSE_SYMLINK,
    REUSE_SOCKET,
    REUSE_TMPFILE,
    REUSE_RENAME,
    REUSE_LINK
};
#define REUSE_FROM_ROOT 1 /* `new` is in the root */
#define REUSE_DIRS      2 /* `cur` and `new` are directories */
#define REUSE_REMOVED   4 /* `cur` is removed, not renamed */
#define REUSE_OVER      8 /* `cur` stays, and the rename replaces it */

/** Give the name `cur` of `d` to another inode as `take` says, from `new` of
 * `from`; 0, or -errno. */
static int async_reuse_take(void *d, void *from, int take)
{
    void *n = 0;
    int rc = -1;

    switch (take) {
    case REUSE_CREATE:
        n = make_file(d, "cur", &rc);
        break;
    case REUSE_MKDIR:
        return OPS->mkdir(&mnt, d, "cur", 0755);
    case REUSE_SYMLINK:
        return OPS->symlink(&mnt, d, "cur", "target");
    case REUSE_SOCKET:
        rc = OPS->mknod(&mnt, d, "cur", 0140644, 0, &n);
        break;
    case REUSE_TMPFILE:
        rc = OPS->tmpfile(&mnt, d, 0644, 1, &n);
        rc = rc == 0 ? OPS->link(&mnt, d, "cur", n) : rc;
        break;
    case REUSE_RENAME:
        return OPS->rename(&mnt, from, "new", d, "cur");
    case REUSE_LINK:
        n = names_find(from, "new");
        rc = n ? OPS->link(&mnt, d, "cur", n) : -1;
        break;
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    return rc;
}

/**
 * On a mount that writes back, a name freed in the first block of a synced
 * directory and given at once to another inode, as `take` and the REUSE_
 * bits `how` say, whose entry goes into the second. The removal waits in the
 * disk's own cache, so the new entry must reach the device after a flush, or
 * a loss of power may leave both, and a lookup finds the old one. The other
 * inode's table block, which the new entry waits for, is another than the
 * directory's, so that the store of the directory's times brings no flush.
 * Judged at every state of the medium by `async_reuse_replay`.
 */
static void async_reuse_row(const char *what, int take, int how)
{
    unsigned char *durable;
    char name[201];
    uint64_t blk[3];
    uint32_t ino[2], table;
    void *d = 0, *from, *f;
    int i, rc, err;

    if (!flush_row_mount()) {
        flush_row_end();
        return;
    }
    durable = malloc(wbytes);
    rc = OPS->mkdir(&mnt, mnt.root, "d", 0755);
    d = rc == 0 ? walk("/d", &err) : 0;
    from = how & REUSE_FROM_ROOT ? mnt.root : d;
    for (i = 0; d && rc == 0 && i < 72; i++) {
        int apart = i > 20 && i < 71; /* files of the root, for their inodes alone */
        const char *n = i == 0 ? "cur" : i == 71 ? "new" : name;
        void *in = i == 71 ? from : apart ? mnt.root : d;

        memset(name, 'x', 200);
        name[0] = (char)('a' + i / 10);
        name[1] = (char)('0' + i % 10);
        name[apart ? 8 : 200] = '\0';
        if ((how & REUSE_DIRS) && (i == 0 || i == 71)) {
            rc = OPS->mkdir(&mnt, in, n, 0755);
        } else if ((f = make_file(in, n, &rc)) != 0) {
            OPS->put(&mnt, f);
        }
    }
    check(d && rc == 0 && OPS->sync(&mnt) == 0, "a directory of two blocks is made and synced");
    table = d ? (uint32_t)(lock_ino(d) - 1) / 32 : 0;
    blk[0] = d ? order_inode_word(lock_ino(d), 0) : 0;
    blk[1] = d ? order_inode_word(lock_ino(d), 1) : 0;
    blk[2] = order_inode_word(2, 0);
    ino[0] = d ? (uint32_t)names_ino(d, "cur") : 0;
    ino[1] = d ? (uint32_t)names_ino(from, "new") : 0;
    check(durable && blk[0] && blk[1] && ino[0] && ino[1] && (ino[1] - 1) / 32 != table &&
              fseek(image, 0, SEEK_SET_) == 0 && fread(durable, 1, wbytes, image) == wbytes,
          "its blocks and inodes are known, and the medium is copied");
    wlog_reset();
    wlog_capture = 1;
    if (how & (REUSE_REMOVED | REUSE_OVER)) {
        ino[0] = 0;
    }
    if (how & REUSE_REMOVED) {
        rc = how & REUSE_DIRS ? OPS->rmdir(&mnt, d, "cur") : OPS->unlink(&mnt, d, "cur");
    } else if (!(how & REUSE_OVER)) {
        rc = OPS->rename(&mnt, d, "cur", d, "old");
    }
    rc = rc == 0 && d ? async_reuse_take(d, from, take) : -1;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a name of it is freed and given again, and synced");
    check(!wlog_overflow && durable && async_reuse_replay(durable, blk, ino), what);
    wlog_capture = 0;
    wlog_reset();
    free(durable);
    if (d) {
        OPS->put(&mnt, d);
    }
    flush_row_end();
}

/** `async_reuse_row` for each operation that adds a name. */
static void async_reuse_rows(void)
{
    static const struct {
        const char *what;
        int take, how;
    } rows[] = {
        {"a new file takes a name a rename freed", REUSE_CREATE, 0},
        {"a new file takes a name an unlink freed", REUSE_CREATE, REUSE_REMOVED},
        {"a new directory takes a name a rename freed", REUSE_MKDIR, REUSE_DIRS},
        {"a new directory takes a name an rmdir freed", REUSE_MKDIR, REUSE_DIRS | REUSE_REMOVED},
        {"a new symbolic link takes a name a rename freed", REUSE_SYMLINK, 0},
        {"a new socket takes a name a rename freed", REUSE_SOCKET, 0},
        {"a new socket takes a name an unlink freed", REUSE_SOCKET, REUSE_REMOVED},
        {"a file with no name takes one a rename freed", REUSE_TMPFILE, 0},
        {"a link takes a name a rename freed", REUSE_LINK, REUSE_FROM_ROOT},
        {"a link takes a name an unlink freed", REUSE_LINK, REUSE_FROM_ROOT | REUSE_REMOVED},
        {"a file renamed takes a name a rename freed", REUSE_RENAME, 0},
        {"a file renamed takes a name an unlink freed", REUSE_RENAME, REUSE_REMOVED},
        {"a file moved in takes a name a rename freed", REUSE_RENAME, REUSE_FROM_ROOT},
        {"a directory renamed takes a name a rename freed", REUSE_RENAME, REUSE_DIRS},
        {"a directory renamed takes a name an rmdir freed", REUSE_RENAME,
         REUSE_DIRS | REUSE_REMOVED},
        {"a directory renamed takes an empty one's", REUSE_RENAME, REUSE_DIRS | REUSE_OVER},
        {"a directory moved in takes a name a rename freed", REUSE_RENAME,
         REUSE_DIRS | REUSE_FROM_ROOT},
        {"a directory moved in takes a name an rmdir freed", REUSE_RENAME,
         REUSE_DIRS | REUSE_FROM_ROOT | REUSE_REMOVED},
        {"a directory moved in takes an empty one's", REUSE_RENAME,
         REUSE_DIRS | REUSE_FROM_ROOT | REUSE_OVER},
    };
    unsigned i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        async_reuse_row(rows[i].what, rows[i].take, rows[i].how);
    }
}

/** The rows that count the disk's flushes on a mount that writes back. */
static void async_flush_rows(void)
{
    async_flush_row();
    async_names_flush_row();
    async_settle_flush_row(0);
    async_settle_flush_row(1);
    async_deep_flush_row();
    async_temp_flush_row();
    async_lock_flush_row();
    async_late_space_row();
    async_late_remount_row();
    async_late_gate_row(0);
    async_late_gate_row(1);
    async_late_stop_row();
    async_rename_newdir_row();
    async_unlink_pair_row();
    async_emptied_row(0);
    async_emptied_row(1);
    async_reused_row(0);
    async_reused_row(1);
    async_reuse_rows();
}

/**
 * On a mount that writes back, a file made and written, then synced by an
 * fsync of the file alone, keeps its name and bytes when the device stops
 * right after the call, and the stop is clean (`fsync_stop_judge`): the
 * fsync writes the directory block that waits for the file's table block
 * (`bcache_sync_waiting`). A neighbour made after the file in the same
 * directory block and table block goes with it.
 */
static void async_fsync_row(void)
{
    static unsigned char data[3 * 4096];
    void *a, *b, *h = 0;
    int rc;

    if (!fsync_mount(0)) {
        return;
    }
    memset(data, 0x5f, sizeof(data));
    a = make_file(mnt.root, "kept", &rc);
    b = a ? make_file(mnt.root, "beside", &rc) : 0;
    check(a && b && OPS->open(&mnt, a, 2, &h) == 0 &&
              OPS->write(&mnt, h, data, sizeof(data), 0) == (int32_t)sizeof(data),
          "a new file of three blocks and a neighbour, both in the cache");
    if (!a || !b || !h) {
        return;
    }
    check(OPS->fsync(&mnt, h) == 0, "an fsync of the file alone");
    if (fsync_stop_judge(h, a, b)) {
        check(file_is("/kept", data, sizeof(data)), "and the file keeps its name and its bytes");
        a = walk("/beside", &rc);
        check(a != 0, "and its neighbour its name");
        if (a) {
            OPS->put(&mnt, a);
        }
        unmount_image();
    }
}

/* The table block whose first write ends `async_flusher`. */
static uint64_t async_watch_table;

/** Process B of `async_fsync_unordered_row`: the flusher's write-back of
 * every dirty block, then the memory reclaim of every buffer nobody holds,
 * at each turn, until a write-back has written `async_watch_table`. */
static void async_flusher(void)
{
    uint32_t written = 0;

    while (!reuse_done) {
        (void)bcache_writeback(&dev, bcache_marks());
        if (first_write_of(async_watch_table) >= 0) {
            return;
        }
        (void)bcache_shrink(bcache_resident(), 1, &written);
        pass_turn();
    }
}

/**
 * On a mount that writes back, a new file whose table block reaches the
 * device before its entry changes, so that the entry keeps no wait for it,
 * still keeps its name through an fsync of the file alone (`name_commit`).
 * The cache is emptied first, and at each read the create makes a second
 * process writes back what is dirty, as the flusher may at any sleep, and
 * reclaims every buffer nobody holds (`async_flusher`): the reclaim drops
 * the root's block after the create's look for the name, and at the read
 * of that block again the write-back takes the new inode's table block,
 * the neighbour's, between the store of the inode and the change of the
 * entry, and the second process ends.
 */
static void async_fsync_unordered_row(void)
{
    static unsigned char data[4096];
    uint64_t root = 0, table = 0;
    uint32_t slot = 0, written = 0;
    void *a = 0, *b, *h = 0;
    int rc, at_table, at_root;

    if (!fsync_mount(0)) {
        return;
    }
    (void)debugfs_numbers("stat /", "(0):", &root, 1);
    memset(data, 0x6b, sizeof(data));
    b = make_file(mnt.root, "beside", &rc);
    check(b && root != 0 && OPS->sync(&mnt) == 0, "a neighbour is on the medium");
    if (!b || root == 0) {
        return;
    }
    async_watch_table = node_table_lba(b, &slot) / 8;
    (void)bcache_shrink(bcache_resident(), 1, &written);
    wlog_reset();
    reuse_done = 0;
    read_pause = reuse_turn;
    start_turns(async_flusher);
    a = make_file(mnt.root, "kept", &rc);
    read_pause = 0;
    reuse_done = 1;
    finish_turns();
    if (a) {
        table = node_table_lba(a, &slot) / 8;
    }
    at_table = a ? first_write_of(table) : -1;
    at_root = first_write_of(root);
    if (!a || at_table < 0 || at_root >= 0) {
        printf("  rc %d: the table block written at %d, the root's block at %d\n", rc, at_table,
               at_root);
    }
    check(a && table == async_watch_table && at_table >= 0 && at_root < 0,
          "a create with write-back at its reads writes its table block and not the entry");
    check(a && OPS->open(&mnt, a, 2, &h) == 0 &&
              OPS->write(&mnt, h, data, sizeof(data), 0) == (int32_t)sizeof(data),
          "and the new file takes a block in the cache");
    if (!a || !h) {
        return;
    }
    check(OPS->fsync(&mnt, h) == 0, "an fsync of the file alone");
    if (fsync_stop_judge(h, a, b)) {
        check(file_is("/kept", data, sizeof(data)), "and the file keeps its name and its bytes");
        unmount_image();
    }
}

/* The directories `async_fsync_links_row` links its file into, one more
 * than a round of `bcache_sync_waiting` gathers. */
#define ASYNC_LINK_DIRS (BCACHE_WAITING + 1)

/**
 * On a mount that writes back, with room in the cache for every block, a
 * synced file given a hard link in each of ASYNC_LINK_DIRS synced
 * directories, with no write of the device, keeps every name through an
 * fsync of the file alone: each directory's block waits for the file's
 * table block, more of them than a round of `bcache_sync_waiting`, and the
 * file's list of them overflows, so the fsync writes the whole device. A
 * stop right after it leaves the volume clean, the link count equal to the
 * names.
 */
static void async_fsync_links_row(void)
{
    static unsigned char data[4096];
    char name[16];
    void *a, *b, *d, *h = 0;
    int i, rc, made = 0, found = 0, before;

    bcache_set_limit(8192);
    if (!fsync_mount(0)) {
        bcache_set_limit(0);
        return;
    }
    memset(data, 0x3d, sizeof(data));
    b = make_file(mnt.root, "beside", &rc);
    a = b ? make_file(mnt.root, "kept", &rc) : 0;
    for (i = 0; a && i < ASYNC_LINK_DIRS; i++) {
        snprintf(name, sizeof name, "d%d", i);
        made += OPS->mkdir(&mnt, mnt.root, name, 0755) == 0;
    }
    check(a && made == ASYNC_LINK_DIRS && write_at(a, data, sizeof(data), 0) == 0 &&
              OPS->sync(&mnt) == 0,
          "a file and 65 directories are on the medium");
    if (!a || made != ASYNC_LINK_DIRS) {
        bcache_set_limit(0);
        return;
    }
    made = 0;
    before = writes_made;
    for (i = 0; i < ASYNC_LINK_DIRS; i++) {
        snprintf(name, sizeof name, "/d%d", i);
        d = walk(name, &rc);
        if (d) {
            made += OPS->link(&mnt, d, "l", a) == 0;
            OPS->put(&mnt, d);
        }
    }
    check(made == ASYNC_LINK_DIRS && writes_made == before && OPS->open(&mnt, a, 2, &h) == 0,
          "the file takes a link in each directory, with no write of the device");
    if (!h) {
        bcache_set_limit(0);
        return;
    }
    check(OPS->fsync(&mnt, h) == 0, "an fsync of the file alone");
    if (fsync_stop_judge(h, a, b)) {
        for (i = 0; i < ASYNC_LINK_DIRS; i++) {
            snprintf(name, sizeof name, "/d%d/l", i);
            found += file_is(name, data, sizeof(data));
        }
        if (found != ASYNC_LINK_DIRS) {
            printf("  %d of %d links found\n", found, ASYNC_LINK_DIRS);
        }
        check(found == ASYNC_LINK_DIRS, "and every link names the file");
        unmount_image();
    }
    bcache_set_limit(0);
}

/**
 * Mount a new volume that writes back, with `old.txt` made in its root and,
 * when `synced`, on the device; the root's block in `*root` and the first
 * sector of the file's table block in `*table`. The write log starts empty.
 * 1, or 0 after a failed check, with nothing mounted.
 */
static int rename_volume(int synced, uint64_t *root, uint64_t *table)
{
    uint32_t slot = 0;
    void *n;
    int rc;

    wbytes = build_image(wimg, 4096, 128, PROFILE, 16, "tree");
    (void)debugfs_numbers("stat /", "(0):", root, 1);
    use_image(wimg, wbytes);
    stop_after = -1;
    if (mount_flags(0) != 0) {
        check(0, "the rename rows' volume mounts so that it writes back");
        return 0;
    }
    n = make_file(mnt.root, "old.txt", &rc);
    if (n) {
        *table = node_table_lba(n, &slot);
        OPS->put(&mnt, n);
    }
    if (!n || (synced && OPS->sync(&mnt) != 0)) {
        check(0, "a file made in the root of the rename rows' volume");
        drop_as_crash();
        return 0;
    }
    wlog_reset();
    writes_made = 0;
    return 1;
}

/**
 * Whether the stopped rename rows' volume names the renamed file by `name`
 * alone, in use with `links` links, or by neither name when `name` is NULL.
 */
static int rename_names(const char *name, const char *links)
{
    char testi[32], count[32];

    if (!name) {
        return !debugfs_lists(wimg, "/", "old.txt") && !debugfs_lists(wimg, "/", "new.txt");
    }
    snprintf(testi, sizeof testi, "testi /%s", name);
    snprintf(count, sizeof count, "stat /%s", name);
    return debugfs_lists(wimg, "/", name) &&
           !debugfs_lists(wimg, "/", strcmp(name, "new.txt") ? "new.txt" : "old.txt") &&
           debugfs_says(wimg, testi, "is marked in use") && debugfs_says(wimg, count, links);
}

/**
 * A rename to a free name in the block of a name the device has, on a
 * mount that writes back: the new name goes in with no order, and the
 * removal of the old one in the same block is written at once
 * (`rename_file`, `name_unwritten`), so the root's block is written once,
 * after the table block with the raised count, and holds the new name
 * alone. A stop after each of the rename's writes leaves one name, the old
 * one until the root's block is written and the new one after it, naming
 * the inode in use with the raised count, which e2fsck lowers.
 */
static void async_rename_had_row(void)
{
    uint64_t root = 0, table = 0;
    int k, n, at_table, first, last, rc, ok;

    if (!rename_volume(1, &root, &table)) {
        return;
    }
    rc = OPS->rename(&mnt, mnt.root, "old.txt", mnt.root, "new.txt");
    n = writes_made;
    at_table = first_write_of(table / 8);
    first = first_write_of(root);
    last = last_write_of(root);
    ok = rc == 0 && !wlog_overflow && at_table >= 0 && first > at_table && last == first;
    if (!ok) {
        printf("  rc %d: table block at write %d, the root's at %d to %d of %d\n", rc, at_table,
               first, last, n);
    }
    check(ok, "a rename to a free name in the block of a name the device has writes the table "
              "block, then the root's block once");
    check(unmount_rw() == 0 && e2fsck_clean(wimg), "and its volume unmounts clean");
    if (!ok) {
        return;
    }
    for (k = 1; k <= n; k++) {
        if (!rename_volume(1, &root, &table)) {
            return;
        }
        stop_after = k;
        (void)OPS->rename(&mnt, mnt.root, "old.txt", mnt.root, "new.txt");
        drop_as_crash();
        fflush(image);
        ok =
            rename_names(k > first ? "new.txt" : "old.txt", k > at_table ? "Links: 2" : "Links: 1");
        if (!ok) {
            printf("  stopped after write %d of %d\n", k, n);
        }
        check(ok, "a stop of that rename leaves the old name until the root's block is written "
                  "and the new one after it, in use");
        check(fsck_judged(wimg) >= 0 &&
                  findings_among(growth_findings,
                                 sizeof(growth_findings) / sizeof(growth_findings[0])),
              "and e2fsck asks only for counts and bitmaps");
    }
}

/**
 * The same rename of a name the device never had, made since the last
 * sync, in a block not written since: the removal stays in the cache
 * (`name_unwritten`), so the rename writes nothing, and the sync after it
 * writes the table block with the raised count, then the root's block
 * once, with the new name alone, and the table block with the lowered
 * count after it. A stop after each of the sync's writes leaves no old
 * name, and no new one before the root's block is written; after it, the
 * new name's inode is in use with the count of the table block's last
 * write.
 */
static void async_rename_never_row(void)
{
    uint64_t root = 0, table = 0;
    int k, n, at_table, last_table, first, last, rc, ok;

    if (!rename_volume(0, &root, &table)) {
        return;
    }
    rc = OPS->rename(&mnt, mnt.root, "old.txt", mnt.root, "new.txt");
    ok = rc == 0 && writes_made == 0;
    check(ok, "a rename to a free name in the block of a name the device never had writes "
              "nothing");
    rc = OPS->sync(&mnt);
    n = writes_made;
    at_table = first_write_of(table / 8);
    last_table = last_write_of(table / 8);
    first = first_write_of(root);
    last = last_write_of(root);
    ok = ok && rc == 0 && !wlog_overflow && at_table >= 0 && first > at_table && last == first;
    if (!ok) {
        printf("  rc %d: table block at write %d, the root's at %d to %d of %d\n", rc, at_table,
               first, last, n);
    }
    check(ok, "and the sync after it writes the table block, then the root's block once");
    check(unmount_rw() == 0 && e2fsck_clean(wimg) && rename_names("new.txt", "Links: 1"),
          "and its volume unmounts clean, with the new name alone");
    if (!ok) {
        return;
    }
    for (k = 1; k <= n; k++) {
        if (!rename_volume(0, &root, &table)) {
            return;
        }
        (void)OPS->rename(&mnt, mnt.root, "old.txt", mnt.root, "new.txt");
        stop_after = k;
        (void)OPS->sync(&mnt);
        drop_as_crash();
        fflush(image);
        ok = rename_names(k > first ? "new.txt" : 0, k > last_table ? "Links: 1" : "Links: 2");
        if (!ok) {
            printf("  stopped after write %d of %d\n", k, n);
        }
        check(ok, "a stop of the sync after that rename leaves no old name, and the new one in "
                  "use with the count the device has once the root's block is written");
    }
}

/** The rows of an fsync that keeps new names on a mount that writes back. */
static void async_fsync_rows(void)
{
    async_fsync_row();
    async_fsync_unordered_row();
    async_fsync_links_row();
}

/** The rows of the operations on names of a mount that writes back. */
static void async_rows(void)
{
    async_create_row();
    async_flush_rows();
    async_rename_had_row();
    async_rename_never_row();
    async_fsync_rows();
    async_matrix_rows();
}

#endif
