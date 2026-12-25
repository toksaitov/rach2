/*
 * ext2_keptname_rows.h: rows of ext2_hosttest.c, which includes this file
 * after ext2_newname_rows.h, for the removals of names kept back in the
 * cache (`removal_keep`): they cost a write for each directory block and not
 * for each name, and no state a power cut can leave has a file's count below
 * its names, a name on a freed inode or a removed name after an fsync.
 */
#ifndef EXT2_KEPTNAME_ROWS_H_
#define EXT2_KEPTNAME_ROWS_H_

#define KEPT_NAMES 40           /* the links of the row, of 200 bytes, in three blocks */
#define KEPT_BYTES (14u * 4096) /* a file with a pointer block */

static uint32_t kept_bytes; /* the size of the file of `kept_last_row` */

/** The name of link `i`, of 200 bytes. */
static const char *kept_name(int i)
{
    static char name[201];

    memset(name, 'x', 200);
    name[0] = (char)('a' + i / 10);
    name[1] = (char)('0' + i % 10);
    return name;
}

/** The bytes of the file of `kept_last_row`, at most KEPT_BYTES. */
static const unsigned char *kept_data(void)
{
    static unsigned char data[KEPT_BYTES];

    memset(data, 'a', sizeof(data));
    return data;
}

/** The link count of the file at `path`, or 0 for none. */
static unsigned kept_count(const char *path)
{
    struct vfs_stat st;
    int err;
    void *n = walk(path, &err);
    unsigned count = n && OPS->getattr(&mnt, n, &st) == 0 ? st.nlink : 0;

    if (n) {
        OPS->put(&mnt, n);
    }
    return count;
}

/** Whether the four files of the store are there, each with a count no lower
 * than its names, those in the copy among them. */
static int kept_stored(void)
{
    char path[216];
    unsigned names[4] = {1, 1, 1, 1};
    int i, ok = newname_stored();

    for (i = 0; i < KEPT_NAMES; i++) {
        snprintf(path, sizeof(path), "/copy/%s", kept_name(i));
        if (!newname_absent(path)) {
            names[i % 4]++;
        }
    }
    for (i = 0; ok && i < 4; i++) {
        snprintf(path, sizeof(path), "/store/s%d", i);
        ok = kept_count(path) >= names[i];
        if (!ok) {
            printf("  %s: a count of %u for %u names\n", path, kept_count(path), names[i]);
        }
    }
    return ok;
}

/**
 * The removal of a container's old copy: forty names of four files, all on
 * the medium, removed in turn from a directory of three blocks, and then the
 * directory. The names cost a write for each block the removals have left
 * and no flush, and the last block goes to the device before the directory's
 * own name, so that no stop leaves a directory without a path that has names.
 */
static void kept_links_row(void)
{
    static const char *const names[] = {"s0", "s1", "s2", "s3"};
    char path[16];
    static unsigned char block[4096];
    void *store = 0, *copy = 0;
    uint64_t last = 0;
    int i, rc = 0, made, sent;

    if (flush_row_mount()) {
        store = newname_dir(mnt.root, "store", "/store");
        copy = newname_dir(mnt.root, "copy", "/copy");
        for (i = 0; rc == 0 && i < 4; i++) {
            rc = newname_file(store, names[i], i);
        }
        for (i = 0; rc == 0 && i < KEPT_NAMES; i++) {
            snprintf(path, sizeof(path), "/store/%s", names[i % 4]);
            rc = newname_link(path, copy, kept_name(i));
        }
        check(store && copy && rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "four files with ten more names each in a directory, synced");
        made = writes_made;
        sent = flushes_sent;
        for (i = 0; copy && rc == 0 && i < KEPT_NAMES; i++) {
            rc = OPS->unlink(&mnt, copy, kept_name(i));
        }
        check(rc == 0 && writes_made <= made + 2 && flushes_sent == sent,
              "the forty names removed with two writes at most and no flush");
        last = copy ? order_inode_word(lock_ino(copy), 2) : 0;
        newname_put_dir(copy);
        rc = OPS->rmdir(&mnt, mnt.root, "copy");
        check(rc == 0 && last != 0 && fseek(image, (long)(last * 4096), SEEK_SET_) == 0 &&
                  fread(block, 1, sizeof(block), image) == sizeof(block) &&
                  async_entry_ino(block, kept_name(KEPT_NAMES - 1)) == 0,
              "then the directory, whose last block has no name on the device by then");
        check(OPS->sync(&mnt) == 0, "and the volume synced");
        newname_put_dir(store);
    }
    newname_judge(kept_stored, "each state has the files, their counts no lower than their names");
}

