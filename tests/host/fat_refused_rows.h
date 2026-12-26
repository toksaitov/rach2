/*
 * fat_refused_rows.h: rows of fat32_hosttest.c and exfat_hosttest.c, which
 * include this file after fat_number_rows.h, for a disk that refuses a write of
 * a file's data. The disk of the rows refuses every write that has a marked
 * sector in it, or one of a range. The write that made such data must fail and
 * the file keep its size and its error, under whatever number a rename gives
 * it; the other files, the names and the free clusters are as if the write had
 * not been made, and the volume goes on. The free clusters of the volumes have
 * the bytes of a removed file, which the file must never show. A refused write
 * of a directory's block stops the volume, also in a cluster that was a file's
 * a moment before. The file that includes this one calls `refuse_write` for
 * each write of its device, and gives `refused_cluster`.
 */
#ifndef FAT_REFUSED_ROWS_H_
#define FAT_REFUSED_ROWS_H_

#define REFUSED_OLD  20480u /* the bytes of the file before the write */
#define REFUSED_MOST 40960u

/* The writes. The marked sector is the write's sixth. */
enum refused_kind { REFUSED_OVER, REFUSED_TAIL, REFUSED_FIRST, REFUSED_GAP, REFUSED_KINDS };

static const struct {
    const char *name;
    uint32_t held; /* the file's bytes before it */
    uint32_t at, count;
} refused_writes[REFUSED_KINDS] = {
    {"a write over old bytes", REFUSED_OLD, 4096, 8192},
    {"a write over the end", REFUSED_OLD, 18432, 12288},
    {"the first write", 0, 0, 8192},
    {"a write past the end", REFUSED_OLD, 24576, 8192},
};

static unsigned char refused_new[REFUSED_MOST];
static unsigned char refused_old[REFUSED_OLD], refused_beside[REFUSED_OLD];
static unsigned char refused_back[REFUSED_MOST];

/* The errors of files, by the number each has now, and of the file system. */
#define REFUSED_ERRORS 8
static struct {
    uint64_t ino;
    int told;
} refused_errors[REFUSED_ERRORS];
static int refused_fs_errors;

/** Count an error of the file `ino`, which in the rows of other faults, whose
 * errors nobody asks for, may take the place of another's. */
void vfs_ino_err_set(struct vfs_mount *m, uint64_t ino, int rc)
{
    int i, at = 0;

    (void)m;
    check(rc == -EIO, "a file's error is EIO");
    for (i = 0; i < REFUSED_ERRORS; i++) {
        if (refused_errors[i].told && refused_errors[i].ino == ino) {
            refused_errors[i].told++;
            return;
        }
        at = refused_errors[i].told ? at : i;
    }
    refused_errors[at].ino = ino;
    refused_errors[at].told = 1;
}

/** Count an error of no file that is known. */
void vfs_sb_err_set(struct vfs_mount *m, int rc)
{
    (void)m;
    (void)rc;
    refused_fs_errors++;
}

/** The errors and the watches go with the file to its other number. */
void vfs_ino_renumber(struct vfs_mount *m, uint64_t was, uint64_t now, int swap)
{
    int i;

    for (i = 0; i < REFUSED_ERRORS; i++) {
        if (refused_errors[i].told && refused_errors[i].ino == was) {
            refused_errors[i].ino = now;
        } else if (refused_errors[i].told && refused_errors[i].ino == now) {
            refused_errors[i].ino = was;
            refused_errors[i].told = swap ? refused_errors[i].told : 0;
        }
    }
    inotify_renumber(m, was, now, swap);
}

/** The errors and the watches end with the file. */
void vfs_ino_forget(struct vfs_mount *m, uint64_t ino)
{
    int i;

    for (i = 0; i < REFUSED_ERRORS; i++) {
        if (refused_errors[i].ino == ino) {
            refused_errors[i].told = 0;
        }
    }
    if (inotify_mount_watched(m)) {
        inotify_gone(m, ino);
    }
}

/** How many errors the file `node` has. */
static int refused_told(void *node)
{
    uint64_t ino = number_now(node);
    int i;

    for (i = 0; i < REFUSED_ERRORS; i++) {
        if (refused_errors[i].told && refused_errors[i].ino == ino) {
            return refused_errors[i].told;
        }
    }
    return 0;
}

/** How many errors all files have. */
static int refused_told_all(void)
{
    int i, n = 0;

    for (i = 0; i < REFUSED_ERRORS; i++) {
        n += refused_errors[i].told;
    }
    return n;
}

/** Whether a write that failed has stopped the volume. */
static int refused_stopped(void)
{
    return (dev.flags & BLOCK_WRITE_FAILED) != 0;
}

/** Fill `size` bytes at `to` with `c`, each sector with its number, from `from`
 * on, in it. */
