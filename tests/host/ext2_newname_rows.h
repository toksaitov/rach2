/*
 * ext2_newname_rows.h: rows of ext2_hosttest.c, which includes this file
 * after ext2_async_rows.h, for the removal of a name in a directory block
 * the device has never had a name in (`ext2_dir_remove_new`): it writes nothing
 * and waits for nothing, and no state a power cut can leave has a file
 * without a name or a name's older file; for the removal of a file that was
 * copied, which leaves the file or its copy; for a name added to the block
 * of a removal kept back, which goes with no write made for the removal; and
 * for a rename within a block, which leaves the file a name when the disk
 * writes a part of the block alone.
 */
#ifndef EXT2_NEWNAME_ROWS_H_
#define EXT2_NEWNAME_ROWS_H_

static unsigned char *newname_before; /* the medium when a capture began */
static int newname_stops; /* judge what a stop of the kernel leaves, no cut of the power */
static int newname_freed; /* a row takes a file's last name: allow the last two findings below */
static int newname_twice; /* a row renames a directory: judge by `newname_twice_findings` */

/* What e2fsck may repair after a cut: the counts and bitmaps, and an inode
 * without a name, which a make leaves whose inode is written first and a
 * removal whose name is. That a file keeps a name the rows look at. The last
 * two are of a file whose names are gone: its pointers are cleared and
 * `i_blocks` is not lowered yet, or its count is 0 and it is not freed yet. */
static const char *const newname_findings[] = {
    "Free inodes count wrong",  "Free blocks count wrong",        "Directories count wrong",
    "Block bitmap differences", "Inode bitmap differences",       "Inode # ref count is",
    "Unattached inode",         "Unconnected directory",          "'..' in ...",
    "Inode #, i_blocks is",     "Deleted inode # has zero dtime",
};

/* What a stop leaves beside them: a file whose names are gone and whose
 * pointers are cleared, `i_blocks` not lowered yet. */
static const char *const newname_stop_findings[] = {
    "Free inodes count wrong",  "Free blocks count wrong",  "Directories count wrong",
    "Block bitmap differences", "Inode bitmap differences", "Inode # ref count is",
    "Unattached inode",         "Inode #, i_blocks is",
};

/* What a cut leaves of a directory's rename: the counts and bitmaps, and both
 * names ("Entry 'newnnn' in /d (324) is a link to directory /d/old (325)."), of
 * which the check at a mount keeps one. */
static const char *const newname_twice_findings[] = {
    "Free inodes count wrong",
    "Free blocks count wrong",
    "Directories count wrong",
    "Block bitmap differences",
    "Inode bitmap differences",
    "Inode # ref count is",
    "Entry 'newn",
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
          : newname_twice
              ? findings_among(newname_twice_findings,
                               sizeof(newname_twice_findings) / sizeof(newname_twice_findings[0]))
              : findings_among(newname_findings,
                               sizeof(newname_findings) / sizeof(newname_findings[0]) -
                                   (newname_freed ? 0 : 2)));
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

/* The sectors of a directory's block, each of which a disk writes whole. */
#define TORN_SECTORS 8

/* The new name of `newname_torn_row`, of which a part of the block has its
 * beginning alone where it crosses into the next sector, and the length of the
 * names beside it. */
#define TORN_NAME 100

/* The length of the name before the new one's place in TORN_SPLIT: it begins in
 * one sector and its record's end, where the new entry goes, is in the next, in
 * the middle of what a longer name has left there. */
#define TORN_SHORT 72

/** The name of TORN_NAME letters that begins with `head`, in a buffer the next
 * call for another `which`, 0 or 1, keeps. */
static const char *torn_name(int which, const char *head)
{
    static char names[2][TORN_NAME + 1];

    memset(names[which], 'n', TORN_NAME);
    __builtin_memcpy(names[which], head, strlen(head));
    return names[which];
}