/** Whether each name that is there leads to the file that had it last, whole,
 * with a count no lower than the names. */
static int kept_whole(void)
{
    int a = !newname_absent("/a/x"), b = !newname_absent("/b/x");

    return (!a || (file_is("/a/x", kept_data(), kept_bytes) && kept_count("/a/x") >= 1u + b)) &&
           (!b || (file_is("/b/x", kept_data(), kept_bytes) && kept_count("/b/x") >= 1u + a)) &&
           (newname_absent("/b/new") || kept_count("/b/new") >= 1);
}

/**
 * A file of `bytes` that loses both its names, the first removal kept back
 * and the second its last, kept back too but for a file with a pointer
 * block, and a new file that takes its inode and blocks: no
 * state has a name on the inode cleared, on the new file or on a file cut
 * short. With `stops` the states are those of a stop of the kernel.
 */
static void kept_last_row(uint32_t bytes, int stops)
{
    void *a = 0, *b = 0, *f = 0;
    int rc, made, err, pointers = bytes > 12 * 4096;

    kept_bytes = bytes;
    newname_stops = stops;
    newname_freed = pointers;
    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = a && b ? newname_file(a, "x", 0) : -EINVAL;
        f = rc == 0 ? walk("/a/x", &err) : 0;
        rc = f ? write_at(f, kept_data(), bytes, 0) : -EINVAL;
        if (f) {
            OPS->put(&mnt, f);
        }
        rc = rc == 0 ? newname_link("/a/x", b, "x") : rc;
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(), "a file of two names, synced");
        made = writes_made;
        check(rc == 0 && OPS->unlink(&mnt, a, "x") == 0 && writes_made == made,
              "the removal of one writes nothing");
        check(rc == 0 && OPS->unlink(&mnt, b, "x") == 0 &&
                  (pointers ? writes_made >= made + 2 : writes_made == made),
              "that of its last writes both, or nothing where the free follows it");
        check(newname_file(b, "new", 1) == 0 && OPS->sync(&mnt) == 0, "a new file made and synced");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(kept_whole, stops      ? "no stop leaves a name on a file cut short"
                              : pointers ? "no state has a name on a file cut short"
                                         : "no state has a name on a freed or a later inode");
    newname_stops = 0;
    newname_freed = 0;
}

/**
 * A name of a file kept back and an fsync of the file, which writes its lower
 * count: the count goes to the medium after the name.
 */
static void kept_count_row(void)
{
    void *a = 0, *b = 0, *f = 0;
    int rc, err;

    kept_bytes = 4096;
    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = a && b ? newname_file(a, "x", 0) : -EINVAL;
        rc = rc == 0 ? newname_link("/a/x", b, "x") : rc;
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(), "a file of two names, synced");
        f = walk("/b/x", &err);
        check(f && OPS->unlink(&mnt, a, "x") == 0 && newname_fsync(f) == 0,
              "one name removed and the file fsynced");
        newname_put_dir(f);
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(kept_whole, "no state has the count below the names");
}

/** Make 40 files in the root, so that the next file's inode lies in another
 * table block than those made before. 0, or an error. */
static int kept_apart(void)
{
    char name[8];
    int i, rc = 0;

    for (i = 0; rc == 0 && i < 40; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        rc = newname_file(mnt.root, name, 3);
    }
    return rc;
}

/* How `kept_lost_row` takes a name of its file: its last one, by an unlink,
 * by one while a description has it open, or by a rename over it; or one of
 * two. */
enum { LOST_LAST, LOST_OPEN, LOST_OVER, LOST_ONE };

extern long kheap_host_fail_in; /* compat/kheap_host.c */
static long kept_refuse; /* the allocation that fails while `kept_lost_row` takes the name, or 0 */
static int kept_refused; /* whether the operation came to it */
static int kept_unread;  /* the file's inode table block cannot be read while it takes the name */

