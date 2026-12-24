/*
 * ext2_newname_rows.h: rows of ext2_hosttest.c, which includes this file
 * after ext2_async_rows.h, for the removal of a name in a directory block
 * the device has never had a name in (`dir_remove_new`): it writes nothing
 * and waits for nothing, and no state a power cut can leave has a file
 * without a name or a name's older file; for the removal of a file that was
 * copied, which leaves the file or its copy; and for a name added to the block
 * of a removal kept back, which goes with no write made for the removal.
 */
#ifndef EXT2_NEWNAME_ROWS_H_
#define EXT2_NEWNAME_ROWS_H_

static unsigned char *newname_before; /* the medium when a capture began */
static int newname_stops; /* judge what a stop of the kernel leaves, no cut of the power */

/* What e2fsck may repair after a cut: the counts and bitmaps, and an inode
 * without a name, which a make leaves whose inode is written first and a
 * removal whose name is. That a file keeps a name the rows look at. */
static const char *const newname_findings[] = {
    "Free inodes count wrong",  "Free blocks count wrong",  "Directories count wrong",
    "Block bitmap differences", "Inode bitmap differences", "Inode # ref count is",
    "Unattached inode",         "Unconnected directory",    "'..' in ...",
};

/* What a stop leaves beside them: a file whose names are gone and whose
 * pointers are cleared, `i_blocks` not lowered yet. */
static const char *const newname_stop_findings[] = {
    "Free inodes count wrong",  "Free blocks count wrong",  "Directories count wrong",
    "Block bitmap differences", "Inode bitmap differences", "Inode # ref count is",
    "Unattached inode",         "Inode #, i_blocks is",
};

/** The files' contents: 'a' and up by number. */
static const unsigned char *newname_data(int which)
{
    static unsigned char data[4096];

    memset(data, 'a' + which, sizeof(data));
    return data;
}

/** Make the file `name` in `d`, filled as `which`. 0, or an error. */
static int newname_file(void *d, const char *name, int which)
{
    int rc = -EINVAL;
    void *f = d ? make_file(d, name, &rc) : 0;

    if (f) {
        rc = write_at(f, newname_data(which), 4096, 0);
        OPS->put(&mnt, f);
    }
    return rc;
}

/** Make the directory `name` in `d`, whose path is `path`, and return it
 * held, or NULL. */
static void *newname_dir(void *d, const char *name, const char *path)
{
    int err;

    return d && OPS->mkdir(&mnt, d, name, 0755) == 0 ? walk(path, &err) : 0;
}

/** Give the file at `path` the name `name` in `d`. 0, or an error. */
static int newname_link(const char *path, void *d, const char *name)
{
    int rc = -ENOENT;
    void *f = walk(path, &rc);

    if (f) {
        rc = d ? OPS->link(&mnt, d, name, f) : -EINVAL;
        OPS->put(&mnt, f);
    }
    return rc;
}

/** Keep a copy of the medium as it is and capture the writes from here on.
 * Returns whether it could. */
static int newname_capture(void)
{
    unsigned long bytes = (unsigned long)wbytes;
    void *f;
    int ok;

    free(newname_before);
    newname_before = malloc(bytes);
    f = fflush(image) == 0 ? fopen(wimg, "rb") : 0;
    ok = newname_before && f && fread(newname_before, 1, bytes, f) == bytes;
    if (f) {
        fclose(f);
    }
    wlog_reset();
    wlog_capture = 1;
    return ok;
}

/** Put the captured write `k` on the medium `m`. */
static void newname_put(unsigned char *m, int k)
{
    __builtin_memcpy(m + wlog_lba[k] * 512, wlog_data[k], wlog_count[k] * 512);
}

/**
 * Judge the medium `m`: e2fsck asks for no repair but those of
 * `newname_findings`, and `named`, called on the volume mounted read-only as
 * the cut left it, finds what the row owes.
 */
