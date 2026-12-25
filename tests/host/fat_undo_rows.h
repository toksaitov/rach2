/*
 * fat_undo_rows.h: rows of fat32_hosttest.c and exfat_hosttest.c, which include
 * this file, for a change of a name that fails part of the way: a rename, an
 * unlink, an rmdir, a create and a mkdir. Each write and each flush of a change
 * fails in turn, a write once or with every later one of its block, and for a
 * rename to a free name each write is followed by the loss of the block that
 * the new name goes to. Whatever fails, the change is whole or undone: a file
 * has one of its two names with its bytes, a file that was to be replaced is
 * there with its own bytes unless it was replaced, and a lookup finds the nodes
 * that are held. The medium says the same at once, since a stick may be pulled
 * after the error, and when a sync has run, and a change undone leaves no
 * cluster lost, but for a block that stays bad. A rename is also stopped after
 * each of its writes, and after each that undoes it once one has failed: the
 * name it replaces is there with the old bytes or the new ones, and the file
 * never has two names. The file that includes this one gives
 * `write_fail_in`, `write_hook`, `bad_block`, `undo_mount` and `undo_check`.
 */
#ifndef FAT_UNDO_ROWS_H_
#define FAT_UNDO_ROWS_H_

#define UNDO_OLD  "the old name.txt"
#define UNDO_NEW  "another and longer name.bin"
#define UNDO_NEAR "the new name.txt"

/* The changes. The first three are renames of SRC/UNDO_OLD to UNDO_NEW in the
 * root: of a file over a file, of a file to a free name, and of a directory
 * over an empty one. They are on the medium when they return, and the rest need
 * not be: a file's rename to UNDO_NEAR in its directory, a name of as many
 * entries; the two removals of SRC/UNDO_OLD; and a file and a directory made as
 * UNDO_NEW in the root. */
enum undo_kind {
    UNDO_OVER,
    UNDO_FREE,
    UNDO_DIR,
    UNDO_HERE,
    UNDO_UNLINK,
    UNDO_RMDIR,
    UNDO_CREATE,
    UNDO_MKDIR,
    UNDO_KINDS
};

static const char *const undo_names[UNDO_KINDS] = {"a rename over a file",
                                                   "a rename to a free name",
                                                   "a directory's rename over an empty one",
                                                   "a rename in place",
                                                   "an unlink",
                                                   "an rmdir",
                                                   "a create",
                                                   "a mkdir"};

/* What fails in a run of a change. */
enum undo_fault { UNDO_WRITE, UNDO_BAD, UNDO_FLUSH, UNDO_READ };

static const char *const undo_faults[] = {"write", "write, whose block stays bad,", "flush",
                                          "write, behind which a block is lost,"};

/* The state of the names: neither, as before the change, or as after it. */
enum undo_state { UNDO_TORN, UNDO_BEFORE, UNDO_AFTER };

/* The held nodes: SRC, what the old name names, and what the new one does. */
static void *undo_src, *undo_old, *undo_new;
/* The cache block that the new name's entries go to, once a run found it, and
 * the writes left before it is lost. */
static uint64_t undo_block;
static int undo_lose_in;
/* The medium right after a change, and once a sync has run. */
static unsigned char undo_now[IMG_BYTES], undo_synced[IMG_BYTES];

/** Whether the change moves, removes or makes a directory. */
static int undo_is_dir(int kind)
{
    return kind == UNDO_DIR || kind == UNDO_RMDIR || kind == UNDO_MKDIR;
}

/** Whether the change moves the old name's file to the new name. */
static int undo_moves(int kind)
{
    return kind <= UNDO_HERE;
}

/** Whether the change makes the new name, with the old one left as it is. */
static int undo_makes(int kind)
{
    return kind >= UNDO_CREATE;
}

/** Make `name` in `dir`, a directory or a file with the bytes `text`: its node
 * held, or NULL. */
static void *undo_make(void *dir, const char *name, int is_dir, const char *text)
{
    void *n = 0;

    if (is_dir) {
        return OPS->mkdir(&mnt, dir, name, 0755) == 0 && OPS->lookup(&mnt, dir, name, &n) == 0 ? n
                                                                                               : 0;
    }
    n = make_file(dir, name);
    if (n && write_at(n, (const unsigned char *)text, 3, 0) != 0) {
        OPS->put(&mnt, n);
        n = 0;
    }
    return n;
}

/** Make the file `name` of two cache blocks in the root, so that what is made
 * before it and after it is in different blocks: whether it was made. */