/** Whether "/a/x" is there and leads to the file that had the name or to the
 * one renamed over it, whole. */
static int kept_over(void)
{
    unsigned char first = 0;
    int err, got;
    void *n = walk("/a/x", &err);

    got = n ? read_at(n, &first, 1, 0) : -1;
    if (n) {
        OPS->put(&mnt, n);
    }
    return got == 1 && (first == 'b' ? newname_is("/a/x", 1) : kept_whole());
}

/** Make the files of `kept_lost_row` in `a` and `b`, on the medium, with
 * nothing left for a removal to wait for, and the inode of "x" in another
 * table block than theirs, beside that of "log". 0, or an error. */
static int kept_lost_files(void *a, void *b, uint32_t bytes, int how)
{
    int err, rc = a && b ? newname_file(a, "y", 1) : -EINVAL;
    void *f;

    rc = rc == 0 ? kept_apart() : rc;
    rc = rc == 0 ? newname_file(a, "x", 0) : rc;
    rc = rc == 0 ? newname_file(b, "log", 2) : rc;
    f = rc == 0 ? walk("/a/x", &err) : 0;
    rc = f ? write_at(f, kept_data(), bytes, 0) : -EINVAL;
    newname_put_dir(f);
    rc = rc == 0 && how == LOST_ONE ? newname_link("/a/x", b, "x") : rc;
    rc = rc == 0 ? OPS->sync(&mnt) : rc;
    rc = rc == 0 ? OPS->unlink(&mnt, mnt.root, "f0") : rc;
    return rc == 0 ? OPS->sync(&mnt) : rc;
}

/**
 * A file of `bytes` that loses a name as `how` says, and then a sync. With
 * `pending` a byte written to it waits in the file-write batch meanwhile and a
 * description has it open, and before the sync comes an fsync of the file
 * beside it in the inode table, of which the mode alone has changed: it writes
 * nothing before the table block that would have the disk flushed. With
 * `kept_refuse` that allocation of the operation fails, which may fail the
 * operation, and with `kept_unread` each read of the table block of the file's
 * inode, so that its lower count is not stored; the file, open meanwhile, is
 * fsynced and closed before that other fsync.
 * No state has the name on a file cut short, on an inode freed or on one whose
 * count is below its names.
 */
static void kept_lost_row(uint32_t bytes, int how, int pending, const char *what)
{
    void *a = 0, *b = 0, *f = 0, *g = 0, *h = 0, *y = 0;
    struct vfs_stat st;
    uint32_t freed = 0;
    int rc, err, faulty = kept_refuse != 0 || kept_unread;

    kept_bytes = bytes;
    newname_freed = 1;
    if (flush_row_mount()) {
        a = newname_dir(mnt.root, "a", "/a");
        b = newname_dir(mnt.root, "b", "/b");
        rc = kept_lost_files(a, b, bytes, how);
        y = rc == 0 ? walk("/a/y", &err) : 0;
        rc = y ? newname_fsync(y) : -EINVAL; /* so that a rename of it waits for nothing */
        g = rc == 0 ? walk("/b/log", &err) : 0;
        f = g && (pending || faulty || how == LOST_OPEN) ? walk("/a/x", &err) : 0;
        rc = f ? OPS->open(&mnt, f, 1, &h) : rc;
        if (rc == 0 && faulty) {
            (void)bcache_shrink(bcache_resident(), 0, &freed); /* no buffer has room for waits */
        }
        check(g && rc == 0 && newname_capture(), "a file on the medium, about to lose a name");
        if (pending) {
            check(h && OPS->write(&mnt, h, kept_data(), 1, 0) == 1 &&
                      ext2_writeback_holds(ext2_em_of(&mnt), f),
                  "a byte written to it waits in the batch");
        }
        if (kept_unread) {
            fail_read_block = inode_block_of(wimg, "/a/x");
            fail_read_hits = 0;
            read_pause = fail_block_reads;
        }
        kheap_host_fail_in = kept_refuse;
        rc = !g                 ? -EINVAL
             : how == LOST_OVER ? OPS->rename(&mnt, a, "y", a, "x")
                                : OPS->unlink(&mnt, a, "x");
        kept_refused = kept_refuse != 0 && kheap_host_fail_in == 0;
        kheap_host_fail_in = 0;
        read_pause = 0;
        read_fails = 0;
        fail_read_block = -1;
        check(rc == 0 || (kept_refused && rc == -ENOMEM), "the name goes");
        check(!kept_unread || fail_read_hits > 0, "with its inode's table block unread");
        check(!faulty || newname_fsync(f) == 0, "the open file is fsynced");
        if (h && !pending) {
            OPS->release(&mnt, h);
            newname_put_dir(f);
            f = h = 0;
        }
        if (pending || faulty) {
            memset(&st, 0, sizeof(st));
            st.mode = 0600;
            check(g && OPS->setattr(&mnt, g, VFS_SET_MODE, &st) == 0 && newname_fsync(g) == 0,
                  "the file beside it changes its mode and is fsynced");
        }
        if (h) {
            OPS->release(&mnt, h);
        }
        newname_put_dir(f);
        newname_put_dir(g);
        newname_put_dir(y);
        check(OPS->sync(&mnt) == 0, "and the volume synced");
        newname_put_dir(b);
        newname_put_dir(a);
    }
    newname_judge(how == LOST_OVER ? kept_over : kept_whole, what);
    newname_freed = 0;
}