static int newname_state_ok(const unsigned char *m, int (*named)(void))
{
    const char *path = fix_path("n.ext2");
    void *f = fopen(path, "wb");
    int ok = f && fwrite(m, 1, (unsigned long)wbytes, f) == (unsigned long)wbytes;

    if (f) {
        fclose(f);
    }
    ok = ok && fsck_judged(path) >= 0 &&
         (newname_stops
              ? findings_among(newname_stop_findings,
                               sizeof(newname_stop_findings) / sizeof(newname_stop_findings[0]))
              : findings_among(newname_findings,
                               sizeof(newname_findings) / sizeof(newname_findings[0])));
    if (ok) {
        use_image(path, wbytes);
        ok = mount_ro() == 0 && named();
        unmount_image();
    }
    return ok;
}

/**
 * End a row's capture and judge what a power cut could have left, as
 * `media_publication_ok` takes a disk with a volatile cache: between two
 * flushes each write alone on the medium, and the newest one, two and so on
 * up to all of them; or, with `newname_stops`, the writes up to each in turn,
 * as a stop of the kernel leaves a disk that keeps its power. The row's volume
 * is unmounted first.
 */
static void newname_judge(int (*named)(void), const char *what)
{
    unsigned long bytes = (unsigned long)wbytes;
    unsigned char *durable = malloc(bytes), *trial = malloc(bytes);
    int i, k, begin = 0, end, states = 0, ok = durable && trial && !wlog_overflow;

    wlog_capture = 0;
    end = wlog_n;
    flush_row_end();
    wlog_n = end; /* the unmount's writes are not the row's */
    if (ok) {
        __builtin_memcpy(durable, newname_before, bytes);
    }
    for (k = 0; ok && newname_stops && k < end; k++) {
        newname_put(durable, k);
        ok = newname_state_ok(durable, named);
        states++;
    }
    for (i = 0; ok && !newname_stops && i <= flush_n; i++) {
        end = i < flush_n && flush_log[i] < wlog_n ? flush_log[i] : wlog_n;
        for (k = begin; ok && k < end; k++) {
            __builtin_memcpy(trial, durable, bytes);
            newname_put(trial, k);
            ok = newname_state_ok(trial, named);
            states++;
        }
        __builtin_memcpy(trial, durable, bytes);
        for (k = end - 1; ok && k >= begin; k--) {
            newname_put(trial, k);
            ok = newname_state_ok(trial, named);
            states++;
        }
        for (k = begin; ok && k < end; k++) {
            newname_put(durable, k);
        }
        begin = end > begin ? end : begin;
    }
    printf("ext2-newname: result: %s: %d writes, %d flushes, %d states judged\n", what, wlog_n,
           flush_n, states);
    if (!ok) {
        printf("  the state after %d of them, before flush %d, fails\n", states, i);
    }
    check(ok && states > 0, what);
    free(durable);
    free(trial);
    free(newname_before);
    newname_before = 0;
    wlog_reset();
}

/** Let go of the directory `d`, if a row has it. */
static void newname_put_dir(void *d)
{
    if (d) {
        OPS->put(&mnt, d);
    }
}

/** Fsync the directory `d`. 0, or an error. */
static int newname_fsync(void *d)
{
    void *h = 0;
    int rc = d ? OPS->open(&mnt, d, 0, &h) : -EINVAL;

    if (rc == 0) {
        rc = OPS->fsync(&mnt, h);
        OPS->release(&mnt, h);
    }
    return rc;
}

/** Whether the file at `path` is there, filled as `which`. */
static int newname_is(const char *path, int which)
{
    return file_is(path, newname_data(which), 4096);
}

/** Whether nothing is at `path`. */
static int newname_absent(const char *path)
{
    int err = 0;
    void *n = walk(path, &err);

    if (n) {
        OPS->put(&mnt, n);
    }
    return !n && err == -ENOENT;
}

