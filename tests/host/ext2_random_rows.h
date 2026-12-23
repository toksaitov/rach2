/*
 * ext2_random_rows.h: random operations on names on a mount that writes
 * back, included by ext2_hosttest.c, judged in the states a disk with a
 * volatile cache may keep after a loss of power: what was synced before them
 * has a path, no directory has two entries of one name, and no file has more
 * names than its count. `EXT2_RANDOM_SEED` in the environment gives the first
 * seed, 1 by default, so that a long run is many short ones.
 */

#ifndef EXT2_RANDOM_ROWS_H_
#define EXT2_RANDOM_ROWS_H_

extern char *getenv(const char *name);
extern int atoi(const char *text);

/* The sequences of a run; the directories, of two blocks each, the last the
 * root; the names the operations use in each; and the bounds of the judge. */
#define RANDOM_RUNS    60
#define RANDOM_DIRS    4
#define RANDOM_NAMES   6
#define RANDOM_KEPT    64
#define RANDOM_ENTRIES 128
#define RANDOM_DEPTH   8
#define RANDOM_INODES  8192

static uint32_t random_state;

/* The inodes synced before the operations and not removed or replaced since,
 * 0 for one that was; the names the walk found of each inode; and the fault
 * it met. */
static uint32_t random_kept[RANDOM_KEPT];
static int random_kept_n;
static uint32_t random_found[RANDOM_INODES];
static char random_why[160];

/* An entry of a directory on the medium. */
struct random_entry {
    uint32_t ino;
    uint32_t len;
    const unsigned char *name;
};

/** The next number of the sequence, below `n`. */
static uint32_t random_below(uint32_t n)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state % n;
}

/** The slot of inode `ino`, of 128 bytes, on the medium `img`. */
static const unsigned char *random_inode(const unsigned char *img, uint32_t ino)
{
    uint32_t ipg = batch_word(img + 1024 + 40);
    uint32_t table = batch_word(img + 4096 + (ino - 1) / ipg * 32 + 8);

    return img + (uint64_t)table * 4096 + (ino - 1) % ipg * 128;
}

/** Read the entries of directory `dir` on the medium `img` but `.` and `..`
 * into `e`, `*n` of them. Returns 0, with `random_why` set, when two have one
 * name. */
static int random_entries(const unsigned char *img, uint32_t dir, struct random_entry *e,
                          uint32_t *n)
{
    const unsigned char *in = random_inode(img, dir);
    uint32_t blocks = batch_word(in + 4) / 4096, b, k;

    *n = 0;
    for (b = 0; b < blocks && b < 12; b++) {
        const unsigned char *d = img + (uint64_t)batch_word(in + 40 + b * 4) * 4096;
        uint32_t at, rec;

        for (at = 0; at + 8 <= 4096; at += rec) {
            const unsigned char *name = d + at + 8;
            uint32_t ino = batch_word(d + at), len = d[at + 6];

            rec = d[at + 4] | d[at + 5] << 8;
            if (rec < 8) {
                break;
            }
            if (ino == 0 || (name[0] == '.' && (len == 1 || (len == 2 && name[1] == '.')))) {
                continue;
            }
            for (k = 0; k < *n; k++) {
                if (e[k].len == len && memcmp(e[k].name, name, len) == 0) {
                    snprintf(random_why, sizeof(random_why),
                             "two entries %.20s in directory %u, of inodes %u and %u",
                             (const char *)name, dir, e[k].ino, ino);
                    return 0;
                }
            }
            if (*n < RANDOM_ENTRIES) {
                e[*n].ino = ino;
                e[*n].len = len;
                e[(*n)++].name = name;
            }
        }
    }
    return 1;
}

/** Walk directory `dir` of the medium `img`, at `depth`, counting the names
 * of each inode; a directory that a stop in its rename left two names is
 * walked once. Returns 0, with `random_why` set, at a fault. */
static int random_walk(const unsigned char *img, uint32_t dir, int depth)
{
    static struct random_entry entries[RANDOM_DEPTH][RANDOM_ENTRIES];
    struct random_entry *e = entries[depth];
    uint32_t n, i;

    if (!random_entries(img, dir, e, &n)) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        const unsigned char *in = random_inode(img, e[i].ino);
        uint32_t names = ++random_found[e[i].ino % RANDOM_INODES];
        uint32_t links = in[26] | in[27] << 8;

        if ((in[1] & 0xF0) == 0x40) {
            if (names == 1 && depth + 1 < RANDOM_DEPTH && !random_walk(img, e[i].ino, depth + 1)) {
                return 0;
            }
        } else if (links < names) {
            snprintf(random_why, sizeof(random_why), "inode %u has %u names and a count of %u",
                     e[i].ino, names, links);
            return 0;
        }
    }
    return 1;
}

/** Whether the medium `img` passes; a fault is printed after `lost` and the
 * write `k`. */