/** `kept_lost_row` of a file of one block that loses its name as `how` says,
 * once for each allocation the operation makes, which fails. */
static void kept_refused_rows(int how, const char *what)
{
    kept_refused = 1;
    for (kept_refuse = 1; kept_refused; kept_refuse++) {
        kept_lost_row(4096, how, 0, what);
    }
    kept_refuse = 0;
}

/** The rows of a name that goes from a file with a pointer block, and from one
 * the file-write batch holds. */
static void kept_lost_rows(void)
{
    kept_last_row(KEPT_BYTES, 0);
    kept_lost_row(KEPT_BYTES, LOST_LAST, 0, "a file with a pointer block is removed whole");
    kept_lost_row(KEPT_BYTES, LOST_OPEN, 0, "and so when it is closed after its removal");
    kept_lost_row(KEPT_BYTES, LOST_OVER, 0, "and replaced whole");
    kept_lost_row(4096, LOST_OPEN, 1, "a file with a write in the batch is removed whole");
    kept_lost_row(4096, LOST_OVER, 1, "and replaced whole while the batch has a write");
    kept_lost_row(4096, LOST_ONE, 1, "and keeps a count for each name it has");
    kept_refused_rows(LOST_OVER, "and replaced whole though an allocation fails");
    kept_unread = 1;
    kept_lost_row(4096, LOST_OPEN, 0, "and removed whole though its inode cannot be stored");
    kept_lost_row(4096, LOST_ONE, 0, "and keeps a count for each name though it cannot be stored");
    kept_unread = 0;
}

/**
 * An fsync of a file whose inode is in another table block, beside a removal
 * kept back: once it has returned, a power cut leaves no removed name, as
 * when each removal was written at its call.
 */
static void kept_fsync_row(void)
{
    void *a = 0, *b = 0, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    a = newname_dir(mnt.root, "a", "/a");
    b = newname_dir(mnt.root, "b", "/b");
    rc = a && b ? newname_file(a, "x", 0) : -EINVAL;
    rc = rc == 0 ? kept_apart() : rc;
    rc = rc == 0 ? newname_file(b, "log", 1) : rc;
    rc = rc == 0 ? newname_link("/a/x", b, "x") : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "a file of two names and another, synced");
    f = walk("/b/log", &err);
    rc = f ? OPS->unlink(&mnt, a, "x") : -EINVAL;
    rc = rc == 0 ? write_at(f, newname_data(2), 4096, 0) : rc;
    check(rc == 0 && newname_fsync(f) == 0 && dev.writes_lost <= dev.writes_flushed,
          "one name removed, the other file written and fsynced");
    newname_put_dir(f);
    newname_put_dir(b);
    newname_put_dir(a);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/a/x") && newname_is("/b/x", 0) &&
              newname_is("/b/log", 2),
          "a power cut after the fsync leaves no removed name");
    unmount_image();
    flush_row_end();
}