static int undo_fill(const char *name)
{
    static const unsigned char filler[2 * BCACHE_BLOCK_BYTES];
    void *f = make_file(mnt.root, name);
    int ok = f && write_at(f, filler, sizeof(filler), 0) == 0;

    if (f) {
        OPS->put(&mnt, f);
    }
    return ok;
}

/** Load a volume, mount it and make the names of `kind`, all on the medium:
 * whether they were. The root, SRC and what the old name names are in different
 * blocks, so that a bad one takes one of them. */
static int undo_setup(int kind)
{
    undo_src = undo_old = undo_new = 0;
    load("--junk");
    if (undo_mount(0) != 0 || !undo_fill("FILLER1.BIN")) {
        return 0;
    }
    undo_src = undo_make(mnt.root, "SRC", 1, "");
    if (undo_src && undo_fill("FILLER2.BIN")) {
        undo_old = undo_make(undo_src, UNDO_OLD, undo_is_dir(kind), "one");
    }
    if (kind == UNDO_OVER || kind == UNDO_DIR) {
        undo_new = undo_make(mnt.root, UNDO_NEW, undo_is_dir(kind), "two");
        if (!undo_new) {
            return 0;
        }
    }
    bcache_sync(&dev);
    settle();
    return undo_old != 0;
}

/** Make the change `kind`: its answer. */
static int undo_change(int kind)
{
    if (kind == UNDO_UNLINK) {
        return OPS->unlink(&mnt, undo_src, UNDO_OLD);
    }
    if (kind == UNDO_RMDIR) {
        return OPS->rmdir(&mnt, undo_src, UNDO_OLD);
    }
    if (kind == UNDO_HERE) {
        return OPS->rename(&mnt, undo_src, UNDO_OLD, undo_src, UNDO_NEAR);
    }
    if (kind == UNDO_MKDIR) {
        return OPS->mkdir(&mnt, mnt.root, UNDO_NEW, 0755);
    }
    if (kind == UNDO_CREATE) {
        return OPS->create(&mnt, mnt.root, UNDO_NEW, 0644, &undo_new);
    }
    return OPS->rename(&mnt, undo_src, UNDO_OLD, mnt.root, UNDO_NEW);
}

/** The node that `name` names in `dir`, which the caller does not hold: only to
 * compare it. NULL when there is none, and `dir` itself after another error. */
static void *undo_find(void *dir, const char *name)
{
    void *n = 0;
    int rc = OPS->lookup(&mnt, dir, name, &n);

    if (rc != 0) {
        return rc == -ENOENT ? 0 : dir;
    }
    OPS->put(&mnt, n);
    return n;
}

/** What the lookups find on the mount after a change of `kind`. */
static enum undo_state undo_found(int kind)
{
    void *old = undo_find(undo_src, UNDO_OLD);
    void *new = kind == UNDO_HERE ? undo_find(undo_src, UNDO_NEAR) : undo_find(mnt.root, UNDO_NEW);
    void *up = kind == UNDO_DIR ? undo_find(undo_old, "..") : 0;

    if (undo_makes(kind)) {
        return old != undo_old || new == mnt.root ? UNDO_TORN : new ? UNDO_AFTER : UNDO_BEFORE;
    }
    if (old == undo_old && new == undo_new && (!up || up == undo_src)) {
        return UNDO_BEFORE;
    }
    return !old && new == (undo_moves(kind) ? undo_old : 0) && (!up || up == mnt.root) ? UNDO_AFTER
                                                                                       : UNDO_TORN;
}

/** Whether `path` on the mount is a file with the bytes `text`, or with NULL
 * for `text` names nothing, or with "" is there. */
static int undo_reads(const char *path, const char *text)
{
    unsigned char got[8];
    int err, ok;
    void *n = walk(path, &err);

    if (!n) {
        return !text && err == -ENOENT;
    }
    ok = text &&
         (!text[0] || (read_all(n, got, sizeof(got)) == 3 && got[0] == (unsigned char)text[0] &&
                       got[1] == (unsigned char)text[1] && got[2] == (unsigned char)text[2]));
    OPS->put(&mnt, n);
    return ok;
}

/** Put the nodes and unmount, with a sync that fails for a bad block, which is
 * good again afterwards. */
static void undo_end(void)
{
    if (undo_new) {
        OPS->put(&mnt, undo_new);
    }
    if (undo_old) {
        OPS->put(&mnt, undo_old);
    }
    if (undo_src) {
        OPS->put(&mnt, undo_src);
    }
    bcache_sync(&dev);
    unmount_image();
    bcache_sync(&dev);
    settle();
    model.bad = 0;
}