static int random_judge(const unsigned char *img, const char *lost, int k)
{
    int i, ok;

    memset(random_found, 0, sizeof(random_found));
    ok = random_walk(img, 2, 0);
    for (i = 0; ok && i < random_kept_n; i++) {
        if (random_kept[i] && random_found[random_kept[i] % RANDOM_INODES] == 0) {
            snprintf(random_why, sizeof(random_why), "synced inode %u has no path", random_kept[i]);
            ok = 0;
        }
    }
    if (!ok) {
        printf("  write %d %s: %s\n", k, lost, random_why);
    }
    return ok;
}

/** Put the bytes of write `k` on `to`: the write's own, or those `from` has
 * there. */
static void random_put(unsigned char *to, const unsigned char *from, int k)
{
    uint64_t at = wlog_lba[k] * 512;

    __builtin_memcpy(to + at, from ? from + at : wlog_data[k], wlog_count[k] * 512);
}

/**
 * Replay the captured writes over `durable`, the medium before them, with
 * `trial` a copy of it, and judge what a loss of power may leave of the
 * writes since the last flush: each alone, and each lost with the ones before
 * it kept and one after it, two and so on. Returns whether all pass; stops at
 * the first that does not.
 */
static int random_replay(unsigned char *durable, unsigned char *trial)
{
    int i, j, k, begin = 0;

    for (i = 0; i <= flush_n; i++) {
        int end = i < flush_n ? flush_log[i] : wlog_n;

        for (k = begin; k < end; k++) {
            random_put(trial, 0, k);
            if (!random_judge(trial, "alone", k)) {
                return 0;
            }
            random_put(trial, durable, k);
        }
        for (k = begin; k < end; k++) {
            for (j = begin; j < end; j++) {
                if (j != k) {
                    random_put(trial, 0, j);
                }
                if ((j > k || end == k + 1) && !random_judge(trial, "lost", k)) {
                    return 0;
                }
            }
            for (j = begin; j < end; j++) {
                random_put(trial, durable, j);
            }
        }
        for (k = begin; k < end; k++) {
            random_put(durable, 0, k);
            random_put(trial, 0, k);
        }
        begin = end;
    }
    return 1;
}

/** Judge inode `ino` no more, which an operation removed or replaced. */
static void random_forget(uint32_t ino)
{
    int i;

    for (i = 0; i < random_kept_n; i++) {
        if (random_kept[i] == ino) {
            random_kept[i] = 0;
        }
    }
}

/** Make the entry `name` of `dir`, a directory when `is_dir`, half of those
 * with a file `in`, to be judged. 0, or -errno. */
static int random_make(void *dir, const char *name, int is_dir)
{
    void *in = dir, *f = 0;
    int rc = is_dir ? OPS->mkdir(&mnt, dir, name, 0755) : 0;

    if (rc == 0 && is_dir) {
        random_kept[random_kept_n++] = (uint32_t)names_ino(dir, name);
        in = random_below(2) ? names_find(dir, name) : 0;
        name = "in";
    }
    if (rc == 0 && in) {
        f = make_file(in, name, &rc);
        random_kept[random_kept_n++] = (uint32_t)lock_ino(f);
    }
    if (f) {
        OPS->put(&mnt, f);
    }
    if (in && in != dir) {
        OPS->put(&mnt, in);
    }
    return rc;
}

/** Make the directories `d`, the root the last, each with three of the names
 * in its first block and the rest behind fillers in its second, half of them
 * directories, and sync them. 0, or -errno. */
static int random_volume(void **d)
{
    char name[201], path[3] = "/A";
    int i, k, err, rc = 0;

    random_kept_n = 0;
    d[RANDOM_DIRS - 1] = mnt.root;
    for (i = 0; i < RANDOM_DIRS - 1; i++) {
        path[1] = (char)('A' + i);
        rc = rc == 0 ? OPS->mkdir(&mnt, mnt.root, path + 1, 0755) : rc;
        d[i] = rc == 0 ? walk(path, &err) : 0;
    }
    for (i = 0; rc == 0 && i < RANDOM_DIRS; i++) {
        for (k = 0; rc == 0 && k < 27; k++) {
            void *f;

            if (k < 3 || k >= 25) {
                rc = random_make(d[i], names_name(name, 'p', k < 3 ? k : k - 22),
                                 (int)random_below(2));
                continue;
            }
            memset(name, 'x', 200);
            name[0] = (char)('a' + k);
            name[200] = '\0';
            f = make_file(d[i], name, &rc);
            if (f) {
                OPS->put(&mnt, f);
            }
        }
    }
    return rc == 0 ? OPS->sync(&mnt) : rc;
}

/** Move the file `in` out of the directory `x` of `from` to `y` of `to`, and
 * remove `x`. 0, or -errno with `x` left. */
static int random_empty(void *from, const char *x, void *to, const char *y)
{
    uint32_t dir = (uint32_t)names_ino(from, x), over = (uint32_t)names_ino(to, y);
    void *s = names_find(from, x);
    int rc = -ENOENT;

    if (s) {
        rc = names_ino(s, "in") ? OPS->rename(&mnt, s, "in", to, y) : -ENOENT;
        OPS->put(&mnt, s);
    }
    if (rc == 0) {
        random_forget(over);
        rc = OPS->rmdir(&mnt, from, x);
    }
    if (rc == 0) {
        random_forget(dir);
    }
    return rc;
}