/** Another processor's removal of `crossed.dir`'s name "x", from beginning to
 * end, just before the first removal, from directory `crossed.first`, takes
 * the lock its mark is kept under. */
static void kept_crossed_unlink(struct spinlock *lock)
{
    struct ext2_mount *em = ext2_em_of(&mnt);
    const struct ext2_newdir *e;

    if (lock != &em->newdir_lock) {
        return;
    }
    for (e = em->newdirs[crossed.first & (EXT2_NEWDIR_HASH - 1u)]; e && e->ino != crossed.first;
         e = e->next) {
    }
    if (e && e->cutting) {
        host_spin_hook = 0;
        crossed.rc = OPS->unlink(&mnt, crossed.dir, "x");
    }
}

/**
 * Two removals kept back in two directories cross on two processors: the
 * second runs whole between the first's reading of the count of marks and
 * its store of it (`removal_kept`). An fsync of a file whose inode is in
 * another table block then still writes both, so that a power cut after it
 * leaves neither name.
 */
static void kept_crossed_row(void)
{
    void *d[2] = {0, 0}, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    d[0] = newname_dir(mnt.root, "a", "/a");
    d[1] = newname_dir(mnt.root, "b", "/b");
    rc = d[0] && d[1] ? newname_file(mnt.root, "s0", 0) : -EINVAL;
    rc = rc == 0 ? newname_file(mnt.root, "s1", 1) : rc;
    rc = rc == 0 ? kept_apart() : rc;
    rc = rc == 0 ? newname_file(mnt.root, "log", 2) : rc;
    rc = rc == 0 ? newname_link("/s0", d[0], "x") : rc;
    rc = rc == 0 ? newname_link("/s1", d[1], "x") : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0, "two files of two names and another, synced");
    crossed.rc = 1;
    crossed.dir = d[1];
    crossed.first = d[0] ? (uint32_t)lock_ino(d[0]) : 0;
    host_spin_hook = kept_crossed_unlink;
    rc = d[0] ? OPS->unlink(&mnt, d[0], "x") : -EINVAL;
    host_spin_hook = 0;
    check(rc == 0 && crossed.rc == 0, "each loses one, the second inside the first's");
    f = walk("/log", &err);
    check(f && newname_fsync(f) == 0, "the other file is fsynced");
    newname_put_dir(f);
    newname_put_dir(d[1]);
    newname_put_dir(d[0]);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/a/x") && newname_absent("/b/x") &&
              newname_is("/s0", 0) && newname_is("/s1", 1),
          "a power cut after the fsync leaves neither name");
    unmount_image();
    flush_row_end();
}

/* The two hand-overs of `kept_missed_row`: process B stops in its removal
 * before its mark is kept, and goes on inside A's fsync. */
static int missed_rc;

/** The record of directory `ino` of the mount, or NULL. */
static const struct ext2_newdir *kept_record(uint32_t ino)
{
    const struct ext2_newdir *e = ext2_em_of(&mnt)->newdirs[ino & (EXT2_NEWDIR_HASH - 1u)];

    while (e && e->ino != ino) {
        e = e->next;
    }
    return e;
}

/** Process B's turn ends just before it takes the lock its removal's mark is
 * kept under: the first take after the entry is cleared in the cache. */
static void kept_missed_stop(struct spinlock *lock)
{
    const struct ext2_newdir *e = kept_record(crossed.first);

    if (lock == &ext2_em_of(&mnt)->newdir_lock && e && e->cutting) {
        host_spin_hook = 0;
        pass_turn();
    }
}

/** Process B goes on inside A's `ext2_removals_commit`, once that has written
 * the removal of A's own directory, whose record comes after B's. */
static void kept_missed_go(struct spinlock *lock)
{
    const struct ext2_newdir *e = kept_record(crossed.first + 1);

    if (lock == &ext2_em_of(&mnt)->newdir_lock && e && e->cut_written != 0) {
        host_spin_hook = 0;
        pass_turn();
    }
}

/** Process B: the removal of "x" from the first directory. */
static void kept_missed_body(void)
{
    host_spin_hook = kept_missed_stop;
    missed_rc = OPS->unlink(&mnt, crossed.dir, "x");
}