/** Mount the medium `what` from itself alone: which of the two states its names
 * and bytes are those of. */
static enum undo_state undo_on(const unsigned char *what, int kind)
{
    int dirs = undo_is_dir(kind), over = kind == UNDO_OVER || kind == UNDO_DIR;
    const char *one = dirs ? "" : "one", *two = dirs ? "" : "two";
    const char *new = kind == UNDO_HERE ? "/SRC/" UNDO_NEAR : "/" UNDO_NEW;
    enum undo_state state = UNDO_TORN;

    load_snapshot(what);
    if (undo_mount(1) != 0) {
        return UNDO_TORN;
    }
    if (undo_reads("/SRC/" UNDO_OLD, one) && undo_reads(new, over ? two : 0)) {
        state = UNDO_BEFORE;
    } else if (undo_makes(kind) ? undo_reads("/SRC/" UNDO_OLD, one) && undo_reads(new, "")
                                : undo_reads("/SRC/" UNDO_OLD, 0) &&
                                      undo_reads(new, undo_moves(kind) ? one : 0)) {
        state = UNDO_AFTER;
    }
    unmount_image();
    return state;
}

/** Find the block of the image that holds the new name, by its first five
 * letters in UTF-16, which both formats store in a row. */
static void undo_find_block(void)
{
    static const unsigned char want[] = {'a', 0, 'n', 0, 'o', 0, 't', 0, 'h', 0};
    uint64_t i;
    unsigned k;

    undo_block = 0;
    for (i = 0; i + sizeof(want) < IMG_BYTES && undo_block == 0; i++) {
        for (k = 0; k < sizeof(want) && image[i + k] == want[k]; k++) {
        }
        if (k == sizeof(want)) {
            undo_block = i / BCACHE_BLOCK_BYTES;
        }
    }
    check(undo_block != 0, "the block of the new name is found");
}

/** After a write: when it is the one to come before the loss, drop every clean
 * block that nobody holds from the cache, and have the new name's block fail
 * each read from now on. */
static void undo_lose(void)
{
    uint64_t blk;

    if (undo_lose_in > 0 && --undo_lose_in == 0) {
        for (blk = 0; blk < IMG_BYTES / BCACHE_BLOCK_BYTES; blk++) {
            bcache_forget(&dev, blk);
        }
        bad_block = undo_block;
    }
}

/** Run the change `kind` with the fault `fault` at its write or flush `k`, and
 * judge what is left. The changes from UNDO_HERE on may end with no flush, so
 * the medium may have either state until the next one. */
static void undo_run(int kind, enum undo_fault fault, int k)
{
    enum undo_state state, now;
    char what[200];
    int rc;

    if (!undo_setup(kind)) {
        check(0, "the names of the undo rows are made");
        return;
    }
    if (fault == UNDO_WRITE) {
        write_fail_in = k;
    } else if (fault == UNDO_BAD) {
        model.bad_in = k;
    } else if (fault == UNDO_FLUSH) {
        model.fail_barrier = model.barriers + k;
    } else {
        undo_lose_in = k;
        write_hook = undo_lose;
    }
    rc = undo_change(kind);
    write_fail_in = undo_lose_in = 0;
    model.fail_barrier = 0;
    write_hook = 0;
    bad_block = 0;
    state = undo_found(kind);
    snprintf(what, sizeof(what), "%s with a fault at %s %d is whole or undone (%d)",
             undo_names[kind], undo_faults[fault], k, rc);
    check(rc == 0 ? state == UNDO_AFTER : state != UNDO_TORN, what);
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, undo_now);
    undo_end();
    devmodel_copy(undo_synced, image, IMG_BYTES);
    now = undo_on(undo_now, kind);
    snprintf(what, sizeof(what), "and so it is on the medium at once (%s, %s %d)", undo_names[kind],
             undo_faults[fault], k);
    check(kind >= UNDO_HERE ? now != UNDO_TORN : now == state, what);
    undo_check(what);
    snprintf(what, sizeof(what), "and after a sync (%s, %s %d)", undo_names[kind],
             undo_faults[fault], k);
    check(undo_on(undo_synced, kind) == state, what);
    undo_check(what);
    check(state == UNDO_AFTER || fault == UNDO_BAD || !strstr(check_out, "check: lost: "),
          "and no cluster is lost by a change that was undone");
}

/** Stop the change `kind`, a rename, after its write `k`, with its write `fail`
 * failing, or for one below 0 its flush -`fail`, or for 0 nothing, so that the
 * stop may come on the way back: in every state the medium can be in, a name
 * that is replaced is there, and the file does not have both names. Whether the
 * change made as many writes. */