/** Whether the store has its four files. */
static int newname_stored(void)
{
    return newname_is("/store/s0", 0) && newname_is("/store/s1", 1) && newname_is("/store/s2", 2) &&
           newname_is("/store/s3", 3);
}

/**
 * The set-up of a container: four files long on the medium get a second name
 * each in a new directory, and then two of the names and a directory made
 * among them are removed. The names' removals write and flush nothing; the
 * directory's writes the inode bitmap alone, which turns from bits set to a
 * bit cleared (`bit_turn`).
 */
static void newname_links_row(void)
{
    static const char *const names[] = {"s0", "s1", "s2", "s3"};
    char path[16];
    void *store = 0, *copy = 0, *sub;
    int i, rc = 0, made, sent, turned;

    if (flush_row_mount()) {
        store = newname_dir(mnt.root, "store", "/store");
        for (i = 0; rc == 0 && i < 4; i++) {
            rc = newname_file(store, names[i], i);
        }
        check(store && rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "four files made and synced in a directory");
        copy = newname_dir(mnt.root, "copy", "/copy");
        for (i = 0; rc == 0 && i < 4; i++) {
            snprintf(path, sizeof(path), "/store/%s", names[i]);
            rc = newname_link(path, copy, names[i]);
        }
        sub = newname_dir(copy, "sub", "/copy/sub");
        newname_put_dir(sub);
        made = writes_made;
        sent = flushes_sent;
        check(rc == 0 && sub && OPS->unlink(&mnt, copy, "s0") == 0 && writes_made == made,
              "linked into a new one, where the removal of a link writes nothing");
        check(OPS->rmdir(&mnt, copy, "sub") == 0 && writes_made <= made + 1,
              "that of a directory writes the inode bitmap at most");
        turned = writes_made;
        check(OPS->unlink(&mnt, copy, "s1") == 0 && writes_made == turned && flushes_sent == sent,
              "and that of a link after it nothing, with no flush in all three");
        check(newname_absent("/copy/s0") && newname_absent("/copy/sub") &&
                  newname_is("/copy/s2", 2) && OPS->sync(&mnt) == 0,
              "the names are gone, the others stay and the volume syncs");
        newname_put_dir(copy);
        newname_put_dir(store);
    }
    newname_judge(newname_stored, "each state on the way keeps the four files' first names");
}

/** Whether the moved file has one of the names it had. */
static int newname_moved(void)
{
    return newname_is("/a/x", 0) || newname_is("/b/x", 0) || newname_is("/b/q/x", 0) ||
           newname_is("/c/x", 0);
}

/**
 * A moved file: renamed from a directory on the medium into a new one, or
 * with `deep` into one in a new one, whose names the removal of the old name
 * then waits for; given a third name, or moved again; and the name in the
 * new directory, or with `deep` the directory's, removed. The device has
 * never had that name, but a change of another block waits for it, so it
 * goes only after the names that stay. An fsync of the old directory then
 * writes the removal of the old name before a sync the rest.
 */
static void newname_moved_row(int deep)
{
    void *a = 0, *b = 0, *c = 0, *q = 0;
    int rc;

    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        rc = newname_file(a, "x", 0);
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "a file made and synced in a directory");
        b = newname_dir(mnt.root, "b", "/b");
        q = deep ? newname_dir(b, "q", "/b/q") : 0;
        rc = b && (q || !deep) ? OPS->rename(&mnt, a, "x", deep ? q : b, "x") : -EINVAL;
        c = newname_dir(mnt.root, "c", "/c");
        if (rc == 0 && deep) {
            rc = c ? OPS->rename(&mnt, q, "x", c, "x") : -EINVAL;
            newname_put_dir(q);
            rc = rc == 0 ? OPS->rmdir(&mnt, b, "q") : rc;
        } else if (rc == 0) {
            rc = newname_link("/b/x", c, "x");
            rc = rc == 0 ? OPS->unlink(&mnt, b, "x") : rc;
        }
        check(rc == 0 && newname_is("/c/x", 0),
              "moved into a new one and on, and the name between removed");
        check(newname_fsync(a) == 0 && OPS->sync(&mnt) == 0,
              "the old directory and then the volume sync");
        newname_put_dir(c);
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(newname_moved, deep ? "each state keeps a name of a file moved two deep"
                                      : "each state keeps a name of a moved file");
}