/**
 * A removal whose mark is read before another processor's removal is counted
 * and kept after an fsync there has passed its directory's record: that fsync
 * may leave it, but the next one, called once the removal has returned, writes
 * it, so that a power cut after it leaves neither name.
 */
static void kept_missed_row(void)
{
    void *d[2] = {0, 0}, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    d[0] = newname_dir(mnt.root, "a", "/a");
    d[1] = newname_dir(mnt.root, "b", "/b");
    rc = d[0] && d[1] ? newname_file(mnt.root, "s0", 0) : -EINVAL;
    rc = rc == 0 ? newname_file(mnt.root, "s1", 1) : rc;
    rc = rc == 0 ? kept_apart() : rc;
    rc = rc == 0 ? newname_file(mnt.root, "log", 2) : rc;
    rc = rc == 0 ? newname_link("/s0", d[0], "x") : rc;
    rc = rc == 0 ? newname_link("/s1", d[1], "x") : rc;
    crossed.first = d[0] ? (uint32_t)lock_ino(d[0]) : 0;
    check(rc == 0 && OPS->sync(&mnt) == 0 && lock_ino(d[1]) == crossed.first + 1,
          "two files of two names, in two directories of adjacent numbers, synced");
    f = walk("/log", &err);
    crossed.dir = d[0];
    missed_rc = 1;
    start_turns(kept_missed_body);
    pass_turn();
    rc = f && missed_rc == 1 ? OPS->unlink(&mnt, d[1], "x") : -EINVAL;
    host_spin_hook = kept_missed_go;
    rc = rc == 0 ? newname_fsync(f) : rc;
    check(rc == 0 && missed_rc == 0 && !turns_active() && !host_spin_hook,
          "one removal is kept back inside an fsync that has passed its directory");
    host_spin_hook = 0;
    finish_turns();
    check(f && newname_fsync(f) == 0, "the file is fsynced again");
    newname_put_dir(f);
    newname_put_dir(d[1]);
    newname_put_dir(d[0]);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/a/x") && newname_absent("/b/x") &&
              newname_is("/s0", 0) && newname_is("/s1", 1),
          "a power cut after that fsync leaves neither name");
    unmount_image();
    flush_row_end();
}

/** Another processor's removal of "x" from `crossed.dir`, from beginning to
 * end, just before the sweep of the records that the first removal starts
 * takes their lock: the first take once the root has a record. */
static void kept_swept_unlink(struct spinlock *lock)
{
    const struct ext2_newdir *e = kept_record(EXT2_ROOT_INO);

    if (lock == &ext2_em_of(&mnt)->newdir_lock && e && !e->cutting) {
        host_spin_hook = 0;
        crossed.rc = OPS->unlink(&mnt, crossed.dir, "x");
    }
}

/**
 * A removal kept back while another processor sweeps the records
 * (`newdirs_sweep`), after its look at a cache with no directory block to
 * write: the record of that removal stays, so that an fsync of another file
 * writes both and a power cut after it leaves neither name.
 */
static void kept_swept_row(void)
{
    void *d = 0, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    d = newname_dir(mnt.root, "a", "/a");
    rc = d ? newname_file(mnt.root, "s0", 0) : -EINVAL;
    rc = rc == 0 ? newname_file(mnt.root, "s1", 1) : rc;
    rc = rc == 0 ? kept_apart() : rc;
    rc = rc == 0 ? newname_file(mnt.root, "log", 2) : rc;
    rc = rc == 0 ? newname_link("/s0", d, "x") : rc;
    rc = rc == 0 ? newname_link("/s1", d, "y") : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0 && !kept_record(EXT2_ROOT_INO),
          "two files of two names and another, synced");
    crossed.rc = 1;
    crossed.dir = d;
    ext2_em_of(&mnt)->newdir_sweep = 1;
    host_spin_hook = kept_swept_unlink;
    rc = rc == 0 ? OPS->unlink(&mnt, mnt.root, "s1") : rc;
    host_spin_hook = 0;
    check(rc == 0 && crossed.rc == 0, "each loses one, the second inside the first's sweep");
    f = walk("/log", &err);
    check(f && newname_fsync(f) == 0, "the other file is fsynced");
    newname_put_dir(f);
    newname_put_dir(d);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/s1") && newname_absent("/a/x") &&
              newname_is("/s0", 0) && newname_is("/a/y", 1),
          "a power cut after the fsync leaves neither name");
    unmount_image();
    flush_row_end();
}