static void refused_fill(unsigned char *to, uint32_t size, int c, uint32_t from)
{
    uint32_t i;

    __builtin_memset(to, c, size);
    for (i = 0; i < size / 512; i++) {
        to[i * 512 + 500] = (unsigned char)(from + i);
    }
}

/** The sector of the image whose bytes are `what`. */
static uint32_t refused_sector(const unsigned char *what)
{
    uint32_t lba;

    for (lba = 0; lba < dev.sector_count; lba++) {
        if (__builtin_memcmp(image + (unsigned long)lba * 512, what, 512) == 0) {
            return lba;
        }
    }
    check(0, "a sector of the refused file is in the image");
    return 0;
}

/** Load the volume `opt`, mount it with no error kept and nothing refused, and
 * make the file of `held` bytes and another beside it; whether that went. */
static int refused_setup(const char *opt, uint32_t held, void **file, void **other)
{
    int i;

    refuse_marked = 0;
    refuse_from = refuse_to = 0;
    refused_fs_errors = 0;
    for (i = 0; i < REFUSED_ERRORS; i++) {
        refused_errors[i].told = 0;
    }
    load(opt);
    dev.flags &= ~BLOCK_WRITE_FAILED;
    refused_fill(refused_old, sizeof(refused_old), 'w', 0);
    refused_fill(refused_beside, sizeof(refused_beside), 'o', 0);
    if (undo_mount(0) != 0) {
        check(0, "the volume of a refused write mounts");
        return 0;
    }
    *file = make_file(mnt.root, "lost.bin");
    *other = make_file(mnt.root, "other.bin");
    if (!*file || !*other || (held && write_at(*file, refused_old, held, 0) != 0) ||
        write_at(*other, refused_beside, 9000, 0) != 0) {
        check(0, "the files of a refused write are made");
        return 0;
    }
    refuse_marked = 1;
    refused_writes_made = 0;
    return 1;
}

/** The end of a row: the nodes given back, the volume unmounted as a user's is,
 * its medium judged, and mounted again to read. */
static void refused_again(void *file, void *other, const char *what)
{
    int rc;

    OPS->put(&mnt, file);
    OPS->put(&mnt, other);
    rc = OPS->prepare_unmount(&mnt);
    check(rc == 0, "the volume that lost a write unmounts");
    unmount_image();
    refuse_marked = 0;
    refuse_from = refuse_to = 0;
    check(run_check(check_out, sizeof(check_out)) == 0, what);
    check(bcache_invalidate(&dev) == 0, "nothing of the volume stays in the cache");
    if (undo_mount(1) != 0) {
        check(0, "the volume that lost a write mounts again");
    }
}

/** Whether the file `path` has `size` bytes, each sector the one of `was` or,
 * from `at` on, the one of `now`; the count of new sectors in `*fresh`. */