/**
 * A name in a directory block that a sync has written since the name went
 * in: its removal takes a name from the device, so the file's other name,
 * new in another directory, is written first.
 */
static void newname_written_row(void)
{
    void *b = 0, *c = 0;
    int rc, made;

    if (flush_row_mount()) {
        b = newname_dir(mnt.root, "b", "/b");
        rc = newname_file(b, "x", 0);
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "a file made in a new directory, and both synced");
        c = newname_dir(mnt.root, "c", "/c");
        rc = newname_link("/b/x", c, "x");
        made = writes_made;
        check(rc == 0 && OPS->unlink(&mnt, b, "x") == 0 && writes_made > made,
              "given a second name in another, the first one's removal writes");
        check(OPS->sync(&mnt) == 0, "and the volume syncs");
        newname_put_dir(c);
        newname_put_dir(b);
    }
    newname_judge(newname_moved, "each state keeps one of its two names");
}

/** Whether the name the device never had does not show the older file, and the
 * one it had, whose removal is kept back, shows either file whole or none. */
static int newname_newer(void)
{
    return (newname_absent("/a/cfg") || newname_is("/a/cfg", 0) || newname_is("/a/cfg", 1)) &&
           (newname_absent("/b/cfg") || newname_is("/b/cfg", 1)) && newname_is("/a/new", 1);
}

/**
 * An older file under the name of a newer one: `cfg`, on the medium and as a
 * link in a new directory, is removed in both and given to a newer file.
 * From the return of the removals on, no state has the older file under the
 * name in the new directory, and none under the other once the sync has
 * returned; before that its removal may be in the cache still, and the name
 * then leads to the older file, whole.
 */
static void newname_older_row(void)
{
    void *a = 0, *b = 0;
    int rc;

    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        rc = newname_file(a, "cfg", 0);
        rc = rc == 0 ? newname_file(a, "new", 1) : rc;
        check(rc == 0 && OPS->sync(&mnt) == 0, "an older and a newer file synced");
        b = newname_dir(mnt.root, "b", "/b");
        rc = newname_link("/a/cfg", b, "cfg");
        check(rc == 0 && OPS->unlink(&mnt, b, "cfg") == 0 && OPS->unlink(&mnt, a, "cfg") == 0 &&
                  newname_capture(),
              "the older linked into a new directory and both its names removed");
        rc = newname_link("/a/new", b, "cfg");
        rc = rc == 0 ? newname_link("/a/new", a, "cfg") : rc;
        check(rc == 0 && OPS->sync(&mnt) == 0, "the names given to the newer, and synced");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(newname_newer, "no state has the older file under a name given to the newer, "
                                 "but the one the device had, whole");
    use_image(wimg, wbytes);
    check(mount_ro() == 0 && newname_is("/a/cfg", 1) && newname_is("/b/cfg", 1),
          "and the volume synced has the newer under both");
    unmount_image();
}

/** Whether the bytes of the removed file are under its name or in the file
 * they were copied to. */
static int newname_copied(void)
{
    return newname_is("/a/x", 0) || newname_is("/b/y", 0);
}

/**
 * A file copied to another directory and then removed, with no sync between:
 * its bytes go to a new file, for `part` in two halves with another old file
 * removed between them, or for `added` in part to the end of an older one,
 * inside the block it has. The last removal reaches the device at once, so
 * the copy, closed before it, does too, with its bytes and its name.
 */