/** Do the operation numbered `op`, from `x` of `from` to `y` of `to`. 0, or
 * nonzero when it could not be done. */
static int random_op(uint32_t op, void *from, const char *x, void *to, const char *y)
{
    uint32_t xi = (uint32_t)names_ino(from, x), yi = (uint32_t)names_ino(to, y);
    void *n;
    int rc;

    if (op < 7) {
        rc = xi ? OPS->rename(&mnt, from, x, to, y) : -ENOENT;
        if (rc == 0 && yi != xi) {
            random_forget(yi);
        }
        return rc;
    }
    switch (op) {
    case 7:
        n = names_find(from, x);
        rc = n ? OPS->link(&mnt, to, y, n) : -ENOENT;
        break;
    case 8:
        return OPS->mkdir(&mnt, to, y, 0755);
    case 9:
        n = yi ? 0 : make_file(to, y, &rc);
        rc = n ? OPS->fsync(&mnt, 0) : -EEXIST;
        break;
    case 10:
        rc = OPS->rmdir(&mnt, from, x);
        if (rc == 0) {
            random_forget(xi);
        }
        return rc;
    default:
        return random_empty(from, x, to, y);
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    return rc;
}

/** Do `count` operations drawn at random in the directories `d`, half of them
 * with the name the last rename or removal freed for the new one, and a
 * sync. The operations done go to `text`, of `size` bytes. */
static void random_ops(void **d, int count, char *text, uint32_t size)
{
    static const char *const names[RANDOM_NAMES] = {"p00", "p01", "p02", "p03", "p04", "p05"};
    int i, tries, freed = -1, at = 0;
    uint32_t name = 0;

    for (i = tries = 0; i < count && tries < 400; tries++) {
        uint32_t op = random_below(12), a = random_below(RANDOM_DIRS), b = a;
        uint32_t x = random_below(RANDOM_NAMES), y = random_below(RANDOM_NAMES);

        if (random_below(2)) {
            b = random_below(RANDOM_DIRS);
        }
        if (freed >= 0 && random_below(2)) {
            b = (uint32_t)freed;
            y = name;
            a = random_below(2) ? b : a;
        }
        if (random_op(op, d[a], names[x], d[b], names[y]) != 0) {
            continue;
        }
        i++;
        if (op < 7 || op > 9) {
            freed = (int)a;
            name = x;
        }
        if (at + 32 < (int)size) {
            at += snprintf(text + at, size - (uint32_t)at, " %u:%u/%s>%u/%s", op, a, names[x], b,
                           names[y]);
        }
    }
    check(OPS->sync(&mnt) == 0, "random operations on names are synced");
}

/**
 * RANDOM_RUNS sequences of 5, 8 or 11 operations on names, each on a volume of
 * its own: renames within four directories and between them, to free names
 * and over others, moves of the one file of a directory that is removed next,
 * links, creates, mkdirs and rmdirs. Every state of the medium that
 * `random_replay` makes must pass (`random_judge`); the seed and the
 * operations of a sequence that fails are printed.
 */
static void random_rows(void)
{
    const char *first = getenv("EXT2_RANDOM_SEED");
    uint32_t seed = first ? (uint32_t)atoi(first) : 1;
    int run, i, bad = 0;

    for (run = 0; run < RANDOM_RUNS; run++, seed++) {
        void *d[RANDOM_DIRS] = {0};
        unsigned char *durable, *trial;
        char text[400] = "";

        random_state = (seed * 2654435761u) | 1;
        if (!flush_row_mount()) {
            flush_row_end();
            return;
        }
        check(random_volume(d) == 0, "a volume for random operations on names is made and synced");
        durable = malloc(wbytes);
        trial = malloc(wbytes);
        if (!durable || !trial || fseek(image, 0, SEEK_SET_) != 0 ||
            fread(durable, 1, wbytes, image) != wbytes) {
            check(0, "the medium before random operations is copied");
        } else {
            __builtin_memcpy(trial, durable, wbytes);
            wlog_reset();
            wlog_capture = 1;
            random_ops(d, 5 + run % 3 * 3, text, sizeof(text));
            if (wlog_overflow || !random_replay(durable, trial)) {
                printf("  seed %u:%s\n", seed, text);
                bad++;
            }
            wlog_capture = 0;
            wlog_reset();
        }
        free(durable);
        free(trial);
        for (i = 0; i < RANDOM_DIRS - 1; i++) {
            if (d[i]) {
                OPS->put(&mnt, d[i]);
            }
        }
        flush_row_end();
    }
    printf("ext2-random: result: %d of %d sequences with a fault\n", bad, RANDOM_RUNS);
    check(bad == 0, "no loss of power beside random operations on names loses a synced path, "
                    "leaves two entries of one name or a count below the names");
}

#endif