/** Process B's turn ends once the entry it gives is in the cache, before it
 * notes the entry's block: the first take of the lock of the names' marks with
 * the block dirty. */
static void kept_tied_stop(struct spinlock *lock)
{
    if (lock == &ext2_em_of(&mnt)->newdir_lock && bcache_dirtied(&dev, crossed.first) != 0) {
        host_spin_hook = 0;
        pass_turn();
    }
}

/** Once A's own name has its mark, and before a mark of its times, the names
 * so far are written as for a removal on another volume (`give`), and process B
 * goes on to its end. */
static void kept_tied_give(struct spinlock *lock)
{
    const struct ext2_mount *em = ext2_em_of(&mnt);

    if (lock != &em->newdir_lock && host_spin_held == 0 && em->only_at > em->only_sure) {
        host_spin_hook = 0;
        crossed.rc = OPS->give(&mnt);
        pass_turn();
    }
}

/** Process B: the name "new" given in the directory. */
static void kept_tied_body(void)
{
    host_spin_hook = kept_tied_stop;
    missed_rc = OPS->symlink(&mnt, crossed.dir, "new", "x");
}

/**
 * Two names given on two processors with no dirty mark between their own, while
 * a third writes the names so far (`names_commit`) and does not find the one
 * whose block has no note yet. The next removal of a last name writes that one,
 * so that a power cut which leaves the removal leaves the name.
 */
static void kept_tied_row(void)
{
    void *d = 0, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    d = newname_dir(mnt.root, "a", "/a");
    rc = d ? newname_file(mnt.root, "old", 0) : -EINVAL;
    f = rc == 0 ? walk("/old", &err) : 0;
    rc = f ? write_at(f, kept_data(), KEPT_BYTES, 0) : -EINVAL;
    newname_put_dir(f);
    rc = rc == 0 ? newname_file(d, "x", 1) : rc;
    check(rc == 0 && OPS->sync(&mnt) == 0 && OPS->give(&mnt) == 0,
          "a file with a pointer block and another, synced");
    crossed.rc = 1;
    crossed.dir = d;
    crossed.first = d ? (uint32_t)order_inode_word(lock_ino(d), 0) : 0;
    missed_rc = 1;
    start_turns(kept_tied_body);
    pass_turn();
    host_spin_hook = kept_tied_give;
    rc = missed_rc == 1 ? OPS->symlink(&mnt, mnt.root, "other", "x") : -EINVAL;
    check(rc == 0 && crossed.rc == 0 && missed_rc == 0 && !turns_active() && !host_spin_hook,
          "two names given, one noted after the names so far were written");
    host_spin_hook = 0;
    finish_turns();
    check(OPS->unlink(&mnt, mnt.root, "old") == 0, "the file is removed");
    newname_put_dir(d);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/old") && !newname_absent("/a/new"),
          "a power cut after the removal leaves the name given before it");
    unmount_image();
    flush_row_end();
}

/** Process B's turn ends once it has noted the block that names its directory
 * and not yet the one above: the first take of the lock of the names' marks
 * with a note on another block than its own. */
static void kept_path_stop(struct spinlock *lock)
{
    if (lock == &ext2_em_of(&mnt)->newdir_lock &&
        bcache_only_pending(&dev, bcache_marks(), crossed.first)) {
        host_spin_hook = 0;
        pass_turn();
    }
}

/** Process B: the name "new" given in the first directory. */
static void kept_path_body(void)
{
    host_spin_hook = kept_path_stop;
    missed_rc = OPS->symlink(&mnt, crossed.dir, "new", "x");
}

/**
 * Two names given on two processors in two directories of one new tree, the
 * second while the first is on its way up their common path (`name_only`): the
 * second has its whole path noted when its call returns, so that a power cut
 * after a removal leaves it where it was given.
 */