static int undo_stop(int kind, int fail, int k)
{
    const char *new = "/" UNDO_NEW, *one = undo_is_dir(kind) ? "" : "one";
    int keep, keeps, old, there, over = kind != UNDO_FREE, stopped;
    char what[200];

    if (!undo_setup(kind)) {
        check(0, "the names of the undo rows are made");
        return 0;
    }
    stop_after = writes_made + k;
    write_fail_in = fail > 0 ? fail : 0;
    model.fail_barrier = fail < 0 ? model.barriers - fail : 0;
    (void)undo_change(kind);
    write_fail_in = 0;
    model.fail_barrier = 0;
    stopped = writes_made >= stop_after;
    keeps = model.npending < DEVMODEL_KEEP_MOST ? model.npending : DEVMODEL_KEEP_MOST;
    for (keep = 0; keep <= keeps; keep++) {
        devmodel_snapshot(&model, keep, snaps[keep]);
    }
    undo_end();
    for (keep = 0; keep <= keeps; keep++) {
        load_snapshot(snaps[keep]);
        there = undo_mount(1) == 0;
        old = there && undo_reads("/SRC/" UNDO_OLD, one);
        if (over) {
            there = there && (undo_reads(new, one) || undo_reads(new, "two"));
        } else {
            there = there && !(old && undo_reads(new, one));
        }
        if (kind == UNDO_OVER) {
            there = there && !(old && undo_reads(new, one));
        }
        unmount_image();
        snprintf(what, sizeof(what),
                 "%s stopped after write %d, with %s %d failing and %d of the pending ones kept, "
                 "has each name right",
                 undo_names[kind], k, fail < 0 ? "flush" : "write", fail < 0 ? -fail : fail, keep);
        check(there, what);
        undo_check(what);
    }
    return stopped;
}

/** `undo_stop` of the rename `kind`, of `writes` writes and `flushes` flushes,
 * at each write; then with each write failing, at each from there on; and with
 * the last flush failing, when every place is written and all are put back. */
static void undo_stops(int kind, int writes, int flushes)
{
    int fail, k;

    for (k = 1; k <= writes; k++) {
        (void)undo_stop(kind, 0, k);
    }
    for (fail = 2; fail <= writes; fail++) {
        for (k = fail - 1; undo_stop(kind, fail, k); k++) {
        }
    }
    for (k = 1; undo_stop(kind, -flushes, k); k++) {
    }
}

/** The inode number of the held node `n`, or 0. */
static uint64_t undo_ino(void *n)
{
    struct vfs_stat st;

    return n && OPS->getattr(&mnt, n, &st) == 0 ? st.ino : 0;
}

/** Every change, whole at first, for the count of its writes and flushes, and
 * then with each fault at each of them. A replaced file that is held and the
 * file now under its name have different inode numbers. */
static void undo_rows(void)
{
    int kind, k, writes, flushes;

    for (kind = 0; kind < UNDO_KINDS; kind++) {
        if (!undo_setup(kind)) {
            check(0, "the names of the undo rows are made");
            return;
        }
        writes = writes_made;
        flushes = model.barriers;
        check(undo_change(kind) == 0 && undo_found(kind) == UNDO_AFTER, undo_names[kind]);
        check(kind != UNDO_OVER || undo_ino(undo_old) != undo_ino(undo_new),
              "a replaced file and the new one have different numbers");
        writes = writes_made - writes;
        flushes = model.barriers - flushes;
        devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, undo_now);
        undo_end();
        if (kind == UNDO_OVER) {
            undo_find_block();
        }
        devmodel_copy(undo_synced, image, IMG_BYTES);
        check(kind >= UNDO_HERE || undo_on(undo_now, kind) == UNDO_AFTER,
              "and on the medium when it returns");
        check(undo_on(undo_synced, kind) == UNDO_AFTER, "and on the medium after a sync");
        check(writes >= 1, "it writes");
        for (k = 1; k <= writes; k++) {
            undo_run(kind, UNDO_WRITE, k);
            undo_run(kind, UNDO_BAD, k);
            if (kind == UNDO_FREE && undo_block != 0) {
                undo_run(kind, UNDO_READ, k);
            }
        }
        for (k = 1; k <= flushes; k++) {
            undo_run(kind, UNDO_FLUSH, k);
        }
        if (kind <= UNDO_DIR) {
            undo_stops(kind, writes, flushes);
        }
    }
}

#endif