static int refused_reads(const char *path, uint32_t size, const unsigned char *was,
                         const unsigned char *now, uint32_t at, uint32_t *fresh)
{
    int err;
    void *n = walk(path, &err);
    int ok = n != 0 && read_all(n, refused_back, sizeof(refused_back)) == (long)size;
    uint32_t i;

    *fresh = 0;
    for (i = 0; ok && i < size; i += 512) {
        uint32_t part = size - i < 512 ? size - i : 512;

        if (now && i >= at && __builtin_memcmp(refused_back + i, now + i - at, part) == 0) {
            (*fresh)++;
        } else {
            ok = __builtin_memcmp(refused_back + i, was + i, part) == 0;
        }
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    return ok;
}

/** Say `claim` of the write `kind` on the volume `opt`. */
static void refused_check(int ok, const char *opt, int kind, const char *claim)
{
    char line[200];

    snprintf(line, sizeof(line), "%s that the disk refuses, %s: %s", refused_writes[kind].name, opt,
             claim);
    check(ok, line);
}

/** The write `kind` with a sector the disk refuses, on the volume `opt`; with
 * `again` it is made once more, without the mark. */
static void refused_write_row(const char *opt, int kind, int again)
{
    uint32_t held = refused_writes[kind].held, at = refused_writes[kind].at;
    uint32_t count = refused_writes[kind].count, end = held, fresh;
    void *file, *other, *after;
    struct vfs_stat st;

    if (!refused_setup(opt, held, &file, &other)) {
        return;
    }
    refused_fill(refused_new, count, 'n', 100);
    __builtin_memcpy(refused_new + 5 * 512, refuse_mark, sizeof(refuse_mark));
    refused_check(write_at(file, refused_new, count, at) == -EIO && refused_writes_made > 0, opt,
                  kind, "it fails");
    refused_check(!refused_stopped() && !(mnt.flags & VFS_MS_RDONLY), opt, kind,
                  "the volume goes on");
    refused_check(refused_told(file) == 1 && refused_told(other) == 0 && refused_fs_errors == 0,
                  opt, kind, "the file has one error, and the other none");
    refused_check(OPS->getattr(&mnt, file, &st) == 0 && st.size == held, opt, kind,
                  "the file has its size");
    refused_check(OPS->rename(&mnt, mnt.root, "lost.bin", mnt.root, "renamed file.bin") == 0 &&
                      refused_told(file) == 1,
                  opt, kind, "the error goes with the file to another name");
    after = make_file(mnt.root, "after.bin");
    refused_check(after && write_at(after, refused_old, 9000, 0) == 0 && refused_told(after) == 0,
                  opt, kind, "a file is made and written after it");
    if (after) {
        OPS->put(&mnt, after);
    }
    refused_check(OPS->fsync(&mnt, file) == 0 && OPS->sync(&mnt) == 0 && refused_told(file) == 1,
                  opt, kind, "no later sync finds the data again");
    if (again) {
        refused_fill(refused_new, count, 'n', 100);
        refused_check(write_at(file, refused_new, count, at) == 0, opt, kind, "it is made again");
        end = at + count > held ? at + count : held;
        if (kind == REFUSED_GAP) {
            __builtin_memset(refused_back, 0, sizeof(refused_back));
        }
    }
    refused_again(file, other, "a refused write leaves a volume with nothing to find");
    if (again && end > held) {
        static unsigned char whole[REFUSED_MOST];

        __builtin_memset(whole, 0, sizeof(whole));
        __builtin_memcpy(whole, refused_old, held);
        refused_check(refused_reads("/renamed file.bin", end, whole, refused_new, at, &fresh) &&
                          fresh == count / 512,
                      opt, kind, "the file has every byte written again");
    } else {
        refused_check(
            refused_reads("/renamed file.bin", held, refused_old, refused_new, at, &fresh) &&
                (!again || fresh == count / 512),
            opt, kind, "the file has old bytes of its own or new ones");
    }
    refused_check(refused_reads("/other.bin", 9000, refused_beside, 0, 0, &fresh) &&
                      refused_reads("/after.bin", 9000, refused_old, 0, 0, &fresh),
                  opt, kind, "the other files are whole");
    unmount_image();
}

/** A file's data that is in the cache when another's sync, or the volume's,
 * sends it: the disk refuses it, the file it is of has the error, and that sync
 * goes well. */
static void refused_beside_row(const char *opt, int whole)
{
    void *file, *other;
    struct bbuf *b;
    uint64_t blk;
    uint32_t first;

    if (!refused_setup(opt, REFUSED_OLD, &file, &other)) {
        return;
    }
    settle();
    blk = refused_sector(refused_old + 8192) / BCACHE_BLOCK_SECTORS;
    first = refused_cluster(refused_sector(refused_old));
    b = bcache_get(&dev, blk);
    if (b) {
        __builtin_memcpy(b->data + 1024, refuse_mark, sizeof(refuse_mark));
        bcache_data(b, 0, BCACHE_BLOCK_BYTES, first, 0);
        bcache_dirty_owned(b, whole ? first : FAT_OWNER_SHARED);
        bcache_release(b);
    }
    check(b != 0 && (whole ? OPS->sync(&mnt) : OPS->fsync(&mnt, other)) == 0 &&
              refused_writes_made > 0,
          whole ? "a sync of the volume that meets a file's refused data goes well"
                : "so does an fsync of another file");
    check(!refused_stopped() && refused_told(file) == 1 && refused_told(other) == 0,
          "and the file whose data it is has the error");
    check(OPS->unlink(&mnt, mnt.root, "lost.bin") == 0 && refused_told(file) == 1,
          "which it keeps without a name");
    OPS->put(&mnt, file);
    check(refused_told_all() == 0, "and which ends with it");
    file = make_file(mnt.root, "lost.bin");
    check(file && write_at(file, refused_old, 9000, 0) == 0 && refused_told(file) == 0,
          "the next file of its name has none");
    refused_again(file, other, "the volume of the two syncs has nothing to find");
    unmount_image();
}

/** Fill the volume with one file, so that the next cluster is one that a
 * removal frees. */
static void refused_fill_volume(void)
{
    static unsigned char filler[65536];
    void *f = make_file(mnt.root, "filler.bin");
    uint32_t step;
    uint64_t at = 0;

    __builtin_memset(filler, 'z', sizeof(filler));
    for (step = sizeof(filler); f && step >= 512; step /= 2) {
        while (write_at(f, filler, step, at) == 0) {
            at += step;
        }
    }
    check(f != 0 && at > 0, "a file fills the volume");
    if (f) {
        OPS->put(&mnt, f);
    }
}

/** A directory made in clusters that were a file's, and with `name` a file in
 * it: each write of the calls goes bad in turn, and whichever it is, calls that
 * say they went well have what they made on the volume. */
static void refused_names_row(const char *opt, int name)
{
    int at, met = 1, err, made, named, kept;
    void *file, *other, *dir, *n;

    for (at = 1; met && at < 40; at++) {
        if (!refused_setup(opt, REFUSED_OLD, &file, &other)) {
            return;
        }
        refused_fill_volume();
        made = OPS->unlink(&mnt, mnt.root, "lost.bin") == 0;
        OPS->put(&mnt, file);
        model.bad_in = at;
        made = made && OPS->mkdir(&mnt, mnt.root, "names", 0755) == 0;
        dir = made ? walk("/names", &err) : 0;
        n = dir && name ? make_file(dir, "a name in it.txt") : 0;
        named = !name || n != 0;
        met = model.bad;
        model.bad_in = 0;
        check(!met || refused_stopped() || (made && named),
              "a refused write of a name that stops nothing has lost none");
        check(!met || !(made && named) || refused_told(other) == 0,
              "a refused write of a name is no error of a file");
        if (n) {
            OPS->put(&mnt, n);
        }
        if (dir) {
            OPS->put(&mnt, dir);
        }
        OPS->put(&mnt, other);
        if (made && named && !refused_stopped()) {
            check(OPS->sync(&mnt) == 0, "the names go to the disk");
            settle();
        }
        kept = made && named && !refused_stopped();
        unmount_image();
        model.bad = 0;
        dev.flags &= ~BLOCK_WRITE_FAILED;
        bcache_drop(&dev);
        if (kept) {
            undo_check("the volume of calls that went well has whole directories");
            check(undo_mount(1) == 0 &&
                      (n = walk(name ? "/names/a name in it.txt" : "/names", &err)) != 0,
                  "the names of calls that went well are on the volume");
            if (n) {
                OPS->put(&mnt, n);
            }
            unmount_image();
        }
    }
    check(at > 3 && at < 40, "every write of the calls went bad once");
}

/** Directories and files of one cluster each, in turn, so that where clusters
 * are smaller than the cache's blocks a block has both. The disk refuses the
 * files' new data, and has the directories' names all the same: they are made,
 * though each goes with the bytes that are refused again. */
static void refused_near_row(const char *opt)
{
    static const char *const dirs[] = {"near one", "near two", "near three", "near four"};
    static const char *const files[] = {"one.bin", "two.bin", "three.bin", "four.bin"};
    void *file, *other, *dir[4], *n[4], *in;
    int i, err;

    if (!refused_setup(opt, REFUSED_OLD, &file, &other)) {
        return;
    }
    refused_fill(refused_new, 512, 'n', 100);
    for (i = 0; i < 4; i++) {
        check(OPS->mkdir(&mnt, mnt.root, dirs[i], 0755) == 0 && (dir[i] = walk(dirs[i], &err)) &&
                  (n[i] = make_file(mnt.root, files[i])) &&
                  write_at(n[i], refused_new, 512, 0) == 0,
              "a directory and a file beside it");
    }
    __builtin_memcpy(refused_new, refuse_mark, sizeof(refuse_mark));
    for (i = 0; i < 4; i++) {
        check(write_at(n[i], refused_new, 512, 0) == -EIO && refused_told(n[i]) == 1,
              "a file beside a directory loses its write");
    }
    for (i = 0; i < 4; i++) {
        in = make_file(dir[i], "a name in it.txt");
        check(in != 0 && !refused_stopped(), "a name is made beside data that is refused again");
        if (in) {
            OPS->put(&mnt, in);
        }
        OPS->put(&mnt, dir[i]);
        OPS->put(&mnt, n[i]);
    }
    refused_again(file, other, "the volume of names beside refused data has nothing to find");
    for (i = 0; i < 4; i++) {
        dir[i] = walk(dirs[i], &err);
        in = 0;
        check(dir[i] && OPS->lookup(&mnt, dir[i], "a name in it.txt", &in) == 0,
              "and has each of the names");
        if (in) {
            OPS->put(&mnt, in);
        }
        if (dir[i]) {
            OPS->put(&mnt, dir[i]);
        }
    }
    unmount_image();
}

/** Run the rows on the `n` volumes `opts`. */
static void refused_rows(const char *const *opts, int n)
{
    int i, kind;

    for (i = 0; i < n; i++) {
        for (kind = 0; kind < REFUSED_KINDS; kind++) {
            refused_write_row(opts[i], kind, 0);
            refused_write_row(opts[i], kind, 1);
        }
        refused_beside_row(opts[i], 0);
        refused_beside_row(opts[i], 1);
        refused_near_row(opts[i]);
        refused_names_row(opts[i], 0);
        refused_names_row(opts[i], 1);
    }
}

#endif /* FAT_REFUSED_ROWS_H_ */