/* What `newname_torn_row` renames, and where to. */
#define TORN_BEHIND 0 /* a file, to a name behind its old one */
#define TORN_AHEAD  1 /* a file, to a name in a hole before it */
#define TORN_OVER   2 /* a file, over another behind it */
#define TORN_DIR    3 /* a directory with a file in it, to a name behind */
#define TORN_SPLIT  4 /* a file, to a name ahead split off an entry of the sector before */
static int torn_way;

/** Whether what `newname_torn_row` renamed has its old name or its new one,
 * with its bytes, and under the new name of a file it goes over nothing is but
 * that file or itself. */
static int newname_torn(void)
{
    const char *in = torn_way == TORN_DIR ? "/f" : "";
    char old[16], new[TORN_NAME + 16];

    snprintf(old, sizeof(old), "/d/old%s", in);
    snprintf(new, sizeof(new), "/d/%s%s", torn_name(0, "new"), in);
    if (torn_way == TORN_OVER && newname_is(new, 2)) {
        return newname_is(old, 0);
    }
    return newname_is(new, 0) || (torn_way != TORN_OVER && newname_is(old, 0));
}

/** Make in `d` what `newname_torn_row` renames, "old". 0, or an error. */
static int torn_make(void *d)
{
    void *sub;
    int rc;

    if (torn_way != TORN_DIR) {
        return newname_file(d, "old", 0);
    }
    sub = newname_dir(d, "old", "/d/old");
    rc = newname_file(sub, "f", 0);
    newname_put_dir(sub);
    return rc;
}

/** The bytes that the captured write `k` has for sector `lba` of the disk, or
 * NULL. */
static const unsigned char *torn_sector(int k, uint64_t lba)
{
    return lba >= wlog_lba[k] && lba < wlog_lba[k] + wlog_count[k]
               ? wlog_data[k] + (lba - wlog_lba[k]) * 512
               : 0;
}

/**
 * Judge every state in which a cut during the captured write `k` can leave the
 * block at sector `lba` of the medium `durable`, whose disk answered the writes
 * from `begin` on without a flush: each sector as it was or as any of those
 * writes has it, with the writes of other blocks, or without them. Counts the
 * states in `*states`. Returns whether all pass (`newname_state_ok`).
 */
static int torn_states_ok(const unsigned char *durable, unsigned char *trial, uint64_t lba,
                          int begin, int k, int *states)
{
    const unsigned char *had[TORN_SECTORS][8];
    int n[TORN_SECTORS], at[TORN_SECTORS], s, i, j, others, ok = 1;

    for (s = 0; s < TORN_SECTORS; s++) {
        had[s][0] = durable + (lba + s) * 512;
        n[s] = 1;
        for (i = begin; i <= k; i++) {
            const unsigned char *now = torn_sector(i, lba + s);

            for (j = 0; now && j < n[s] && memcmp(had[s][j], now, 512) != 0; j++) {
            }
            if (now && j == n[s] && j < 8) {
                had[s][n[s]++] = now;
            }
        }
    }
    for (others = 0; ok && others < 2; others++) {
        __builtin_memcpy(trial, durable, (unsigned long)wbytes);
        for (i = begin; others && i < k; i++) {
            newname_put(trial, i);
        }
        memset(at, 0, sizeof(at));
        for (s = 0; ok && s < TORN_SECTORS;) {
            for (s = 0; s < TORN_SECTORS; s++) {
                __builtin_memcpy(trial + (lba + s) * 512, had[s][at[s]], 512);
            }
            ok = newname_state_ok(trial, newname_torn);
            ++*states;
            for (s = 0; s < TORN_SECTORS && ++at[s] == n[s]; s++) {
                at[s] = 0;
            }
        }
    }
    return ok;
}

/**
 * A rename within a block of a directory, `way` of TORN_, of what is long on
 * the medium, on a disk that writes sectors of 512 bytes whole and no more. The
 * hole of TORN_AHEAD crosses from one sector into the next. Whatever part of
 * each write of the block the medium has when the power goes, what was renamed
 * has a name, since the new one is on the medium before the old one goes
 * (`moved_first`).
 */