static void kept_path_row(void)
{
    void *p = 0, *q = 0, *d[2] = {0, 0}, *f = 0;
    int rc, err;

    if (!flush_row_mount()) {
        return;
    }
    rc = newname_file(mnt.root, "old", 0);
    f = rc == 0 ? walk("/old", &err) : 0;
    rc = f ? write_at(f, kept_data(), KEPT_BYTES, 0) : -EINVAL;
    newname_put_dir(f);
    check(rc == 0 && OPS->sync(&mnt) == 0 && OPS->give(&mnt) == 0,
          "a file with a pointer block, synced");
    p = newname_dir(mnt.root, "p", "/p");
    q = p ? newname_dir(p, "q", "/p/q") : 0;
    d[0] = q ? newname_dir(q, "a", "/p/q/a") : 0;
    d[1] = q ? newname_dir(q, "b", "/p/q/b") : 0;
    crossed.dir = d[0];
    crossed.first = d[0] ? ((const struct ext2_node *)d[0])->block[0] : 0;
    missed_rc = 1;
    if (d[0] && d[1]) {
        start_turns(kept_path_body);
        pass_turn();
        rc = missed_rc == 1 ? OPS->symlink(&mnt, d[1], "new", "x") : -EINVAL;
        rc = rc == 0 ? OPS->unlink(&mnt, mnt.root, "old") : rc;
        check(rc == 0 && turns_active() && !host_spin_hook,
              "a name given and the file removed while another name is given");
        finish_turns();
    }
    newname_put_dir(d[1]);
    newname_put_dir(d[0]);
    newname_put_dir(q);
    newname_put_dir(p);
    drop_as_crash();
    check(mount_ro() == 0 && newname_absent("/old") && !newname_absent("/p/q/b/new"),
          "a power cut after the removal leaves the name and its path");
    unmount_image();
    flush_row_end();
}

/**
 * A removal in one block of a directory after one in another that an fsync has
 * written: it leaves the other block alone, where a new name waits that must
 * not go to the device ahead of the names given before it.
 */
static void kept_other_block_row(void)
{
    void *d = 0, *f = 0;
    int i, rc, made, err;

    if (!flush_row_mount()) {
        return;
    }
    d = newname_dir(mnt.root, "d", "/d");
    rc = d ? newname_file(mnt.root, "s", 0) : -EINVAL;
    rc = rc == 0 ? newname_file(mnt.root, "log", 1) : rc;
    for (i = 0; rc == 0 && i < KEPT_NAMES; i++) {
        rc = newname_link("/s", d, kept_name(i));
    }
    check(rc == 0 && OPS->sync(&mnt) == 0, "a file with forty names in three blocks, synced");
    f = walk("/log", &err);
    rc = f ? OPS->unlink(&mnt, d, kept_name(KEPT_NAMES - 1)) : -EINVAL;
    check(rc == 0 && newname_fsync(f) == 0, "the last removed, and an fsync that writes it");
    rc = newname_file(d, kept_name(KEPT_NAMES - 1), 2);
    made = writes_made;
    rc = rc == 0 ? OPS->unlink(&mnt, d, kept_name(0)) : rc;
    check(rc == 0 && writes_made == made,
          "a new file under its name, and the first removed with no write of the new name");
    newname_put_dir(f);
    newname_put_dir(d);
    flush_row_end();
}

/** The rows of the removals kept back, and of a name taken again after one. */
static void kept_rows(void)
{
    kept_links_row();
    kept_last_row(4096, 0);
    kept_last_row(KEPT_BYTES, 1);
    kept_lost_rows();
    kept_count_row();
    kept_fsync_row();
    kept_crossed_row();
    kept_missed_row();
    kept_swept_row();
    kept_tied_row();
    kept_path_row();
    kept_other_block_row();
    async_reuse_row("a new file takes a name kept back", REUSE_CREATE, REUSE_REMOVED | REUSE_TWO);
    async_reuse_row("a link takes a name kept back", REUSE_LINK,
                    REUSE_FROM_ROOT | REUSE_REMOVED | REUSE_TWO);
    async_reuse_row("a file moved in takes a name kept back", REUSE_RENAME,
                    REUSE_FROM_ROOT | REUSE_REMOVED | REUSE_TWO);
    async_reuse_row("a link takes a name kept back before one in the next block", REUSE_LINK,
                    REUSE_FROM_ROOT | REUSE_REMOVED | REUSE_TWO | REUSE_NEXT);
}

#endif
