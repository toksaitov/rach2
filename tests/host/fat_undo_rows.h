/*
 * fat_undo_rows.h: rows of fat32_hosttest.c and exfat_hosttest.c, which include
 * this file, for a rename, an unlink and an rmdir that fail part of the way.
 * Each write and each flush of a change fails in turn, and for a rename to a
 * free name each write is followed by the loss of the block that the new name
 * goes to. Whatever fails, the change is whole or undone: a file has one of its
 * two names with its bytes, a file that was to be replaced is there with its
 * own bytes unless it was replaced, and a lookup finds the nodes that are held;
 * and the medium says the same once a sync has run and it is mounted again. The
 * file that includes this one gives `write_fail_in`, `write_hook`, `bad_block`,
 * `undo_mount` and `undo_check`.
 */
#ifndef FAT_UNDO_ROWS_H_
#define FAT_UNDO_ROWS_H_

#define UNDO_OLD "the old name.txt"
#define UNDO_NEW "another and longer name.bin"

/* The changes. The first three are renames from the directory SRC to the root:
 * of a file over a file, of a file to a free name, and of a directory over an
 * empty one. The last two are removals from SRC. */
enum undo_kind { UNDO_OVER, UNDO_FREE, UNDO_DIR, UNDO_UNLINK, UNDO_RMDIR, UNDO_KINDS };

static const char *const undo_names[UNDO_KINDS] = {
    "a rename over a file", "a rename to a free name", "a directory's rename over an empty one",
    "an unlink", "an rmdir"};

/* What fails in a run of a change. */
enum undo_fault { UNDO_WRITE, UNDO_FLUSH, UNDO_READ };

static const char *const undo_faults[] = {"write", "flush", "write, behind which a block is lost,"};

/* The state of the names: neither, as before the change, or as after it. */
enum undo_state { UNDO_TORN, UNDO_BEFORE, UNDO_AFTER };

/* The held nodes: SRC, what the old name names, and what the new one does. */
static void *undo_src, *undo_old, *undo_new;
/* The cache block that the new name's entries go to, once a run found it, and
 * the writes left before it is lost. */
static uint64_t undo_block;
static int undo_lose_in;

/** Whether the change moves or removes a directory. */
static int undo_is_dir(int kind)
{
    return kind == UNDO_DIR || kind == UNDO_RMDIR;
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

/** Load a volume, mount it and make the names of `kind`, all on the medium:
 * whether they were. */
static int undo_setup(int kind)
{
    undo_src = undo_old = undo_new = 0;
    load("--junk");
    if (undo_mount(0) != 0) {
        return 0;
    }
    undo_src = undo_make(mnt.root, "SRC", 1, "");
    if (undo_src) {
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
    void *old = undo_find(undo_src, UNDO_OLD), *new = undo_find(mnt.root, UNDO_NEW);
    void *up = undo_is_dir(kind) && kind != UNDO_RMDIR ? undo_find(undo_old, "..") : 0;

    if (old == undo_old && new == undo_new && (!up || up == undo_src)) {
        return UNDO_BEFORE;
    }
    return !old && new == (kind < UNDO_UNLINK ? undo_old : 0) && (!up || up == mnt.root)
               ? UNDO_AFTER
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

/** Put the nodes, sync and unmount, then mount the medium again from itself
 * alone: whether its names and bytes are those of `state`. */
static int undo_on_medium(int kind, enum undo_state state)
{
    int dirs = undo_is_dir(kind), over = kind == UNDO_OVER || kind == UNDO_DIR, ok;
    const char *one = dirs ? "" : "one", *two = dirs ? "" : "two";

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
    if (bcache_invalidate(&dev) != 0 || undo_mount(1) != 0) {
        return 0;
    }
    if (state == UNDO_BEFORE) {
        ok = undo_reads("/SRC/" UNDO_OLD, one) && undo_reads("/" UNDO_NEW, over ? two : 0);
    } else {
        ok = undo_reads("/SRC/" UNDO_OLD, 0) &&
             undo_reads("/" UNDO_NEW, kind < UNDO_UNLINK ? one : 0);
    }
    unmount_image();
    return ok;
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
 * judge what is left. */
static void undo_run(int kind, enum undo_fault fault, int k)
{
    enum undo_state state;
    char what[200];
    int rc;

    if (!undo_setup(kind)) {
        check(0, "the names of the undo rows are made");
        return;
    }
    if (fault == UNDO_WRITE) {
        write_fail_in = k;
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
    snprintf(what, sizeof(what), "and so it is on the medium (%s, %s %d)", undo_names[kind],
             undo_faults[fault], k);
    check(undo_on_medium(kind, state), what);
    undo_check(what);
}

/** Every change, whole at first, for the count of its writes and flushes, and
 * then with each fault at each of them. */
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
        writes = writes_made - writes;
        flushes = model.barriers - flushes;
        check(undo_on_medium(kind, UNDO_AFTER), "and on the medium");
        check(writes >= 1, "it writes");
        if (kind == UNDO_OVER) {
            undo_find_block();
        }
        for (k = 1; k <= writes; k++) {
            undo_run(kind, UNDO_WRITE, k);
            if (kind == UNDO_FREE && undo_block != 0) {
                undo_run(kind, UNDO_READ, k);
            }
        }
        for (k = 1; k <= flushes; k++) {
            undo_run(kind, UNDO_FLUSH, k);
        }
    }
}

#endif