static void newname_copied_row(int part, int added)
{
    void *a = 0, *b = 0, *f = 0, *h = 0;
    int rc;

    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = newname_file(a, "x", 0);
        rc = rc == 0 ? newname_file(a, "z", 1) : rc;
        if (rc == 0 && added) {
            f = make_file(b, "y", &rc);
            rc = f ? write_at(f, newname_data(0), 2048, 0) : rc;
        }
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "two files made and synced in a directory beside another");
        f = f ? f : make_file(b, "y", &rc);
        rc = f ? OPS->open(&mnt, f, 1, &h) : -EINVAL;
        if (rc == 0) {
            if (!added && OPS->write(&mnt, h, newname_data(0), 2048, 0) != 2048) {
                rc = -EIO;
            }
            if (rc == 0 && part) {
                rc = OPS->unlink(&mnt, a, "z");
            }
            if (OPS->write(&mnt, h, newname_data(0), 2048, 2048) != 2048) {
                rc = -EIO;
            }
            OPS->release(&mnt, h);
        }
        if (f) {
            OPS->put(&mnt, f);
        }
        check(rc == 0 && OPS->unlink(&mnt, a, "x") == 0 && newname_is("/b/y", 0),
              "one copied into the other directory and removed");
        check(OPS->sync(&mnt) == 0, "and the volume syncs");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(newname_copied,
                  added  ? "each state has the bytes in the file or in the longer one"
                  : part ? "each state has the file or its copy, written in two halves"
                         : "each state has the file or its copy");
}

/** The write of a device that fails each one: -EIO. */
static int newname_refuse(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    (void)lba;
    (void)count;
    (void)buf;
    return -EIO;
}

/**
 * Leave the cache's next misses the buffers of a device that was lost after
 * each of their writes failed. Returns whether every write did.
 */
static int newname_lost_buffers(void)
{
    block_device_t lost = dev;
    uint64_t blk;
    int failed = 1;

    lost.flags = BLOCK_FAULT_SAFE;
    lost.write = newname_refuse;
    for (blk = 0; blk < 16; blk++) {
        struct bbuf *b = bcache_get(&lost, blk);

        if (!b) {
            failed = 0;
            break;
        }
        bcache_dirty(b);
        bcache_release(b);
        failed &= bcache_sync_block(&lost, blk) != 0;
    }
    bcache_device_gone(&lost);
    return failed;
}

/**
 * A file copied to a directory whose block lies in a buffer that a lost
 * device left, its last write there failed: another file of that directory is
 * removed, which stays in the cache, and then the one that was copied, whose
 * removal an fsync of its directory writes. The failure is the lost device's,
 * so the block counts as dirty from the copy's name on, and the last removal
 * has it written first (`names_commit`).
 */
static void newname_reused_row(void)
{
    void *a = 0, *b = 0;
    uint64_t blk = 0;
    int rc;

    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = newname_file(a, "x", 0);
        rc = rc == 0 ? newname_file(b, "t", 1) : rc;
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture() &&
                  debugfs_numbers("stat /b", "(0):", &blk, 1) == 1,
              "a file made and synced in each of two directories");
        bcache_forget(&dev, blk);
        check(!bcache_cached(&dev, blk) && newname_lost_buffers(),
              "one directory's block leaves the cache, and a device is lost whose writes failed");
        rc = newname_file(b, "y", 0);
        check(rc == 0 && bcache_dirtied(&dev, blk) != 0,
              "the other's file is copied to it, whose block then counts as dirty");
        rc = OPS->unlink(&mnt, b, "t");
        rc = rc == 0 ? OPS->unlink(&mnt, a, "x") : rc;
        check(rc == 0 && newname_fsync(a) == 0 && newname_is("/b/y", 0),
              "its older file is removed, then the one that was copied, whose directory is synced");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(newname_copied, "each state has the file or its copy, whose directory's block "
                                  "is in a buffer of a lost device");
}

/** Whether the name given last is there only with the file made before it. */
static int newname_ahead(void)
{
    return newname_absent("/a/n") || (newname_is("/a/n", 1) && newname_is("/b/y", 0));
}