static void newname_torn_row(int way)
{
    static const char *const ways[] = {"of a file to a name behind", "of a file to a name ahead",
                                       "of a file over another", "of a directory",
                                       "of a file to a name ahead in the next sector"};
    unsigned long bytes;
    unsigned char *durable = 0, *trial = 0;
    char pad[TORN_NAME + 1];
    uint64_t lba = 0;
    void *d = 0;
    int ahead = way == TORN_AHEAD || way == TORN_SPLIT;
    int i, k, begin = 0, end, states = 0, writes = 0, ok = 0, rc = -EINVAL;

    torn_way = way;
    newname_twice = way == TORN_DIR;
    if (flush_row_mount()) {
        d = newname_dir(mnt.root, "d", "/d");
        rc = d && !ahead ? torn_make(d) : d ? 0 : -EINVAL;
        rc = rc == 0 ? newname_file(mnt.root, "pads", 1) : rc;
        for (i = 0; rc == 0 && i < 12; i++) {
            snprintf(pad, sizeof(pad), "pad%02d", i);
            __builtin_memcpy(pad, torn_name(1, pad), sizeof(pad));
            rc = newname_link("/pads", d, pad);
        }
        if (rc == 0 && ahead) {
            rc = torn_make(d);
            rc = rc == 0 ? OPS->unlink(&mnt, d, torn_name(1, "pad04")) : rc;
        }
        if (rc == 0 && way == TORN_SPLIT) {
            rc = OPS->unlink(&mnt, d, torn_name(1, "pad05"));
            snprintf(pad, sizeof(pad), "%.*s", TORN_SHORT, torn_name(1, "short"));
            rc = rc == 0 ? newname_link("/pads", d, pad) : rc;
        } else if (rc == 0 && way == TORN_OVER) {
            rc = newname_file(d, torn_name(0, "new"), 2);
        }
        lba = d ? (uint64_t)((const struct ext2_node *)d)->block[0] * TORN_SECTORS : 0;
        check(rc == 0 && OPS->sync(&mnt) == 0 && newname_capture(),
              "a name and twelve beside it made and synced in a directory");
        rc = rc == 0 ? OPS->rename(&mnt, d, "old", d, torn_name(0, "new")) : rc;
        check(rc == 0 && newname_torn() && newname_absent("/d/old") && OPS->sync(&mnt) == 0,
              "renamed within its block, and the volume syncs");
        newname_put_dir(d);
    }
    wlog_capture = 0;
    end = wlog_n;
    flush_row_end();
    wlog_n = end;
    bytes = (unsigned long)wbytes;
    durable = malloc(bytes);
    trial = malloc(bytes);
    if (rc == 0 && durable && trial && newname_before && !wlog_overflow) {
        __builtin_memcpy(durable, newname_before, bytes);
        ok = 1;
    }
    for (i = 0; ok && i <= flush_n; i++) {
        end = i < flush_n && flush_log[i] < wlog_n ? flush_log[i] : wlog_n;
        for (k = begin; ok && k < end; k++) {
            if (torn_sector(k, lba)) {
                writes++;
                ok = torn_states_ok(durable, trial, lba, begin, k, &states);
            }
        }
        for (k = begin; ok && k < end; k++) {
            newname_put(durable, k);
        }
        begin = end > begin ? end : begin;
    }
    printf("ext2-newname: result: a rename %s within a block: %d writes of it, %d states judged\n",
           ways[way], writes, states);
    check(
        ok && writes == (ahead ? 3 : 2),
        "each part of the block's writes, the new name's, that of the record before it in another "
        "sector and the removal's, that a cut of the power leaves on the medium has what was "
        "renamed under one name or the other");
    newname_twice = 0;
    free(durable);
    free(trial);
    free(newname_before);
    newname_before = 0;
    wlog_reset();
}

/** The renames within a block, each part of whose writes a cut may leave. */
static void newname_torn_rows(void)
{
    newname_torn_row(TORN_BEHIND);
    newname_torn_row(TORN_AHEAD);
    newname_torn_row(TORN_OVER);
    newname_torn_row(TORN_DIR);
    newname_torn_row(TORN_SPLIT);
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
    newname_ahead_row();
    newname_given_row();
    newname_torn_rows();
}

#endif