/**
 * Remove a file whose removal is kept back, make one in another directory,
 * and rename a new one to a free name in the first, in the block of the
 * removal; then make a fourth and remove it, whose free has the removals kept
 * back written. The capture ends there: no state up to it may have the new name
 * without the file made before it, a branch without its commit.
 */
static void newname_ahead_row(void)
{
    void *a = 0, *b = 0;
    int rc;

    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = newname_file(a, "x", 2);
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "a file made and synced in a directory beside another");
        rc = OPS->unlink(&mnt, a, "x");
        rc = rc == 0 ? newname_file(b, "y", 0) : rc;
        rc = rc == 0 ? newname_file(a, "l", 1) : rc;
        check(rc == 0 && OPS->rename(&mnt, a, "l", a, "n") == 0,
              "it is removed, one made in the other and one renamed in its place");
        rc = newname_file(mnt.root, "t", 3);
        check(rc == 0 && OPS->unlink(&mnt, mnt.root, "t") == 0, "and a fourth comes and goes");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(newname_ahead, "no state has the later name without the earlier file");
}

/** Whether the file given to the volume is there, whole. */
static int newname_there(void)
{
    return newname_is("/b/y", 0);
}

/**
 * A file copied from another volume, whose removal there asks for the `give`
 * of this one first. The close tells the VFS of it (`vfs_given`); `give`
 * writes the file, its name and its directory's, and flushes the disk, so
 * that a power cut right after it leaves the file whole; and a removal takes
 * bytes from the medium (`removal_takes`) once the file is there, and none
 * before, nor from an empty file.
 */
static void newname_given_row(void)
{
    unsigned char *kept = 0;
    void *b = 0, *f = 0, *e = 0, *h = 0;
    int k, rc, told, before = 1, after = 0, empty = 1, covered = 0;

    if (flush_row_mount() && newname_capture()) {
        b = newname_dir(mnt.root, "b", "/b");
        told = given_told;
        f = b ? make_file(b, "y", &rc) : 0;
        rc = f ? OPS->open(&mnt, f, 1, &h) : -EINVAL;
        if (rc == 0) {
            rc = OPS->write(&mnt, h, newname_data(0), 4096, 0) == 4096 ? 0 : -EIO;
            OPS->release(&mnt, h);
        }
        check(rc == 0 && given_told > told, "a file written and closed is told as given");
        e = b ? make_file(b, "e", &rc) : 0;
        if (f && e) {
            before = OPS->removal_takes(&mnt, b, f);
            check(OPS->give(&mnt) == 0, "and written for a removal on another volume");
            covered = flush_n > 0 ? flush_log[flush_n - 1] : 0;
            after = OPS->removal_takes(&mnt, b, f);
            empty = OPS->removal_takes(&mnt, b, e);
        }
        check(!before && after && !empty,
              "its own removal takes bytes from the medium once it is there");
        kept = newname_before;
        newname_before = 0;
        for (k = 0; kept && k < covered; k++) {
            newname_put(kept, k);
        }
        wlog_capture = 0;
        if (f) {
            OPS->put(&mnt, f);
        }
        if (e) {
            OPS->put(&mnt, e);
        }
        newname_put_dir(b);
    }
    flush_row_end();
    check(kept && covered > 0 && newname_state_ok(kept, newname_there),
          "and a power cut after that write leaves the file whole");
    free(kept);
    wlog_reset();
}

/** The rows of the removal of names the device has never had, and of what
 * goes before the removal of one it has. */
static void newname_rows(void)
{
    newname_links_row();
    newname_moved_row(0);
    newname_moved_row(1);
    newname_written_row();
    newname_older_row();
    newname_copied_row(0, 0);
    newname_copied_row(1, 0);
    newname_copied_row(0, 1);
    newname_reused_row();
    newname_ahead_row();
    newname_given_row();
}

#endif
